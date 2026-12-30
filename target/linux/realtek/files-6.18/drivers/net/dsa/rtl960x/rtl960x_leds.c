// SPDX-License-Identifier: GPL-2.0-only
/*
 * LED backend for the RTL9607C integrated LED engine.
 *
 * The LED pins of the switch are described by a standard "led-controller"
 * node under the switch device tree node and driven directly by the LED
 * engine registers. A "netdev" hw_control trigger offloads link, speed and
 * activity blink to the chip, so link state changes produce no software
 * activity on the CPU.
 *
 * Register layout follows the SDK chipdef for RTL9607C
 * (DATA_LED_CFG_RTL9607C_FIELDS in rtk_rtl9607c_regField_list.c):
 * every LED pad 0..17 has its own DATA_LED_CFG register.
 *
 * See the SDK chipdef sources rtk_rtl9607c_regField_list.c and
 * dal_rtl9607c_led.c for the full register and field reference.
 */

#include <linux/bitfield.h>
#include <linux/device.h>
#include <linux/leds.h>
#include <linux/minmax.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/string.h>
#include <dt-bindings/leds/common.h>

#include "rtl960x_dsa.h"
#include "rtl960x_leds.h"

/* LED engine registers, offsets from Assembler Start (0x0000_0000). */
#define RTL9607C_LED_LED			0x1E000 /* catalog: USED - LED LED_LED */
#define  RTL9607C_LED_SEL			BIT(0)	/* catalog: USED - LED LED_SEL */
#define RTL9607C_DATA_LED_CFG(n)		(0x1E004 + 4 * (n))
						/* catalog: USED - LED DATA_LED_CFG[n] */
#define  RTL9607C_LED_CFG_START			16	/* catalog: USED - LED LED_CFG start */
#define  RTL9607C_LED_CFG_END			20	/* catalog: USED - LED LED_CFG end */
#define  RTL9607C_LED_CFG_MASK			GENMASK(20, 16)
						/* catalog: USED - LED LED_CFG mask */
#define  RTL9607C_CPU_FORCE_MOD			BIT(14)	/* catalog: USED - LED CPU_FORCE_MOD */
#define  RTL9607C_HSG_SPD2500			BIT(13)	/* catalog: unused — non-utp-features */
#define  RTL9607C_UTP_SPD1000			BIT(12)	/* catalog: USED - LED SPD1000 */
#define  RTL9607C_UTP_SPD500			BIT(11)	/* catalog: unused — non-utp-features */
#define  RTL9607C_UTP_SPD100			BIT(10)	/* catalog: USED - LED SPD100 */
#define  RTL9607C_UTP_SPD10			BIT(9)	/* catalog: USED - LED SPD10 */
#define  RTL9607C_UTP_DUP			BIT(8)	/* catalog: USED - LED DUP */
#define  RTL9607C_HSG_SPD2500_ACT		BIT(7)	/* catalog: unused — non-utp-features */
#define  RTL9607C_UTP_SPD1000_ACT		BIT(6)	/* catalog: unused — mapping-table extension */
#define  RTL9607C_UTP_SPD500_ACT		BIT(5)	/* catalog: unused — non-utp-features */
#define  RTL9607C_UTP_SPD100_ACT		BIT(4)	/* catalog: unused — mapping-table extension */
#define  RTL9607C_UTP_SPD10_ACT			BIT(3)	/* catalog: unused — mapping-table extension */
#define  RTL9607C_UTP_RX_ACT			BIT(2)	/* catalog: USED - LED RX_ACT */
#define  RTL9607C_UTP_TX_ACT			BIT(1)	/* catalog: USED - LED TX_ACT */
#define  RTL9607C_UTP_COL			BIT(0)	/* catalog: unused — debug */
/* Event enables are bits [13:0]; bit 15 is reserved, LED_CFG is [20:16]. */
#define  RTL9607C_LED_EVENT_MASK		GENMASK(13, 0)
						/* catalog: USED - LED DATA_LED_CFG mask */
/*
 * The catalog lists event enables as "bit = enum index" but the 9607C
 * chipdef inserts the 2.5G bits into the list, so the speed/duplex bits
 * above RX/TX_ACT sit one position higher than the generic SDK enum
 * implies; the register values above are the real hardware bits.
 */
/*
 * rtk_led_event_led_type_e PON_LINK, SOC_LINK_ACK, PON_ALARM and
 * PON_WARNING have no DATA_LED_CFG event bit on this chip: the PON DAL
 * reuses the UTP_SPD1000 bit for the PON link state and drives the
 * alarm patterns over the serial LED bus, so their absence from the
 * field defines above is not an oversight.
 */
						/* catalog: unused — no 9607C event bits */
#define RTL9607C_LED_FORCE_VALUE		0x1E054 /* catalog: USED - LED LED_FORCE_VALUE_CFG */
#define  RTL9607C_LED_FORCE_WORD(n)		((n) / 16)	/* catalog: USED - LED LED_FORCE_VALUE index */
#define  RTL9607C_LED_FORCE_SHIFT(n)		(2 * ((n) % 16))
						/* catalog: USED - LED FORCE_VAL start (formula) */
#define  RTL9607C_LED_FORCE_MASK		GENMASK(1, 0)
#define RTL9607C_LED_BLINK_RATE			0x1E05C /* catalog: USED - LED LED_BLINK_RATE */
#define  RTL9607C_SEL_LED_FORCE_RATE		GENMASK(5, 3)
						/* catalog: USED - LED SEL_LED_FORCE_RATE mask */
#define  RTL9607C_SEL_LED_FORCE_RATE_START	3	/* catalog: USED - LED BLINK_RATE start */
#define  RTL9607C_SEL_LED_FORCE_RATE_END	5	/* catalog: USED - LED BLINK_RATE end */
#define RTL9607C_LED_EN				0x1E068 /* catalog: USED - LED LED_EN */
#define  RTL9607C_LEDn_PARA_EN(n)		BIT((n) + 1)
						/* catalog: USED - LED LED0..17_PARA_EN at lsp n+1 */
#define  RTL9607C_LED_SERI_DATA_EN		BIT(25)	/* catalog: USED - LED LED_SERI_DATA_EN */
#define RTL9607C_IO_LED_EN			0x23010 /* catalog: USED - PSM IO_LED_EN */
						/* The same bits are the pled0..pled17
						 * groups of pinctrl-rtl9607c.c; no
						 * board requests those groups, so this
						 * driver writes the bits directly.
						 */
#define  RTL9607C_LEDn_EN(n)			BIT(n)	/* catalog: USED - PSM IO_LED0..17_EN at lsp n */
#define  RTL9607C_SERI_LED_EN			BIT(23)	/* catalog: USED - PSM SERI_LED_EN */

/*
 * DATA_LED_CFG.LED_CFG event type values from the 9607C DAL: NONE=0,
 * UTP0=0x01 .. UTP4=0x05, FIBER=0x06, RGMII=0x09, PON=0x1B, USB0=0x1C,
 * USB1=0x1D, SATA=0x1E. Only UTP sources are programmed here.
 */
#define RTL9607C_LED_TYPE_NONE			0x00
						/* catalog: unused — reserved for CPU-force */
#define RTL9607C_LED_TYPE_UTP(n)		((n) + 1)
						/* catalog: USED - LED UTP0..UTP4 */
#define RTL9607C_LED_TYPE_FIBER			0x06	/* catalog: unused — non-utp */
#define RTL9607C_LED_TYPE_RGMII			0x09	/* catalog: unused — non-utp */
#define RTL9607C_LED_TYPE_PON			0x1B	/* catalog: unused — non-utp */
#define RTL9607C_LED_TYPE_USB0			0x1C	/* catalog: unused — non-utp */
#define RTL9607C_LED_TYPE_USB1			0x1D	/* catalog: unused — non-utp */
#define RTL9607C_LED_TYPE_SATA			0x1E	/* catalog: unused — non-utp */
/* SDK generic rtk_led_type_e names with no 9607C register value: the
 * fiber pads share the single FIBER source and UTP5 does not exist on
 * this chip, so only the names are recorded, without numbers.
 */
#define RTL9607C_LED_TYPE_FIBER0		/* catalog: unused — generic-enum-only */
#define RTL9607C_LED_TYPE_FIBER1		/* catalog: unused — generic-enum-only */
#define RTL9607C_LED_TYPE_UTP5			/* catalog: unused — generic-enum-only */
#define RTL9607C_LED_UTP_MAX			4	/* UTP0..UTP4 event sources */

/*
 * Catalog registers this driver never writes (spec constraint: serial and
 * PON paths stay with the boot loader).
 */
#define RTL9607C_LED_ACTIVE_LOW_CFG		0x1E04C
						/* catalog: unused — strap */
#define RTL9607C_SERI_LED_ACTIVE_LOW_CFG	0x1E050
						/* catalog: unused — serial */
#define RTL9607C_SERI_LED_CLK_PER		0x1E06C
						/* catalog: unused — serial */
#define RTL9607C_SERI_LED_REFRESH_TIME		0x1E070
						/* catalog: unused — serial */
#define RTL9607C_LED_FLT_MPCP			0x1E090
						/* catalog: unused — filter */
#define RTL9607C_PON_LED_CFG			0x1E078
						/* catalog: unused — non-utp */
#define RTL9607C_SEL_MAC_LED_RATE		GENMASK(2, 0)
						/* catalog: unused — rate-group */
/* rtk_led_operation_e SERIAL, rtk_led_active_e ACTIVE_HIGH/LOW, the */
/* blinkGroup enum (PORT/USB/SATA/FORCE_MODE2) and the side fields	*/
/* LED_POLARITY_INV, SERI_LED_POLARITY_INV, DRI_LED, DBG_BY_LED,	*/
/* CFG_RXIDLEDET_CTRL, SWLED_PONN_ALARM, SWLED_PON_WARN:		*/
/* catalog: unused — serial, strap, rate-group and debug paths		*/

/* LED_FORCE_VALUE register values (the SDK enum order differs). */
#define RTL9607C_LED_FORCE_OFF			0	/* catalog: USED - LED OFF */
#define RTL9607C_LED_FORCE_ON			1	/* catalog: USED - LED ON */
#define RTL9607C_LED_FORCE_BLINK		2	/* catalog: USED - LED BLINK */
#define RTL9607C_LED_FORCE_GROUP2		3	/* catalog: unused — rate-group */

/*
 * SEL_LED_FORCE_RATE codes, from the SDK rtk_led_blink_rate_e values.
 * The codes are not sorted by duration, so blink requests search the
 * whole table. The field is global to all force-blinking pads.
 */
static const struct {
	u8	code;
	u16	ms;
} rtl9607c_blink_rates[] = {	/* catalog: USED - LED LED_BLINKRATE_* */
	{ 0, 32 },		/* LED_BLINKRATE_32MS */
	{ 1, 64 },		/* LED_BLINKRATE_64MS */
	{ 2, 128 },		/* LED_BLINKRATE_128MS */
	{ 3, 256 },		/* LED_BLINKRATE_256MS */
	{ 4, 512 },		/* LED_BLINKRATE_512MS */
	{ 5, 1024 },		/* LED_BLINKRATE_1024MS */
	{ 6, 48 },		/* LED_BLINKRATE_48MS */
	{ 7, 96 },		/* LED_BLINKRATE_96MS */
};

#define RTL9607C_HW_CONTROL_TRIGGER		"netdev"

/*
 * LED pads handled by this driver: all DATA_LED_CFG indices 0..17 are
 * parallel-capable on the 9607C (LED_EN carries LEDn_PARA_EN for n up to
 * 17); the board wires its LAN LEDs to pads 2..5, 15 and 17. The catalog
 * numbering of a serial block (LED_DATA_LED_CFG[6..21]) does not exist on
 * this chip and nothing outside 0..17 is written.
 */
#define RTL9607C_LED_PIN_MAX			18	/* DATA_LED_CFG array 0..17 */

struct rtl960x_led {
	struct rtl960x_leds	*leds;
	struct led_classdev	cdev;
	u32	pin;	/* LED_DATA_LED_CFG index of this pad */
	u32	port;	/* DSA port index serving this pad */
	u32	events;	/* chip event bits this pad supports */
	bool	gated;	/* pad gate was enabled by this driver */
};

struct rtl960x_leds {
	struct rtl960x_dsa	*priv;
	struct regmap		*map;
	struct rtl960x_led	*led[RTL9607C_LED_PIN_MAX];
};

/* Masked read-modify-write only: the blocks are shared with pads that
 * other software (boot loader) may still own.
 */
// TODO drop this wrapper
static int rtl960x_led_rmw(struct rtl960x_leds *leds, u32 reg, u32 mask, u32 val)
{
	return regmap_update_bits(leds->map, reg, mask, val);
}

static int rtl960x_led_force(struct rtl960x_led *led, u32 value)
{
	struct rtl960x_leds *leds = led->leds;
	int err;

	/* A forced pad needs its event source programmed as well, the
	 * SDK forces through the pad's real UTPn type.
	 */
	err = rtl960x_led_rmw(leds, RTL9607C_DATA_LED_CFG(led->pin),
			      RTL9607C_LED_CFG_MASK,
				      FIELD_PREP(RTL9607C_LED_CFG_MASK,
						 RTL9607C_LED_TYPE_UTP(led->port)));
	if (err)
		return err;

	err = rtl960x_led_rmw(leds, RTL9607C_DATA_LED_CFG(led->pin),
			      RTL9607C_CPU_FORCE_MOD,
			      RTL9607C_CPU_FORCE_MOD);
	if (err)
		return err;

	return rtl960x_led_rmw(leds,
			       RTL9607C_LED_FORCE_VALUE + 4 * RTL9607C_LED_FORCE_WORD(led->pin),
			       RTL9607C_LED_FORCE_MASK << RTL9607C_LED_FORCE_SHIFT(led->pin),
			       FIELD_PREP(RTL9607C_LED_FORCE_MASK, value)
			       << RTL9607C_LED_FORCE_SHIFT(led->pin));
}

/* ---------------------------------------------------------------------- */
/* Brightness and blink (software entry points)				*/
/* ---------------------------------------------------------------------- */

static void rtl960x_led_brightness_set(struct led_classdev *cdev,
				       enum led_brightness value)
{
	struct rtl960x_led *led = container_of(cdev, struct rtl960x_led, cdev);

	rtl960x_led_force(led, value ? RTL9607C_LED_FORCE_ON
				     : RTL9607C_LED_FORCE_OFF);
}

/*
 * Blink on the chip: the global force-blink rate covers both phases with
 * the smallest supported rate >= the longer requested delay. The core
 * does not run its timer when blink_set succeeds, so the chip must
 * produce the whole pattern.
 */
static int rtl960x_led_blink_set(struct led_classdev *cdev,
				 unsigned long *delay_on,
				 unsigned long *delay_off)
{
	struct rtl960x_led *led = container_of(cdev, struct rtl960x_led, cdev);
	unsigned long delay = max(*delay_on, *delay_off);
	int best = -1;
	unsigned int code;
	int err;

	/* Codes are not sorted by duration, search for the smallest fit;
	 * a 0/0 request has no constraint, so the fastest rate wins.
	 */
	for (code = 0; code < ARRAY_SIZE(rtl9607c_blink_rates); code++) {
		u16 ms = rtl9607c_blink_rates[code].ms;

		if (ms >= delay && (best < 0 || ms < rtl9607c_blink_rates[best].ms))
			best = code;
	}
	if (best < 0)
		return -EOPNOTSUPP;	/* too slow for the chip, leave LED */

	code = best;

	err = rtl960x_led_rmw(led->leds, RTL9607C_LED_BLINK_RATE,
			      RTL9607C_SEL_LED_FORCE_RATE,
			      FIELD_PREP(RTL9607C_SEL_LED_FORCE_RATE,
					 rtl9607c_blink_rates[code].code));
	if (err)
		return err;

	err = rtl960x_led_force(led, RTL9607C_LED_FORCE_BLINK);
	if (err)
		return err;

	*delay_on = rtl9607c_blink_rates[code].ms;
	*delay_off = rtl9607c_blink_rates[code].ms;

	return 0;
}

#if IS_ENABLED(CONFIG_LEDS_TRIGGERS)
/* ---------------------------------------------------------------------- */
/* netdev hw_control offload						*/
/* ---------------------------------------------------------------------- */

/*
 * netdev trigger mode bits to chip event bits. Every mode has to land in
 * event bits the pad supports (led->events) or the offload is rejected
 * and the trigger falls back to software blinking. There is no bare
 * LINK event on this chip: a link LED lights through the speed bits.
 */
struct rtl9607c_event_map {
	unsigned long	mode;
	u32		events;
};

static const struct rtl9607c_event_map rtl9607c_event_map[] = {
	{ TRIGGER_NETDEV_LINK,
	  RTL9607C_UTP_SPD10 | RTL9607C_UTP_SPD100 | RTL9607C_UTP_SPD1000 },
	{ TRIGGER_NETDEV_LINK_10,	RTL9607C_UTP_SPD10 },
	{ TRIGGER_NETDEV_LINK_100,	RTL9607C_UTP_SPD100 },
	{ TRIGGER_NETDEV_LINK_1000,	RTL9607C_UTP_SPD1000 },
	{ TRIGGER_NETDEV_HALF_DUPLEX,	RTL9607C_UTP_DUP },
	{ TRIGGER_NETDEV_FULL_DUPLEX,	RTL9607C_UTP_DUP },
	{ TRIGGER_NETDEV_TX,		RTL9607C_UTP_TX_ACT },
	{ TRIGGER_NETDEV_RX,		RTL9607C_UTP_RX_ACT },
};

static int rtl960x_netdev_flags_to_events(struct rtl960x_led *led,
					  unsigned long flags, u32 *events)
{
	unsigned long bit;
	u32 evt = 0;

	if (flags & ~GENMASK(__TRIGGER_NETDEV_MAX - 1, 0))
		return -EOPNOTSUPP;

	for_each_set_bit(bit, &flags, __TRIGGER_NETDEV_MAX) {
		unsigned int i;
		bool mapped = false;

		for (i = 0; i < ARRAY_SIZE(rtl9607c_event_map); i++) {
			if (rtl9607c_event_map[i].mode == bit) {
				evt |= rtl9607c_event_map[i].events;
				mapped = true;
				break;
			}
		}
		if (!mapped)
			return -EOPNOTSUPP;
	}

	/* All modes must be expressible with the events the pad has */
	if (evt & ~led->events)
		return -EOPNOTSUPP;

	*events = evt;
	return 0;
}

static int rtl960x_led_hw_control_is_supported(struct led_classdev *cdev,
					       unsigned long flags)
{
	struct rtl960x_led *led = container_of(cdev, struct rtl960x_led, cdev);
	u32 events;

	return rtl960x_netdev_flags_to_events(led, flags, &events);
}

static int rtl960x_led_hw_control_set(struct led_classdev *cdev,
				      unsigned long flags)
{
	struct rtl960x_led *led = container_of(cdev, struct rtl960x_led, cdev);
	struct rtl960x_leds *leds = led->leds;
	u32 events;
	int err;

	err = rtl960x_netdev_flags_to_events(led, flags, &events);
	if (err)
		return err;

	/* Program the pad as its real UTPn source, enable the events and
	 * release CPU force so the engine drives the pad.
	 */
	err = rtl960x_led_rmw(leds, RTL9607C_DATA_LED_CFG(led->pin),
			      RTL9607C_LED_CFG_MASK,
			      FIELD_PREP(RTL9607C_LED_CFG_MASK,
					 RTL9607C_LED_TYPE_UTP(led->port)));
	if (err)
		return err;

	err = rtl960x_led_rmw(leds, RTL9607C_DATA_LED_CFG(led->pin),
			      RTL9607C_LED_EVENT_MASK, events);
	if (err)
		return err;

	return rtl960x_led_rmw(leds, RTL9607C_DATA_LED_CFG(led->pin),
			       RTL9607C_CPU_FORCE_MOD, 0);
}

static int rtl960x_led_hw_control_get(struct led_classdev *cdev,
				      unsigned long *flags)
{
	struct rtl960x_led *led = container_of(cdev, struct rtl960x_led, cdev);
#define RTL9607C_LINK_EVENTS	(RTL9607C_UTP_SPD10 | RTL9607C_UTP_SPD100 | \
				 RTL9607C_UTP_SPD1000)
#define RTL9607C_OWNED_EVENTS	(RTL9607C_LINK_EVENTS | RTL9607C_UTP_DUP | \
				 RTL9607C_UTP_TX_ACT | RTL9607C_UTP_RX_ACT)
	u32 events, val;
	int err;

	*flags = 0;

	err = regmap_read(led->leds->map, RTL9607C_DATA_LED_CFG(led->pin), &val);
	if (err)
		return err;

	/* A CPU-forced pad is not under hardware control */
	// TODO check if returning EINVAL is correct for not offloaded LED
	if (val & RTL9607C_CPU_FORCE_MOD)
		return -EINVAL;

	// TODO drop this check
	if (FIELD_GET(RTL9607C_LED_CFG_MASK, val) !=
	    RTL9607C_LED_TYPE_UTP(led->port))
		return -EINVAL;

	events = val & RTL9607C_LED_EVENT_MASK;

	/*
	 * Invert the offload mapping: the three speed bits together are
	 * the LINK pattern, any smaller speed combination reads back as
	 * the matching LINK_n modes, DUP reads as full duplex (the chip
	 * cannot tell the two apart) and the activity bits as TX/RX.
	 * Event bits this driver never programs (COL, SPD500, the per
	 * speed _ACT bits, HSG) may belong to other software, so the
	 * pad is not reportable while any of them is set.
	 */
	// TODO remove this check
	if (events & ~RTL9607C_OWNED_EVENTS)
		return -EINVAL;

	// TODO check any flag?.. Research what other drivers does
	if ((events & RTL9607C_LINK_EVENTS) == RTL9607C_LINK_EVENTS) {
		*flags |= BIT(TRIGGER_NETDEV_LINK);
	} else {
		if (events & RTL9607C_UTP_SPD10)
			*flags |= BIT(TRIGGER_NETDEV_LINK_10);
		if (events & RTL9607C_UTP_SPD100)
			*flags |= BIT(TRIGGER_NETDEV_LINK_100);
		if (events & RTL9607C_UTP_SPD1000)
			*flags |= BIT(TRIGGER_NETDEV_LINK_1000);
	}

	if (events & RTL9607C_UTP_DUP)
		*flags |= BIT(TRIGGER_NETDEV_FULL_DUPLEX);
	if (events & RTL9607C_UTP_TX_ACT)
		*flags |= BIT(TRIGGER_NETDEV_TX);
	if (events & RTL9607C_UTP_RX_ACT)
		*flags |= BIT(TRIGGER_NETDEV_RX);

#undef RTL9607C_LINK_EVENTS
#undef RTL9607C_OWNED_EVENTS
	return 0;
}

static struct device *rtl960x_led_hw_control_get_device(struct led_classdev *cdev)
{
	struct rtl960x_led *led = container_of(cdev, struct rtl960x_led, cdev);
	struct dsa_port *dp;

	dp = dsa_to_port(led->leds->priv->ds, led->port);
	if (!dp || !dp->user)
		return NULL;

	return &dp->user->dev;
}
#endif /* CONFIG_LEDS_TRIGGERS */

/* ---------------------------------------------------------------------- */
/* Device tree parsing							*/
/* ---------------------------------------------------------------------- */

// TODO use physical switch ports instead of labels
/*
 * Resolve lan<number> to the DSA port index it physically is. The board
 * DT labels the ethernet-ports children lanN in PCB order, which is
 * inverted against the switch port numbers, so the label is the only
 * reliable mapping; the LED DT reg is the pad index, not the port.
 */
static int rtl960x_led_resolve_port(struct device *dev, u32 lan, u32 *port)
{
	struct device_node *eth, *child;
	int ret = -ENOENT;

	eth = of_get_child_by_name(dev->of_node, "ethernet-ports");
	if (!eth)
		return -ENOENT;

	for_each_child_of_node(eth, child) {
		const char *label;
		int n;

		if (of_property_read_string(child, "label", &label))
			continue;
		if (sscanf(label, "lan%d", &n) != 1)
			continue;
		if (n != lan)
			continue;

		ret = of_property_read_u32(child, "reg", port);
		break;
	}

	of_node_put(child);
	of_node_put(eth);

	return ret;
}

#if IS_ENABLED(CONFIG_LEDS_TRIGGERS)
/*
 * The chip events a LED function can express. Only the lan and speed-lan
 * functions of the board file have hardware equivalents on this engine;
 * any other function registers the pad as a plain CPU-driven LED.
 */
static u32 rtl960x_led_function_events(const char *function, u32 color)
{
// TODO leave it to userspace configuration
	if (!strcmp(function, LED_FUNCTION_LAN))
		return RTL9607C_UTP_SPD10 | RTL9607C_UTP_SPD100 |
		       RTL9607C_UTP_SPD1000 | RTL9607C_UTP_TX_ACT |
		       RTL9607C_UTP_RX_ACT | RTL9607C_UTP_DUP;
	if (!strcmp(function, LED_FUNCTION_SPEED_LAN)) {
		/* A speed lamp shows exactly one speed per color */
		switch (color) {
		case LED_COLOR_ID_GREEN:
			return RTL9607C_UTP_SPD100;
		case LED_COLOR_ID_AMBER:
			return RTL9607C_UTP_SPD1000;
		default:
			return 0;
		}
	}

	return 0;
}
#endif /* CONFIG_LEDS_TRIGGERS */

static int rtl960x_led_add(struct rtl960x_leds *leds, struct device_node *np)
{
	struct device *dev = leds->priv->dev;
	struct rtl960x_led *led;
	u32 pin, lan, led_port, color = 0;
	const char *function = NULL;
	int err;

	if (of_property_read_u32(np, "reg", &pin)) {
		dev_err(dev, "LED %pOFn: missing reg\n", np);
		return -EINVAL;
	}
	if (pin >= RTL9607C_LED_PIN_MAX) {
		/* Outside the DATA_LED_CFG array: a declaration bug, not an
		 * unimplemented feature.
		 */
		dev_err(dev, "LED %pOFn: invalid pin %u (max %u)\n", np, pin,
			RTL9607C_LED_PIN_MAX - 1);
		return -EINVAL;
	}
	if (leds->led[pin]) {
		dev_err(dev, "LED %pOFn: duplicate pin %u\n", np, pin);
		return -EINVAL;
	}

	err = of_property_read_string(np, "function", &function);
	if (err == -EINVAL) {
		dev_err(dev, "LED %pOFn: missing function\n", np);
		return -EINVAL;
	}
	if (err)
		return err;
	if (strcmp(function, LED_FUNCTION_LAN) &&
	    strcmp(function, LED_FUNCTION_SPEED_LAN)) {
		/* Only ethernet port functions are implemented; a valid
		 * declaration of something else is skipped visibly, not
		 * mis-routed.
		 */
		dev_warn(dev, "LED %pOFn: function %s not supported, skipping\n",
			 np, function);
		return 0;
	}

	if (of_property_read_u32(np, "function-enumerator", &lan)) {
		dev_err(dev, "LED %pOFn: missing function-enumerator\n", np);
		return -EINVAL;
	}
	if (lan == 0 || lan > RTL9607C_LED_UTP_MAX + 1) {
		dev_err(dev, "LED %pOFn: invalid function-enumerator %u\n", np, lan);
		return -EINVAL;
	}

	// O(n^2)
	err = rtl960x_led_resolve_port(dev, lan, &led_port);
	if (err) {
		dev_err(dev, "LED %pOFn: cannot resolve lan%u port\n", np, lan);
		return -EINVAL;
	}
	if (led_port > RTL9607C_LED_UTP_MAX) {
		dev_err(dev, "LED %pOFn: port %u has no UTP event source\n",
			np, led_port);
		return -EINVAL;
	}

	of_property_read_u32(np, "color", &color);

	led = devm_kzalloc(dev, sizeof(*led), GFP_KERNEL);
	if (!led)
		return -ENOMEM;

	led->leds = leds;
	led->pin = pin;
	led->port = led_port;
	// TODO drop ifdef's
#if IS_ENABLED(CONFIG_LEDS_TRIGGERS)
	led->events = rtl960x_led_function_events(function, color);
#endif

	led->cdev.brightness_set = rtl960x_led_brightness_set;
	// TODO max_brightness (and research configuration params)
	led->cdev.blink_set = rtl960x_led_blink_set;
#if IS_ENABLED(CONFIG_LEDS_TRIGGERS)
	if (led->events) {
		led->cdev.hw_control_trigger = RTL9607C_HW_CONTROL_TRIGGER;
		led->cdev.hw_control_is_supported = rtl960x_led_hw_control_is_supported;
		led->cdev.hw_control_set = rtl960x_led_hw_control_set;
		led->cdev.hw_control_get = rtl960x_led_hw_control_get;
		led->cdev.hw_control_get_device = rtl960x_led_hw_control_get_device;
	}
#endif

	/* Gate the pad before anything drives it */
	err = rtl960x_led_rmw(leds, RTL9607C_IO_LED_EN, RTL9607C_LEDn_EN(pin),
			      RTL9607C_LEDn_EN(pin));
	if (err)
		return err;

	err = rtl960x_led_rmw(leds, RTL9607C_LED_EN, RTL9607C_LEDn_PARA_EN(pin),
			      RTL9607C_LEDn_PARA_EN(pin));
	if (err) {
		rtl960x_led_rmw(leds, RTL9607C_IO_LED_EN, RTL9607C_LEDn_EN(pin), 0);
		return err;
	}
	led->gated = true;

	err = devm_led_classdev_register_ext(dev, &led->cdev,
					     &(struct led_init_data){
						     .fwnode = of_fwnode_handle(np),
						     .devname_mandatory = false,
					     });
	if (err) {
		dev_err(dev, "LED %pOFn: registration failed (%d)\n", np, err);
		rtl960x_led_rmw(leds, RTL9607C_LED_EN, RTL9607C_LEDn_PARA_EN(pin), 0);
		rtl960x_led_rmw(leds, RTL9607C_IO_LED_EN, RTL9607C_LEDn_EN(pin), 0);
		led->gated = false;
		return err;
	}

	leds->led[pin] = led;

	switch (led_init_default_state_get(of_fwnode_handle(np))) {
	case LEDS_DEFSTATE_ON:
		led_set_brightness(&led->cdev, LED_FULL);
		break;
	case LEDS_DEFSTATE_OFF:
		led_set_brightness(&led->cdev, LED_OFF);
		break;
	default:
		/* "keep" or unknown: leave whatever the boot loader drove */
		break;
	}

	return 0;
}

/* ---------------------------------------------------------------------- */
/* Setup / remove								*/
/* ---------------------------------------------------------------------- */

int rtl960x_leds_setup(struct rtl960x_dsa *priv)
{
	struct device *dev = priv->dev;
	struct device_node *leds_np, *child;
	struct rtl960x_leds *leds;
	int err;

	leds_np = of_get_child_by_name(dev->of_node, "led-controller");
	if (!leds_np)
		return 0;	/* no LED engine users on this board */

	leds = devm_kzalloc(dev, sizeof(*leds), GFP_KERNEL);
	if (!leds) {
		of_node_put(leds_np);
		return -ENOMEM;
	}

	leds->priv = priv;
	leds->map = priv->map;
	priv->leds = leds;

	/*
	 * Take the pads away from the serial LED bus: parallel mode
	 * (LED_SEL=0) and both serial enables off. Serial pads stay
	 * untouched beyond this gate.
	 */
	err = rtl960x_led_rmw(leds, RTL9607C_LED_LED, RTL9607C_LED_SEL, 0);
	if (!err)
		err = rtl960x_led_rmw(leds, RTL9607C_IO_LED_EN,
				      RTL9607C_SERI_LED_EN, 0);
	if (!err)
		err = rtl960x_led_rmw(leds, RTL9607C_LED_EN,
				      RTL9607C_LED_SERI_DATA_EN, 0);
	if (err)
		goto out;

	for_each_available_child_of_node(leds_np, child) {
		err = rtl960x_led_add(leds, child);
		if (err) {
			of_node_put(child);
			goto out;
		}
	}

	// TODO do strap pin invertion - no, don't do that because of USB and stuff

out:
	of_node_put(leds_np);
	if (err)
		rtl960x_leds_remove(priv);

	return err;
}

void rtl960x_leds_remove(struct rtl960x_dsa *priv)
{
	struct rtl960x_leds *leds = priv->leds;
	unsigned int pin;

	if (!leds)
		return;

	priv->leds = NULL;

	/* Clear only the per-pin gate bits we set; LED_SEL and the
	 * serial-enable gates keep their setup values, so this frees the
	 * pads rather than restoring the boot loader state.
	 */
	for (pin = 0; pin < RTL9607C_LED_PIN_MAX; pin++) {
		struct rtl960x_led *led = leds->led[pin];

		if (!led || !led->gated)
			continue;

		rtl960x_led_rmw(leds, RTL9607C_LED_EN,
				RTL9607C_LEDn_PARA_EN(led->pin), 0);
		rtl960x_led_rmw(leds, RTL9607C_IO_LED_EN,
				RTL9607C_LEDn_EN(led->pin), 0);
		led->gated = false;
	}
}
