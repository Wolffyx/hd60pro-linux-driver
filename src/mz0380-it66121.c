// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * mz0380-it66121.c - ITE IT66121 HDMI transmitter (HDMI OUT passthrough)
 * support for the Elgato Game Capture HD60 Pro.
 *
 * On the HD60 Pro, the HDMI OUT port is driven by an IT66121 transmitter at
 * 8-bit I2C address 0x98 (7-bit 0x4c), sharing the card's mailbox I2C proxy
 * with the MST3367 receiver at 0x9c.  All writes go to volatile IT66121
 * registers; nothing is written to card flash or EEPROM.
 *
 * Verified PCB bus wiring between MST3367 and IT66121 on HD60 Pro:
 *   - 16-bit non-sequential YCbCr 4:2:2 (reg 0x70 = 0x40, reg 0x71 = 0x1c)
 *   - Separate HSYNC / VSYNC / DE (embedded sync does not lock VidStable)
 *   - Inverted pixel-clock latch edge (reg 0x59 = 0x48, VDO_LATCH_EDGE)
 *   - 48 kHz stereo 16-bit LPCM over I2S0 (N = 6144, auto-CTS)
 *
 * Every operation here is non-fatal to V4L2/ALSA capture, costs zero encoder
 * spawns, and is serialized under mst3367_lock so receiver and transmitter
 * mailbox I2C transactions never interleave.
 */

#include <linux/delay.h>
#include <linux/string.h>

#include "mz0380-mst3367-internal.h"

#define IT66121_I2C_DEV			0x98

/* Common registers (accessible in any bank) */
#define IT66121_REG_VENDOR_ID0		0x00
#define IT66121_REG_VENDOR_ID1		0x01
#define IT66121_REG_DEVICE_ID0		0x02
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
#define IT66121_REG_INT_MASK2		0x0a
#define IT66121_REG_INT_MASK3		0x0b
#define IT66121_REG_INT_CLR0		0x0c
#define IT66121_REG_INT_CLR1		0x0d

#define IT66121_REG_SYS_STATUS		0x0e
#define IT66121_SYS_HPDETECT		MZ0380_IT66121_SYS_HPD
#define IT66121_SYS_RXSENDETECT		MZ0380_IT66121_SYS_RXSEN
#define IT66121_SYS_VID_STABLE		MZ0380_IT66121_SYS_VIDSTABLE
#define IT66121_SYS_AUD_CTS_CLR		BIT(1)
#define IT66121_SYS_INTACTDONE		BIT(0)

#define IT66121_REG_CLK_BANK		0x0f
#define IT66121_CLK_PWROFF_RCLK		BIT(6)
#define IT66121_CLK_PWROFF_ACLK		BIT(5)
#define IT66121_CLK_PWROFF_TXCLK	BIT(4)
#define IT66121_CLK_PWROFF_CRCLK	BIT(3)
#define IT66121_CLK_BANK_MASK		0x03

/* Bank 0 registers */
#define IT66121_REG_CLK_CTRL0		0x58
#define IT66121_REG_CLK_CTRL1		0x59
#define IT66121_VDO_LATCH_EDGE		BIT(3)
#define IT66121_REG_CLK_STATUS1		0x5e
#define IT66121_REG_CLK_STATUS2		0x5f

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
#define IT66121_IN_YUV422		(1 << 6)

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
#define IT66121_REG_AUD_CTRL1		0xe1
#define IT66121_REG_AUD_FIFOMAP		0xe2
#define IT66121_REG_AUD_CTRL3		0xe3
#define IT66121_REG_AUD_SRCVALID	0xe4
#define IT66121_REG_AUD_HDAUDIO		0xe5

/* Bank 1 registers */
#define IT66121_B1_AUD_CTS0		0x30
#define IT66121_B1_AUD_N0		0x33
#define IT66121_B1_AVI_DB1		0x58
#define IT66121_B1_AVI_CSUM		0x5d
#define IT66121_B1_AUD_DB1		0x68
#define IT66121_B1_AUD_CSUM		0x6d
#define IT66121_B1_CHST_MODE		0x91
#define IT66121_B1_CHST_CAT		0x92
#define IT66121_B1_CHST_SRCNUM		0x93
#define IT66121_B1_CHST_CHTNUM		0x94
#define IT66121_B1_CHST_CA_FS		0x98
#define IT66121_B1_CHST_OFS_WL		0x99

#define IT66121_AFE_CLK_HIGH_HZ		80000000ULL

enum it66121_audio_mode {
	IT66121_AUD_OFF = 0,
	IT66121_AUD_I2S = 1,
	IT66121_AUD_SPDIF = 2,
};

struct it66121_out_mode {
	const char *name;
	bool csc_yuv2rgb;
	u8 out_color;		/* AVI DB1 color bits: 0=RGB, 1=YUV422 */
};

/*
 * Output color modes on the HD60 Pro's 16-bit non-sequential YUV422 bus.
 * Live-switchable via `echo 'tx mode <rgb|yuv422>' > /proc/mz0380-hdmi`
 * (or `tx preset <0|1>`) at zero encoder spawns.
 */
static const struct it66121_out_mode it66121_out_modes[] = {
	{ "rgb",    true,  0 },
	{ "yuv422", false, 1 },
};

/*
 * YUV->RGB 21-byte CSC tables (regs 0x73..0x87: YOFF, COFF=0x80 for unsigned
 * 128-centered chroma, RGBOFF, and 9x2 little-endian coefficients).
 */
static const u8 it66121_csc_yuv2rgb_709_limited[21] = {
	0x00, 0x80, 0x00,
	0x00, 0x08, 0x53, 0x3c, 0x89, 0x3e,
	0x00, 0x08, 0x51, 0x0c, 0x00, 0x00,
	0x00, 0x08, 0x00, 0x00, 0x87, 0x0e,
};

static const u8 it66121_csc_yuv2rgb_601_limited[21] = {
	0x00, 0x80, 0x00,
	0x00, 0x08, 0x6b, 0x3a, 0x50, 0x3d,
	0x00, 0x08, 0xf5, 0x0a, 0x02, 0x00,
	0x00, 0x08, 0xfd, 0x3f, 0xda, 0x0d,
};

/* --- low-level I2C helpers (caller holds mst3367_lock) ------------------- */

static int tx_wr(struct mz0380_dev *dev, u8 reg, u8 val)
{
	return mz0380_periph_write(dev, IT66121_I2C_DEV, reg, val);
}

static int tx_rd(struct mz0380_dev *dev, u8 reg, u8 *val)
{
	u32 v = 0;
	int ret = mz0380_periph_read(dev, IT66121_I2C_DEV, reg, &v);

	if (ret)
		return ret;
	*val = v & 0xff;
	return 0;
}

static int tx_update(struct mz0380_dev *dev, u8 reg, u8 mask, u8 val)
{
	u8 cur = 0;
	int ret;

	ret = tx_rd(dev, reg, &cur);
	if (ret)
		return ret;
	return tx_wr(dev, reg, (cur & ~mask) | (val & mask));
}

static int tx_bank(struct mz0380_dev *dev, u8 bank)
{
	return tx_update(dev, IT66121_REG_CLK_BANK,
			 IT66121_CLK_BANK_MASK, bank & 1);
}

static u8 it66121_timings_to_vic(const struct v4l2_dv_timings *timings)
{
	const struct v4l2_bt_timings *bt = &timings->bt;
	u64 total = (u64)V4L2_DV_BT_FRAME_WIDTH(bt) *
		    V4L2_DV_BT_FRAME_HEIGHT(bt);
	u32 fps = total && bt->pixelclock ?
		  div_u64(bt->pixelclock + total / 2, total) : 0;

	if (bt->width == 1920 && bt->height == 1080) {
		if (bt->interlaced)
			return fps <= 52 ? 20 : 5;
		if (fps <= 24)
			return 32;
		if (fps <= 26)
			return 33;
		if (fps <= 32)
			return 34;
		if (fps <= 52)
			return 31;
		return 16;
	}
	if (bt->width == 1280 && bt->height == 720)
		return fps <= 52 ? 19 : 4;
	if (bt->width == 720 && bt->height == 480)
		return 2;
	return 16;
}

static int it66121_probe_and_init_locked(struct mz0380_dev *dev)
{
	u8 id[4] = { 0 };
	u16 vid, pid;
	int ret;

	lockdep_assert_held(&mst3367_lock);

	if (dev->it66121_inited)
		return 0;

	ret = tx_rd(dev, IT66121_REG_VENDOR_ID0, &id[0]);
	if (!ret)
		ret = tx_rd(dev, IT66121_REG_VENDOR_ID1, &id[1]);
	if (!ret)
		ret = tx_rd(dev, IT66121_REG_DEVICE_ID0, &id[2]);
	if (!ret)
		ret = tx_rd(dev, IT66121_REG_DEVICE_ID1, &id[3]);
	if (ret)
		return ret;

	vid = ((u16)id[1] << 8) | id[0];
	pid = (((u16)(id[3] & 0x0f)) << 8) | id[2];
	if (vid != 0x4954 || pid != 0x0612) {
		dev_info(&dev->pci->dev,
			 "IT66121 not detected at 0x%02x (vid=%04x pid=%04x)\n",
			 IT66121_I2C_DEV, vid, pid);
		return -ENODEV;
	}

	/* Wake RCLK/ACLK/TXCLK and select bank 0 */
	ret = tx_update(dev, IT66121_REG_CLK_BANK,
			IT66121_CLK_PWROFF_RCLK | IT66121_CLK_PWROFF_ACLK |
			IT66121_CLK_PWROFF_TXCLK | IT66121_CLK_BANK_MASK, 0);
	if (ret)
		return ret;

	/* Hold TX/IP PLLs in reset, pulse soft resets */
	tx_update(dev, IT66121_REG_AFE_XP, IT66121_AFE_XP_RESETB, 0);
	tx_update(dev, IT66121_REG_AFE_IP, IT66121_AFE_IP_RESETB, 0);
	tx_wr(dev, IT66121_REG_SW_RST,
	      IT66121_SW_RST_REF | IT66121_SW_RST_AREF |
	      IT66121_SW_RST_VID | IT66121_SW_RST_AUD | IT66121_SW_RST_HDCP);
	msleep(20);

	/* Enable TX clock and power up AFE/PLL */
	tx_update(dev, IT66121_REG_INT_CTRL,
		  IT66121_INT_OPEN_DRAIN | IT66121_INT_TX_CLK_OFF,
		  IT66121_INT_OPEN_DRAIN);
	tx_update(dev, IT66121_REG_AFE_DRV,
		  IT66121_AFE_DRV_PWD | IT66121_AFE_DRV_RST, 0);
	tx_update(dev, IT66121_REG_AFE_XP,
		  IT66121_AFE_XP_PWDI | IT66121_AFE_XP_PWDPLL |
		  IT66121_AFE_XP_RESETB,
		  IT66121_AFE_XP_RESETB);
	tx_update(dev, IT66121_REG_AFE_IP,
		  IT66121_AFE_IP_PWDPLL | IT66121_AFE_IP_RESETB,
		  IT66121_AFE_IP_RESETB);

	/* Standard ITE init tuning */
	tx_update(dev, 0xd1, 0x0e, 0x0c);
	tx_update(dev, 0x65, 0x03, 0x00);
	tx_wr(dev, IT66121_REG_TXFIFO_RST, IT66121_TXFIFO_NONSEQ_YUV422);

	/* Unlock/lock sequence from ITE init table */
	tx_wr(dev, 0xf8, 0xc3);
	tx_wr(dev, 0xf8, 0xa5);
	tx_update(dev, 0x20, 0x80, 0x80);
	tx_update(dev, 0x37, 0x01, 0x00);
	tx_update(dev, 0x20, 0x80, 0x00);
	tx_wr(dev, 0xf8, 0xff);

	/* Mask IRQs (polled via /proc only) and clear stale status */
	tx_wr(dev, IT66121_REG_INT_MASK1, 0xff);
	tx_wr(dev, IT66121_REG_INT_MASK2, 0xff);
	tx_wr(dev, IT66121_REG_INT_MASK3, 0xff);
	tx_wr(dev, IT66121_REG_INT_CLR0, 0xff);
	tx_wr(dev, IT66121_REG_INT_CLR1, 0xff);
	tx_update(dev, IT66121_REG_SYS_STATUS, IT66121_SYS_INTACTDONE,
		  IT66121_SYS_INTACTDONE);
	tx_update(dev, IT66121_REG_SYS_STATUS, IT66121_SYS_INTACTDONE, 0);

	msleep(20);
	dev->it66121_present = true;
	dev->it66121_inited = true;
	dev->it66121_rev = id[3] >> 4;
	if (dev->it66121_audio_mode == 0)
		dev->it66121_audio_mode = IT66121_AUD_I2S;

	dev_info(&dev->pci->dev,
		 "IT66121 HDMI TX rev %u probed at 0x%02x (HDMI OUT passthrough)\n",
		 dev->it66121_rev, IT66121_I2C_DEV);
	return 0;
}

static void it66121_config_audio_locked(struct mz0380_dev *dev, u8 mode)
{
	u8 aud_ctrl0;
	u8 sum;

	tx_bank(dev, 0);
	if (mode == IT66121_AUD_OFF) {
		tx_wr(dev, IT66121_REG_AUD_PKT_CTRL, 0x00);
		tx_update(dev, IT66121_REG_AUD_CTRL0, 0x0f, 0x00);
		tx_update(dev, IT66121_REG_SW_RST,
			  IT66121_SW_RST_AUD | IT66121_SW_RST_AREF,
			  IT66121_SW_RST_AUD | IT66121_SW_RST_AREF);
		return;
	}

	/* Auto oversampling + 256fs + auto IPCLK */
	tx_wr(dev, IT66121_REG_CLK_CTRL0, 0x15);

	/* 48 kHz -> N = 6144 (0x001800), auto CTS */
	tx_bank(dev, 1);
	tx_wr(dev, IT66121_B1_AUD_N0, 0x00);
	tx_wr(dev, IT66121_B1_AUD_N0 + 1, 0x18);
	tx_wr(dev, IT66121_B1_AUD_N0 + 2, 0x00);

	/* Channel status: 2ch 48 kHz 16-bit LPCM */
	tx_wr(dev, IT66121_B1_CHST_MODE, 0x00);
	tx_wr(dev, IT66121_B1_CHST_CAT, 0x00);
	tx_wr(dev, IT66121_B1_CHST_SRCNUM, 0x01);
	tx_wr(dev, IT66121_B1_CHST_CHTNUM, 0x02);
	tx_wr(dev, IT66121_B1_CHST_CA_FS, 0x02);	/* 48 kHz */
	tx_wr(dev, IT66121_B1_CHST_OFS_WL, 0xd2);	/* ~0x2<<4 | 16-bit */

	/* Audio InfoFrame: 2ch LPCM (DB1..DB5 = 0) */
	tx_wr(dev, IT66121_B1_AUD_DB1 + 0, 0x00);
	tx_wr(dev, IT66121_B1_AUD_DB1 + 1, 0x00);
	tx_wr(dev, IT66121_B1_AUD_DB1 + 2, 0x00);
	tx_wr(dev, IT66121_B1_AUD_DB1 + 3, 0x00);
	tx_wr(dev, IT66121_B1_AUD_DB1 + 4, 0x00);
	sum = (u8)(0x100 - (0x84 + 0x01 + 0x0a));
	tx_wr(dev, IT66121_B1_AUD_CSUM, sum);

	tx_bank(dev, 0);
	/* Auto-CTS mode */
	tx_wr(dev, 0xf8, 0xc3);
	tx_wr(dev, 0xf8, 0xa5);
	tx_update(dev, IT66121_REG_PKT_CTS_CTRL, BIT(1), 0);
	tx_wr(dev, 0xf8, 0xff);

	/* 16-bit LPCM, I2S0 or SPDIF */
	aud_ctrl0 = (mode == IT66121_AUD_SPDIF) ? 0x11 : 0x01;
	tx_wr(dev, IT66121_REG_AUD_CTRL0, aud_ctrl0 & 0xf0);
	tx_wr(dev, IT66121_REG_AUD_CTRL1, 0x01);
	tx_wr(dev, IT66121_REG_AUD_FIFOMAP, 0xe4);
	tx_wr(dev, IT66121_REG_AUD_CTRL3, 0x00);
	tx_wr(dev, IT66121_REG_AUD_SRCVALID, 0x00);
	tx_wr(dev, IT66121_REG_AUD_HDAUDIO, 0x00);

	/* Release audio soft reset and enable channel 0 */
	tx_update(dev, IT66121_REG_SW_RST,
		  IT66121_SW_RST_AUD | IT66121_SW_RST_AREF, 0);
	tx_wr(dev, IT66121_REG_AUD_CTRL0, aud_ctrl0);
	tx_wr(dev, IT66121_REG_AUD_PKT_CTRL, 0x03);
}

static void it66121_config_avi_locked(struct mz0380_dev *dev, u8 vic,
				      bool is_hd, u8 out_color)
{
	u8 db[13] = { 0 };
	u8 sum = 0;
	unsigned int i;

	/* DB1: Y1:Y0 (0=RGB, 1=YUV422), A0=1 (active format valid), S=0 */
	db[0] = ((out_color & 0x03) << 5) | 0x10;
	/* DB2: C1:C0 (1=BT.601, 2=BT.709), M1:M0 (2=16:9, 1=4:3), R=8 (same) */
	db[1] = (is_hd ? (2 << 6) : (1 << 6)) | (is_hd ? (2 << 4) : (1 << 4)) | 0x08;
	/* DB3: limited range */
	db[2] = 0x04;
	/* DB4: CEA VIC */
	db[3] = vic;

	sum = 0x82 + 0x02 + 0x0d;
	for (i = 0; i < ARRAY_SIZE(db); i++)
		sum += db[i];
	sum = (u8)(0x100 - sum);

	tx_bank(dev, 1);
	for (i = 0; i < 5; i++)
		tx_wr(dev, IT66121_B1_AVI_DB1 + i, db[i]);
	tx_wr(dev, IT66121_B1_AVI_CSUM, sum);
	for (i = 5; i < ARRAY_SIZE(db); i++)
		tx_wr(dev, IT66121_B1_AVI_CSUM + 1 + (i - 5), db[i]);

	tx_bank(dev, 0);
	tx_wr(dev, IT66121_REG_AVI_PKT_CTRL, 0x03);
}

static int it66121_apply_mode_locked(struct mz0380_dev *dev,
				     const struct v4l2_dv_timings *timings)
{
	const struct it66121_out_mode *m;
	const u8 *csc_tbl;
	bool high_clk;
	bool is_hd;
	u8 vic, status = 0;
	unsigned int i;
	int ret;

	lockdep_assert_held(&mst3367_lock);

	ret = it66121_probe_and_init_locked(dev);
	if (ret)
		return ret;

	if (dev->it66121_preset >= ARRAY_SIZE(it66121_out_modes))
		dev->it66121_preset = 0;
	m = &it66121_out_modes[dev->it66121_preset];

	vic = it66121_timings_to_vic(timings);
	is_hd = timings->bt.height >= 720;
	high_clk = timings->bt.pixelclock > IT66121_AFE_CLK_HIGH_HZ;

	tx_bank(dev, 0);
	/* Gate TXCLK during mode reconfiguration */
	tx_update(dev, IT66121_REG_CLK_BANK, IT66121_CLK_PWROFF_TXCLK,
		  IT66121_CLK_PWROFF_TXCLK);
	tx_wr(dev, IT66121_REG_PLL_CTRL, high_clk ? 0x30 : 0x00);
	tx_wr(dev, IT66121_REG_SW_RST,
	      IT66121_SW_RST_VID | IT66121_SW_RST_AUD |
	      IT66121_SW_RST_AREF | IT66121_SW_RST_HDCP);

	/* Mute while switching */
	tx_wr(dev, IT66121_REG_HDMI_MODE, 0x01);
	tx_wr(dev, IT66121_REG_AV_MUTE, 0x01);
	tx_wr(dev, IT66121_REG_PKT_GEN_CTRL, 0x03);

	/* 16-bit non-sequential YUV422, separate sync, inverted PCLK latch */
	tx_wr(dev, IT66121_REG_INPUT_MODE, IT66121_IN_YUV422);
	tx_wr(dev, IT66121_REG_TXFIFO_RST, IT66121_TXFIFO_NONSEQ_YUV422);
	tx_update(dev, IT66121_REG_CLK_CTRL1, 0xd8,
		  0x40 | IT66121_VDO_LATCH_EDGE);

	/* CSC: YUV422 -> RGB (with 4:2:2->4:4:4 up-filter) or bypass */
	if (m->csc_yuv2rgb) {
		csc_tbl = is_hd ? it66121_csc_yuv2rgb_709_limited
				: it66121_csc_yuv2rgb_601_limited;
		for (i = 0; i < 21; i++)
			tx_wr(dev, IT66121_REG_CSC_YOFF + i, csc_tbl[i]);
		tx_update(dev, 0x88, 0xf0, 0x00);
		tx_wr(dev, IT66121_REG_CSC_CTRL,
		      IT66121_CSC_YUV2RGB | IT66121_CSC_EN_UDFILTER);
	} else {
		tx_wr(dev, IT66121_REG_CSC_CTRL, IT66121_CSC_BYPASS);
	}

	/* Configure AFE for high (>80 MHz) or low pixel clock */
	tx_wr(dev, IT66121_REG_AFE_DRV, IT66121_AFE_DRV_RST);
	if (high_clk) {
		tx_update(dev, IT66121_REG_AFE_XP,
			  IT66121_AFE_XP_GAINBIT | IT66121_AFE_XP_ENO,
			  IT66121_AFE_XP_GAINBIT);
		tx_update(dev, IT66121_REG_AFE_IP,
			  IT66121_AFE_IP_GAINBIT | IT66121_AFE_IP_ER0 |
			  IT66121_AFE_IP_EC1,
			  IT66121_AFE_IP_GAINBIT);
		tx_update(dev, IT66121_REG_AFE_XP_EC1,
			  IT66121_AFE_XP_EC1_LOWCLK, 0);
	} else {
		tx_update(dev, IT66121_REG_AFE_XP,
			  IT66121_AFE_XP_GAINBIT | IT66121_AFE_XP_ENO,
			  IT66121_AFE_XP_ENO);
		tx_update(dev, IT66121_REG_AFE_IP,
			  IT66121_AFE_IP_GAINBIT | IT66121_AFE_IP_ER0 |
			  IT66121_AFE_IP_EC1,
			  IT66121_AFE_IP_ER0 | IT66121_AFE_IP_EC1);
		tx_update(dev, IT66121_REG_AFE_XP_EC1,
			  IT66121_AFE_XP_EC1_LOWCLK,
			  IT66121_AFE_XP_EC1_LOWCLK);
	}

	/* Release video reset, ungate TXCLK, and fire AFE */
	tx_update(dev, IT66121_REG_SW_RST,
		  IT66121_SW_RST_REF | IT66121_SW_RST_VID, 0);
	tx_update(dev, IT66121_REG_CLK_BANK, IT66121_CLK_PWROFF_TXCLK, 0);
	tx_wr(dev, IT66121_REG_AFE_DRV, 0x00);

	/* AVI InfoFrame + Audio + unmute */
	it66121_config_avi_locked(dev, vic, is_hd, m->out_color);
	it66121_config_audio_locked(dev, dev->it66121_audio_mode);
	tx_wr(dev, IT66121_REG_AV_MUTE, 0x00);
	tx_wr(dev, IT66121_REG_PKT_GEN_CTRL, 0x03);

	msleep(20);
	tx_rd(dev, IT66121_REG_SYS_STATUS, &status);
	dev->it66121_last_status = status;
	dev->it66121_enabled = true;
	dev->it66121_vic = vic;
	dev->it66121_timings = *timings;
	dev->it66121_timings_valid = true;

	dev_info(&dev->pci->dev,
		 "IT66121 TX on: VIC=%u mode=%s audio=%u sys=0x%02x (HPD=%u RxSen=%u VidStable=%u)\n",
		 vic, m->name, dev->it66121_audio_mode, status,
		 !!(status & IT66121_SYS_HPDETECT),
		 !!(status & IT66121_SYS_RXSENDETECT),
		 !!(status & IT66121_SYS_VID_STABLE));
	return 0;
}

static void it66121_power_off_locked(struct mz0380_dev *dev)
{
	tx_bank(dev, 0);
	tx_wr(dev, IT66121_REG_AV_MUTE, 0x01);
	tx_wr(dev, IT66121_REG_AFE_DRV,
	      IT66121_AFE_DRV_PWD | IT66121_AFE_DRV_RST);
	dev->it66121_enabled = false;
	dev_info(&dev->pci->dev, "IT66121 HDMI TX muted/powered down\n");
}

static int it66121_log_status_locked(struct mz0380_dev *dev)
{
	u8 sys = 0, clk1 = 0, clk2 = 0, in_mode = 0, csc = 0;
	u8 afe_drv = 0, afe_xp = 0, afe_ip = 0, hdmi_mode = 0, mute = 0;
	u8 bank = 0, swrst = 0, aud0 = 0;
	int ret;

	ret = it66121_probe_and_init_locked(dev);
	if (ret)
		return ret;

	tx_bank(dev, 0);
	tx_rd(dev, IT66121_REG_SYS_STATUS, &sys);
	tx_rd(dev, IT66121_REG_CLK_BANK, &bank);
	tx_rd(dev, IT66121_REG_SW_RST, &swrst);
	tx_rd(dev, IT66121_REG_CLK_STATUS1, &clk1);
	tx_rd(dev, IT66121_REG_CLK_STATUS2, &clk2);
	tx_rd(dev, IT66121_REG_AFE_DRV, &afe_drv);
	tx_rd(dev, IT66121_REG_AFE_XP, &afe_xp);
	tx_rd(dev, IT66121_REG_AFE_IP, &afe_ip);
	tx_rd(dev, IT66121_REG_INPUT_MODE, &in_mode);
	tx_rd(dev, IT66121_REG_CSC_CTRL, &csc);
	tx_rd(dev, IT66121_REG_HDMI_MODE, &hdmi_mode);
	tx_rd(dev, IT66121_REG_AV_MUTE, &mute);
	tx_rd(dev, IT66121_REG_AUD_CTRL0, &aud0);

	dev->it66121_last_status = sys;
	dev_info(&dev->pci->dev,
		 "IT66121 status: sys=0x%02x (HPD=%u RxSen=%u VidStable=%u) bank=0x%02x swrst=0x%02x clk=%02x/%02x afe=%02x/%02x/%02x in=0x%02x csc=0x%02x hdmi=0x%02x mute=0x%02x aud0=0x%02x mode=%s\n",
		 sys,
		 !!(sys & IT66121_SYS_HPDETECT),
		 !!(sys & IT66121_SYS_RXSENDETECT),
		 !!(sys & IT66121_SYS_VID_STABLE),
		 bank, swrst, clk1, clk2, afe_drv, afe_xp, afe_ip,
		 in_mode, csc, hdmi_mode, mute, aud0,
		 mz0380_it66121_preset_name(dev->it66121_preset));
	return 0;
}

/* Called from mst3367_commit_digital_output() with mst3367_lock held. */
void mz0380_it66121_commit_mode_locked(struct mz0380_dev *dev,
				       const struct v4l2_dv_timings *timings)
{
	int ret;

	if (!mz0380_enable_passthrough)
		return;
	if (dev->fw_state != MZ0380_FW_STATE_READY)
		return;

	ret = it66121_apply_mode_locked(dev, timings);
	if (ret)
		dev_warn(&dev->pci->dev,
			 "IT66121 passthrough commit failed (%d) - capture unaffected\n",
			 ret);
}

/* Mute and power down TMDS output cleanly on unload, shutdown, or suspend. */
void mz0380_it66121_shutdown(struct mz0380_dev *dev)
{
	if (!dev->it66121_inited || !dev->it66121_enabled)
		return;
	if (dev->fw_state != MZ0380_FW_STATE_READY)
		return;

	mutex_lock(&mst3367_lock);
	if (dev->it66121_inited && dev->it66121_enabled)
		it66121_power_off_locked(dev);
	mutex_unlock(&mst3367_lock);
}

/* Clear cached init state across system suspend/resume so chip re-inits. */
void mz0380_it66121_suspend_reset(struct mz0380_dev *dev)
{
	dev->it66121_inited = false;
	dev->it66121_enabled = false;
	dev->it66121_timings_valid = false;
}

/* Called from /proc/mz0380-hdmi "tx <subcmd>". */
int mz0380_it66121_cmd(struct mz0380_dev *dev, const char *args)
{
	const struct v4l2_dv_timings *t;
	char buf[48];
	char *p, *sub, *val;
	unsigned int num;
	int ret = 0;

	if (dev->fw_state != MZ0380_FW_STATE_READY)
		return -ENODEV;

	strscpy(buf, args, sizeof(buf));
	p = strim(buf);
	sub = strsep(&p, " \t");
	val = p ? skip_spaces(p) : "";

	t = dev->mst_committed_valid ? &dev->mst_committed :
	    (dev->have_last_good ? &dev->last_good_timings :
	     &mz0380_default_timings);

	mutex_lock(&mst3367_lock);
	if (!sub || !*sub || !strcmp(sub, "status")) {
		ret = it66121_log_status_locked(dev);
	} else if (!strcmp(sub, "on")) {
		ret = it66121_apply_mode_locked(dev, t);
	} else if (!strcmp(sub, "off")) {
		ret = it66121_probe_and_init_locked(dev);
		if (!ret)
			it66121_power_off_locked(dev);
	} else if (!strcmp(sub, "mode")) {
		if (!strcmp(val, "rgb")) {
			dev->it66121_preset = 0;
			ret = it66121_apply_mode_locked(dev, t);
		} else if (!strcmp(val, "yuv422")) {
			dev->it66121_preset = 1;
			ret = it66121_apply_mode_locked(dev, t);
		} else {
			ret = -EINVAL;
		}
	} else if (!strcmp(sub, "preset")) {
		if (!*val || kstrtouint(val, 10, &num) ||
		    num >= ARRAY_SIZE(it66121_out_modes)) {
			ret = -EINVAL;
		} else {
			dev->it66121_preset = num;
			ret = it66121_apply_mode_locked(dev, t);
		}
	} else if (!strcmp(sub, "audio")) {
		if (!strcmp(val, "off"))
			dev->it66121_audio_mode = IT66121_AUD_OFF;
		else if (!strcmp(val, "i2s"))
			dev->it66121_audio_mode = IT66121_AUD_I2S;
		else if (!strcmp(val, "spdif"))
			dev->it66121_audio_mode = IT66121_AUD_SPDIF;
		else
			ret = -EINVAL;
		if (!ret) {
			ret = it66121_probe_and_init_locked(dev);
			if (!ret) {
				it66121_config_audio_locked(dev,
					dev->it66121_audio_mode);
				dev_info(&dev->pci->dev,
					 "IT66121 TX audio set to %s\n", val);
			}
		}
	} else if (!strcmp(sub, "wr")) {
		unsigned int reg, rval;

		if (!mz0380_passthrough_debug) {
			dev_warn(&dev->pci->dev,
				 "IT66121 raw register writes disabled (set passthrough_debug=1 to enable)\n");
			ret = -EPERM;
		} else if (sscanf(val, "%x %x", &reg, &rval) != 2 ||
			   reg > 0xff || rval > 0xff) {
			ret = -EINVAL;
		} else {
			ret = it66121_probe_and_init_locked(dev);
			if (!ret) {
				tx_bank(dev, 0);
				ret = tx_wr(dev, reg, rval);
				dev_info(&dev->pci->dev,
					 "IT66121 wr 0x%02x = 0x%02x (ret=%d)\n",
					 reg, rval, ret);
			}
		}
	} else {
		ret = -EINVAL;
	}
	mutex_unlock(&mst3367_lock);
	return ret;
}

const char *mz0380_it66121_preset_name(unsigned int preset)
{
	if (preset >= ARRAY_SIZE(it66121_out_modes))
		return "unknown";
	return it66121_out_modes[preset].name;
}
