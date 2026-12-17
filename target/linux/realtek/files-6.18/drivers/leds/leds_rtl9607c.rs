// SPDX-License-Identifier: GPL-2.0

//! LED driver for the Realtek RTL9607C SoC, exercising the in-tree Rust
//! led class bindings (`rust/kernel/led.rs` and friends).
//!
//! The hardware access is not implemented yet: every controller touchpoint is
//! a `pr_info!()` stub marked `TODO(hw)` standing in for the RTL9607C LED
//! engine. What the driver does exercise for real is the contract a
//! hardware-accelerated blink driver must honour
//! (see `include/linux/leds.h` `blink_set`):
//!
//! * when the caller passes zero delays (on either side), the driver
//!   substitutes sensible defaults and reports the values it actually
//!   programmed;
//! * the caller's delay variables and the internal blink flag are mutated only
//!   after the hardware write succeeded, so on `Err` the led core falls back
//!   to software blinking with the original values untouched; the reachable
//!   error path is demonstrated in `hw_blink_start()` (delays above
//!   `HW_MAX_DELAY_MS` -> `-EOPNOTSUPP`); the stub brightness write cannot
//!   fail, a real controller would report `Err` for values it cannot apply;
//! * setting the brightness to 0 stops the hardware blink again.
//!
//! It binds to platform devices with the `realtek,rtl9607c-leds`
//! compatible string; no shipped device tree uses it, so the driver stays
//! inert until a board opts in. To exercise it on a board — dmesg stub traces
//! and `/sys/class/leds/rtl9607c` — add a node like:
//!
//! ```dts
//! / {
//!     leds {
//!         compatible = "realtek,rtl9607c-leds";
//!     };
//! };
//! ```

use kernel::{
    bindings, c_str,
    device::{self, Bound, Core},
    led,
    new_spinlock, of,
    platform,
    prelude::*,
    sync::{aref::ARef, SpinLock},
};

/// Shadow of the (stubbed) controller state that a real driver would keep.
struct HwState {
    /// Hardware blink is currently active.
    blinking: bool,
}

/// Led operations of the RTL9607C controller.
///
/// The struct is embedded as the `ops` field of `led::Device`, so callbacks
/// reach it through `Deref`.
#[pin_data]
struct Rtl9607cLed {
    #[pin]
    state: SpinLock<HwState>,
}

impl Rtl9607cLed {
    /// Delay used when the caller asks for "any sensible value".
    const DEFAULT_BLINK_DELAY_MS: usize = 200;
    /// The stub hardware can only produce this fixed blink period.
    const HW_BLINK_PERIOD_MS: usize = 90;
    /// The slowest blink phase the stub hardware can time.
    const HW_MAX_DELAY_MS: usize = 1000;

    fn new() -> impl PinInit<Self, Error> {
        try_pin_init!(Self {
            state <- new_spinlock!(HwState { blinking: false }),
        })
    }

    /// TODO(hw): write the real brightness/duty-cycle register here. A real
    /// driver would return `Err` when the value cannot be applied; the stub
    /// accepts everything.
    fn hw_set_brightness(&self, brightness: u32) {
        pr_info!("leds_rtl9607c: hw_set_brightness({brightness}) [stub]\n");
    }

    /// TODO(hw): program the real blink timer. Returns the delays the
    /// hardware actually uses; the stub can only time `HW_BLINK_PERIOD_MS`
    /// and only up to `HW_MAX_DELAY_MS`, rejecting slower requests with
    /// `-EOPNOTSUPP` before touching anything, which makes the led core blink
    /// in software instead.
    fn hw_blink_start(&self, delay_on: usize, delay_off: usize) -> Result<(usize, usize)> {
        if delay_on > Self::HW_MAX_DELAY_MS || delay_off > Self::HW_MAX_DELAY_MS {
            pr_info!(
                "leds_rtl9607c: hw_blink_start(on={delay_on}ms off={delay_off}ms) exceeds stub hardware, falling back to software blink [stub]\n"
            );
            // `error::code` only carries `ENOTSUPP`; the led core reports
            // unsupported hardware as the ABI's `-EOPNOTSUPP`.
            return Err(Error::from_errno(-(bindings::EOPNOTSUPP as i32)));
        }

        pr_info!(
            "leds_rtl9607c: hw_blink_start(on={delay_on}ms off={delay_off}ms) [stub]\n"
        );
        Ok((Self::HW_BLINK_PERIOD_MS, Self::HW_BLINK_PERIOD_MS))
    }

    /// TODO(hw): stop the real blink timer here.
    fn hw_blink_stop(&self) {
        pr_info!("leds_rtl9607c: hw_blink_stop() [stub]\n");
    }
}

#[vtable]
impl led::LedOps for Rtl9607cLed {
    type Mode = led::Normal;

    // The led core may call back from atomic context (blink timer), so the
    // stubs must not sleep and the shared state uses a spinlock.
    const BLOCKING: bool = false;
    const MAX_BRIGHTNESS: u32 = 255;

    fn brightness_set<'bound>(self: &led::Device<'bound, Self>, brightness: u32) -> Result {
        let mut state = self.state.lock();

        // Turning the led off must also stop hardware blinking.
        if brightness == 0 && state.blinking {
            self.hw_blink_stop();
            state.blinking = false;
        }

        self.hw_set_brightness(brightness);
        Ok(())
    }

    fn blink_set<'bound>(
        self: &led::Device<'bound, Self>,
        delay_on: &mut usize,
        delay_off: &mut usize,
    ) -> Result {
        // A zero delay means "the driver should pick a sensible default";
        // substitute per side so no zero-length phase reaches the controller.
        let req_on = if *delay_on == 0 {
            Self::DEFAULT_BLINK_DELAY_MS
        } else {
            *delay_on
        };
        let req_off = if *delay_off == 0 {
            Self::DEFAULT_BLINK_DELAY_MS
        } else {
            *delay_off
        };

        // Hold the lock across the hardware write and the flag update: a
        // concurrent `brightness_set(0)` must not observe a half-applied
        // blink state (and callbacks must not sleep, `BLOCKING = false`).
        let mut state = self.state.lock();

        // On `Err` this returns before any delay write-back or flag update,
        // so the led core falls back to software blinking untouched.
        let (on, off) = self.hw_blink_start(req_on, req_off)?;

        state.blinking = true;

        // Report the (possibly adjusted) delays back only after the hardware
        // accepted them.
        *delay_on = on;
        *delay_off = off;
        Ok(())
    }
}

/// Driver state of one RTL9607C led device.
#[pin_data]
struct Rtl9607cLedDevice {
    /// The registered led class device.
    ///
    /// `led::Device` normally borrows the parent device; the borrow is
    /// laundered to `'static` in `probe` because this struct owns a strong
    /// reference to the parent (`_parent`) and is destroyed before the parent
    /// device goes away. Declared first, so it drops (unregisters) before
    /// `_parent`.
    #[pin]
    led: led::Device<'static, Rtl9607cLed>,
    /// Keeps the parent device alive while the led class device exists.
    _parent: ARef<device::Device>,
}

kernel::of_device_table!(
    OF_TABLE,
    MODULE_OF_TABLE,
    <Rtl9607cLedDevice as platform::Driver>::IdInfo,
    [(of::DeviceId::new(c_str!("realtek,rtl9607c-leds")), ())]
);

impl platform::Driver for Rtl9607cLedDevice {
    type IdInfo = ();
    const OF_ID_TABLE: Option<of::IdTable<Self::IdInfo>> = Some(&OF_TABLE);

    fn probe(
        pdev: &platform::Device<Core>,
        _id_info: Option<&Self::IdInfo>,
    ) -> Result<Pin<KBox<Self>>> {
        let dev = pdev.as_ref();

        // The led core takes its own reference to the parent device on
        // registration, and `Rtl9607cLedDevice` holds one more (`_parent`) for as
        // long as the `led::Device` exists, so the reference stays valid for
        // the whole lifetime of the object below.
        let parent: &device::Device<Bound> = dev;

        // SAFETY: during `probe` the device is bound to this driver, and the
        // laundered reference is only used to register the led class device,
        // which itself takes a parent reference. The `ARef` stored in
        // `_parent` below keeps the `struct device` refcount non-zero while
        // `Rtl9607cLedDevice` exists, and its field order destroys `led`
        // (unregistering) before `_parent`, so the pointee outlives every use
        // of the `'static` borrow.
        // CAST: Extending the lifetime of `&device::Device<Bound>` to
        // `'static`; the pointer never changes (the type is
        // `#[repr(transparent)]` over `bindings::device` for every context).
        let parent: &'static device::Device<Bound> = unsafe {
            core::mem::transmute::<&device::Device<Bound>, &'static device::Device<Bound>>(parent)
        };

        KBox::pin_init(
            try_pin_init!(Self {
                led <- led::DeviceBuilder::<led::Named>::new()
                    .name(c_str!("rtl9607c"))
                    .color(led::Color::Amber)
                    .build(parent, Rtl9607cLed::new()),
                _parent: ARef::from(dev),
            }),
            GFP_KERNEL,
        )
    }
}

kernel::module_platform_driver! {
    type: Rtl9607cLedDevice,
    name: "leds_rtl9607c",
    authors: ["openwrt-dev"],
    description: "RTL9607C Rust LED driver demonstrating hardware-accelerated blinking",
    license: "GPL v2",
}
