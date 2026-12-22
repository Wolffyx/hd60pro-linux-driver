// SPDX-License-Identifier: GPL-2.0-or-later
/*
 *  Driver for MZ0380 based capture cards.
 *
 *  HDMI OUT passthrough: the card's ITE IT66121 HDMI transmitter.
 *
 *  Contributed by IngeniiImperator (PR #31), who found the chip and the bus
 *  settings below on an HD60 Pro (1cfa:0006) and verified them with a PS5 at
 *  1080p60 into a TV. Reworked for merge in M261.
 *
 *  The transmitter sits at 8-bit I2C address 0x98 on the same mailbox I2C
 *  proxy as the MST3367 receiver (0x9c), so every access here runs under
 *  mst3367_lock. It only writes the chip's volatile registers: nothing goes to
 *  flash or EEPROM, and it costs no encoder spawn.
 *
 *  What the PR measured on the board's MST3367 -> IT66121 bus:
 *    - 16-bit non-sequential YCbCr 4:2:2 (0x70 = 0x40, 0x71 = 0x1c)
 *    - separate HSYNC/VSYNC/DE (embedded sync never sets VidStable)
 *    - inverted pixel-clock latch edge (0x59 bit3), needed at 148.5 MHz
 *    - I2S audio on input 0
 *
 *  Off by default (enable_passthrough=0) until it has been through the
 *  release-gate run.
 */

#include <linux/string.h>

#include "mz0380-mst3367-internal.h"

#define IT66121_I2C_DEV			0x98

/* Common registers (any bank) */
#define IT66121_REG_VENDOR_ID0		0x00
#define IT66121_REG_DEVICE_ID1		0x03
#define IT66121_REG_SW_RST		0x04
#define IT66121_SW_RST_REF		BIT(5)
#define IT66121_SW_RST_AREF		BIT(4)
#define IT66121_SW_RST_VID		BIT(3)
#define IT66121_SW_RST_AUD		BIT(2)
#define IT66121_SW_RST_HDCP		BIT(0)
#define IT66121_REG_INT_CTRL		0x05
#define IT66121_INT_OPEN_DRAIN		BIT(6)
#define IT66121_INT_TX_CLK_OFF		BIT(0)
#define IT66121_REG_INT_MASK1		0x09
#define IT66121_REG_INT_CLR0		0x0c
#define IT66121_REG_INT_CLR1		0x0d
#define IT66121_REG_SYS_STATUS		0x0e
#define IT66121_SYS_INTACTDONE		BIT(0)
#define IT66121_REG_CLK_BANK		0x0f
#define IT66121_CLK_PWROFF_RCLK		BIT(6)
#define IT66121_CLK_PWROFF_ACLK		BIT(5)
#define IT66121_CLK_PWROFF_TXCLK	BIT(4)
#define IT66121_CLK_BANK_MASK		0x03

/* Bank 0 */
#define IT66121_REG_CLK_CTRL0		0x58
#define IT66121_REG_CLK_CTRL1		0x59
#define IT66121_VDO_LATCH_EDGE		BIT(3)
#define IT66121_REG_AFE_DRV		0x61
#define IT66121_AFE_DRV_PWD		BIT(5)
#define IT66121_AFE_DRV_RST		BIT(4)
#define IT66121_REG_AFE_XP		0x62
#define IT66121_AFE_XP_GAINBIT		BIT(7)
#define IT66121_AFE_XP_PWDPLL		BIT(6)
#define IT66121_AFE_XP_ENO		BIT(4)
#define IT66121_AFE_XP_RESETB		BIT(3)
#define IT66121_AFE_XP_PWDI		BIT(2)
#define IT66121_REG_AFE_IP		0x64
#define IT66121_AFE_IP_GAINBIT		BIT(7)
#define IT66121_AFE_IP_PWDPLL		BIT(6)
#define IT66121_AFE_IP_ER0		BIT(3)
#define IT66121_AFE_IP_RESETB		BIT(2)
#define IT66121_AFE_IP_EC1		BIT(0)
#define IT66121_REG_AFE_XP_EC1		0x68
#define IT66121_AFE_XP_EC1_LOWCLK	BIT(4)
#define IT66121_REG_PLL_CTRL		0x6a
#define IT66121_REG_INPUT_MODE		0x70
#define IT66121_IN_YUV422		BIT(6)
#define IT66121_REG_TXFIFO_RST		0x71
#define IT66121_TXFIFO_NONSEQ_YUV422	0x1c
#define IT66121_REG_CSC_CTRL		0x72
#define IT66121_CSC_BYPASS		0x00
#define IT66121_CSC_YUV2RGB		0x03
#define IT66121_CSC_EN_UDFILTER		BIT(6)
#define IT66121_REG_CSC_YOFF		0x73
#define IT66121_REG_HDMI_MODE		0xc0
#define IT66121_REG_AV_MUTE		0xc1
#define IT66121_REG_PKT_CTS_CTRL	0xc5
#define IT66121_REG_PKT_GEN_CTRL	0xc6
#define IT66121_REG_AVI_PKT_CTRL	0xcd
#define IT66121_REG_AUD_PKT_CTRL	0xce
#define IT66121_REG_AUD_CTRL0		0xe0

/* Bank 1 */
#define IT66121_B1_AUD_N0		0x33
#define IT66121_B1_AVI_DB1		0x58
#define IT66121_B1_AVI_CSUM		0x5d
#define IT66121_B1_AUD_DB1		0x68
#define IT66121_B1_AUD_CSUM		0x6d
#define IT66121_B1_CHST_MODE		0x91

#define IT66121_AFE_CLK_HIGH_HZ		80000000ULL

static const struct {
	const char *name;
	bool yuv2rgb;
	u8 avi_y;		/* AVI DB1 Y1:Y0 - 0 RGB, 1 YCbCr 4:2:2 */
} it66121_out_modes[] = {
	{ "rgb",    true,  0 },
	{ "yuv422", false, 1 },
};

/*
 * YCbCr -> RGB tables for regs 0x73..0x87: Y/C/RGB offsets (C = 0x80 for
 * 128-centred chroma), then nine little-endian coefficients. Both are the
 * vendor Windows driver's limited-range entries for this chip.
 */
static const u8 it66121_csc_709[21] = {
	0x00, 0x80, 0x00,
	0x00, 0x08, 0x53, 0x3c, 0x89, 0x3e,
	0x00, 0x08, 0x51, 0x0c, 0x00, 0x00,
	0x00, 0x08, 0x00, 0x00, 0x87, 0x0e,
};

static const u8 it66121_csc_601[21] = {
	0x00, 0x80, 0x00,
	0x00, 0x08, 0x6a, 0x3a, 0x4f, 0x3d,
	0x00, 0x08, 0xf7, 0x0a, 0x00, 0x00,
	0x00, 0x08, 0x00, 0x00, 0xdb, 0x0d,
};

/*
 * I2C helpers with a sticky error: once one access fails the rest are
 * skipped, and the caller returns the first error (NAKs are real on this
 * proxy). Caller holds mst3367_lock.
 */
static void tx_wr(struct mz0380_dev *dev, int *ret, u8 reg, u8 val)
{
	if (!*ret)
		*ret = mz0380_periph_write(dev, IT66121_I2C_DEV, reg, val);
}

static u8 tx_rd(struct mz0380_dev *dev, int *ret, u8 reg)
{
	u32 v = 0;

	if (!*ret)
		*ret = mz0380_periph_read(dev, IT66121_I2C_DEV, reg, &v);
	return v & 0xff;
}

static void tx_update(struct mz0380_dev *dev, int *ret, u8 reg, u8 mask,
		      u8 val)
{
	u8 cur = tx_rd(dev, ret, reg);

	tx_wr(dev, ret, reg, (cur & ~mask) | (val & mask));
}

static void tx_bank(struct mz0380_dev *dev, int *ret, u8 bank)
{
	tx_update(dev, ret, IT66121_REG_CLK_BANK, IT66121_CLK_BANK_MASK, bank);
}

/* 0xf8 write-protect key around the chip's protected registers */
static void tx_unlock(struct mz0380_dev *dev, int *ret, bool unlock)
{
	if (unlock) {
		tx_wr(dev, ret, 0xf8, 0xc3);
		tx_wr(dev, ret, 0xf8, 0xa5);
	} else {
		tx_wr(dev, ret, 0xf8, 0xff);
	}
}

/* CEA-861 VIC for the AVI InfoFrame; 0 (no VIC) for anything unlisted. */
static u8 it66121_vic(const struct v4l2_dv_timings *t)
{
	const struct v4l2_bt_timings *bt = &t->bt;
	u32 fps = mz0380_source_fps(t);

	if (bt->width == 1920 && bt->height == 1080) {
		if (bt->interlaced)
			return fps <= 52 ? 20 : 5;
		if (fps <= 24)
			return 32;
		if (fps <= 26)
			return 33;
		if (fps <= 32)
			return 34;
		return fps <= 52 ? 31 : 16;
	}
	if (bt->width == 1280 && bt->height == 720)
		return fps <= 32 ? 62 : fps <= 52 ? 19 : 4;
	if (bt->width == 720 && bt->height == 480 && !bt->interlaced)
		return 2;
	if (bt->width == 720 && bt->height == 576 && !bt->interlaced)
		return 17;
	return 0;
}

static int it66121_init_locked(struct mz0380_dev *dev)
{
	u8 id[4];
	int ret = 0;
	int i;

	lockdep_assert_held(&mst3367_lock);
	if (dev->it66121_inited)
		return 0;

	for (i = 0; i < 4; i++)
		id[i] = tx_rd(dev, &ret, IT66121_REG_VENDOR_ID0 + i);
	if (ret)
		return ret;
	/* vendor 0x4954 ("IT"), device 0x612 */
	if (id[0] != 0x54 || id[1] != 0x49 || id[2] != 0x12 ||
	    (id[3] & 0x0f) != 0x06) {
		dev_info(&dev->pci->dev,
			 "HDMI OUT: no IT66121 at 0x%02x (id %*phN)\n",
			 IT66121_I2C_DEV, 4, id);
		return -ENODEV;
	}

	/* Wake RCLK/ACLK/TXCLK, bank 0 */
	tx_update(dev, &ret, IT66121_REG_CLK_BANK,
		  IT66121_CLK_PWROFF_RCLK | IT66121_CLK_PWROFF_ACLK |
		  IT66121_CLK_PWROFF_TXCLK | IT66121_CLK_BANK_MASK, 0);

	/* PLLs held in reset, soft resets pulsed */
	tx_update(dev, &ret, IT66121_REG_AFE_XP, IT66121_AFE_XP_RESETB, 0);
	tx_update(dev, &ret, IT66121_REG_AFE_IP, IT66121_AFE_IP_RESETB, 0);
	tx_wr(dev, &ret, IT66121_REG_SW_RST,
	      IT66121_SW_RST_REF | IT66121_SW_RST_AREF | IT66121_SW_RST_VID |
	      IT66121_SW_RST_AUD | IT66121_SW_RST_HDCP);
	if (ret)
		return ret;
	msleep(20);

	/* TX clock on, AFE and PLLs powered */
	tx_update(dev, &ret, IT66121_REG_INT_CTRL,
		  IT66121_INT_OPEN_DRAIN | IT66121_INT_TX_CLK_OFF,
		  IT66121_INT_OPEN_DRAIN);
	tx_update(dev, &ret, IT66121_REG_AFE_DRV,
		  IT66121_AFE_DRV_PWD | IT66121_AFE_DRV_RST, 0);
	tx_update(dev, &ret, IT66121_REG_AFE_XP,
		  IT66121_AFE_XP_PWDI | IT66121_AFE_XP_PWDPLL |
		  IT66121_AFE_XP_RESETB, IT66121_AFE_XP_RESETB);
	tx_update(dev, &ret, IT66121_REG_AFE_IP,
		  IT66121_AFE_IP_PWDPLL | IT66121_AFE_IP_RESETB,
		  IT66121_AFE_IP_RESETB);

	/* ITE init table tuning */
	tx_update(dev, &ret, 0xd1, 0x0e, 0x0c);
	tx_update(dev, &ret, 0x65, 0x03, 0x00);
	tx_wr(dev, &ret, IT66121_REG_TXFIFO_RST, IT66121_TXFIFO_NONSEQ_YUV422);
	tx_unlock(dev, &ret, true);
	tx_update(dev, &ret, 0x20, 0x80, 0x80);
	tx_update(dev, &ret, 0x37, 0x01, 0x00);
	tx_update(dev, &ret, 0x20, 0x80, 0x00);
	tx_unlock(dev, &ret, false);

	/* IRQs masked (status is polled), stale status cleared */
	for (i = 0; i < 3; i++)
		tx_wr(dev, &ret, IT66121_REG_INT_MASK1 + i, 0xff);
	tx_wr(dev, &ret, IT66121_REG_INT_CLR0, 0xff);
	tx_wr(dev, &ret, IT66121_REG_INT_CLR1, 0xff);
	tx_update(dev, &ret, IT66121_REG_SYS_STATUS, IT66121_SYS_INTACTDONE,
		  IT66121_SYS_INTACTDONE);
	tx_update(dev, &ret, IT66121_REG_SYS_STATUS, IT66121_SYS_INTACTDONE, 0);
	if (ret)
		return ret;
	msleep(20);

	dev->it66121_inited = true;
	dev_info(&dev->pci->dev, "HDMI OUT: IT66121 rev %u at 0x%02x\n",
		 id[3] >> 4, IT66121_I2C_DEV);
	return 0;
}

/*
 * shortcut: N and the channel status say 48 kHz whatever the source sends -
 * SET_AIC asks the card for 48 kHz, and the receiver's audio rate is not read.
 * A 44.1 or 32 kHz source is labelled 48 kHz to the sink; derive it from the
 * MST3367 if that ever matters.
 */
static void it66121_audio_locked(struct mz0380_dev *dev, int *ret, bool on)
{
	static const u8 chst[] = { 0x00, 0x00, 0x01, 0x02, 0, 0, 0, 0x02, 0xd2 };
	unsigned int i;

	tx_bank(dev, ret, 0);
	if (!on) {
		tx_wr(dev, ret, IT66121_REG_AUD_PKT_CTRL, 0x00);
		tx_update(dev, ret, IT66121_REG_AUD_CTRL0, 0x0f, 0x00);
		tx_update(dev, ret, IT66121_REG_SW_RST,
			  IT66121_SW_RST_AUD | IT66121_SW_RST_AREF,
			  IT66121_SW_RST_AUD | IT66121_SW_RST_AREF);
		return;
	}

	/* auto oversampling, 256 fs, auto IPCLK */
	tx_wr(dev, ret, IT66121_REG_CLK_CTRL0, 0x15);

	tx_bank(dev, ret, 1);
	/* N = 6144 (48 kHz), CTS measured by the chip */
	tx_wr(dev, ret, IT66121_B1_AUD_N0, 0x00);
	tx_wr(dev, ret, IT66121_B1_AUD_N0 + 1, 0x18);
	tx_wr(dev, ret, IT66121_B1_AUD_N0 + 2, 0x00);
	/* channel status 0x91..0x99: LPCM, 2 ch, 48 kHz, 16-bit */
	for (i = 0; i < ARRAY_SIZE(chst); i++)
		if (i < 4 || i > 6)
			tx_wr(dev, ret, IT66121_B1_CHST_MODE + i, chst[i]);
	/* Audio InfoFrame: 2 ch LPCM, everything "refer to stream header" */
	for (i = 0; i < 5; i++)
		tx_wr(dev, ret, IT66121_B1_AUD_DB1 + i, 0x00);
	tx_wr(dev, ret, IT66121_B1_AUD_CSUM, (u8)(0x100 - (0x84 + 0x01 + 0x0a)));

	tx_bank(dev, ret, 0);
	tx_unlock(dev, ret, true);
	tx_update(dev, ret, IT66121_REG_PKT_CTS_CTRL, BIT(1), 0);	/* auto CTS */
	tx_unlock(dev, ret, false);

	/* 16-bit I2S on input 0, FIFO map identity */
	tx_wr(dev, ret, IT66121_REG_AUD_CTRL0, 0x00);
	tx_wr(dev, ret, IT66121_REG_AUD_CTRL0 + 1, 0x01);
	tx_wr(dev, ret, IT66121_REG_AUD_CTRL0 + 2, 0xe4);
	for (i = 3; i < 6; i++)
		tx_wr(dev, ret, IT66121_REG_AUD_CTRL0 + i, 0x00);
	tx_update(dev, ret, IT66121_REG_SW_RST,
		  IT66121_SW_RST_AUD | IT66121_SW_RST_AREF, 0);
	tx_wr(dev, ret, IT66121_REG_AUD_CTRL0, 0x01);
	tx_wr(dev, ret, IT66121_REG_AUD_PKT_CTRL, 0x03);
}

static void it66121_avi_locked(struct mz0380_dev *dev, int *ret, u8 vic,
			       bool hd, u8 avi_y)
{
	u8 db[13] = { 0 };
	u8 sum = 0x82 + 0x02 + 0x0d;
	unsigned int i;

	db[0] = (avi_y << 5) | 0x10;		/* Y, active format present */
	/* colorimetry 709/601, picture 16:9/4:3, AFD "same as picture" */
	db[1] = (hd ? 0xa0 : 0x50) | 0x08;
	db[2] = 0x04;				/* limited range */
	db[3] = vic;
	for (i = 0; i < ARRAY_SIZE(db); i++)
		sum += db[i];

	tx_bank(dev, ret, 1);
	for (i = 0; i < 5; i++)
		tx_wr(dev, ret, IT66121_B1_AVI_DB1 + i, db[i]);
	tx_wr(dev, ret, IT66121_B1_AVI_CSUM, (u8)(0x100 - sum));
	for (i = 5; i < ARRAY_SIZE(db); i++)
		tx_wr(dev, ret, IT66121_B1_AVI_CSUM + 1 + (i - 5), db[i]);
	tx_bank(dev, ret, 0);
	tx_wr(dev, ret, IT66121_REG_AVI_PKT_CTRL, 0x03);
}

static int it66121_apply_locked(struct mz0380_dev *dev,
				const struct v4l2_dv_timings *t)
{
	bool hd = t->bt.height >= 720;
	bool high_clk = t->bt.pixelclock > IT66121_AFE_CLK_HIGH_HZ;
	u8 vic = it66121_vic(t);
	unsigned int i;
	u8 status;
	int ret;

	lockdep_assert_held(&mst3367_lock);
	ret = it66121_init_locked(dev);
	if (ret)
		return ret;
	if (dev->it66121_mode >= ARRAY_SIZE(it66121_out_modes))
		dev->it66121_mode = 0;

	tx_bank(dev, &ret, 0);
	/* TXCLK gated and everything in reset while the mode changes */
	tx_update(dev, &ret, IT66121_REG_CLK_BANK, IT66121_CLK_PWROFF_TXCLK,
		  IT66121_CLK_PWROFF_TXCLK);
	tx_wr(dev, &ret, IT66121_REG_PLL_CTRL, high_clk ? 0x30 : 0x00);
	tx_wr(dev, &ret, IT66121_REG_SW_RST,
	      IT66121_SW_RST_VID | IT66121_SW_RST_AUD | IT66121_SW_RST_AREF |
	      IT66121_SW_RST_HDCP);
	tx_wr(dev, &ret, IT66121_REG_HDMI_MODE, 0x01);
	tx_wr(dev, &ret, IT66121_REG_AV_MUTE, 0x01);
	tx_wr(dev, &ret, IT66121_REG_PKT_GEN_CTRL, 0x03);

	/* the board's bus: 16-bit non-sequential 4:2:2, inverted PCLK latch */
	tx_wr(dev, &ret, IT66121_REG_INPUT_MODE, IT66121_IN_YUV422);
	tx_wr(dev, &ret, IT66121_REG_TXFIFO_RST, IT66121_TXFIFO_NONSEQ_YUV422);
	tx_update(dev, &ret, IT66121_REG_CLK_CTRL1, 0xd8,
		  0x40 | IT66121_VDO_LATCH_EDGE);

	if (it66121_out_modes[dev->it66121_mode].yuv2rgb) {
		const u8 *csc = hd ? it66121_csc_709 : it66121_csc_601;

		for (i = 0; i < ARRAY_SIZE(it66121_csc_709); i++)
			tx_wr(dev, &ret, IT66121_REG_CSC_YOFF + i, csc[i]);
		tx_update(dev, &ret, 0x88, 0xf0, 0x00);
		/* with the 4:2:2 -> 4:4:4 up-filter */
		tx_wr(dev, &ret, IT66121_REG_CSC_CTRL,
		      IT66121_CSC_YUV2RGB | IT66121_CSC_EN_UDFILTER);
	} else {
		tx_wr(dev, &ret, IT66121_REG_CSC_CTRL, IT66121_CSC_BYPASS);
	}

	/* AFE for a pixel clock above or below 80 MHz */
	tx_wr(dev, &ret, IT66121_REG_AFE_DRV, IT66121_AFE_DRV_RST);
	tx_update(dev, &ret, IT66121_REG_AFE_XP,
		  IT66121_AFE_XP_GAINBIT | IT66121_AFE_XP_ENO,
		  high_clk ? IT66121_AFE_XP_GAINBIT : IT66121_AFE_XP_ENO);
	tx_update(dev, &ret, IT66121_REG_AFE_IP,
		  IT66121_AFE_IP_GAINBIT | IT66121_AFE_IP_ER0 |
		  IT66121_AFE_IP_EC1,
		  high_clk ? IT66121_AFE_IP_GAINBIT :
			     IT66121_AFE_IP_ER0 | IT66121_AFE_IP_EC1);
	tx_update(dev, &ret, IT66121_REG_AFE_XP_EC1, IT66121_AFE_XP_EC1_LOWCLK,
		  high_clk ? 0 : IT66121_AFE_XP_EC1_LOWCLK);

	/* video out of reset, TXCLK on, AFE fired */
	tx_update(dev, &ret, IT66121_REG_SW_RST,
		  IT66121_SW_RST_REF | IT66121_SW_RST_VID, 0);
	tx_update(dev, &ret, IT66121_REG_CLK_BANK, IT66121_CLK_PWROFF_TXCLK, 0);
	tx_wr(dev, &ret, IT66121_REG_AFE_DRV, 0x00);

	it66121_avi_locked(dev, &ret, vic, hd,
			   it66121_out_modes[dev->it66121_mode].avi_y);
	it66121_audio_locked(dev, &ret, !dev->it66121_audio_off);
	tx_wr(dev, &ret, IT66121_REG_AV_MUTE, 0x00);
	tx_wr(dev, &ret, IT66121_REG_PKT_GEN_CTRL, 0x03);
	if (ret)
		goto fail;

	msleep(20);
	status = tx_rd(dev, &ret, IT66121_REG_SYS_STATUS);
	if (ret)
		goto fail;
	dev->it66121_status = status;
	dev->it66121_vic = vic;
	dev->it66121_on = true;
	dev_info(&dev->pci->dev,
		 "HDMI OUT: on, %ux%u%c VIC %u, %s, audio %s (HPD %u RxSen %u VidStable %u)\n",
		 t->bt.width, t->bt.height, t->bt.interlaced ? 'i' : 'p', vic,
		 it66121_out_modes[dev->it66121_mode].name,
		 dev->it66121_audio_off ? "off" : "on",
		 !!(status & MZ0380_IT66121_SYS_HPD),
		 !!(status & MZ0380_IT66121_SYS_RXSEN),
		 !!(status & MZ0380_IT66121_SYS_VIDSTABLE));
	return 0;

fail:
	/* a half-programmed transmitter is not reported as on */
	dev->it66121_on = false;
	return ret;
}

static int it66121_off_locked(struct mz0380_dev *dev)
{
	int ret = 0;

	tx_bank(dev, &ret, 0);
	tx_wr(dev, &ret, IT66121_REG_AV_MUTE, 0x01);
	tx_wr(dev, &ret, IT66121_REG_AFE_DRV,
	      IT66121_AFE_DRV_PWD | IT66121_AFE_DRV_RST);
	dev->it66121_on = false;
	return ret;
}

static int it66121_status_locked(struct mz0380_dev *dev)
{
	static const u8 regs[] = {
		IT66121_REG_SYS_STATUS, IT66121_REG_CLK_BANK,
		IT66121_REG_SW_RST, 0x5e, 0x5f, IT66121_REG_AFE_DRV,
		IT66121_REG_AFE_XP, IT66121_REG_AFE_IP, IT66121_REG_INPUT_MODE,
		IT66121_REG_CSC_CTRL, IT66121_REG_HDMI_MODE,
		IT66121_REG_AV_MUTE, IT66121_REG_AUD_CTRL0,
	};
	u8 v[ARRAY_SIZE(regs)];
	unsigned int i;
	int ret;

	ret = it66121_init_locked(dev);
	tx_bank(dev, &ret, 0);
	for (i = 0; i < ARRAY_SIZE(regs); i++)
		v[i] = tx_rd(dev, &ret, regs[i]);
	if (ret)
		return ret;
	dev->it66121_status = v[0];
	dev_info(&dev->pci->dev,
		 "HDMI OUT: %s, HPD %u RxSen %u VidStable %u; regs 0e/0f/04/5e/5f/61/62/64/70/72/c0/c1/e0 = %*ph\n",
		 dev->it66121_on ? "on" : "off",
		 !!(v[0] & MZ0380_IT66121_SYS_HPD),
		 !!(v[0] & MZ0380_IT66121_SYS_RXSEN),
		 !!(v[0] & MZ0380_IT66121_SYS_VIDSTABLE),
		 (int)ARRAY_SIZE(v), v);
	return 0;
}

/*
 * Programming the transmitter is ~110 mailbox I2C transactions, so it runs
 * here rather than inside the receiver's commit, which the signal monitor
 * reaches while streaming (PR #31 review). Also the load and resume path:
 * with no committed mode yet it measures the source once, and a successful
 * commit queues this again.
 */
static void mz0380_it66121_work_fn(struct work_struct *work)
{
	struct mz0380_dev *dev = container_of(work, struct mz0380_dev,
					      it66121_work);
	struct v4l2_dv_timings t;
	int ret = -ENOLCK;

	if (dev->fw_state != MZ0380_FW_STATE_READY)
		return;

	/*
	 * dev->lock: the signal and stream state the ioctls also use. Not held
	 * over the transmitter programming below, which would stall DQBUF.
	 */
	mutex_lock(&dev->lock);
	if (!READ_ONCE(dev->mst_committed_valid)) {
		mz0380_query_signal(dev, &t);
		mutex_unlock(&dev->lock);
		return;
	}

	/*
	 * HDMI OUT shows the receiver's output, so it needs the CSC the stream
	 * start would pick. Same order as there: the output diag's BANK2 0x48
	 * read is the reliable one (M133). A running stream already has it.
	 */
	if (!READ_ONCE(dev->streaming)) {
		mz0380_mst3367_output_diag(dev, "HDMI OUT");
		mz0380_mst3367_apply_csc_mode(dev);
	}
	mutex_unlock(&dev->lock);

	mutex_lock(&mst3367_lock);
	if (dev->mst_committed_valid) {
		t = dev->mst_committed;
		ret = it66121_apply_locked(dev, &t);
	}
	mutex_unlock(&mst3367_lock);
	if (ret && ret != -ENOLCK)
		dev_warn(&dev->pci->dev,
			 "HDMI OUT: transmitter setup failed (%d); capture is unaffected\n",
			 ret);
}

/*
 * M264: with no capture running nothing polls the receiver, so a source
 * switched on after the module loaded never reached HDMI OUT. One lock-byte
 * read per interval; a new lock is measured, and its commit queues the setup.
 *
 * shortcut: a detached persistent encoder or a mode change that keeps the lock
 * is not watched; the next capture start picks those up.
 */
static void mz0380_it66121_poll_fn(struct work_struct *work)
{
	struct mz0380_dev *dev = container_of(to_delayed_work(work),
					      struct mz0380_dev, it66121_poll);
	struct v4l2_dv_timings t;
	bool locked;

	mutex_lock(&dev->lock);
	if (dev->fw_state == MZ0380_FW_STATE_READY && dev->mst3367_ready &&
	    !READ_ONCE(dev->streaming) && !READ_ONCE(dev->pipeline_running) &&
	    !mz0380_signal_idle_lock(dev, &locked) && locked &&
	    !dev->signal_locked)
		mz0380_query_signal(dev, &t);
	mutex_unlock(&dev->lock);

	queue_delayed_work(MZ0380_SYSTEM_WQ, &dev->it66121_poll,
			   msecs_to_jiffies(MZ0380_PASSTHROUGH_POLL_MS));
}

void mz0380_it66121_init(struct mz0380_dev *dev)
{
	INIT_WORK(&dev->it66121_work, mz0380_it66121_work_fn);
	INIT_DELAYED_WORK(&dev->it66121_poll, mz0380_it66121_poll_fn);
}

void mz0380_it66121_queue(struct mz0380_dev *dev)
{
	if (!mz0380_enable_passthrough)
		return;
	queue_work(MZ0380_SYSTEM_WQ, &dev->it66121_work);
	queue_delayed_work(MZ0380_SYSTEM_WQ, &dev->it66121_poll,
			   msecs_to_jiffies(MZ0380_PASSTHROUGH_POLL_MS));
}

/*
 * Unload, shutdown and suspend: stop the work for good (a commit cannot
 * queue it again until mz0380_it66121_resume()) and mute the output.
 */
void mz0380_it66121_stop(struct mz0380_dev *dev)
{
	disable_delayed_work_sync(&dev->it66121_poll);
	disable_work_sync(&dev->it66121_work);
	if (!dev->it66121_on || dev->fw_state != MZ0380_FW_STATE_READY)
		return;
	mutex_lock(&mst3367_lock);
	if (!it66121_off_locked(dev))
		dev_info(&dev->pci->dev, "HDMI OUT: muted, powered down\n");
	mutex_unlock(&mst3367_lock);
}

/* The card may have cold-booted: initialise the chip again from scratch. */
void mz0380_it66121_resume(struct mz0380_dev *dev)
{
	dev->it66121_inited = false;
	dev->it66121_on = false;
	enable_work(&dev->it66121_work);
	enable_delayed_work(&dev->it66121_poll);
}

/* /proc/mz0380-hdmi "tx ..." */
int mz0380_it66121_cmd(struct mz0380_dev *dev, const char *args)
{
	const struct v4l2_dv_timings *t;
	char buf[32];
	char *p = buf;
	char *sub, *val;
	int ret;

	if (!mz0380_enable_passthrough)
		return -EOPNOTSUPP;
	if (dev->fw_state != MZ0380_FW_STATE_READY)
		return -ENODEV;

	strscpy(buf, args ?: "", sizeof(buf));
	sub = strsep(&p, " \t");
	val = p ? strim(p) : "";

	mutex_lock(&mst3367_lock);
	t = dev->mst_committed_valid ? &dev->mst_committed :
	    dev->have_last_good ? &dev->last_good_timings :
	    &mz0380_default_timings;
	if (!*sub || !strcmp(sub, "status")) {
		ret = it66121_status_locked(dev);
	} else if (!strcmp(sub, "on")) {
		ret = it66121_apply_locked(dev, t);
	} else if (!strcmp(sub, "off")) {
		ret = it66121_init_locked(dev) ?: it66121_off_locked(dev);
	} else if (!strcmp(sub, "mode") && sysfs_streq(val, "rgb")) {
		dev->it66121_mode = 0;
		ret = it66121_apply_locked(dev, t);
	} else if (!strcmp(sub, "mode") && sysfs_streq(val, "yuv422")) {
		dev->it66121_mode = 1;
		ret = it66121_apply_locked(dev, t);
	} else if (!strcmp(sub, "audio") &&
		   (sysfs_streq(val, "on") || sysfs_streq(val, "off"))) {
		dev->it66121_audio_off = sysfs_streq(val, "off");
		ret = it66121_apply_locked(dev, t);
	} else {
		ret = -EINVAL;
	}
	mutex_unlock(&mst3367_lock);
	return ret;
}
