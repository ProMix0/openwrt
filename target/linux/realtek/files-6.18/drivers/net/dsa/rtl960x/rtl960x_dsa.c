// SPDX-License-Identifier: GPL-2.0-only
/*
 * DSA switch driver for the Realtek RTL9607C family switch core.
 *
 * The RTL9607C family of SoCs has an embedded 11 port switch controller.
 * rtl960x_dsa_phylink_get_caps() describes the ports this driver supports.
 */

#define DEBUG

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/if_bridge.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/phy.h>
#include <linux/phylink.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/soc/realtek/otto_table.h>
#include <net/dsa.h>

#include "rtl960x_dsa.h"
#include "rtl960x_l2.h"
#include "rtl960x_vlan.h"

/* Forced MAC ability of a port, used to force the CPU ports' link up */
#define RTL960X_FORCE_P_ABLTY_REG(_port)	(0x1cc + (_port) * 4)
#define   RTL960X_FORCE_P_ABLTY_NWAY		BIT(7)
#define   RTL960X_FORCE_P_ABLTY_TXPAUSE		BIT(6)
#define   RTL960X_FORCE_P_ABLTY_RXPAUSE		BIT(5)
#define   RTL960X_FORCE_P_ABLTY_LINK		BIT(4)
#define   RTL960X_FORCE_P_ABLTY_DUPLEX		BIT(2)
#define   RTL960X_FORCE_P_ABLTY_SPEED_MASK	GENMASK(1, 0)	/* SPEED01 */
#define   RTL960X_FORCE_P_ABLTY_SPEED23_MASK	GENMASK(13, 12)
#define   RTL960X_FORCE_P_ABLTY_SPEED_1000	2	/* PORT_SPEED_1000M */
#define   RTL960X_FORCE_P_ABLTY_SPEED_2500	5	/* PORT_SPEED_2500M */
#define RTL960X_ABLTY_FORCE_MODE_REG(_port)	(0x238 + (_port) * 4)

/*
 * Preferred CPU port for the user ports when the device tree describes more
 * than one. Port 7 can also be a CPU port (GMAC2) but is muxed with the
 * second HSGMII SerDes, so keep GMAC0 on port 9 as the default.
 */
#define RTL960X_DEFAULT_CPU_PORT		9

/*
 * Port isolation registers - one egress portmask per port. Bits 28:11 are
 * the extension ports of MAC7/9/10, which the driver leaves clear.
 */
#define RTL960X_PORT_ISOLATION_REG(_port)	(0x27000 + (_port) * 4)
#define   RTL960X_PORT_ISOLATION_MASK		GENMASK(10, 0)

/* MSTP port state registers - one per port, a 2-bit state per MSTI */
#define RTL960X_MSTI_CTRL_REG(_port)		(0x1704c + (_port) * 4)
#define   RTL960X_MSTI_CTRL_PORT_STATE_OFFSET(_msti)	((_msti) << 1)
#define   RTL960X_MSTI_CTRL_PORT_STATE_MASK(_msti) \
		(0x3 << RTL960X_MSTI_CTRL_PORT_STATE_OFFSET(_msti))

/*
 * Per-port L2 learning limit, two 12-bit counts per register. A limit of 0
 * disables learning; the register maximum 0xfff disables the limit.
 */
#define RTL960X_LUT_LRN_LIMITNO_REG(_port)	(0x17008 + ((_port) / 2) * 4)
#define   RTL960X_LUT_LRN_LIMITNO_SHIFT(_port)	(((_port) % 2) * 12)
#define   RTL960X_LUT_LRN_LIMITNO_MASK(_port)	(GENMASK(11, 0) << \
					 RTL960X_LUT_LRN_LIMITNO_SHIFT(_port))
/* What to do with a frame once the port's limit is reached, 2 bits per port */
#define RTL960X_LUT_LEARN_OVER_CTRL_REG		0x1c010
#define   RTL960X_LUT_LEARN_OVER_ACT_MASK(_port)	(0x3 << ((_port) * 2))
#define   RTL960X_LUT_LEARN_OVER_ACT_FORWARD	0	/* forward, do not learn */

/* Per port MIB statistics */
#define RTL960X_STAT_PORT_MIB_BASE		(0x32000)
#define RTL960X_STAT_PORT_MIB(x)		(RTL960X_STAT_PORT_MIB_BASE + (x) * 0x80)
/* Each define is an offset of RTL960X_STAT_PORT_MIB */
#define   RTL960X_IF_OUT_BROADCAST_PKTS		(0x64)
#define   RTL960X_IF_OUT_MULTICAST_PKTS		(0x60)
#define   RTL960X_IF_OUT_UCAST_PKTS		(0x5c)
#define   RTL960X_DOT1D_TP_PORT_IN_DISCARDS	(0x58)
#define   RTL960X_ETHER_STATS_TX_PKTS_1519_TO_MAX_OCTETS	(0x50)
#define   RTL960X_IF_OUT_DISCARDS		(0x4c)
#define   RTL960X_DOT3_OUT_PAUSE_FRAMES		(0x48)
#define   RTL960X_DOT3_STATS_EXCESSIVE_COLLISIONS	(0x44)
#define   RTL960X_ETHER_STATS_COLLISIONS	(0x40)
#define   RTL960X_DOT3_STATS_LATE_COLLISIONS	(0x3c)
#define   RTL960X_DOT3_STATS_DEFERRED_TRANSMISSIONS	(0x38)
#define   RTL960X_DOT3_STATS_MULTIPLE_COLLISION_FRAMES	(0x34)
#define   RTL960X_DOT3_STATS_SINGLE_COLLISION_FRAMES	(0x30)
#define   RTL960X_IF_OUT_OCTETS			(0x28) /* 64 bits */
#define   RTL960X_ETHER_STATS_TX_PKTS_1024_TO_1518_OCTETS	(0x24)
#define   RTL960X_ETHER_STATS_TX_PKTS_512_TO_1023_OCTETS	(0x20)
#define   RTL960X_ETHER_STATS_TX_PKTS_256_TO_511_OCTETS	(0x1c)
#define   RTL960X_ETHER_STATS_TX_PKTS_128_TO_255_OCTETS	(0x18)
#define   RTL960X_ETHER_STATS_TX_PKTS_65_TO_127_OCTETS	(0x14)
#define   RTL960X_ETHER_STATS_TX_PKTS_64_OCTETS	(0x10)
#define   RTL960X_ETHER_STATS_TX_OVERSIZE_PKTS	(0xc)
#define   RTL960X_ETHER_STATS_TX_UNDERSIZE_PKTS	(0x8)
#define   RTL960X_ETHER_STATS_TX_BROADCAST_PKTS	(0x4)
#define   RTL960X_ETHER_STATS_TX_MULTICAST_PKTS	(0x0)
#define STAT_RX_OFFSET	(0x600)
#define   RTL960X_ETHER_STATS_RX_PKTS_1024_TO_1518_OCTETS	(STAT_RX_OFFSET + 0x54)
#define   RTL960X_ETHER_STATS_RX_PKTS_512_TO_1023_OCTETS	(STAT_RX_OFFSET + 0x50)
#define   RTL960X_ETHER_STATS_RX_PKTS_256_TO_511_OCTETS	(STAT_RX_OFFSET + 0x4c)
#define   RTL960X_ETHER_STATS_RX_PKTS_128_TO_255_OCTETS	(STAT_RX_OFFSET + 0x48)
#define   RTL960X_ETHER_STATS_RX_PKTS_65_TO_127_OCTETS	(STAT_RX_OFFSET + 0x44)
#define   RTL960X_ETHER_STATS_RX_PKTS_64_OCTETS	(STAT_RX_OFFSET + 0x40)
#define   RTL960X_ETHER_STATS_RX_OVERSIZE_PKTS	(STAT_RX_OFFSET + 0x3c)
#define   RTL960X_ETHER_STATS_RX_UNDERSIZE_PKTS	(STAT_RX_OFFSET + 0x38)
#define   RTL960X_ETHER_STATS_RX_PKTS_1519_TO_MAX_OCTETS	(STAT_RX_OFFSET + 0x30)
#define   RTL960X_IF_IN_BROADCAST_PKTS		(STAT_RX_OFFSET + 0x2c)
#define   RTL960X_IF_IN_MULTICAST_PKTS		(STAT_RX_OFFSET + 0x28)
#define   RTL960X_ETHER_STATS_DROP_EVENTS	(STAT_RX_OFFSET + 0x24)
#define   RTL960X_IF_IN_UCAST_PKTS		(STAT_RX_OFFSET + 0x20)
#define   RTL960X_ETHER_STATS_JABBERS		(STAT_RX_OFFSET + 0x1c)
#define   RTL960X_ETHER_STATS_FRAGMENTS		(STAT_RX_OFFSET + 0x18)
#define   RTL960X_DOT3_CONTROL_IN_UNKNOWN_OPCODES	(STAT_RX_OFFSET + 0x14)
#define   RTL960X_DOT3_IN_PAUSE_FRAMES		(STAT_RX_OFFSET + 0x10)
#define   RTL960X_DOT3_STATS_SYMBOL_ERRORS	(STAT_RX_OFFSET + 0xc)
#define   RTL960X_ETHER_STATS_CRC_ALIGN_ERRORS	(STAT_RX_OFFSET + 0x8)
#define   RTL960X_IF_IN_OCTETS			(STAT_RX_OFFSET + 0x0) /* 64 bits */
#define RTL960X_STAT_PORT_OAM_MIB(x)		(RTL960X_STAT_PORT_MIB_BASE + (x) * 0x8)
#define STAT_OAM_OFFSET	(0xc00)
#define   RTL960X_OUT_OAM_PDU_PKTS	(STAT_OAM_OFFSET + 0x0)
#define   RTL960X_IN_OAM_PDU_PKTS	(STAT_OAM_OFFSET + 0x4)

#define RTL960X_STAT_CTRL		0x34000
#define RTL960X_STAT_PORT_RESET		0x34014
#define RTL960X_STAT_RESET		0x34018
#define   STAT_RESET_STATUS		BIT(3)
#define RTL960X_STAT_RESET_CONFIG	0x3401c
#define   STAT_RESET_CMD		BIT(5)

#define RTL960X_MAX_PACKET_LENGTH	0x3fff

/*
 * Port 6 (sds0) 2.5G SerDes programming.
 *
 * Port 6 is the "combo" sds0 SerDes, muxed with USB 3.0 and normally used as
 * the 2.5G WAN link toward an external 10G/2.5G-capable PHY. Switching the
 * serial interface is a sequence of switch-core register writes (below, via
 * priv->map at base 0x1b000000) plus two mandatory "enable common-IP" pokes
 * into the SoC analog (IO) block at base 0xB8000000 (see
 * rtl960x_sds0_common_ip_enable()). All offsets are the sds0 lane: every
 * per-lane register here uses array index 1 / the WSDS_HSG0_* window.
 */
#define RTL960X_SDS0_PORT			6

/* Switch-core registers (offsets relative to 0x1b000000, via priv->map). */
#define   RTL960X_SDS_CFG(_idx)		(0x270 + (_idx) * 4)
#define     RTL960X_CFG_COMBO_SDS_EN	BIT(5)
#define     RTL960X_CFG_SDS_MODE_MASK	GENMASK(4, 0)
#define   RTL960X_SDS_MODE_HSGMII		0x12	/* primary: 2.5G copper */
#define   RTL960X_SDS_MODE_2500BASEX		0x16	/* fallback if HSGMII no link */
#define   RTL960X_SDS_MODE_RESET			0x1f
#define   RTL960X_UTP_FIBER_AUTODET(_idx)	(0x2c0 + (_idx) * 4)
#define     RTL960X_SDS_CMD_STOP_GLI_CLK	BIT(8)
#define     RTL960X_SDS_PHY_MODE		BIT(10)
#define   RTL960X_CPU_PLL_CTRL_DUMMY		0x354
#define     RTL960X_SPDSEL_SGMII_USB3		GENMASK(31, 30)
#define     RTL960X_SGMII_SEL_USB3		BIT(29)
#define   RTL960X_WRAP_GPHY_MISC		0x114
#define     RTL960X_PATCH_PHY_DONE		BIT(0)
#define   RTL960X_LINE_RATE_2500M_0		0x2d96c
#define     RTL960X_EN_RATE_2500M		BIT(19)
#define     RTL960X_RATE_MASK			GENMASK(18, 0)
#define     RTL960X_RATE_2500M			0x4ffff
#define   RTL960X_WSDS_HSG0_ANA_00		0x41000
#define     RTL960X_CFG_MDIO_RSTB		BIT(3)
#define   RTL960X_WSDS_HSG0_DIG_01		0x41034
#define     RTL960X_CFG_SDS_MDX_REQ		BIT(15)
#define   RTL960X_WSDS_HSG0_DIG_02		0x41038
#define   RTL960X_HSG0_FIB_REG0			0x41c00
#define     RTL960X_FP_CFG_FIB_PDOWN		BIT(11)
#define   RTL960X_HSG0_FIB_REG5			0x41c14
#define     RTL960X_FP_CFG_FIB_RX_CFG_REG	GENMASK(15, 0)
#define   RTL960X_HSG0_FIB_REG6			0x41c18
#define     RTL960X_FP_CFG_FIB_RXPAGE		BIT(1)
#define   RTL960X_HSG0_FIB_EXT_REG19		0x41e4c
#define     RTL960X_FEP_CFG_TX_MODE		GENMASK(15, 14)
#define   RTL960X_HSG0_FIB_EXT_REG21		0x41e54
#define     RTL960X_FEP_TX_EN_FIB1G		BIT(15)
/*
 * Vendor-blob FIB TX/RX config constants (working firmware values, not
 * present in the reference SDK sources). See 2p5g-serdes-port6-analysis.md.
 */
#define   RTL960X_FIRMWARE_FIB_REG5		0xf440
#define   RTL960X_FIRMWARE_FIB_EXT_REG21	0xe003

/* SoC analog (IO) block — separate ioremap at fixed 0xB8000000. */
#define RTL960X_SOC_BASE			0xb8000000
#define RTL960X_SOC_SIZE			0x1000
/* "Enable common IP" pokes, mandatory before the WSDS_HSG0 window writes. */
#define   RTL960X_SOC_SDS_COMMON_IP		0x600
#define     RTL960X_SOC_COMMON_IP_EN		(BIT(29) | BIT(1))
#define   RTL960X_SOC_SDS_CLK_CTRL		0x508
#define     RTL960X_SOC_SDS_CLK_EN		(BIT(27) | BIT(28))

/*
 * The sds0 analog (ANA) registers are only reachable through an indirect
 * doorbell: write the data to DIG_02, the command to DIG_01, then poll the
 * CFG_SDS_MDX_REQ bit of DIG_01 until it clears. cmd/data pairs below are the
 * sds0-lane 2500BASE-X patch values (NOT byte-identical to sds1/port 7).
 */
struct rtl960x_sds0_ana {
	u32 cmd;
	u32 data;
};

static const struct rtl960x_sds0_ana rtl960x_sds0_ana_tbl[] = {
	{ 0xc001, 0xac4c }, /* CDR_KI=1, CDR_KP=0xc */
	{ 0xc003, 0x276d }, /* OOBS_SEN_VAL=0x16 */
	{ 0xc004, 0x5000 }, /* CMU_EN_SSC=0 */
	{ 0xc005, 0x63db }, /* CMU_NCODE_IN=0x7B */
	{ 0xc006, 0x001c }, /* CMU_CP_ISEL=0x1C */
	{ 0xc009, 0x521c }, /* OOBS_RXIDLE_MANUAL=0 */
	{ 0xc00a, 0xb628 }, /* RX_EQ_SELREG=1 */
	{ 0xc00d, 0xe714 }, /* RX_Z0_RX=0x5 */
	{ 0xc100, 0x50a5 }, /* TXDRV_DAC_DAT=0x5 */
	{ 0xc101, 0x888a }, /* TXDRV_DAC_POST1=0x8 */
	{ 0xc102, 0x0053 }, /* TX_DEEMP_EN=1 */
	{ 0xc103, 0x8b66 }, /* TX_TERM=0x8 */
	{ 0xc104, 0x450c }, /* FILTER_OUT=0x0C */
	{ 0xc109, 0xf0f2 }, /* RX_RESERVED */
	{ 0xc10b, 0x80a1 }, /* RX_PI_TRISEL / CPHY_BG_EN */
};

struct rtl960x_mib_counter {
	u32 offset;
	u32 length;
	const char *name;
};

#define MIB_DESC(_o, _l, _n)	\
	{			\
		.offset = (_o),	\
		.length = (_l),	\
		.name = (_n),	\
	}

static const struct rtl960x_mib_counter rtl960x_mib_counters[] = {
	MIB_DESC(RTL960X_ETHER_STATS_TX_MULTICAST_PKTS, 1, "etherStatsTxMulticastPkts"),
	MIB_DESC(RTL960X_ETHER_STATS_TX_BROADCAST_PKTS, 1, "etherStatsTxBroadcastPkts"),
	MIB_DESC(RTL960X_ETHER_STATS_TX_UNDERSIZE_PKTS, 1, "etherStatsTxUndersizePkts"),
	MIB_DESC(RTL960X_ETHER_STATS_TX_OVERSIZE_PKTS, 1, "etherStatsTxOversizePkts"),
	MIB_DESC(RTL960X_ETHER_STATS_COLLISIONS, 1, "etherStatsCollisions"),
	MIB_DESC(RTL960X_IF_OUT_DISCARDS, 1, "ifOutDiscards"),
	MIB_DESC(RTL960X_DOT1D_TP_PORT_IN_DISCARDS, 1, "dot1dTpPortInDiscards"),
	MIB_DESC(RTL960X_ETHER_STATS_DROP_EVENTS, 1, "etherStatsDropEvents"),
	MIB_DESC(RTL960X_ETHER_STATS_CRC_ALIGN_ERRORS, 1, "etherStatsCrcAlignErrors"),
};

enum rtl960x_stp_state {
	RTL960X_STP_STATE_DISABLED = 0,
	RTL960X_STP_STATE_BLOCKING = 1,
	RTL960X_STP_STATE_LEARNING = 2,
	RTL960X_STP_STATE_FORWARDING = 3,
};

static int rtl960x_cpu_port_setup(struct rtl960x_dsa *priv, int port)
{
	int ret;

	/* Force the link to the GMAC up at 1000/full */
	ret = regmap_write(priv->map, RTL960X_FORCE_P_ABLTY_REG(port),
			   RTL960X_FORCE_P_ABLTY_NWAY |
			   RTL960X_FORCE_P_ABLTY_LINK |
			   RTL960X_FORCE_P_ABLTY_DUPLEX |
			   FIELD_PREP(RTL960X_FORCE_P_ABLTY_SPEED_MASK,
				      RTL960X_FORCE_P_ABLTY_SPEED_1000));
	if (ret)
		return ret;

	return regmap_write(priv->map, RTL960X_ABLTY_FORCE_MODE_REG(port),
			    0xffff);
}

static int rtl960x_port_set_isolation(struct rtl960x_dsa *priv, int port,
				      u32 mask)
{
	return regmap_write(priv->map, RTL960X_PORT_ISOLATION_REG(port), mask);
}

static int rtl960x_port_add_isolation(struct rtl960x_dsa *priv, int port,
				      u32 mask)
{
	return regmap_set_bits(priv->map, RTL960X_PORT_ISOLATION_REG(port),
			       mask);
}

static int rtl960x_port_remove_isolation(struct rtl960x_dsa *priv, int port,
					 u32 mask)
{
	return regmap_clear_bits(priv->map, RTL960X_PORT_ISOLATION_REG(port),
				 mask);
}

static int rtl960x_port_mib_reset(struct rtl960x_dsa *priv, u32 pmask)
{
	u32 val;
	int ret;

	ret = regmap_set_bits(priv->map, RTL960X_STAT_PORT_RESET, pmask);
	if (ret)
		return ret;

	ret = regmap_set_bits(priv->map, RTL960X_STAT_RESET_CONFIG, STAT_RESET_CMD);
	if (ret)
		return ret;

	return regmap_read_poll_timeout(priv->map, RTL960X_STAT_RESET, val,
					!FIELD_GET(STAT_RESET_STATUS, val),
					10, 10000);
}

static void rtl960x_mib_counter_read(struct rtl960x_dsa *priv, int port, u32 offset,
				     u32 length, u64 *mibvalue)
{
	u32 low, high, high1, reg = RTL960X_STAT_PORT_MIB(port) + offset;

	if (length == 2) {
		regmap_read(priv->map, reg + 4, &high);
		regmap_read(priv->map, reg, &low);
		*mibvalue = low;
		regmap_read(priv->map, reg + 4, &high1);
		if (high != high1) {
			regmap_read(priv->map, reg, &low);
			*mibvalue = low;
		}
		*mibvalue |= (u64)high1 << 32;
	} else {
		regmap_read(priv->map, reg, &low);
		*mibvalue = low;
	}
}

static void rtl960x_get_ethtool_stats(struct dsa_switch *ds, int port, u64 *data)
{
	struct rtl960x_dsa *priv = ds->priv;
	const struct rtl960x_mib_counter *mib;
	int i;

	for (i = 0; i < ARRAY_SIZE(rtl960x_mib_counters); i++) {
		mib = &rtl960x_mib_counters[i];

		rtl960x_mib_counter_read(priv, port, mib->offset, mib->length, data + i);
	}
}

static void rtl960x_get_strings(struct dsa_switch *ds, int port, u32 stringset, u8 *data)
{
	if (stringset != ETH_SS_STATS)
		return;

	for (int i = 0; i < ARRAY_SIZE(rtl960x_mib_counters); i++)
		ethtool_puts(&data, rtl960x_mib_counters[i].name);
}

static int rtl960x_get_sset_count(struct dsa_switch *ds, int port, int sset)
{
	if (sset != ETH_SS_STATS)
		return -EOPNOTSUPP;

	return ARRAY_SIZE(rtl960x_mib_counters);
}

static void rtl960x_get_phy_stats(struct dsa_switch *ds, int port,
				  struct ethtool_eth_phy_stats *phy_stats)
{
	struct rtl960x_dsa *priv = ds->priv;

	rtl960x_mib_counter_read(priv, port, RTL960X_DOT3_STATS_SYMBOL_ERRORS, 1,
				 &phy_stats->SymbolErrorDuringCarrier);
}

static void rtl960x_get_mac_stats(struct dsa_switch *ds, int port,
				  struct ethtool_eth_mac_stats *mac_stats)
{
	struct rtl960x_dsa *priv = ds->priv;
	u64 data;

	/* The RTL960X exposes MIB objects, which we have to translate into
	 * IEEE 802.3 Managed Objects. This is not always completely faithful,
	 * but we try out best. See RFC 3635 for a detailed treatment of the
	 * subject.
	 */

	rtl960x_mib_counter_read(priv, port, RTL960X_IF_OUT_UCAST_PKTS, 1,
				 &mac_stats->FramesTransmittedOK);

	rtl960x_mib_counter_read(priv, port, RTL960X_DOT3_STATS_SINGLE_COLLISION_FRAMES, 1,
				 &mac_stats->SingleCollisionFrames);

	rtl960x_mib_counter_read(priv, port, RTL960X_DOT3_STATS_MULTIPLE_COLLISION_FRAMES, 1,
				 &mac_stats->MultipleCollisionFrames);

	rtl960x_mib_counter_read(priv, port, RTL960X_IF_IN_UCAST_PKTS, 1,
				 &mac_stats->FramesReceivedOK);

	rtl960x_mib_counter_read(priv, port, RTL960X_IF_OUT_OCTETS, 2,
				 &mac_stats->OctetsTransmittedOK);

	rtl960x_mib_counter_read(priv, port, RTL960X_DOT3_STATS_DEFERRED_TRANSMISSIONS, 1,
				 &mac_stats->FramesWithDeferredXmissions);

	rtl960x_mib_counter_read(priv, port, RTL960X_DOT3_STATS_LATE_COLLISIONS, 1,
				 &mac_stats->LateCollisions);

	rtl960x_mib_counter_read(priv, port, RTL960X_DOT3_STATS_EXCESSIVE_COLLISIONS, 1,
				 &mac_stats->FramesAbortedDueToXSColls);

	rtl960x_mib_counter_read(priv, port, RTL960X_IF_IN_OCTETS, 2,
				 &mac_stats->OctetsReceivedOK);

	rtl960x_mib_counter_read(priv, port, RTL960X_IF_OUT_MULTICAST_PKTS, 1,
				 &mac_stats->MulticastFramesXmittedOK);
	mac_stats->FramesTransmittedOK += mac_stats->MulticastFramesXmittedOK;

	rtl960x_mib_counter_read(priv, port, RTL960X_IF_OUT_BROADCAST_PKTS, 1,
				 &mac_stats->BroadcastFramesXmittedOK);
	mac_stats->FramesTransmittedOK += mac_stats->BroadcastFramesXmittedOK;

	rtl960x_mib_counter_read(priv, port, RTL960X_DOT3_OUT_PAUSE_FRAMES, 1,
				 &data);
	mac_stats->FramesTransmittedOK += data;

	rtl960x_mib_counter_read(priv, port, RTL960X_IF_OUT_DISCARDS, 1, &data);
	mac_stats->FramesTransmittedOK -= data;

	mac_stats->OctetsTransmittedOK -= 18 * mac_stats->FramesTransmittedOK;

	rtl960x_mib_counter_read(priv, port, RTL960X_IF_IN_MULTICAST_PKTS, 1,
				 &mac_stats->MulticastFramesReceivedOK);
	mac_stats->FramesReceivedOK += mac_stats->MulticastFramesReceivedOK;

	rtl960x_mib_counter_read(priv, port, RTL960X_IF_IN_BROADCAST_PKTS, 1,
				 &mac_stats->BroadcastFramesReceivedOK);
	mac_stats->FramesReceivedOK += mac_stats->BroadcastFramesReceivedOK;

	rtl960x_mib_counter_read(priv, port, RTL960X_DOT3_IN_PAUSE_FRAMES, 1,
				 &data);
	mac_stats->FramesReceivedOK += data;

	mac_stats->OctetsReceivedOK -= 18 * mac_stats->FramesReceivedOK;
}

static void rtl960x_get_ctrl_stats(struct dsa_switch *ds, int port,
				   struct ethtool_eth_ctrl_stats *ctrl_stats)
{
	struct rtl960x_dsa *priv = ds->priv;

	rtl960x_mib_counter_read(priv, port, RTL960X_DOT3_CONTROL_IN_UNKNOWN_OPCODES, 1,
				   &ctrl_stats->UnsupportedOpcodesReceived);

	rtl960x_mib_counter_read(priv, port, RTL960X_DOT3_OUT_PAUSE_FRAMES, 1,
				   &ctrl_stats->MACControlFramesTransmitted);

	rtl960x_mib_counter_read(priv, port, RTL960X_DOT3_IN_PAUSE_FRAMES, 1,
				   &ctrl_stats->MACControlFramesReceived);
}

static const struct ethtool_rmon_hist_range rtl960x_rmon_ranges[] = {
	{ 0, 64 },
	{ 65, 127 },
	{ 128, 255 },
	{ 256, 511 },
	{ 512, 1023 },
	{ 1024, 1518 },
	{ 1519, RTL960X_MAX_PACKET_LENGTH },
	{ }
};

static void rtl960x_get_rmon_stats(struct dsa_switch *ds, int port,
				   struct ethtool_rmon_stats *rmon_stats,
				   const struct ethtool_rmon_hist_range **ranges)
{
	struct rtl960x_dsa *priv = ds->priv;

	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_RX_UNDERSIZE_PKTS, 1,
				 &rmon_stats->undersize_pkts);
	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_RX_OVERSIZE_PKTS, 1,
				 &rmon_stats->oversize_pkts);
	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_FRAGMENTS, 1,
				 &rmon_stats->fragments);
	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_JABBERS, 1,
				 &rmon_stats->jabbers);

	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_RX_PKTS_64_OCTETS, 1,
				 &rmon_stats->hist[0]);
	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_RX_PKTS_65_TO_127_OCTETS, 1,
				 &rmon_stats->hist[1]);
	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_RX_PKTS_128_TO_255_OCTETS, 1,
				 &rmon_stats->hist[2]);
	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_RX_PKTS_256_TO_511_OCTETS, 1,
				 &rmon_stats->hist[3]);
	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_RX_PKTS_512_TO_1023_OCTETS, 1,
				 &rmon_stats->hist[4]);
	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_RX_PKTS_1024_TO_1518_OCTETS, 1,
				 &rmon_stats->hist[5]);
	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_RX_PKTS_1519_TO_MAX_OCTETS, 1,
				 &rmon_stats->hist[6]);

	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_TX_PKTS_64_OCTETS, 1,
				 &rmon_stats->hist_tx[0]);
	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_TX_PKTS_65_TO_127_OCTETS, 1,
				 &rmon_stats->hist_tx[1]);
	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_TX_PKTS_128_TO_255_OCTETS, 1,
				 &rmon_stats->hist_tx[2]);
	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_TX_PKTS_256_TO_511_OCTETS, 1,
				 &rmon_stats->hist_tx[3]);
	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_TX_PKTS_512_TO_1023_OCTETS, 1,
				 &rmon_stats->hist_tx[4]);
	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_TX_PKTS_1024_TO_1518_OCTETS, 1,
				 &rmon_stats->hist_tx[5]);
	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_TX_PKTS_1519_TO_MAX_OCTETS, 1,
				 &rmon_stats->hist_tx[6]);

	*ranges = rtl960x_rmon_ranges;
}

static void rtl960x_get_pause_stats(struct dsa_switch *ds, int port,
				    struct ethtool_pause_stats *pause_stats)
{
	struct rtl960x_dsa *priv = ds->priv;

	rtl960x_mib_counter_read(priv, port, RTL960X_DOT3_OUT_PAUSE_FRAMES, 1,
				       &pause_stats->tx_pause_frames);

	rtl960x_mib_counter_read(priv, port, RTL960X_DOT3_IN_PAUSE_FRAMES, 1,
				       &pause_stats->rx_pause_frames);
}

static void rtl960x_get_stats64(struct dsa_switch *ds, int port,
				struct rtnl_link_stats64 *s)
{

	struct rtl960x_dsa *priv = ds->priv;
	u64 data;

	/* MIB counter doesn't provide a FramesTransmittedOK but instead
	 * provide stats for Unicast, Broadcast and Multicast frames separately.
	 * To simulate a global frame counter, read Unicast and addition Multicast
	 * and Broadcast later
	 */

	rtl960x_mib_counter_read(priv, port, RTL960X_IF_IN_UCAST_PKTS, 1,
				 &s->rx_packets);
	rtl960x_mib_counter_read(priv, port, RTL960X_IF_IN_MULTICAST_PKTS, 1,
				 &s->multicast);
	s->rx_packets += s->multicast;
	rtl960x_mib_counter_read(priv, port, RTL960X_IF_IN_BROADCAST_PKTS, 1,
				 &data);
	s->rx_packets += data;

	rtl960x_mib_counter_read(priv, port, RTL960X_IF_OUT_UCAST_PKTS, 1,
				 &s->tx_packets);
	rtl960x_mib_counter_read(priv, port, RTL960X_IF_OUT_MULTICAST_PKTS, 1,
				 &data);
	s->tx_packets += data;
	rtl960x_mib_counter_read(priv, port, RTL960X_IF_OUT_BROADCAST_PKTS, 1,
				 &data);
	s->tx_packets += data;

	rtl960x_mib_counter_read(priv, port, RTL960X_IF_IN_OCTETS, 2,
				 &s->rx_bytes);
	rtl960x_mib_counter_read(priv, port, RTL960X_IF_OUT_OCTETS, 2,
				 &s->tx_bytes);

	/* if{In,Out}Octets includes FCS - remove it */
	s->rx_bytes -= 4 * s->rx_packets;
	s->tx_bytes -= 4 * s->tx_packets;
	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_DROP_EVENTS, 1,
				 &s->rx_dropped);

	rtl960x_mib_counter_read(priv, port, RTL960X_IF_OUT_DISCARDS, 1,
				 &s->tx_dropped);

	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_COLLISIONS, 1,
				 &s->collisions);

	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_FRAGMENTS, 1,
				 &s->rx_length_errors);
	rtl960x_mib_counter_read(priv, port, RTL960X_ETHER_STATS_JABBERS, 1,
				 &data);
	s->rx_length_errors += data;

	s->rx_errors = s->rx_length_errors;

	rtl960x_mib_counter_read(priv, port, RTL960X_DOT3_STATS_EXCESSIVE_COLLISIONS, 1,
				 &s->tx_aborted_errors);
	rtl960x_mib_counter_read(priv, port, RTL960X_DOT3_STATS_LATE_COLLISIONS, 1,
				 &s->tx_window_errors);

	s->tx_errors = s->tx_aborted_errors + s->tx_window_errors;
}

/*
 * A learn limit of 0 disables learning; the over-limit action is
 * forward-without-learning, so the port keeps forwarding.
 */
static int rtl960x_port_set_learning(struct rtl960x_dsa *priv, int port,
				     bool enable)
{
	int ret;

	ret = regmap_update_bits(priv->map,
				 RTL960X_LUT_LEARN_OVER_CTRL_REG,
				 RTL960X_LUT_LEARN_OVER_ACT_MASK(port),
				 RTL960X_LUT_LEARN_OVER_ACT_FORWARD);
	if (ret)
		return ret;

	return regmap_assign_bits(priv->map, RTL960X_LUT_LRN_LIMITNO_REG(port),
				  RTL960X_LUT_LRN_LIMITNO_MASK(port), enable);
}

static void rtl960x_port_fast_age(struct dsa_switch *ds, int port)
{
	struct rtl960x_dsa *priv = ds->priv;
	int ret;

	ret = rtl960x_l2_flush(priv, port);
	if (ret)
		dev_err(priv->dev, "failed to fast age on port %d: %pe\n",
			port, ERR_PTR(ret));
}

static void rtl960x_port_stp_state_set(struct dsa_switch *ds, int port,
				       u8 state)
{
	struct rtl960x_dsa *priv = ds->priv;
	enum rtl960x_stp_state val;
	int msti;

	switch (state) {
	case BR_STATE_DISABLED:
		val = RTL960X_STP_STATE_DISABLED;
		break;
	case BR_STATE_BLOCKING:
	case BR_STATE_LISTENING:
		val = RTL960X_STP_STATE_BLOCKING;
		break;
	case BR_STATE_LEARNING:
		val = RTL960X_STP_STATE_LEARNING;
		break;
	case BR_STATE_FORWARDING:
		val = RTL960X_STP_STATE_FORWARDING;
		break;
	default:
		dev_err(priv->dev, "invalid STP state: %u\n", state);
		return;
	}

	/*
	 * A VLAN entry's FID field doubles as its MSTI: standalone ports and
	 * VLAN-aware bridges use FID 0, VLAN-unaware bridges FID 1. MST is not
	 * offloaded, so mirror the port's single STP state into every MSTI.
	 */
	for (msti = 0; msti < RTL960X_NUM_MSTI; msti++)
		regmap_update_bits(priv->map, RTL960X_MSTI_CTRL_REG(port),
				   RTL960X_MSTI_CTRL_PORT_STATE_MASK(msti),
				   field_prep(RTL960X_MSTI_CTRL_PORT_STATE_MASK(msti),
					      val));
}

static enum dsa_tag_protocol rtl960x_dsa_get_tag_protocol(struct dsa_switch *ds,
							  int port,
							  enum dsa_tag_protocol mp)
{
	return DSA_TAG_PROTO_RTL_OTTO;
}

static int rtl960x_dsa_setup(struct dsa_switch *ds)
{
	struct rtl960x_dsa *priv = ds->priv;
	u32 cpu_ports = 0, user_ports = 0;
	struct dsa_port *dp;
	int ret;

	/*
	 * Start with all ports completely isolated and not learning, the CPU
	 * and unused ports included, as rtl8365mb does. Learning is enabled
	 * per user port by the bridge's BR_LEARNING flag; a standalone port
	 * must not learn, or a destination it learned on another port would
	 * be blocked by isolation instead of reaching the CPU for the software
	 * bridge. Unknown destinations are flooded within the ingress port's
	 * isolation group, which is how CPU-bound traffic reaches the CPU.
	 */
	dsa_switch_for_each_port(dp, ds) {
		ret = rtl960x_port_set_isolation(priv, dp->index, 0);
		if (ret)
			return ret;

		ret = rtl960x_port_set_learning(priv, dp->index, false);
		if (ret)
			return ret;

		if (dsa_port_is_cpu(dp))
			cpu_ports |= BIT(dp->index);
	}

	/* User ports forward only to the CPU ports */
	dsa_switch_for_each_user_port(dp, ds) {
		ret = rtl960x_port_set_isolation(priv, dp->index, cpu_ports);
		if (ret)
			return ret;

		user_ports |= BIT(dp->index);
	}

	/* CPU ports forward to every user port */
	dsa_switch_for_each_cpu_port(dp, ds) {
		ret = rtl960x_cpu_port_setup(priv, dp->index);
		if (ret)
			return ret;

		ret = rtl960x_port_set_isolation(priv, dp->index, user_ports);
		if (ret)
			return ret;
	}

	/* One reserved VID per offloaded bridge; DSA numbers them for us. */
	ds->max_num_bridges = RTL960X_NUM_BRIDGE_VIDS;

	ds->assisted_learning_on_cpu_port = true;

	ret = rtl960x_port_mib_reset(priv, user_ports | cpu_ports);
	if (ret)
		return ret;

	/* Every user port starts standalone (see rtl960x_vlan_setup). */
	return rtl960x_vlan_setup(ds);
}

static int rtl960x_port_bridge_join(struct dsa_switch *ds, int port,
				    struct dsa_bridge bridge,
				    bool *tx_fwd_offload,
				    struct netlink_ext_ack *extack)
{
	struct rtl960x_dsa *priv = ds->priv;
	struct dsa_port *dp;
	u32 mask = 0;
	int ret;

	dev_dbg(priv->dev, "bridge %d join port %d\n", bridge.num, port);

	/*
	 * The port forwards as standalone until here. Block it before the
	 * isolation groups are opened, so nothing crosses into the bridge
	 * before its VLANs are replayed; DSA then syncs the bridge port's STP
	 * state, and the bridge enables the port. A join DSA rolls back later
	 * is put back into forwarding by rtl960x_port_bridge_leave(); a
	 * failure below restores it here, as DSA does not call leave then.
	 */
	rtl960x_port_stp_state_set(ds, port, BR_STATE_BLOCKING);

	/*
	 * Add this port to the isolation group of every other port
	 * offloading this bridge.
	 */
	dsa_switch_for_each_bridge_member(dp, ds, bridge.dev) {
		if (dp->index == port)
			continue;

		ret = rtl960x_port_add_isolation(priv, dp->index, BIT(port));
		if (ret)
			goto undo_isolation;

		mask |= BIT(dp->index);
	}

	/* Add those ports to the isolation group of this port */
	ret = rtl960x_port_add_isolation(priv, port, mask);
	if (ret)
		goto undo_isolation;

	ret = rtl960x_vlan_port_bridge_join(ds, port, bridge, extack);
	if (ret)
		goto undo_self_isolation;

	return 0;

undo_self_isolation:
	rtl960x_port_remove_isolation(priv, port, mask);

undo_isolation:
	dsa_switch_for_each_user_port(dp, ds) {
		if (mask & BIT(dp->index))
			rtl960x_port_remove_isolation(priv, dp->index,
						      BIT(port));
	}
	rtl960x_port_stp_state_set(ds, port, BR_STATE_FORWARDING);

	return ret;
}

static void rtl960x_port_bridge_leave(struct dsa_switch *ds, int port,
				      struct dsa_bridge bridge)
{
	struct rtl960x_dsa *priv = ds->priv;
	struct dsa_port *dp;
	u32 mask = 0;
	int ret;

	dev_dbg(priv->dev, "bridge %d leave port %d\n", bridge.num, port);

	/*
	 * Remove this port from the isolation group of every other port
	 * offloading this bridge.
	 */
	dsa_switch_for_each_bridge_member(dp, ds, bridge.dev) {
		if (dp->index == port)
			continue;

		ret = rtl960x_port_remove_isolation(priv, dp->index, BIT(port));
		if (ret)
			dev_err(priv->dev,
				"failed to remove port %d from isolation group of port %d: %pe\n",
				port, dp->index, ERR_PTR(ret));

		mask |= BIT(dp->index);
	}

	/* Remove those ports from the isolation group of this port */
	ret = rtl960x_port_remove_isolation(priv, port, mask);
	if (ret)
		dev_err(priv->dev,
			"failed to remove isolation group of port %d: %pe\n",
			port, ERR_PTR(ret));

	/*
	 * On a normal leave the bridge disables the port, which fast-ages it,
	 * and DSA then clears BR_LEARNING and puts the port back into
	 * forwarding. A join that DSA rolls back after inheriting the bridge
	 * port's flags and (disabled) STP state leaves without any of that,
	 * so restore the standalone state here: learning off, the port's
	 * dynamic entries flushed, the standalone VLAN state, and forwarding
	 * last, once the port is standalone again.
	 */
	ret = rtl960x_port_set_learning(priv, port, false);
	if (ret)
		dev_err(priv->dev, "failed to disable learning on port %d: %pe\n",
			port, ERR_PTR(ret));
	rtl960x_port_fast_age(ds, port);
	rtl960x_vlan_port_bridge_leave(ds, port, bridge);
	rtl960x_port_stp_state_set(ds, port, BR_STATE_FORWARDING);
}

static int rtl960x_port_pre_bridge_flags(struct dsa_switch *ds, int port,
					 struct switchdev_brport_flags flags,
					 struct netlink_ext_ack *extack)
{
	/* Flooding follows the hardware defaults (everything is flooded). */
	if (flags.mask & ~BR_LEARNING)
		return -EINVAL;

	return 0;
}

static int rtl960x_port_bridge_flags(struct dsa_switch *ds, int port,
				     struct switchdev_brport_flags flags,
				     struct netlink_ext_ack *extack)
{
	struct rtl960x_dsa *priv = ds->priv;

	if (flags.mask & BR_LEARNING)
		return rtl960x_port_set_learning(priv, port,
						 !!(flags.val & BR_LEARNING));

	return 0;
}

static void rtl960x_dsa_phylink_get_caps(struct dsa_switch *ds, int port,
					 struct phylink_config *config)
{
	switch (port) {
	/* Ports connected to the integrated GPHYs. There is no MII pinout. */
	case 0 ... 3:
		__set_bit(PHY_INTERFACE_MODE_INTERNAL,
			  config->supported_interfaces);
		/*
		 * GMII is the default interface mode for phylib, so we have
		 * to support it for ports with integrated PHY.
		 */
		__set_bit(PHY_INTERFACE_MODE_GMII,
			  config->supported_interfaces);

		config->mac_capabilities = MAC_SYM_PAUSE | MAC_ASYM_PAUSE |
					   MAC_10 | MAC_100 | MAC_1000FD;
		break;

	/*
	 * CPU ports connected to GMAC0 and GMAC1, forced to 1000/full without
	 * flow control in rtl960x_cpu_port_setup().
	 */
	case 9:
	case 10:
		__set_bit(PHY_INTERFACE_MODE_INTERNAL,
			  config->supported_interfaces);

		config->mac_capabilities = MAC_1000FD;
		break;

	case 6:
		__set_bit(PHY_INTERFACE_MODE_SGMII,
			  config->supported_interfaces);
		__set_bit(PHY_INTERFACE_MODE_1000BASEX,
			  config->supported_interfaces);
		// TODO HSGMII?
		__set_bit(PHY_INTERFACE_MODE_2500BASEX,
			  config->supported_interfaces);

		// TODO figure out PHYLINK_PCS_NEG_*
		config->mac_capabilities = MAC_SYM_PAUSE | MAC_ASYM_PAUSE |
					   MAC_10 | MAC_100 | MAC_1000FD | MAC_2500FD;
		break;

	/*
	 * Port 5 (PON SerDes) and ports 6 and 7 (HSGMII SerDes) need SerDes
	 * configuration this driver does not implement; port 7 as the GMAC2
	 * CPU port is also not supported yet. Ports 4 and 8 are unused. Leave
	 * supported_interfaces empty so phylink rejects them rather than
	 * accepting a mode this driver never configures.
	 */
	default:
		break;
	}
}

static struct dsa_port *
rtl960x_dsa_preferred_default_local_cpu_port(struct dsa_switch *ds)
{
	struct dsa_port *cpu_dp = dsa_to_port(ds, RTL960X_DEFAULT_CPU_PORT);

	if (dsa_port_is_cpu(cpu_dp))
		return cpu_dp;

	return NULL;
}

/* Bring the sds0 SerDes common IP out of reset (SoC analog block, own ioremap). */
static void rtl960x_sds0_common_ip_enable(struct rtl960x_dsa *priv)
{
unsigned int val;
	if (!priv->soc_base){
	printk("%s:%d ERROR - no soc base\n", __func__, __LINE__);
		return;
		}

	/*
	 * Match the working u-boot bootstrap exactly: a single write of
	 * 0x20000002 (bit29 common-IP enable | bit1) to 0x600. u-boot does NOT
	 * poke 0x508, so drop that write (inherited earlier from the SDK ref).
	 */
	iowrite32(RTL960X_SOC_COMMON_IP_EN,
		  priv->soc_base + RTL960X_SOC_SDS_COMMON_IP);
	val = ioread32(priv->soc_base + RTL960X_SOC_SDS_CLK_CTRL);
	val |= RTL960X_SOC_SDS_CLK_EN;
	iowrite32(val, priv->soc_base + RTL960X_SOC_SDS_CLK_CTRL);
}

/*
 * One sds0 analog (ANA) write via the DIG_01/DIG_02 indirect doorbell: load the
 * data, post the command, then poll CFG_SDS_MDX_REQ until the access completes.
 */
static int rtl960x_sds0_indirect_write(struct rtl960x_dsa *priv, u32 cmd, u32 data)
{
	u32 val;
	int ret;

	ret = regmap_write(priv->map, RTL960X_WSDS_HSG0_DIG_02, data);
	if (ret)
		return ret;

	ret = regmap_write(priv->map, RTL960X_WSDS_HSG0_DIG_01, cmd);
	if (ret)
		return ret;

	mdelay(10);// For test

	ret = regmap_read_poll_timeout(priv->map, RTL960X_WSDS_HSG0_DIG_01, val,
					!FIELD_GET(RTL960X_CFG_SDS_MDX_REQ, val),
					10, 100000);
	mdelay(10);// For another test
	return ret;
}

/*
 * Program the sds0 SerDes serial mode for port 6 (the 8-step sequence from
 * serdes-programming.md, mirroring the vendor _rtl9607c_lan_sds0_modeV3_set()).
 */
static int rtl960x_sds0_set_mode(struct rtl960x_dsa *priv, unsigned int mode)
{
	u32 ab, ab_fm;
	int ret, i;

	/*
	 * The common-IP enable is mandatory for any WSDS_HSG0_* write to take
	 * effect. Without the SoC block mapping nothing can be configured, so
	 * fail rather than report (and cache) a successful program.
	 */
	if (!priv->soc_base)
		return -ENODEV;

	rtl960x_sds0_common_ip_enable(priv);

	/* Save the port-6 force-link state so the cleanup can restore it. */
	ret = regmap_read(priv->map,
			  RTL960X_FORCE_P_ABLTY_REG(RTL960X_SDS0_PORT), &ab);
	if (ret)
		return ret;
	ret = regmap_read(priv->map,
			  RTL960X_ABLTY_FORCE_MODE_REG(RTL960X_SDS0_PORT), &ab_fm);
	if (ret)
		return ret;

#if 0
	/* Step 2: force the link down on port 6. */
	ret = regmap_clear_bits(priv->map,
				RTL960X_FORCE_P_ABLTY_REG(RTL960X_SDS0_PORT),
				RTL960X_FORCE_P_ABLTY_LINK);
	if (ret)
		goto out;
	ret = regmap_write(priv->map,
			   RTL960X_ABLTY_FORCE_MODE_REG(RTL960X_SDS0_PORT),
			   0xffff);
	if (ret)
		goto out;
#else // Follow bootloader
	ret = regmap_write(priv->map,
				RTL960X_FORCE_P_ABLTY_REG(RTL960X_SDS0_PORT),
				0);
	if (ret)
		goto out;
	ret = regmap_write(priv->map,
			   RTL960X_ABLTY_FORCE_MODE_REG(RTL960X_SDS0_PORT),
			   0xbfff);
	if (ret)
		goto out;
#endif

	/* Step 3: stop the SerDes clock. */
	ret = regmap_write(priv->map, RTL960X_UTP_FIBER_AUTODET(1),
			      RTL960X_SDS_CMD_STOP_GLI_CLK);
	if (ret)
		goto out;
	mdelay(100);

	/* Step 4a: release the SerDes MDIO reset. */
	ret = regmap_write(priv->map, RTL960X_WSDS_HSG0_ANA_00,
			      RTL960X_CFG_MDIO_RSTB);
	if (ret)
		goto out;

	/* Step 4b: combo enable + serial mode on sds0 (index 1). */
	ret = regmap_update_bits(priv->map, RTL960X_SDS_CFG(1),
				 RTL960X_CFG_COMBO_SDS_EN,
				 RTL960X_CFG_COMBO_SDS_EN);
	if (ret)
		goto out;
	ret = regmap_update_bits(priv->map, RTL960X_SDS_CFG(1),
				 RTL960X_CFG_SDS_MODE_MASK,
				 mode);
	if (ret)
		goto out;

#if 0
	/* Step 4c: PLL select — SPDSEL_SGMII_USB3=1 (PLL/2), SGMII_SEL_USB3=0. */
	ret = regmap_update_bits(priv->map, RTL960X_CPU_PLL_CTRL_DUMMY,
				 RTL960X_SPDSEL_SGMII_USB3,
				 FIELD_PREP(RTL960X_SPDSEL_SGMII_USB3, 1));
	if (ret)
		goto out;
	ret = regmap_update_bits(priv->map, RTL960X_CPU_PLL_CTRL_DUMMY,
				 RTL960X_SGMII_SEL_USB3,
				 0);
	if (ret)
		goto out;
#else
	ret = regmap_write(priv->map, RTL960X_CPU_PLL_CTRL_DUMMY,
				 0x40000424); // From running board
	if (ret)
		goto out;
#endif

	/* Step 4d: load the sds0-lane analog blobs through the doorbell. */
	for (i = 0; i < ARRAY_SIZE(rtl960x_sds0_ana_tbl); i++) {
		ret = rtl960x_sds0_indirect_write(priv,
						  rtl960x_sds0_ana_tbl[i].cmd,
						  rtl960x_sds0_ana_tbl[i].data);
		if (ret)
			goto out;
	}

#if 0
	/* Step 4e: reset SDS — 0x1f then the target mode. */
	ret = regmap_update_bits(priv->map, RTL960X_SDS_CFG(1),
				 RTL960X_CFG_SDS_MODE_MASK, RTL960X_SDS_MODE_RESET);
	if (ret)
		goto out;
	ret = regmap_update_bits(priv->map, RTL960X_SDS_CFG(1),
				 RTL960X_CFG_SDS_MODE_MASK, mode);
	if (ret)
		goto out;
#else // Follow bootloader
	ret = regmap_write(priv->map, RTL960X_SDS_CFG(1),
				 0x3f);
	if (ret)
		goto out;
	ret = regmap_write(priv->map, RTL960X_SDS_CFG(1),
				 0x32);
	if (ret)
		goto out;
#endif

#if 0 // It's for 2500base-X
	/* Step 4f: fiber regs — PDOWN=0, silent-start disable. */
	ret = regmap_clear_bits(priv->map, RTL960X_HSG0_FIB_REG0,
				RTL960X_FP_CFG_FIB_PDOWN);
	if (ret)
		goto out;
	ret = regmap_clear_bits(priv->map, RTL960X_HSG0_FIB_EXT_REG19,
				RTL960X_FEP_CFG_TX_MODE);
	if (ret)
		goto out;
#else
	/*
	 * Step 4f: fiber (FIB) transceiver config. The analog window, PLL,
	 * line-rate and UTP blocks all match the working firmware; the only
	 * remaining live diffs were the FIB TX/RX enable/config registers that
	 * the reference SDK never programs (vendor blob constants). Program
	 * them here to match the working firmware:
	 *   - FIB_REG5  (0x41c14): FP_CFG_FIB_RX_CFG_REG = 0xf440 (RX config)
	 *   - FIB_REG6  (0x41c18): FP_CFG_FIB_RXPAGE     = 1        (RX page)
	 *   - FIB_EXT_REG21 (0x41e54): FEP_TX_EN_FIB1G  = 1 -> 0xe003 (TX enable)
	 */
	ret = regmap_write(priv->map, RTL960X_HSG0_FIB_REG5,
			   RTL960X_FIRMWARE_FIB_REG5);
	if (ret)
		goto out;
	ret = regmap_set_bits(priv->map, RTL960X_HSG0_FIB_REG6,
			       RTL960X_FP_CFG_FIB_RXPAGE);
	if (ret)
		goto out;
	ret = regmap_write(priv->map, RTL960X_HSG0_FIB_EXT_REG21,
			   RTL960X_FIRMWARE_FIB_EXT_REG21);
	if (ret)
		goto out;
	/* Keep PDOWN=0 and silent-start disabled, matching the firmware. */
//	ret = regmap_clear_bits(priv->map, RTL960X_HSG0_FIB_REG0,
//				RTL960X_FP_CFG_FIB_PDOWN);
//	if (ret)
//		goto out;
//	ret = regmap_clear_bits(priv->map, RTL960X_HSG0_FIB_EXT_REG19,
//				RTL960X_FEP_CFG_TX_MODE);
//	if (ret)
//		goto out;
#endif

	/* Step 5: restore the SerDes clock. */
	ret = regmap_clear_bits(priv->map, RTL960X_UTP_FIBER_AUTODET(1),
				RTL960X_SDS_CMD_STOP_GLI_CLK);
	if (ret)
		goto out;
	mdelay(100);

	/* Step 6: PATCH_PHY_DONE. */
#if 0 /* u-boot does not write this; keep disabled to match the working ref */
	ret = regmap_set_bits(priv->map, RTL960X_WRAP_GPHY_MISC,
			      RTL960X_PATCH_PHY_DONE);
	if (ret)
		goto out;
#endif

	/* Step 7: switch the sds0 line rate to 2500M. Required: working FW has
 * LINE_RATE_2500M_0 = 0xcffff => EN_RATE_2500M (bit19) = 1, RATE(18:0)=0x4ffff. */
	ret = regmap_update_bits(priv->map, RTL960X_LINE_RATE_2500M_0,
				 RTL960X_EN_RATE_2500M,
				 RTL960X_EN_RATE_2500M);
	if (ret)
		goto out;
	ret = regmap_update_bits(priv->map, RTL960X_LINE_RATE_2500M_0,
				 RTL960X_RATE_MASK,
				 RTL960X_RATE_2500M);
	if (ret)
		goto out;

	/* Step 4g: MAC/PHY role — the external PHY (RTL8221B) is the PHY, so the
	 * sds0 SerDes must run in PHY role (SDS_PHY_MODE=1), matching the
	 * reference LAN_SDS_MODE_HSGMII_PHY case. Without this the TX/RX
	 * framing stays in the default role and the SerDes<->PHY link never
	 * comes up. */
#if 0
	// TODO test with 0
	ret = regmap_set_bits(priv->map, RTL960X_UTP_FIBER_AUTODET(1),
			      RTL960X_SDS_PHY_MODE);
	if (ret)
		goto out;
#else // Follow bootloader
	ret = regmap_write(priv->map, RTL960X_UTP_FIBER_AUTODET(1),
			      0);
	if (ret)
		goto out;
#endif

out:
	/*
	 * Step 8: restore every force state this sequence modified — both the
	 * force-ability and the force-mode registers — regardless of whether
	 * the programming succeeded or aborted, so port 6 is never left with
	 * the link forced down or the force-mode register parked at 0xffff.
	 */
	regmap_write(priv->map,
		     RTL960X_ABLTY_FORCE_MODE_REG(RTL960X_SDS0_PORT), ab_fm);
	regmap_write(priv->map,
		     RTL960X_FORCE_P_ABLTY_REG(RTL960X_SDS0_PORT), 0x1015);
	/* 0x1015 matches working FW: SPEED01=1|SPEED23=1 => 2500M, DUPLEX, LINK,
	 * pause bits clear (FW uses 0x1015, not 0x1075). */

	return ret;
}

/*
 * TEST-ONLY: clear the port-6 <-> USB 3.0 mux contention so the sds0 SerDes
 * test can run. This handling must NOT live in the driver permanently — it
 * belongs in the board config. The exact mux register is not documented in
 * the SDK references used here, so leave it a guarded no-op for now.
 */
static void rtl960x_port6_usb3_mux_test_only(struct rtl960x_dsa *priv)
{
	dev_warn(priv->dev,
		 "port %d: TEST-ONLY USB3 mux handling — move into board config",
		 RTL960X_SDS0_PORT);
}

static void rtl960x_dsa_mac_config(struct phylink_config *config,
				   unsigned int mode,
				   const struct phylink_link_state *state)
{
	struct rtl960x_dsa *priv;
	struct dsa_port *dp;
	unsigned int sds_mode;
	int ret;

	dp = dsa_phylink_to_port(config);
	priv = dp->ds->priv;

	/* Only port 6 / sds0 on the 2.5G path needs SerDes programming. */
	if (dp->index != RTL960X_SDS0_PORT ||
	    state->interface != PHY_INTERFACE_MODE_2500BASEX)
		return;

	/*
	 * This kernel's phylink has no HSGMII interface enum, so the DT/phylink
	 * interface stays 2500base-x while the sds0 serial mode targets HSGMII
	 * (0x12) first. If HSGMII does not link, flip the sds0 mode below to
	 * RTL960X_SDS_MODE_2500BASEX (0x16, 2500BASE-X) and reassert mac_config.
	 */
	sds_mode = RTL960X_SDS_MODE_HSGMII;

	/* Reconfigure the SerDes only when the mode actually changed. */
	if (priv->sds0_mode == sds_mode) {
		dev_dbg(priv->dev, "port %d: sds0 already mode 0x%02x, skip\n",
			dp->index, sds_mode);
		return;
	}

	rtl960x_port6_usb3_mux_test_only(priv);

	ret = rtl960x_sds0_set_mode(priv, sds_mode);
	if (ret) {
		dev_err(priv->dev,
			"failed to program sds0 SerDes for port %d (mode 0x%02x): %pe\n",
			dp->index, sds_mode, ERR_PTR(ret));
		return;
	}

	priv->sds0_mode = sds_mode;
	dev_info(priv->dev, "port %d: sds0 SerDes programmed for mode 0x%02x\n",
		 dp->index, sds_mode);
}

static void rtl960x_dsa_mac_link_down(struct phylink_config *config,
				      unsigned int mode,
				      phy_interface_t interface)
{
	// TODO do admin state for all ports (FORCE_P_ABILITY)
	// Or better MAC_ACT_CFG
	struct dsa_port *dp = dsa_phylink_to_port(config);
	struct rtl960x_dsa *priv = dp->ds->priv;

	/*
	 * The internal GPHYs (0-3) and the CPU ports (9/10) sync speed/duplex
	 * in hardware, so nothing to program here. Port 6 (sds0, 2.5G SerDes
	 * WAN) MAC is force-configured, so drop its forced link on link down
	 * so the switch MAC tracks the external PHY.
	 */
	if (dp->index != RTL960X_SDS0_PORT)
		return;

	dev_dbg(priv->dev, "port %d: sds0 link down\n", dp->index);

	regmap_clear_bits(priv->map, RTL960X_FORCE_P_ABLTY_REG(dp->index),
			  RTL960X_FORCE_P_ABLTY_LINK);
}

static void rtl960x_dsa_mac_link_up(struct phylink_config *config,
				    struct phy_device *phydev,
				    unsigned int mode,
				    phy_interface_t interface,
				    int speed, int duplex,
				    bool tx_pause, bool rx_pause)
{
	struct dsa_port *dp = dsa_phylink_to_port(config);
	struct rtl960x_dsa *priv = dp->ds->priv;
	u32 ab;
	unsigned int spd;

	/*
	 * The internal GPHYs (0-3) and the CPU ports (9/10) sync speed/duplex
	 * in hardware, so nothing to program here. Port 6 (sds0, 2.5G SerDes
	 * WAN) MAC does not self-sync with the external PHY, so force its
	 * ability to the negotiated link parameters.
	 */
	if (dp->index != RTL960X_SDS0_PORT)
		return;

	switch (speed) {
	case SPEED_10:
		spd = 0;	/* PORT_SPEED_10M */
		break;
	case SPEED_100:
		spd = 1;	/* PORT_SPEED_100M */
		break;
	case SPEED_1000:
		spd = RTL960X_FORCE_P_ABLTY_SPEED_1000;
		break;
	case SPEED_2500:
		spd = RTL960X_FORCE_P_ABLTY_SPEED_2500;
		break;
	default:
		dev_warn(priv->dev, "port %d: unhandled sds0 speed %d\n",
			 dp->index, speed);
		spd = RTL960X_FORCE_P_ABLTY_SPEED_1000;
		break;
	}

	ab = RTL960X_FORCE_P_ABLTY_LINK;
	if (duplex == DUPLEX_FULL)
		ab |= RTL960X_FORCE_P_ABLTY_DUPLEX;
// SDK does set only speed, duplex and link up
//	if (tx_pause)
//		ab |= RTL960X_FORCE_P_ABLTY_TXPAUSE;
//	if (rx_pause)
//		ab |= RTL960X_FORCE_P_ABLTY_RXPAUSE;
	/*
	 * speed is the full rtk PORT_SPEED_* value: low two bits land in the
	 * SPEED01 field (b[1:0]), the rest in SPEED23 (b[13:12]).
	 */
	ab |= FIELD_PREP(RTL960X_FORCE_P_ABLTY_SPEED_MASK, spd & 0x3);
	ab |= FIELD_PREP(RTL960X_FORCE_P_ABLTY_SPEED23_MASK, spd >> 2);

	/* Write the computed ability (for 2500/full this = 0x1015, matching the
	 * working FW; the pause bits stay clear) and use ABLTY_FORCE_MODE =
	 * 0xbfff exactly like the FW/bootstrap — not 0xffff. */
	regmap_write(priv->map, RTL960X_FORCE_P_ABLTY_REG(dp->index), ab);
	regmap_write(priv->map, RTL960X_ABLTY_FORCE_MODE_REG(dp->index),
		     0xbfff);

	dev_dbg(priv->dev, "port %d: sds0 forced %d%s%s%s => ability 0x%x\n",
		dp->index, speed,
		duplex == DUPLEX_FULL ? "/full" : "/half",
		tx_pause ? ",txpause" : "", rx_pause ? ",rxpause" : "", ab);
}

static const struct phylink_mac_ops rtl960x_dsa_phylink_mac_ops = {
	.mac_config	= rtl960x_dsa_mac_config,
	.mac_link_down	= rtl960x_dsa_mac_link_down,
	.mac_link_up	= rtl960x_dsa_mac_link_up,
};

static const struct dsa_switch_ops rtl960x_dsa_ops = {
	.get_tag_protocol	= rtl960x_dsa_get_tag_protocol,
	.setup			= rtl960x_dsa_setup,
	.preferred_default_local_cpu_port = rtl960x_dsa_preferred_default_local_cpu_port,
	.phylink_get_caps	= rtl960x_dsa_phylink_get_caps,
	.port_bridge_join	= rtl960x_port_bridge_join,
	.port_bridge_leave	= rtl960x_port_bridge_leave,
	.port_pre_bridge_flags	= rtl960x_port_pre_bridge_flags,
	.port_bridge_flags	= rtl960x_port_bridge_flags,
	.port_stp_state_set	= rtl960x_port_stp_state_set,
	.port_fast_age		= rtl960x_port_fast_age,
	.port_vlan_filtering	= rtl960x_port_vlan_filtering,
	.port_vlan_add		= rtl960x_port_vlan_add,
	.port_vlan_del		= rtl960x_port_vlan_del,
	.port_fdb_add		= rtl960x_port_fdb_add,
	.port_fdb_del		= rtl960x_port_fdb_del,
	.port_fdb_dump		= rtl960x_port_fdb_dump,
	.get_strings		= rtl960x_get_strings,
	.get_ethtool_stats	= rtl960x_get_ethtool_stats,
	.get_sset_count		= rtl960x_get_sset_count,
	.get_eth_phy_stats	= rtl960x_get_phy_stats,
	.get_eth_mac_stats	= rtl960x_get_mac_stats,
	.get_eth_ctrl_stats	= rtl960x_get_ctrl_stats,
	.get_rmon_stats		= rtl960x_get_rmon_stats,
	.get_stats64		= rtl960x_get_stats64,
	.get_pause_stats	= rtl960x_get_pause_stats,
};

static int rtl960x_dsa_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct rtl960x_dsa *priv;
	struct dsa_switch *ds;
	int ret;

	ret = otto_table_loaded();
	if (ret)
		return dev_err_probe(dev, ret, "table access not available\n");

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	ds = devm_kzalloc(dev, sizeof(*ds), GFP_KERNEL);
	if (!ds)
		return -ENOMEM;

	priv->dev = dev;
	priv->ds = ds;

	ret = devm_mutex_init(dev, &priv->l2_lock);
	if (ret)
		return ret;

	priv->map = syscon_node_to_regmap(dev->of_node);
	if (IS_ERR(priv->map))
		return dev_err_probe(dev, PTR_ERR(priv->map),
				     "failed to get switch-core regmap\n");

	/*
	 * Map the SoC analog (IO) block for the sds0 SerDes common-IP pokes.
	 * Not an error if it fails — the sds0 programming then simply won't
	 * take effect (port 6 stays down); GPHY/CPU ports are unaffected.
	 */
	priv->soc_base = devm_ioremap(dev, RTL960X_SOC_BASE, RTL960X_SOC_SIZE);
	if (!priv->soc_base){
		dev_warn(dev,
			 "failed to ioremap SoC block at 0x%x; port-6 sds0 SerDes unavailable\n",
			 RTL960X_SOC_BASE);
		return -1;
	}

	/* sds0 not programmed yet; mac_config will trigger the first setup. */
	priv->sds0_mode = -1;

	ds->dev = dev;
	ds->num_ports = RTL960X_NUM_PORTS;
	ds->ops = &rtl960x_dsa_ops;
	ds->phylink_mac_ops = &rtl960x_dsa_phylink_mac_ops;
	ds->priv = priv;

	platform_set_drvdata(pdev, priv);

	return dsa_register_switch(ds);
}

static void rtl960x_dsa_remove(struct platform_device *pdev)
{
	struct rtl960x_dsa *priv = platform_get_drvdata(pdev);

	if (priv)
		dsa_unregister_switch(priv->ds);
}

static void rtl960x_dsa_shutdown(struct platform_device *pdev)
{
	struct rtl960x_dsa *priv = platform_get_drvdata(pdev);

	if (priv)
		dsa_switch_shutdown(priv->ds);

	platform_set_drvdata(pdev, NULL);
}

static const struct of_device_id rtl960x_dsa_of_match[] = {
	{ .compatible = "realtek,rtl9607c-switch" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, rtl960x_dsa_of_match);

static struct platform_driver rtl960x_dsa_driver = {
	.probe = rtl960x_dsa_probe,
	.remove = rtl960x_dsa_remove,
	.shutdown = rtl960x_dsa_shutdown,
	.driver = {
		.name = "rtl960x-switch",
		.of_match_table = rtl960x_dsa_of_match,
	},
};
module_platform_driver(rtl960x_dsa_driver);

MODULE_DESCRIPTION("Realtek RTL9607C family DSA switch driver");
MODULE_AUTHOR("Taiga Ogawa");
MODULE_LICENSE("GPL");
