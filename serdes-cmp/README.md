# sds0 SerDes register comparison — working FW vs OpenWrt

Brings up/compares the port-6 (sds0, 2.5G HSGMII) SerDes config between the
known-good vendor firmware and the OpenWrt driver, register by register.

## Files

- `regs.list`            – one switch-core offset per line (relative to base `0x1b000000`).
- `dump_fw.sh`          – run on the WORKING firmware via `diag reg get`.
- `dump_openwrt.sh`     – run on OpenWrt via `devmem`.
- `compare_serdes.sh`   – diff the two `offset=value` dumps.

## Register coverage (regs.list)

All offsets/bit-fields are resolved from the SDK register tables under
`reference/rtl8198d/linux-5.10.x/.../sdk/src/hal/chipdef/rtl9607c/`
(`rtk_rtl9607c_reg_list.c` for base offsets, `rtk_rtl9607c_regField_list.c`
for bit-fields), and from the sds0 mode driver
`_rtl9607c_lan_sds0_modeV3_set()` in `dal_rtl9607c_port.c`.

Bundles:
- **MAC force/ability** (port 6): `0x114`, `0x1e4`, `0x250`.
- **SDS_CFG lane-mode** & **UTP_FIBER_AUTODET** at **both** candidate strides so
  the dump reveals which the working FW uses: SDK array stride `0x20`
  (`0x290`/`0x2e0`) vs u-boot/driver stride `4` (`0x274`/`0x2c4`).
  `rtl960x_dsa.c` currently programs the stride-4 u-boot offsets.
- **PLL select** `0x354`, **line-rate** `0x2d96c` (`_0`, sds0) + `0x2d970` (`_1`).
- **WSDS_HSG0 analog window** `ANA_00..ANA_0B` (`0x41000..0x4102c`) — the actual
  CDR / TX-drive / equalizer / impedance values the SDK programs **indirectly**.
  This is the key addition: `DIG_01`/`DIG_02` alone only show the *last doorbell
  write*, not the resulting analog configuration.
- **WSDS_HSG0 digital window** `DIG_00..04` (`0x41030..0x41040`) — indirect
  doorbell + status.
- **HSG0_SDS_REG0..2** (`0x41800..`) — serdes link/CDR status.
- **HSG0_FIB / FIB_EXT** blocks (`0x41C00..`, `0x41E00..`) — power-down + TX mode.

## Usage

1. On the working (stock) firmware:
   `sh dump_fw.sh serdes_fw.txt`
   (copy out `serdes_fw.txt` to your compare host)
2. On OpenWrt:
   `bash dump_openwrt.sh serdes_openwrt.txt`
   (copy out `serdes_openwrt.txt` to your compare host)
3. On the compare host:
   `bash compare_serdes.sh serdes_fw.txt serdes_openwrt.txt`

Offsets listed in `regs.list` include **both** candidate addresses for the mode
and clock registers (`0x274`/`0x2c4` — u-boot offset; `0x290`/`0x2e0` — SDK
"index 1") so the comparison reveals which one the working FW actually uses.

## Notes

- `diag reg get` addresses are switch-core offsets: `0x1b000000 + offset`.
- `devmem` takes the absolute physical address `0x1b000000 + offset`.
- The SoC/analog block (base `0xB8000000`, e.g. `0xb8000600`) is **not** covered –
  `diag reg get` cannot reach it. If you need it, read `0xb8000600` on OpenWrt with
  `devmem 0xb8000600 32`; on the FW use whatever SoC-mem command is available.
- The four HSG0 FIB/ANA/indirect registers (0x41000..0x41e4c) are the window where
  the analog blob lands, so include them to catch any analog-value drift.