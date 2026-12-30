// SPDX-License-Identifier: GPL-2.0-only
/*
 * RME Babyface Pro / Pro FS - proprietary-mode USB audio driver
 *
 * ALSA control surface: the hardware mixer (output masters and mutes,
 * the crosspoint matrix, preamps, routing flags, varispeed pitch),
 * the front-panel poll and controls, and the hardware DSP EQ
 * (3-band + low cut).
 *
 * See babyfacepro.h for the shared device state and register map,
 * and babyfacepro.c for the core driver (protocol, PCM streaming,
 * state persistence, card lifecycle).
 */
#include <linux/bitops.h>
#include <linux/log2.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/usb.h>
#include <linux/workqueue.h>
#include <sound/control.h>
#include <sound/tlv.h>
#include <sound/core.h>
#include <sound/initval.h>
#include <sound/pcm.h>

#include "babyfacepro.h"

/*
 * The two high bits of wIndex in a 0x12 write are the two lowest bits of
 * an 18-bit gain, wValue holding the rest (gain >> 2), as
 * snd_bbfpro_vol_update() splits it for this unit in class-compliant mode.
 * Every write here carries a 16-bit level and leaves them at 0.
 */

static const struct bf_source bf_sources[14] = {
	{ "AN1",     0,  0 },
	{ "AN2",     1,  1 },
	{ "AN3",     2,  2 },
	{ "AN4",     3,  3 },
	{ "AS1/2",   4,  5 },
	{ "ADAT3/4", 6,  7 },
	{ "ADAT5/6", 8,  9 },
	{ "ADAT7/8", 10, 11 },
	{ "PB1",    12, 13 },
	{ "PB2",    14, 15 },
	{ "PB3",    16, 17 },
	{ "PB4",    18, 19 },
	{ "PB5",    20, 21 },
	{ "PB6",    22, 23 },
};

/* The crosspoint blocks are in the canonical output order (AN1/2, PH3/4,
 * AS1/2, ...), one per output pair at 0x34 * pair, see BF_REG_XPOINT_BASE_L.
 * They used to be read as starting at 0x34, with the first two swapped,
 * which put every pair from AS1/2 on the wrong output (see that comment).
 */

/* Master-register output order - the master map lists AN1/2 first
 * (0x03E0) and the Phones master SECOND (0x03E2, HARDWARE-VERIFIED
 * 2026-08-24).  Control index -> canonical output (AN1/2=0, PH3/4=1, ...)
 * = the master register position directly: the names 'AN1/2 Playback
 * Volume' etc. must match the register they write (corrected 2026-08-26
 * - a {1,0,...} swap made 'AN1/2' drive the Phones and 'PH3/4' drive
 * the AN1/2 analog out).
 */
static const u8 bf_master_out[6] = { 0, 1, 2, 3, 4, 5 };

/* dBx2 -> 16-bit master (0x2000*2^(half_db/12), rounded), from the
 * 12th-root table 2^(n/12).
 */
static const u16 bf_twelfth[12] = {
	0x1000, 0x10f4, 0x11f6, 0x1307, 0x1429, 0x155c,
	0x16a1, 0x17f9, 0x1966, 0x1ae9, 0x1c82, 0x1e34,
};

static int bf_master_16bit(int half_db)
{
	int k = half_db / 12;
	int n = half_db % 12;
	u32 v;

	if (n < 0) {
		n += 12;
		k--;
	}
	v = (u32)bf_twelfth[n] << 1;	/* 0x2000*2^(n/12) */
	if (k >= 0) {
		v <<= k;
	} else {
		v += 1u << (-k - 1);	/* round-half-up */
		v >>= -k;
	}
	return (u16)clamp(v, 1, 0x4000);
}

/* A master control step (BF_MASTER_STEP_*) -> the two registers. */
static u8 bf_master_reg8(unsigned int step)
{
	if (step == 0)
		return BF_MASTER_MUTE;
	return (u8)clamp((int)step - BF_MASTER_STEP_0DB + BF_MASTER_8_0DB,
			 BF_MASTER_8_MIN, 0xff);
}

static u16 bf_master_reg16(unsigned int step)
{
	if (step == 0)
		return 0;
	return bf_master_16bit((int)step - BF_MASTER_STEP_0DB);
}

/* The 8-bit pair of an output.  The ADAT outputs have none: their
 * addresses would be the front panel's gain registers.
 */
static int bf_master_write8(struct snd_usb_babyface *chip, int out, u8 l, u8 r)
{
	int ret;

	if (out >= BF_MASTER_8_OUTS)
		return 0;
	ret = bf_vendor_write(chip, BF_REQ_GAIN, l, BF_REG_MASTER_8 + 2 * out);
	if (ret < 0)
		return ret;
	return bf_vendor_write(chip, BF_REQ_GAIN, r,
			       BF_REG_MASTER_8 + 2 * out + 1);
}

/* The cold-init register clear zeroes the mixer registers TotalMix
 * re-uploads afterwards.  The kernel driver has no saved scene (no
 * readback for faders), so on a probe with no saved state it applies a
 * factory routing so the card makes sound without any user-space mixer:
 * the six playback channels feed every output at unity, and the
 * hardware inputs (AN1-4, AS1/2, ADAT) are NOT routed - raising an
 * input's crosspoint in a mixer is what monitors it.
 *
 * The inputs are left out deliberately.  Routing all 14 sources into
 * every output at unity (the earlier default) summed a live mic or line
 * input straight into the main out and the headphones the moment the
 * module loaded, before alsa-restore had a chance to put the user's own
 * levels back - a feedback and level hazard a user reported, and the "mic
 * audible in the phones" surprise.  The failure is asymmetric: a
 * default that is too quiet is turned up in a second, one that is too
 * loud cannot be taken back.
 *
 * The two analog masters (AN1/2, the main out; PH3/4, the headphone
 * out) come up at -20 dB rather than TotalMix's 0 dB, for the same
 * reason - the six playback channels into an output at unity sum, and
 * -20 dB is plainly audible but safe.  It is not an invented number: it
 * is the exact 8-bit/16-bit pair the hardware's own DIM button writes.
 *
 * The other four outputs (AS1/2, ADAT3/4, ADAT5/6, ADAT7/8) are all
 * digital, carried over the single optical port - nothing downstream
 * of them can be damaged by a loud signal the way a speaker or a pair
 * of headphones can, so there is no hazard to mitigate, only a
 * digital feed that would otherwise arrive 20 dB quiet for no reason
 * a downstream device could infer.  They keep TotalMix's own 0 dB
 * default (raised 2026-09-15 after David Fredman pointed out the
 * blanket -20 dB reached them too, on his report of the AN1/2/PH3/4
 * default).
 */
int babyface_write_default_mixer(struct snd_usb_babyface *chip)
{
	int out, src, ret;
	u16 level;

	/* Output masters: the two analog outputs at -20 dB, the four
	 * digital ones at 0 dB (see the comment above).  Unmuted either
	 * way.
	 */
	for (out = 0; out < 6; out++) {
		bool analog = out < 2;
		u8 gain8 = analog ? BF_MASTER_MINUS20_8 : BF_MASTER_UNMUTE;
		u16 gain16 = analog ? BF_MASTER_MINUS20_16 : BF_MASTER_0DB;

		ret = bf_master_write8(chip, out, gain8, gain8);
		if (ret < 0)
			return ret;
		ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, gain16,
				      BF_REG_MASTER_16 + 2 * out);
		if (ret < 0)
			return ret;
		ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, gain16,
				      BF_REG_MASTER_16 + 2 * out + 1);
		if (ret < 0)
			return ret;
		chip->master[out][0] = analog ? BF_MASTER_STEP_MINUS20 :
						BF_MASTER_STEP_0DB;
		chip->master[out][1] = chip->master[out][0];
		chip->muted[out] = false;
	}

	/* Every playback source into every output pair, L and R, at 0 dB,
	 * and the hardware inputs off.  The addresses use the source's
	 * idx_l/idx_r on the pair's block - writing the raw index on both
	 * bases would put PB1 R on the L side and PB1 L on the R side (L+R
	 * on both = mono).  The "cross" registers (L-reg idx_r / R-reg
	 * idx_l), which the 0x16 cold-init clear (0x00-0x3D) leaves as the
	 * last session set them, are written too: a stereo source writes
	 * all four of its cells, the cross ones 0 at full stereo width.
	 */
	for (src = 0; src < 14; src++)
		chip->xwidth[src] = BF_WIDTH_STEREO;
	for (out = 0; out < 6; out++) {
		for (src = 0; src < 14; src++) {
			/* Only the playback channels are routed out of the
			 * box; a hardware input stays out of every output
			 * until a mixer raises its crosspoint.
			 */
			level = src < BF_SRC_PB1 ? 0 : BF_FADER_STEREO_0DB;
			ret = bf_xpoint_write(chip, out, src, level, level);
			if (ret < 0)
				return ret;
		}
	}

	/* Mirror the defaults into the control cache (14 controls/output). */
	for (out = 0; out < 6; out++)
		for (src = 0; src < 14; src++) {
			level = src < BF_SRC_PB1 ? 0 : BF_FADER_STEREO_0DB;
			chip->xpoint[out][src][0] = level;
			chip->xpoint[out][src][1] = level;
		}

	/* Host settings word - composed from tracked state (clock defaults
	 * to Internal, chip->clock_optical is zero-initialized).
	 */
	return bf_settings_write(chip);
}

/* The cold init's 0x16 clear leaves the 8-bit masters muted: the
 * output stays silent until a master write lands (hardware-verified
 * 2026-08-24 - only a write un-mutes the 8-bit register).  Re-apply
 * the six output masters + mutes from the cache; used by the state
 * restore that follows the cold init.
 */
/* dB TLV for the output masters: 0.5 dB per step, step 0 = mute,
 * step 1 = -90 dB, 181 = 0 dB, and the top step 193 = +6 dB, above
 * unity as on the OUT wheel (BF_MASTER_STEP_*).  WirePlumber needs it
 * to map the volume 1:1 to the hardware control instead of applying a
 * software volume on top.
 */
static const DECLARE_TLV_DB_SCALE(bf_master_tlv, -9050, 50, 1);

static int bf_master_info(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 2;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = BF_MASTER_STEP_MAX;
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_master_get(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = bf_master_out[kctl->private_value];

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->master[out][0];
	ucontrol->value.integer.value[1] = chip->master[out][1];
	return 0;
}

/* DIM takes 20 dB off the current level, as TotalMix does: with the
 * Phones master at -10 dB it writes the -30 dB pair (0xb7 / 0x0103),
 * at -21.8 dB the -41.8 dB pair.  It never mutes: a level within 20 dB
 * of the bottom goes to the bottom step.  Step 0 is the fader's own
 * mute and stays muted.
 */
static u16 bf_dim_step(u16 step, u16 cut)
{
	if (!step)
		return 0;
	return step > cut ? step - cut : 1;
}

/* The two master registers to put on the wire.  The cache keeps the
 * real volume and every writer derives the wire value from it the same
 * way: mute wins, then DIM.
 */
/* dim is DIM's cut in master steps (BF_DIM_STEPS = 20 dB by default),
 * 0 when DIM is off.
 */
static u8 bf_out_reg8(bool muted, u16 dim, u16 step)
{
	if (muted)
		return BF_MASTER_MUTE;
	return bf_master_reg8(dim ? bf_dim_step(step, dim) : step);
}

static u16 bf_out_reg16(bool muted, u16 dim, u16 step)
{
	if (muted)
		return 0;
	return bf_master_reg16(dim ? bf_dim_step(step, dim) : step);
}

/* The master registers of one output, in TotalMix's order: the 8-bit
 * pair is the analog level, the 16-bit pair the digital one.
 */
static int bf_master_write(struct snd_usb_babyface *chip, int out,
			   bool muted, u16 dim, u16 l, u16 r)
{
	int ret;

	ret = bf_master_write8(chip, out, bf_out_reg8(muted, dim, l),
			       bf_out_reg8(muted, dim, r));
	if (ret < 0)
		return ret;
	ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT,
			      bf_out_reg16(muted, dim, l),
			      BF_REG_MASTER_16 + 2 * out);
	if (ret < 0)
		return ret;
	return bf_vendor_write(chip, BF_REQ_CROSSPOINT,
			       bf_out_reg16(muted, dim, r),
			       BF_REG_MASTER_16 + 2 * out + 1);
}

/* Replay the masters from the cache.  DIM is applied here already, so
 * that the dimmed output never plays loud while the rest of a resume
 * is written.
 */
int bf_apply_masters(struct snd_usb_babyface *chip)
{
	int out, ret;

	for (out = 0; out < 6; out++) {
		ret = bf_master_write(chip, out, chip->muted[out],
				      out == chip->main_out && chip->dim ?
				      chip->dim_steps : 0,
				      chip->master[out][0],
				      chip->master[out][1]);
		if (ret < 0)
			return ret;
	}
	return 0;
}

/* A master set by anything but the OUT wheel: the wheel starts again
 * from the master, not from its own tracked level (which may hold a
 * balance below the floor that no longer applies).  Caller holds the
 * mutex.
 */
static void bf_panel_master_set(struct snd_usb_babyface *chip, int out)
{
	chip->panel_master_last[out][0] = 0xffff;
	chip->panel_master_last[out][1] = 0xffff;
}

static int bf_master_put(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = bf_master_out[kctl->private_value];
	long nl = ucontrol->value.integer.value[0];
	long nr = ucontrol->value.integer.value[1];
	bool muted;
	u16 dim, l, r;
	int ret = 0;

	/* Reject anything outside the declared range, so the registers and
	 * the cache stay in spec (the ALSA core only enforces this with
	 * CONFIG_SND_CTL_INPUT_VALIDATION).  Check before narrowing:
	 * .value.integer.value[] is a long.
	 */
	if (nl < 0 || nl > BF_MASTER_STEP_MAX ||
	    nr < 0 || nr > BF_MASTER_STEP_MAX)
		return -EINVAL;
	l = nl;
	r = nr;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (l == chip->master[out][0] && r == chip->master[out][1])
		return 0;

	muted = chip->muted[out];
	dim = (out == chip->main_out && chip->dim) ? chip->dim_steps : 0;

	ret = bf_master_write(chip, out, muted, dim, l, r);
	if (ret < 0) {
		/* Some registers may hold the new level: put the cached one
		 * back, or writing it again would be taken as no change.
		 */
		bf_master_write(chip, out, muted, dim, chip->master[out][0],
				chip->master[out][1]);
		return ret;
	}

	chip->master[out][0] = l;
	chip->master[out][1] = r;
	bf_panel_master_set(chip, out);
	return 1;
}

static int bf_mute_get(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = bf_master_out[kctl->private_value];

	guard(mutex)(&chip->mutex);

	/* ALSA convention: 1 = enabled (sound on) = not muted. */
	ucontrol->value.integer.value[0] = !chip->muted[out];
	return 0;
}

static int bf_mute_put(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = bf_master_out[kctl->private_value];
	bool muted = !ucontrol->value.integer.value[0];
	u16 dim;
	int ret = 0;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (muted == chip->muted[out])
		return 0;

	dim = (out == chip->main_out && chip->dim) ? chip->dim_steps : 0;

	/* TotalMix keeps the pre-mute fader value host-side, so unmute
	 * restores it; mute is the 8-bit mute code and a zero 16-bit.
	 */
	ret = bf_master_write(chip, out, muted, dim, chip->master[out][0],
			      chip->master[out][1]);
	if (ret < 0) {
		bf_master_write(chip, out, !muted, dim, chip->master[out][0],
				chip->master[out][1]);
		return ret;
	}
	chip->muted[out] = muted;
	return 1;
}

/* The crosspoint fader is linear in amplitude, and its top is +6 dB:
 * BF_FADER_TOP for a mono source (0 dB = BF_FADER_0DB, the pan law's
 * centre), BF_FADER_STEREO_TOP for a stereo one (0 dB = 0x2000).  The
 * control's maximum is that top, so one TLV fits both.  Raw 0 is off.
 */
static const DECLARE_TLV_DB_LINEAR(bf_xpoint_tlv, TLV_DB_GAIN_MUTE, 600);

/* The same level on the mono and the stereo scale (0x16a0 = 0x2000). */
static u16 bf_xpoint_mono_to_stereo(u16 raw)
{
	return (u16)min_t(u32, ((u32)raw * BF_FADER_STEREO_0DB +
				BF_FADER_0DB / 2) / BF_FADER_0DB,
			  BF_FADER_STEREO_TOP);
}

static u16 bf_xpoint_stereo_to_mono(u16 raw)
{
	return (u16)(((u32)raw * BF_FADER_0DB + BF_FADER_STEREO_0DB / 2) /
		     BF_FADER_STEREO_0DB);
}

/* The top of a source's crosspoint control: +6 dB on its own scale. */
static u16 bf_xpoint_top(int src)
{
	return src < BF_SRC_STEREO ? BF_FADER_TOP : BF_FADER_STEREO_TOP;
}

/* (1 + w) / 2 of a level, w in hundredths (-100..100), rounded: 0x2000
 * at w = 98 gives 0x1fae and its complement 0x0052, as TotalMix writes.
 */
static u16 bf_width_part(u16 level, int w)
{
	return (u16)(((u32)level * (u32)(100 + w) + 100) / 200);
}

/* A part of a level, signed: v * t / 200, rounded away from zero. */
static s32 bf_cell_part(u16 v, int t)
{
	s32 part = ((s32)v * abs(t) + 100) / 200;

	return t < 0 ? -part : part;
}

/* The four cells of a pair of channels in one mix, as TotalMix FX writes
 * them.  `a` and `b` are the levels (left side, right side) of the first
 * and the second channel; `ca` and `cb` what their registers take:
 *  - width w (hundredths): the first channel becomes (1 + w) / 2 of itself
 *    and (1 - w) / 2 of the second one, and the other way around.  +1.00
 *    leaves the cells as they are;
 *  - MS processing: the channels are mid and side, so the pair becomes
 *    (a + w * b) / 2 and (a - w * b) / 2.
 * Measured with usbmon on a stereo playback at 0 dB (0x2000), 2026-12-23:
 * MS writes 0x1000 0x1000 0x1000 0xf000, and with the width at 0.80
 * 0x1000 0x1000 0x0ccc 0xf333.
 */
static void bf_pair_cells(const u16 a[2], const u16 b[2], int w, bool ms,
			  s32 ca[2], s32 cb[2])
{
	/* What each channel puts in the first (0) and second (1) channel
	 * of the processed pair.
	 */
	int ta[2] = { ms ? 100 : 100 + w, ms ? 100 : 100 - w };
	int tb[2] = { ms ? w : 100 - w, ms ? -w : 100 + w };
	int side;

	for (side = 0; side < 2; side++) {
		ca[side] = bf_cell_part(a[side], ta[0]) +
			   bf_cell_part(b[side], ta[1]);
		cb[side] = bf_cell_part(a[side], tb[0]) +
			   bf_cell_part(b[side], tb[1]);
	}
}

static u16 bf_fxs_side(int src, u16 v, bool stereo, bool left);

/* The level the mixer set for a source in a mix, both sides. */
static void bf_mix_level(struct snd_usb_babyface *chip, int mix, int src,
			 u16 level[2])
{
	bool stereo;

	if (mix < BF_OUT_FX) {
		level[0] = chip->xpoint[mix][src][0];
		level[1] = chip->xpoint[mix][src][1];
		return;
	}
	stereo = src < BF_SRC_STEREO && chip->fxs_stereo[src / 2];
	level[0] = bf_fxs_side(src, chip->fxs[src], stereo, true);
	level[1] = bf_fxs_side(src, chip->fxs[src], stereo, false);
}

/* A source's Trim on top of its level: TotalMix FX's trim moves the
 * source in every mix and its FX send with them, but not in an output set
 * to "no trim".  The cells are linear, so it is the master curve's gain
 * over its 0 dB, up to the fader's top.
 */
static u16 bf_trimmed(struct snd_usb_babyface *chip, int mix, int src, u16 v)
{
	u32 t;

	if (!chip->trim[src] || (mix < BF_OUT_FX && chip->no_trim[mix]))
		return v;
	t = ((u32)v * bf_master_16bit(chip->trim[src] * 2) +
	     BF_MASTER_0DB / 2) / BF_MASTER_0DB;
	return min_t(u32, t, bf_xpoint_top(src));
}

/* Write a crosspoint slot on the wire: the pair's block of the map, see
 * BF_REG_XPOINT_BASE_L.
 *
 * AN1/2 is the block at 0x0000.  It used to be written as a "low map"
 * beside a "standard map" that this function put at 0x0068 (AN1/2 was
 * thought to be the second block, the Phones the first), and every other
 * pair was written one block off.  Measured on a Pro FS through the six
 * digital loopbacks (2026-10-26), one source routed to one pair at a time:
 * the AN1/2 control came out on AN1/2 and AS1/2, AS1/2 on ADAT3/4, ADAT3/4
 * on ADAT5/6, ADAT5/6 on ADAT7/8, and ADAT7/8 on nothing (0x0138 is the FX
 * send).  That also explains the finding of 2026-09-14 that sweeping the
 * "standard map" alone changed nothing on AN1/2: it was AS1/2's submix.
 *
 * The two high bits of wIndex are not a transaction counter: they are
 * the two lowest bits of the 18-bit gain (wValue = gain >> 2), as RME's
 * own traffic shows.  Every write leaves them at 0.
 */
static int bf_cell_write(struct snd_usb_babyface *chip, int out, int idx,
			 bool right, s32 v)
{
	u16 base = right ? BF_REG_XPOINT_BASE_R : BF_REG_XPOINT_BASE_L;

	/* A negative cell is an inverted one, in two's complement. */
	v = clamp(v, -BF_FADER_STEREO_TOP, BF_FADER_STEREO_TOP);
	return bf_vendor_write(chip, BF_REQ_CROSSPOINT, (u16)v,
			       base + BF_REG_XPOINT_STRIDE * out + idx);
}

/* Write source `src` at the levels l / r into the block of `out`.  `mix`
 * is the output whose submix that is, `out` itself except on Main's block
 * while another output is cued.
 *
 * The cache keeps the mixer's own levels.  Everything the strips add is
 * worked out here, so the faders, the panel wheel and the state restore
 * all agree: Trim, width, MS, the source's phase, and the output's phase
 * (the cued output's own on Main's block).  The FX return has no phase:
 * TotalMix FX leaves it alone when an output is inverted.
 *
 * An analog pair is two mono sources.  Its width and MS processing mix the
 * two, so all four cells are written from both levels while one of them is
 * in use; otherwise only the source's own two are.
 */
static int bf_xpoint_wire(struct snd_usb_babyface *chip, int out, int mix,
			  int src, u16 l, u16 r)
{
	bool analog = src < BF_SRC_STEREO;
	int first = analog ? src & ~1 : src;
	int w = chip->xwidth[first];
	bool ms = chip->ms[first];
	bool pair = !analog || ms || w != BF_WIDTH_STEREO;
	u16 level[2][2] = {};	/* channel, side */
	bool flip[2];		/* channel */
	s32 cell[2][2];		/* channel, side */
	u8 idx[2];
	int ch, side, ret;

	if (analog) {
		for (ch = 0; ch < 2; ch++) {
			int s = first + ch;

			if (s == src) {
				level[ch][0] = l;
				level[ch][1] = r;
			} else if (pair) {
				bf_mix_level(chip, mix, s, level[ch]);
			}
			for (side = 0; side < 2; side++)
				level[ch][side] = bf_trimmed(chip, mix, s,
							     level[ch][side]);
			flip[ch] = chip->phase[s][0];
			idx[ch] = bf_sources[s].idx_l;
		}
	} else {
		level[0][0] = bf_trimmed(chip, mix, src, l);
		level[1][1] = bf_trimmed(chip, mix, src, r);
		flip[0] = chip->phase[src][0];
		flip[1] = chip->phase[src][1];
		idx[0] = bf_sources[src].idx_l;
		idx[1] = bf_sources[src].idx_r;
		if (chip->main_mono && out == chip->main_out)
			w = 0;
	}

	bf_pair_cells(level[0], level[1], w, ms, cell[0], cell[1]);

	/* In the order TotalMix sends them. */
	for (ch = 0; ch < 2; ch++) {
		if (!pair && first + ch != src)
			continue;
		for (side = 0; side < 2; side++) {
			bool neg = flip[ch];

			if (mix < BF_OUT_FX && chip->out_phase[mix][side])
				neg = !neg;
			ret = bf_cell_write(chip, out, idx[ch], side,
					    neg ? -cell[ch][side] :
						  cell[ch][side]);
			if (ret < 0)
				return ret;
		}
	}
	return 0;
}

/* The output pair whose submix Main plays: its own, or the one a CUE
 * picked.
 */
static int bf_main_feed(struct snd_usb_babyface *chip)
{
	return chip->cue ? chip->cue - 1 : chip->main_out;
}

/* Write a crosspoint the mixer set for output pair `out`, following CUE
 * (TotalMix FX, measured with usbmon 2026-11-26): while an output is
 * cued, Main's block on the wire carries that output's submix, and
 * Main's own levels stay in the cache until CUE is released.  So a
 * write for the cued output also goes to Main's block, and one for Main
 * waits.  Main Mono still applies on its block.
 */
int bf_xpoint_write(struct snd_usb_babyface *chip, int out, int src,
		    u16 l, u16 r)
{
	int ret;

	int main = chip->main_out;

	if (out == main && bf_main_feed(chip) != main)
		return 0;
	ret = bf_xpoint_wire(chip, out, out, src, l, r);
	if (ret < 0 || out == main || out == BF_OUT_FX ||
	    bf_main_feed(chip) != out)
		return ret;
	return bf_xpoint_wire(chip, main, out, src, l, r);
}

/* A slot's cached level, on the wire again after a write of a new one
 * failed half way.
 */
static int bf_xpoint_replay(struct snd_usb_babyface *chip, int out, int src)
{
	return bf_xpoint_write(chip, out, src, chip->xpoint[out][src][0],
			       chip->xpoint[out][src][1]);
}

static int bf_xpoint_info(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 2;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = bf_xpoint_top(kctl->private_value & 0xff);
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_xpoint_get(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = kctl->private_value >> 8;
	int src = kctl->private_value & 0xff;

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->xpoint[out][src][0];
	ucontrol->value.integer.value[1] = chip->xpoint[out][src][1];
	return 0;
}

static int bf_xpoint_put(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = kctl->private_value >> 8;
	int src = kctl->private_value & 0xff;
	long nl = ucontrol->value.integer.value[0];
	long nr = ucontrol->value.integer.value[1];
	u16 l, r;
	int ret = 0;

	/* Check before narrowing: a value of 0x10000 or more would wrap to a
	 * passing u16 (see the note in bf_master_put()).
	 */
	if (nl < 0 || nl > bf_xpoint_top(src) ||
	    nr < 0 || nr > bf_xpoint_top(src))
		return -EINVAL;
	l = nl;
	r = nr;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (l == chip->xpoint[out][src][0] && r == chip->xpoint[out][src][1])
		return 0;

	ret = bf_xpoint_write(chip, out, src, l, r);
	if (ret < 0) {
		/* One side may hold the new level: put the cached one back,
		 * see bf_master_put().
		 */
		bf_xpoint_replay(chip, out, src);
		return ret;
	}

	chip->xpoint[out][src][0] = l;
	chip->xpoint[out][src][1] = r;
	return 1;
}

int babyface_create_xpoints(struct snd_usb_babyface *chip)
{
	struct snd_kcontrol *kctl;
	int out, src, err;

	for (out = 0; out < 6; out++) {
		for (src = 0; src < 14; src++) {
			kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
				.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
				.name = "Playback Volume",
				.index = out * 14 + src,
				.access = SNDRV_CTL_ELEM_ACCESS_READWRITE |
					  SNDRV_CTL_ELEM_ACCESS_TLV_READ,
				.info = bf_xpoint_info,
				.get = bf_xpoint_get,
				.put = bf_xpoint_put,
				.tlv.p = bf_xpoint_tlv,
				.private_value = (out << 8) | src,
			}, chip);
			if (!kctl)
				return -ENOMEM;
			/* Name the control by its source: "AN1 Playback Volume",
			 * "PB1 Playback Volume"... with a unique index.
			 */
			strscpy(kctl->id.name, bf_sources[src].name,
				sizeof(kctl->id.name));
			strlcat(kctl->id.name, " Playback Volume",
				sizeof(kctl->id.name));
			if (!kctl)
				return -ENOMEM;
			err = snd_ctl_add(chip->card, kctl);
			if (err < 0)
				return err;
			chip->xpoint_kctl[out][src] = kctl;
		}
	}

	return 0;
}

int babyface_create_masters(struct snd_usb_babyface *chip)
{
	static const char * const out_names[6] = {
		"AN1/2", "PH3/4", "AS1/2", "ADAT3/4", "ADAT5/6", "ADAT7/8"
	};
	struct snd_kcontrol *kctl;
	int i, err;

	for (i = 0; i < 6; i++) {
		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = out_names[i],
			.index = i,
			.access = SNDRV_CTL_ELEM_ACCESS_READWRITE |
				  SNDRV_CTL_ELEM_ACCESS_TLV_READ,
			.info = bf_master_info,
			.get = bf_master_get,
			.put = bf_master_put,
			.tlv.p = bf_master_tlv,
			.private_value = i,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		strlcat(kctl->id.name, " Playback Volume", sizeof(kctl->id.name));
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
		chip->master_kctl[i] = kctl;

		/* One switch for the pair: bf_mute_put() mutes both channels
		 * together.
		 */
		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = out_names[i],
			.index = i,
			.info = snd_ctl_boolean_mono_info,
			.get = bf_mute_get,
			.put = bf_mute_put,
			.private_value = i,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		strlcat(kctl->id.name, " Playback Switch", sizeof(kctl->id.name));
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;

		dev_dbg(&chip->dev->dev, "output %d = %s\n", i, out_names[i]);
	}

	return 0;
}

/* Boost's 0x21 commit value (bit 0 IN3, bit 1 IN4) is NOT a persisted register bit -
 * PROTOCOL.md's "Ref level" section found it only in the one-shot 0x21
 * value alongside the 0x17 state write, so it has to be re-sent
 * alongside EVERY preamp write (phantom/PAD toggles, AN 1>2, link and
 * the state replay included), or Boost would silently degrade to plain
 * -10dBV the next time anything else touches this shared byte.
 */
int bf_preamp_commit(struct snd_usb_babyface *chip)
{
	u16 boost = 0;
	int i;

	for (i = 0; i < 2; i++)
		if (chip->ref_level[i] == BF_REF_LEVEL_BOOST)
			boost |= BIT(i);
	return bf_vendor_write(chip, BF_REQ_PREAMP_COMMIT, boost, 0x0000);
}

int bf_preamp_state_write(struct snd_usb_babyface *chip)
{
	int ret;

	ret = bf_vendor_write(chip, BF_REQ_PREAMP, chip->preamp, BF_REG_PREAMP);
	if (ret < 0)
		return ret;
	return bf_preamp_commit(chip);
}

static int bf_fxs_write(struct snd_usb_babyface *chip, int src, u16 v);

/* A source's cells in every mix and in the FX send, from the cache. */
static int bf_src_write(struct snd_usb_babyface *chip, int src)
{
	int out, ret;

	for (out = 0; out < BF_OUT_FX; out++) {
		ret = bf_xpoint_write(chip, out, src, chip->xpoint[out][src][0],
				      chip->xpoint[out][src][1]);
		if (ret < 0)
			return ret;
	}
	return bf_fxs_write(chip, src, chip->fxs[src]);
}

/* The same for a stereo source, or for both inputs of an analog pair
 * (`src` is the first one).
 */
static int bf_pair_write(struct snd_usb_babyface *chip, int src)
{
	int ret = bf_src_write(chip, src);

	if (ret < 0 || src >= BF_SRC_STEREO)
		return ret;
	return bf_src_write(chip, src + 1);
}

/* An output's whole submix, from the cache. */
static int bf_mix_write(struct snd_usb_babyface *chip, int out)
{
	int src, ret;

	for (src = 0; src < 14; src++) {
		ret = bf_xpoint_write(chip, out, src, chip->xpoint[out][src][0],
				      chip->xpoint[out][src][1]);
		if (ret < 0)
			return ret;
	}
	return 0;
}

/* Phase (polarity) invert of a source, one switch per channel: both of a
 * channel's cells change sign in every mix and in the FX send.  A mono
 * input in the middle has two of them (usbmon against TotalMix FX,
 * 2026-12-23: AN1 at 0 dB goes from 0x16a0 / 0x16a0 to 0xe95f / 0xe95f).
 * Only the left one used to be inverted, which put the input out of phase
 * with itself between the two sides.
 */
static int bf_phase_get(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int src = kctl->private_value;

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->phase[src][0];
	if (src >= BF_SRC_STEREO)
		ucontrol->value.integer.value[1] = chip->phase[src][1];
	return 0;
}

static int bf_phase_put(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int src = kctl->private_value;
	bool l = ucontrol->value.integer.value[0];
	bool r = src >= BF_SRC_STEREO && ucontrol->value.integer.value[1];
	bool old[2];
	int ret;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (l == chip->phase[src][0] && r == chip->phase[src][1])
		return 0;
	old[0] = chip->phase[src][0];
	old[1] = chip->phase[src][1];
	chip->phase[src][0] = l;
	chip->phase[src][1] = r;
	ret = bf_src_write(chip, src);
	if (ret < 0) {
		/* Back to the old polarity, on the wire too as far as it
		 * goes: a write may have landed before the one that failed.
		 */
		chip->phase[src][0] = old[0];
		chip->phase[src][1] = old[1];
		bf_src_write(chip, src);
		return ret;
	}
	return 1;
}

/* Phase invert of an output, one switch per side: every source's cell on
 * that side changes sign, the FX return's does not (usbmon, 2026-12-23).
 */
static int bf_out_phase_get(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = kctl->private_value;

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->out_phase[out][0];
	ucontrol->value.integer.value[1] = chip->out_phase[out][1];
	return 0;
}

static int bf_out_phase_put(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = kctl->private_value;
	bool l = ucontrol->value.integer.value[0];
	bool r = ucontrol->value.integer.value[1];
	bool old[2];
	int ret;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (l == chip->out_phase[out][0] && r == chip->out_phase[out][1])
		return 0;
	old[0] = chip->out_phase[out][0];
	old[1] = chip->out_phase[out][1];
	chip->out_phase[out][0] = l;
	chip->out_phase[out][1] = r;
	ret = bf_mix_write(chip, out);
	if (ret < 0) {
		chip->out_phase[out][0] = old[0];
		chip->out_phase[out][1] = old[1];
		bf_mix_write(chip, out);
		return ret;
	}
	return 1;
}

/* "no trim" of an output: its mix ignores the sources' Trim. */
static int bf_no_trim_get(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->no_trim[kctl->private_value];
	return 0;
}

static int bf_no_trim_put(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = kctl->private_value;
	bool on = ucontrol->value.integer.value[0];
	int ret;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (on == chip->no_trim[out])
		return 0;
	chip->no_trim[out] = on;
	ret = bf_mix_write(chip, out);
	if (ret < 0) {
		chip->no_trim[out] = !on;
		bf_mix_write(chip, out);
		return ret;
	}
	return 1;
}

/* MS processing of a stereo source or of an analog pair: the pair is a mid
 * and a side channel, see bf_pair_cells().  "MS Processor Switch", which
 * this replaces, only muted AN2 in AN1/2 and PH3/4.
 */
static int bf_ms_get(struct snd_kcontrol *kctl,
		     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->ms[kctl->private_value];
	return 0;
}

static int bf_ms_put(struct snd_kcontrol *kctl,
		     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int src = kctl->private_value;
	bool on = ucontrol->value.integer.value[0];
	int ret;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (on == chip->ms[src])
		return 0;
	chip->ms[src] = on;
	ret = bf_pair_write(chip, src);
	if (ret < 0) {
		chip->ms[src] = !on;
		bf_pair_write(chip, src);
		return ret;
	}
	return 1;
}

/* Stereo split: a state for the mixer applications, nothing on the wire.
 *
 * TotalMix FX writes no AN1/2 crosspoint when a playback pair is split or
 * joined again (usbmon, 2026-12-01, pair at -26.6 dB in AN1/2, width
 * +1.00): a joined pair and the same pair split into a hard-left and a
 * hard-right mono strip feed AN1/2 the same cells, left channel to the
 * left output, right channel to the right one, at the same level.  Only
 * the fader moves after the split are per channel.
 *
 * This used to write 0x2000 for the left channel and 0x0000 for the
 * right one into AN1/2: a pair turned down or muted there jumped to 0 dB
 * on its left side, and its right side went silent.
 *
 * Not measured: a pair split while its width is not +1.00.  The cached
 * width keeps applying.
 */
static int bf_split_get(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int pb = kctl->private_value;

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->split[pb];
	return 0;
}

static int bf_split_put(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int pb = kctl->private_value;
	bool split = ucontrol->value.integer.value[0];

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (split == chip->split[pb])
		return 0;
	chip->split[pb] = split;
	return 1;
}

/* MIX-mode monitoring level (fader curve).
 * Calibrated crosspoint-fader curve (AN1->AN1/2, cap_calib.pcap
 * 2026-08-22; the same table as tuxmix-core/src/usb.rs FADER_CURVE).
 * dB stored x2 (half-dB grid): the MIX wheel steps +/-0.5 dB per click
 * on this curve (cap_mix.pcap).  0x0000 = -inf (digital mute),
 * 0x0003 = -62 dB, ... 0x2D41 = +6 dB.  Raw values interpolate linearly
 * between the 1-dB points.
 */
#define BF_FADER_DB2_INF	(-130)	/* -65 dB = the wheel's -inf floor */

static const struct bf_fader_pt {
	s16 db2;	/* dB x 2 */
	u16 raw;
} bf_fader_curve[] = {
	{ -124, 0x0003 }, { -122, 0x0004 }, { -120, 0x0005 },
	{ -118, 0x0006 }, { -116, 0x0007 }, { -114, 0x0008 },
	{ -112, 0x0009 }, { -110, 0x000a }, { -108, 0x000b },
	{ -106, 0x000d }, { -104, 0x000e }, { -102, 0x0010 },
	{ -100, 0x0012 }, {  -98, 0x0014 }, {  -96, 0x0017 },
	{  -94, 0x0019 }, {  -92, 0x001d }, {  -90, 0x0020 },
	{  -88, 0x0024 }, {  -86, 0x0029 }, {  -84, 0x002e },
	{  -82, 0x0033 }, {  -80, 0x003a }, {  -78, 0x0041 },
	{  -76, 0x0049 }, {  -74, 0x0051 }, {  -72, 0x005b },
	{  -70, 0x0067 }, {  -68, 0x0073 }, {  -66, 0x0081 },
	{  -64, 0x0091 }, {  -62, 0x00a3 }, {  -60, 0x00b7 },
	{  -58, 0x00cd }, {  -56, 0x00e6 }, {  -54, 0x0102 },
	{  -52, 0x0122 }, {  -50, 0x0145 }, {  -48, 0x016d },
	{  -46, 0x019a }, {  -44, 0x01cc }, {  -42, 0x0204 },
	{  -40, 0x0243 }, {  -38, 0x028a }, {  -36, 0x02d9 },
	{  -34, 0x0332 }, {  -32, 0x0396 }, {  -30, 0x0406 },
	{  -28, 0x0483 }, {  -26, 0x0510 }, {  -24, 0x05af },
	{  -22, 0x0660 }, {  -20, 0x0727 }, {  -18, 0x0807 },
	{  -16, 0x0902 }, {  -14, 0x0a1b }, {  -12, 0x0b57 },
	{  -10, 0x0cb9 }, {   -8, 0x0e47 }, {   -6, 0x1004 },
	{   -4, 0x11f9 }, {   -2, 0x142a }, {    0, 0x16a0 },
	{    2, 0x1963 }, {    4, 0x1c7c }, {    6, 0x1ff6 },
	{    8, 0x23dc }, {   10, 0x283d }, {   12, 0x2d41 },
};

/* Fader raw -> dBx2 (linear interpolation; raw 0 = -inf). */
static int bf_fader_raw_to_db2(u16 raw)
{
	int i;

	if (raw == 0 || raw < bf_fader_curve[0].raw)
		return BF_FADER_DB2_INF;
	for (i = 0; i < ARRAY_SIZE(bf_fader_curve) - 1; i++) {
		if (raw <= bf_fader_curve[i + 1].raw) {
			u32 num = (u32)(raw - bf_fader_curve[i].raw) *
				  (u32)(bf_fader_curve[i + 1].db2 - bf_fader_curve[i].db2);
			u32 den = bf_fader_curve[i + 1].raw - bf_fader_curve[i].raw;

			return bf_fader_curve[i].db2 + (int)((num + den / 2) / den);
		}
	}
	return bf_fader_curve[ARRAY_SIZE(bf_fader_curve) - 1].db2;
}

/* dBx2 -> fader raw (linear interpolation; below -62 dB = mute 0). */
static u16 bf_fader_db2_to_raw(int db2)
{
	int i;

	if (db2 <= bf_fader_curve[0].db2)
		return db2 < bf_fader_curve[0].db2 ? 0 : bf_fader_curve[0].raw;
	for (i = 0; i < ARRAY_SIZE(bf_fader_curve) - 1; i++) {
		if (db2 <= bf_fader_curve[i + 1].db2) {
			u32 num = (u32)(db2 - bf_fader_curve[i].db2) *
				  (u32)(bf_fader_curve[i + 1].raw - bf_fader_curve[i].raw);
			u32 den = bf_fader_curve[i + 1].db2 - bf_fader_curve[i].db2;

			return bf_fader_curve[i].raw + (u16)((num + den / 2) / den);
		}
	}
	return bf_fader_curve[ARRAY_SIZE(bf_fader_curve) - 1].raw;
}

/* Trim (T button): a gain of the source in every mix, applied through the
 * crosspoint registers, there is no trim register (cap_trim*.pcap: a cell
 * is fader x trim).  TotalMix FX has it on every input and playback strip.
 * The two inputs of an analog pair have their own; when the pair is sent
 * as stereo ("FX Send Stereo", a linked pair) a write on one sets both.
 */
/* Trim's control value is dB as well, -65..+6. */
static const DECLARE_TLV_DB_SCALE(bf_trim_tlv, -6500, 100, 0);

static int bf_trim_info(struct snd_kcontrol *kctl, struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = -65;
	uinfo->value.integer.max = 6;
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_trim_get(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int mic = kctl->private_value;

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->trim[mic];
	return 0;
}

static int bf_trim_put(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int src = kctl->private_value;
	long db = ucontrol->value.integer.value[0];
	bool linked;
	int ret;

	if (db < -65 || db > 6)
		return -EINVAL;

	scoped_guard(mutex, &chip->mutex) {
		int old = chip->trim[src], sib = src ^ 1, old_sib = 0;

		if (chip->shutdown)
			return -ENODEV;
		linked = src < BF_SRC_STEREO && chip->fxs_stereo[src / 2];
		if (linked)
			old_sib = chip->trim[sib];
		if (db == old && (!linked || db == old_sib))
			return 0;
		chip->trim[src] = db;
		if (linked)
			chip->trim[sib] = db;
		ret = linked ? bf_pair_write(chip, src & ~1) :
			       bf_src_write(chip, src);
		if (ret < 0) {
			/* Back to the old trim, on the wire too as far as
			 * it goes: a write may have landed before the one
			 * that failed.
			 */
			chip->trim[src] = old;
			if (linked)
				chip->trim[sib] = old_sib;
			if (linked)
				bf_pair_write(chip, src & ~1);
			else
				bf_src_write(chip, src);
			return ret;
		}
	}
	if (linked && chip->trim_kctl[src ^ 1])
		snd_ctl_notify(chip->card, SNDRV_CTL_EVENT_MASK_VALUE,
			       &chip->trim_kctl[src ^ 1]->id);
	return 1;
}

/* The name of a stereo source or, by its first input, of an analog pair. */
static const char *bf_pair_name(int src)
{
	if (src < BF_SRC_STEREO)
		return src < 2 ? "AN1/2" : "AN3/4";
	return bf_sources[src].name;
}

static int bf_add_named(struct snd_usb_babyface *chip,
			const struct snd_kcontrol_new *tmpl, const char *who,
			struct snd_kcontrol **slot)
{
	struct snd_kcontrol *kctl = snd_ctl_new1(tmpl, chip);
	int err;

	if (!kctl)
		return -ENOMEM;
	/* "<who> <template name>": "PB1 Phase Switch"... */
	strscpy(kctl->id.name, who, sizeof(kctl->id.name));
	strlcat(kctl->id.name, " ", sizeof(kctl->id.name));
	strlcat(kctl->id.name, tmpl->name, sizeof(kctl->id.name));
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;
	if (slot)
		*slot = kctl;
	return 0;
}

/* The strips' settings that live in the crosspoints: phase, MS, Trim and
 * the stereo split of the sources, phase and "no trim" of the outputs.
 */
int babyface_create_trim(struct snd_usb_babyface *chip)
{
	static const char * const out_names[6] = {
		"AN1/2", "PH3/4", "AS1/2", "ADAT3/4", "ADAT5/6", "ADAT7/8"
	};
	int i, err;

	for (i = 0; i < 14; i++) {
		bool analog = i < BF_SRC_STEREO;

		err = bf_add_named(chip, &(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Phase Switch",
			.index = analog ? i : 0,
			.info = analog ? snd_ctl_boolean_mono_info :
					 snd_ctl_boolean_stereo_info,
			.get = bf_phase_get,
			.put = bf_phase_put,
			.private_value = i,
		}, bf_sources[i].name, NULL);
		if (err < 0)
			return err;

		err = bf_add_named(chip, &(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Trim Volume",
			.index = analog ? i : 0,
			.access = SNDRV_CTL_ELEM_ACCESS_READWRITE |
				  SNDRV_CTL_ELEM_ACCESS_TLV_READ,
			.info = bf_trim_info,
			.get = bf_trim_get,
			.put = bf_trim_put,
			.tlv.p = bf_trim_tlv,
			.private_value = i,
		}, bf_sources[i].name, &chip->trim_kctl[i]);
		if (err < 0)
			return err;

		if (analog && (i & 1))
			continue;
		err = bf_add_named(chip, &(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "MS Processor Switch",
			.info = snd_ctl_boolean_mono_info,
			.get = bf_ms_get,
			.put = bf_ms_put,
			.private_value = i,
		}, bf_pair_name(i), NULL);
		if (err < 0)
			return err;
	}

	for (i = 0; i < 6; i++) {
		err = bf_add_named(chip, &(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Stereo Split Switch",
			.index = i,
			.info = snd_ctl_boolean_mono_info,
			.get = bf_split_get,
			.put = bf_split_put,
			.private_value = i,
		}, bf_sources[BF_SRC_PB1 + i].name, NULL);
		if (err < 0)
			return err;

		err = bf_add_named(chip, &(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Output Phase Switch",
			.info = snd_ctl_boolean_stereo_info,
			.get = bf_out_phase_get,
			.put = bf_out_phase_put,
			.private_value = i,
		}, out_names[i], NULL);
		if (err < 0)
			return err;

		err = bf_add_named(chip, &(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Output No Trim Switch",
			.info = snd_ctl_boolean_mono_info,
			.get = bf_no_trim_get,
			.put = bf_no_trim_put,
			.private_value = i,
		}, out_names[i], NULL);
		if (err < 0)
			return err;
	}
	return 0;
}

static int bf_phantom_get(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] =
		!!(chip->preamp & kctl->private_value);
	return 0;
}

static int bf_phantom_put(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	u16 bit = kctl->private_value;
	bool on = ucontrol->value.integer.value[0];
	bool cur;
	u16 old;
	int ret = 0;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	cur = !!(chip->preamp & bit);
	old = chip->preamp;
	/* Send the state even when the cache already agrees: the cache can
	 * be stale (the unit's 48V can go off without the driver knowing,
	 * seen after switching a stereo-linked pair one mic at a time), and
	 * skipping the write then swallowed the request until the unit was
	 * reset. The preamp state write is idempotent.
	 */
	chip->preamp = on ? (chip->preamp | bit) : (chip->preamp & ~bit);
	ret = bf_preamp_state_write(chip);
	if (ret < 0) {
		/* The state may have landed and only its commit failed: put
		 * the old one back on the wire as well, or 48V could stay on
		 * while the control reads off.
		 */
		chip->preamp = old;
		bf_preamp_state_write(chip);
		return ret;
	}
	return on != cur;
}

/* Ref Level (Instr 3/4) - see the constants' own comment in the
 * header.  One 3-state value per input: item[0] is IN3, item[1] IN4.
 */
static const char *const bf_reflevel_texts[] = {
	"+4dBu", "-10dBV", "Boost", NULL
};

static int bf_reflevel_info(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 2, 3, bf_reflevel_texts);
}

static int bf_reflevel_get(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.enumerated.item[0] = chip->ref_level[0];
	ucontrol->value.enumerated.item[1] = chip->ref_level[1];
	return 0;
}

static int bf_reflevel_put(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_value *ucontrol)
{
	static const u16 ref_bit[2] = { BF_PREAMP_REF_IN3, BF_PREAMP_REF_IN4 };
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	unsigned int item[2] = {
		ucontrol->value.enumerated.item[0],
		ucontrol->value.enumerated.item[1],
	};
	int old_ref_level[2];
	u16 old_preamp;
	int i, ret;

	if (item[0] > BF_REF_LEVEL_BOOST || item[1] > BF_REF_LEVEL_BOOST)
		return -EINVAL;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if ((int)item[0] == chip->ref_level[0] &&
	    (int)item[1] == chip->ref_level[1])
		return 0;
	old_preamp = chip->preamp;
	memcpy(old_ref_level, chip->ref_level, sizeof(old_ref_level));
	for (i = 0; i < 2; i++) {
		chip->preamp &= ~ref_bit[i];
		if (item[i] == BF_REF_LEVEL_4DBU)
			chip->preamp |= ref_bit[i];
		chip->ref_level[i] = item[i];
	}
	ret = bf_preamp_state_write(chip);
	if (ret < 0) {
		chip->preamp = old_preamp;
		memcpy(chip->ref_level, old_ref_level, sizeof(old_ref_level));
		bf_preamp_state_write(chip);
		return ret;
	}
	return 1;
}

/* Gain scales.
 *
 * The mic preamps (AN1/2) span 0-65 dB in 1 dB steps, carried in a
 * packed byte rather than a plain count:
 *
 *	coarse = min(db / 3, 20)	bits 0-4, 3 dB per step
 *	fine   = db - 3 * coarse	bits 5-7, the 0-2 dB remainder
 *	value  = (fine << 5) | coarse
 *
 * Above 60 dB coarse saturates at 20 and fine continues 3, 4, 5, so
 * 65 dB is 0xb4.  Decoded from USBPcap captures of TotalMix on
 * Windows (bbf-gain2/3/4.pcap, 48 writes, all matching).
 *
 * Bits 5-7 were previously read as a transaction counter and written
 * with a rotating 0x20/0x00/0x40, which both discarded the fine part
 * of the setting and applied 0-2 dB of error depending on where the
 * rotation happened to be.
 *
 * The Hi-Z instrument inputs (AN3/4) are not packed: the value is the
 * gain in 0.5 dB units, 0-9 dB over 0-18.
 */
int bf_gain_max_db(int mic)
{
	return mic < 2 ? BF_GAIN_MAX_DB : 9;
}

u8 bf_gain_raw(int mic, int db)
{
	int coarse, fine;

	if (mic >= 2)
		return db * 2;
	coarse = min(db / 3, BF_GAIN_COARSE_MAX);
	fine = db - 3 * coarse;
	return (u8)((fine << BF_GAIN_FINE_SHIFT) | coarse);
}

/* The preamp control's value already IS the gain in dB (0..65 for the mic
 * inputs, 0..9 for the instrument ones), and the hardware really does
 * resolve every one of those steps - bf_gain_raw() packs it into the
 * register's coarse and fine fields.
 */
static const DECLARE_TLV_DB_SCALE(bf_gain_tlv, 0, 100, 0);

static int bf_gain_info(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = bf_gain_max_db(kctl->private_value);
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_gain_get(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int mic = kctl->private_value;

	guard(mutex)(&chip->mutex);

	/* chip->gain[] tracks the dB; the packed register value is derived
	 * at write time (bf_gain_raw).
	 */
	ucontrol->value.integer.value[0] = chip->gain[mic];
	return 0;
}

static int bf_gain_put(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int mic = kctl->private_value;
	long db = ucontrol->value.integer.value[0];
	u8 raw;
	int ret = 0;

	if (db < 0 || db > bf_gain_max_db(mic))
		return -EINVAL;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (db == chip->gain[mic])
		return 0;
	raw = bf_gain_raw(mic, db);

	ret = bf_vendor_write(chip, BF_REQ_GAIN, (u16)raw,
			      BF_REG_GAIN + mic);
	if (ret < 0) {
		bf_vendor_write(chip, BF_REQ_GAIN,
				bf_gain_raw(mic, chip->gain[mic]),
				BF_REG_GAIN + mic);
		return ret;
	}
	chip->gain[mic] = db;
	return 1;
}

/* Preamp controls: phantom power, pad, instrument ref level and the
 * four mic/instrument gains.  Registered separately from the output
 * masters (babyface_create_masters()) since they cover a different
 * part of the signal path (mic input, not output routing).
 */
int babyface_create_preamp(struct snd_usb_babyface *chip)
{
	struct snd_kcontrol *kctl;
	int i, err;

	/* The control name is the type and .index is the channel (0 =
	 * Mic 1/AN1, 1 = Mic 2/AN2), the convention the companion mixer
	 * and existing asound.state files use.
	 */
	for (i = 0; i < 2; i++) {
		u16 bit = i == 0 ? BF_PREAMP_48V_MIC1 : BF_PREAMP_48V_MIC2;

		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Phantom Power Mic 1",
			.index = i,
			.info = snd_ctl_boolean_mono_info,
			.get = bf_phantom_get,
			.put = bf_phantom_put,
			.private_value = bit,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
		chip->phantom_kctl[i] = kctl;
	}

	for (i = 0; i < 2; i++) {
		u16 bit = i == 0 ? BF_PREAMP_PAD_MIC1 : BF_PREAMP_PAD_MIC2;

		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Pad Mic 1",
			.index = i,
			.info = snd_ctl_boolean_mono_info,
			.get = bf_phantom_get,
			.put = bf_phantom_put,
			.private_value = bit,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
	}

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Instrument Ref Level",
		.info = bf_reflevel_info,
		.get = bf_reflevel_get,
		.put = bf_reflevel_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	for (i = 0; i < 4; i++) {
		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Mic 1 Capture Volume",
			.index = i,
			.access = SNDRV_CTL_ELEM_ACCESS_READWRITE |
				  SNDRV_CTL_ELEM_ACCESS_TLV_READ,
			.info = bf_gain_info,
			.get = bf_gain_get,
			.put = bf_gain_put,
			.tlv.p = bf_gain_tlv,
			.private_value = i,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
		chip->gain_kctl[i] = kctl;
	}
	return 0;
}

static int bf_pitch_info(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = -50;		/* -5.0 % */
	uinfo->value.integer.max = 50;		/* +5.0 % */
	uinfo->value.integer.step = 1;		/* 0.1 % */
	return 0;
}

static int bf_pitch_get(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->pitch;
	return 0;
}

static int bf_pitch_put(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	long np = ucontrol->value.integer.value[0];
	int p, ret = 0;

	if (np < -50 || np > 50)
		return -EINVAL;
	p = np;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (p == chip->pitch)
		return ret;

	/* The DDS quad is a ratio on top of the family rate, the same at
	 * every sample rate; bf_pitch_write() sends it with the settings
	 * keepalive that commits it.
	 */
	ret = bf_pitch_write(chip, p);
	if (ret < 0) {
		/* The device applies the banks it holds at the next settings
		 * write, whatever that is for: do not leave new ones there.
		 */
		bf_pitch_write(chip, chip->pitch);
		return ret;
	}
	chip->pitch = p;
	return 1;
}

static int bf_loopback_get(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = kctl->private_value;

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->loopback[out];
	return 0;
}

/* Write the full 30-channel loopback map: pair (2*out, 2*out+1) at
 * `on` (0x0001/0x0000), all other channels cleared - exactly what
 * TotalMix sends on every loopback toggle (cap_loopback2.pcap).  The
 * full-map write is also the reliable OFF (the old per-pair write
 * sometimes failed to disengage on the hardware).
 */
int bf_loopback_write_map(struct snd_usb_babyface *chip, int out,
			  bool on)
{
	int ch, ret;

	for (ch = 0; ch < BF_LOOPBACK_CHANNELS; ch++) {
		u16 val = (on && (ch == out * 2 || ch == out * 2 + 1))
			  ? 0x0001 : 0x0000;

		ret = bf_vendor_write(chip, BF_REQ_LOOPBACK, val, ch);
		if (ret < 0)
			return ret;
	}
	return 0;
}

static int bf_loopback_put(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = kctl->private_value;
	bool on = ucontrol->value.integer.value[0];
	int prev = -1, notify = -1;
	int i, ret = 0;

	scoped_guard(mutex, &chip->mutex) {
		if (chip->shutdown)
			return -ENODEV;
		if (on == chip->loopback[out])
			return 0;
		for (i = 0; i < 6; i++)
			if (chip->loopback[i])
				prev = i;
		ret = bf_loopback_write_map(chip, out, on);
		if (ret < 0) {
			/* Back to the old map, as far as it goes. */
			bf_loopback_write_map(chip, prev, prev >= 0);
			return ret;
		}
		/* Single-active model (TotalMix writes one pair at 0x0001,
		 * the rest 0x0000): toggling one output clears the others.
		 * The cleared one did not get its own put(), so tell user
		 * space.
		 */
		memset(chip->loopback, 0, sizeof(chip->loopback));
		chip->loopback[out] = on;
		if (on && prev >= 0 && prev != out)
			notify = prev;
		ret = 1;
	}
	if (notify >= 0 && chip->loopback_kctl[notify])
		snd_ctl_notify(chip->card, SNDRV_CTL_EVENT_MASK_VALUE,
			       &chip->loopback_kctl[notify]->id);
	return ret;
}

/* The AN1/2 link and the AN 1>2 copy share one word, sent with wIndex
 * 0x1000 for either of them, as TotalMix does.
 */
int bf_routing_write(struct snd_usb_babyface *chip, bool linked, bool an12)
{
	int ret;

	ret = bf_vendor_write(chip, BF_REQ_PREAMP,
			      (linked ? 0x0400 : 0x0000) |
			      (an12 ? 0x1000 : 0x0000), 0x1000);
	if (ret < 0)
		return ret;
	return bf_preamp_commit(chip);
}

static int bf_an12_get(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->an12;
	return 0;
}

static int bf_an12_put(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	bool an12 = ucontrol->value.integer.value[0];
	int ret;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (an12 == chip->an12)
		return 0;
	ret = bf_routing_write(chip, chip->linked, an12);
	if (ret < 0) {
		bf_routing_write(chip, chip->linked, chip->an12);
		return ret;
	}
	chip->an12 = an12;
	return 1;
}

/* Clock source (PROTOCOL.md "Clock source / no-lock state",
 * hardware-verified 2026-08-22, clktest.c): NOT a register write at
 * all - only the BF_REG_KEEPALIVE_SETTINGS word changes (bit 2 =
 * Optical). Matches the naming TuxMix's ALSA backend already looks
 * for ("Sample Clock Source", the same name found on the stock
 * snd-usb-audio Class-Compliant driver) so it picks this control up
 * with zero changes on that side.
 */
static const char *const bf_clock_texts[] = {
	"Internal", "Optical In", NULL
};

static int bf_clock_info(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, 2, bf_clock_texts);
}

static int bf_clock_get(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.enumerated.item[0] = chip->clock_optical ? 1 : 0;
	return 0;
}

static int bf_clock_put(struct snd_kcontrol *kctl,
			struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	unsigned int item = ucontrol->value.enumerated.item[0];
	bool optical;
	int ret = 0;

	if (item > 1)
		return -EINVAL;
	optical = item;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (optical == chip->clock_optical)
		return 0;
	chip->clock_optical = optical;
	ret = bf_settings_write(chip);
	if (ret < 0) {
		chip->clock_optical = !optical;
		bf_settings_write(chip);
		return ret;
	}
	return 1;
}

/* CUE: Main (PH3/4) plays another output pair's submix, as TotalMix
 * FX's CUE button on an output strip does.  TotalMix rewrites Main's
 * crosspoint block with the cued output's levels, and with Main's own
 * when CUE is released (usbmon, 2026-11-26).  Cueing Main itself is the
 * same as Off.
 */
static const char *const bf_cue_texts[] = {
	"Off", "AN1/2", "PH3/4", "AS1/2", "ADAT3/4", "ADAT5/6", "ADAT7/8", NULL
};

static int bf_cue_info(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, 7, bf_cue_texts);
}

static int bf_cue_get(struct snd_kcontrol *kctl,
		      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.enumerated.item[0] = chip->cue;
	return 0;
}

/* Main's block from the cache of the output that feeds it. */
static int bf_cue_write(struct snd_usb_babyface *chip)
{
	int feed = bf_main_feed(chip);
	int src, ret;

	for (src = 0; src < 14; src++) {
		ret = bf_xpoint_wire(chip, chip->main_out, feed, src,
				     chip->xpoint[feed][src][0],
				     chip->xpoint[feed][src][1]);
		if (ret < 0)
			return ret;
	}
	return 0;
}

static int bf_cue_put(struct snd_kcontrol *kctl,
		      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	unsigned int item = ucontrol->value.enumerated.item[0];
	u8 old;
	int ret;

	if (item > 6)
		return -EINVAL;
	/* Cueing Main is no cue at all. */
	if (item == chip->main_out + 1)
		item = 0;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (item == chip->cue)
		return 0;
	old = chip->cue;
	chip->cue = item;
	ret = bf_cue_write(chip);
	if (ret < 0) {
		/* Back to the old feed, on the wire too as far as it goes. */
		chip->cue = old;
		bf_cue_write(chip);
		return ret;
	}
	return 1;
}

/* Optical Out format: bit 10 of the same BF_REG_KEEPALIVE_SETTINGS
 * word (PROTOCOL.md, LINUX-VALIDATION.md section 7).  The single optical
 * port carries ADAT by default; S/PDIF mode uses only AS1/2.  Like the
 * clock source, this is not a register write of its own.
 */
static const char *const bf_optical_texts[] = {
	"ADAT", "S/PDIF", NULL
};

static int bf_optical_info(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, 2, bf_optical_texts);
}

static int bf_optical_get(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.enumerated.item[0] = chip->optical_spdif ? 1 : 0;
	return 0;
}

static int bf_optical_put(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	unsigned int item = ucontrol->value.enumerated.item[0];
	bool spdif;
	int ret = 0;

	if (item > 1)
		return -EINVAL;
	spdif = item;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (spdif == chip->optical_spdif)
		return 0;
	chip->optical_spdif = spdif;
	ret = bf_settings_write(chip);
	if (ret < 0) {
		chip->optical_spdif = !spdif;
		bf_settings_write(chip);
		return ret;
	}
	return 1;
}

/* Host FX: TotalMix FX runs its reverb and echo on the host.  The unit
 * sends the FX bus on capture channels 13/14 and, while this is on, mixes
 * playback channels 13/14 into the outputs as the FX return (each output's
 * FX Return sets how much).  So an application can run an effect between
 * the two.  Off by default: those playback channels are silent otherwise,
 * but an application that plays 14 channels of something else would be
 * heard.  The unit keeps it across sessions, and so does a driver reload,
 * so each session start sends it, on or off.
 */
int bf_host_fx_write(struct snd_usb_babyface *chip)
{
	return bf_vendor_write(chip, chip->host_fx ? BF_REQ_SESSION_ARM :
			       BF_REQ_SESSION_DISARM, BF_ARM_HOST_FX, 0x0000);
}

static int bf_host_fx_get(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->host_fx;
	return 0;
}

static int bf_host_fx_put(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	bool on = ucontrol->value.integer.value[0];
	int ret;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (on == chip->host_fx)
		return 0;
	chip->host_fx = on;
	/* Without a session it goes out with the next one. */
	if (!READ_ONCE(chip->streaming))
		return 1;
	ret = bf_host_fx_write(chip);
	if (ret < 0) {
		chip->host_fx = !on;
		bf_host_fx_write(chip);
		return ret;
	}
	return 1;
}

/* EQ for Record: whether the strips' EQ also acts on the capture path
 * (the Windows settings dialog's box, on by default).  Bit 6 of the
 * settings word, set when the box is cleared.
 */
static int bf_eq_record_get(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = !chip->eq_not_recorded;
	return 0;
}

static int bf_eq_record_put(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	bool not_recorded = !ucontrol->value.integer.value[0];
	int ret;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (not_recorded == chip->eq_not_recorded)
		return 0;
	chip->eq_not_recorded = not_recorded;
	ret = bf_settings_write(chip);
	if (ret < 0) {
		chip->eq_not_recorded = !not_recorded;
		bf_settings_write(chip);
		return ret;
	}
	return 1;
}

/* Meter Post FX: whether the unit's input meters show the level after
 * the strips' EQ, as TotalMix FX's "post FX" option (off by default).
 */
static int bf_meter_post_fx_write(struct snd_usb_babyface *chip)
{
	return bf_vendor_write(chip, BF_REQ_PREAMP,
			       chip->meter_post_fx ? BF_PREAMP_METER_POST_FX : 0,
			       BF_PREAMP_METER_POST_FX);
}

static int bf_meter_post_fx_get(struct snd_kcontrol *kctl,
				struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->meter_post_fx;
	return 0;
}

static int bf_meter_post_fx_put(struct snd_kcontrol *kctl,
				struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	bool on = ucontrol->value.integer.value[0];
	int ret;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (on == chip->meter_post_fx)
		return 0;
	chip->meter_post_fx = on;
	ret = bf_meter_post_fx_write(chip);
	if (ret < 0) {
		chip->meter_post_fx = !on;
		bf_meter_post_fx_write(chip);
		return ret;
	}
	return 1;
}

static int bf_link_get(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->linked;
	return 0;
}

static int bf_link_put(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	bool linked = ucontrol->value.integer.value[0];
	int ret;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (linked == chip->linked)
		return 0;
	ret = bf_routing_write(chip, linked, chip->an12);
	if (ret < 0) {
		bf_routing_write(chip, chip->linked, chip->an12);
		return ret;
	}
	chip->linked = linked;
	return 1;
}

/* DIM: 20 dB off the Main master (both registers, see bf_dim_step()),
 * then the 0x17 wIdx=0x2000 flag; release writes the plain master.
 * The master cache keeps the real volume.  TotalMix dims whichever
 * output its Main Out names (Phones out of the box, see "Main Out").
 * The flag is what the unit's DIM LEDs follow, and it does not depend on
 * the output: with Main on AN1/2 the 0x17 readback shows DIM (byte 1,
 * 0x20) as soon as the flag is set (Pro FS, 2026-12-30).  TotalMix sets
 * it only while Main is PH3/4 (usbmon, 2026-12-04), which leaves the
 * LEDs dark for a DIM of any other Main.
 */
static int bf_dim_get(struct snd_kcontrol *kctl,
		      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->dim;
	return 0;
}

/* DIM's registers.  The caller holds chip->mutex. */
int bf_dim_apply(struct snd_usb_babyface *chip, bool on)
{
	int m = chip->main_out;
	int ret;

	lockdep_assert_held(&chip->mutex);
	ret = bf_master_write(chip, m, chip->muted[m], on ? chip->dim_steps : 0,
			      chip->master[m][0], chip->master[m][1]);
	if (ret < 0)
		return ret;
	return bf_vendor_write(chip, BF_REQ_PREAMP,
			       on ? 0x2000 : 0x0000, 0x2000);
}

static int bf_dim_put(struct snd_kcontrol *kctl,
		      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	bool on = ucontrol->value.integer.value[0];
	int ret = 0;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (on == chip->dim)
		return 0;
	ret = bf_dim_apply(chip, on);
	if (ret < 0) {
		bf_dim_apply(chip, chip->dim);
		return ret;
	}
	chip->dim = on;
	return 1;
}

/* Dim Level: how much DIM takes off, in dB (TotalMix FX's Mixer Settings,
 * "Main Out Dim", -20 dB by default).  The cut is kept in master steps
 * (two per dB); changing it with DIM engaged re-writes the Phones master.
 */
static int bf_dim_level_info(struct snd_kcontrol *kctl,
			     struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = BF_DIM_LEVEL_MAX_DB;
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_dim_level_get(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->dim_steps / 2;
	return 0;
}

static int bf_dim_level_put(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	long db = ucontrol->value.integer.value[0];
	u16 old;
	int ret = 0;

	if (db < 0 || db > BF_DIM_LEVEL_MAX_DB)
		return -EINVAL;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (db * 2 == chip->dim_steps)
		return 0;
	old = chip->dim_steps;
	chip->dim_steps = db * 2;
	if (chip->dim) {
		ret = bf_dim_apply(chip, true);
		if (ret < 0) {
			chip->dim_steps = old;
			bf_dim_apply(chip, true);
			return ret;
		}
	}
	return 1;
}

static int bf_fxr_write(struct snd_usb_babyface *chip, int out, u16 v);

/* Main's stereo sources and FX return, from the cache of the output that
 * feeds it, for a Main Mono change.
 */
static int bf_main_stereo_write(struct snd_usb_babyface *chip)
{
	int main = chip->main_out, feed = bf_main_feed(chip);
	int src, ret;

	for (src = BF_SRC_STEREO; src < 14; src++) {
		ret = bf_xpoint_wire(chip, main, feed, src,
				     chip->xpoint[feed][src][0],
				     chip->xpoint[feed][src][1]);
		if (ret < 0)
			return ret;
	}
	return bf_fxr_write(chip, main, chip->fxr[main]);
}

/* Main Mono: TotalMix FX's mono button on the control room.  It sums the
 * stereo sources into the Main pair by taking their width to 0 for that
 * output only: each source's own width (see below) stays what it is for
 * every other output.  Measured: switching it on writes the Main
 * crosspoints of PB3 and PB4 at 0x1000 on both sides, off writes
 * 0x2000 / 0 back; the FX return goes the same way (usbmon, 2026-12-05,
 * cells 0x4c/0x4d/0x66/0x67), and with Main on AN1/2 it is AN1/2's
 * block.  See bf_xpoint_write().
 */
static int bf_main_mono_get(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->main_mono;
	return 0;
}

static int bf_main_mono_put(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	bool on = ucontrol->value.integer.value[0];
	int ret;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (on == chip->main_mono)
		return 0;
	chip->main_mono = on;
	/* Main's block, whichever submix feeds it (see CUE). */
	ret = bf_main_stereo_write(chip);
	if (ret < 0) {
		chip->main_mono = !on;
		bf_main_stereo_write(chip);
		return ret;
	}
	return 1;
}

/* Width of a stereo source (TotalMix FX's width knob, -1.00..+1.00 in
 * hundredths): +1.00 is plain stereo, 0 is mono, -1.00 swaps the sides.
 * It is a property of the source, so it applies to the source's
 * crosspoints into every output; see bf_xpoint_write().
 */
static int bf_xwidth_info(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = -BF_WIDTH_STEREO;
	uinfo->value.integer.max = BF_WIDTH_STEREO;
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_xwidth_get(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->xwidth[kctl->private_value];
	return 0;
}

static int bf_xwidth_put(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int src = kctl->private_value;
	long w = ucontrol->value.integer.value[0];
	int ret;
	s8 old;

	if (w < -BF_WIDTH_STEREO || w > BF_WIDTH_STEREO)
		return -EINVAL;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (w == chip->xwidth[src])
		return 0;
	old = chip->xwidth[src];
	chip->xwidth[src] = w;
	ret = bf_pair_write(chip, src);
	if (ret < 0) {
		chip->xwidth[src] = old;
		bf_pair_write(chip, src);
		return ret;
	}
	return 1;
}

int babyface_create_xwidths(struct snd_usb_babyface *chip)
{
	int src, err;

	/* "AN1/2 Width", "AS1/2 Width", "PB1 Width"... */
	for (src = 0; src < 14; src += src < BF_SRC_STEREO ? 2 : 1) {
		err = bf_add_named(chip, &(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Width",
			.info = bf_xwidth_info,
			.get = bf_xwidth_get,
			.put = bf_xwidth_put,
			.private_value = src,
		}, bf_pair_name(src), NULL);
		if (err < 0)
			return err;
	}
	return 0;
}

/* One side of a source's FX send, for the level `v` of its control.  A
 * stereo source has it on both sides (its left channel goes to the left
 * one, its right channel to the right).  A mono input goes to the middle,
 * unless its pair is sent as stereo: then the odd input goes to the left
 * only and the even one to the right only, at the full level.  As
 * TotalMix FX writes it (cap_an2.pcap, AN1/2 split then linked, at 0 dB):
 *	split	AN1 0x0b5c / 0x0b5c	AN2 0x0b5c / 0x0b5c
 *	linked	AN1 0x1000 / 0		AN2 0 / 0x1000
 */
static u16 bf_fxs_side(int src, u16 v, bool stereo, bool left)
{
	if (src >= BF_SRC_STEREO)
		return v;
	if (stereo)
		return left == !(src & 1) ? v : 0;
	return (u16)(((u32)v * BF_FX_SEND_CENTER + BF_FX_SEND_TOP / 2) /
		     BF_FX_SEND_TOP);
}

static int bf_fxs_write(struct snd_usb_babyface *chip, int src, u16 v)
{
	bool stereo = src < BF_SRC_STEREO && chip->fxs_stereo[src / 2];

	return bf_xpoint_write(chip, BF_OUT_FX, src,
			       bf_fxs_side(src, v, stereo, true),
			       bf_fxs_side(src, v, stereo, false));
}

static int bf_fx_send_info(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = 0x1000;
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_fx_send_get(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->fxs[0];
	return 0;
}

static int bf_fx_send_put(struct snd_kcontrol *kctl,
			  struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	long nv = ucontrol->value.integer.value[0];
	u16 v;
	int ret = 0;

	/* Check before narrowing (a value >= 0x10000 would wrap to a
	 * passing u16); see bf_master_put().
	 */
	if (nv < 0 || nv > 0x1000)
		return -EINVAL;
	v = nv;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (v == chip->fxs[0])
		return 0;
	ret = bf_fxs_write(chip, 0, v);
	if (ret < 0) {
		bf_fxs_write(chip, 0, chip->fxs[0]);
		return ret;
	}
	chip->fxs[0] = v;
	return 1;
}

/* FX send, per source: TotalMix FX's "send FX" knob of every input and
 * playback strip.  It is the source's crosspoint into the FX bus, the block
 * after the six outputs (0x0138 on), with the same level on both sides:
 * the AN 1/2 playback strip writes PB1 at 0x0144 / 0x015f (AN1-4 have
 * their own placement, see bf_fxs_side()).  0 dB is
 * 0x1000 and the level is linear in amplitude (-1.5 dB 0x0d76, -5.5 dB
 * 0x087e, -61.5 dB 0x0003).  "FX Send Volume" above is the AN1 one.
 */
static int bf_fxs_info(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = BF_FX_SEND_TOP;
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_fxs_get(struct snd_kcontrol *kctl,
		      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->fxs[kctl->private_value];
	return 0;
}

static int bf_fxs_put(struct snd_kcontrol *kctl,
		      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int src = kctl->private_value;
	long nv = ucontrol->value.integer.value[0];
	int ret;

	if (nv < 0 || nv > BF_FX_SEND_TOP)
		return -EINVAL;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (nv == chip->fxs[src])
		return 0;
	ret = bf_fxs_write(chip, src, nv);
	if (ret < 0) {
		bf_fxs_write(chip, src, chip->fxs[src]);
		return ret;
	}
	chip->fxs[src] = nv;
	return 1;
}

/* Whether an analog input pair reaches the FX bus as a stereo source, its
 * two inputs left and right, as TotalMix FX does with a linked pair.  Off
 * by default: a single microphone belongs in the middle.  It is apart from
 * "AN1/2 Link", which is on by default and has no AN3/4 counterpart.
 */
static int bf_fxs_stereo_get(struct snd_kcontrol *kctl,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->fxs_stereo[kctl->private_value];
	return 0;
}

static int bf_fxs_stereo_write(struct snd_usb_babyface *chip, int pair)
{
	int ret;

	ret = bf_fxs_write(chip, pair * 2, chip->fxs[pair * 2]);
	if (ret < 0)
		return ret;
	return bf_fxs_write(chip, pair * 2 + 1, chip->fxs[pair * 2 + 1]);
}

static int bf_fxs_stereo_put(struct snd_kcontrol *kctl,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	bool on = ucontrol->value.integer.value[0];
	int pair = kctl->private_value;
	int ret;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (on == chip->fxs_stereo[pair])
		return 0;
	chip->fxs_stereo[pair] = on;
	ret = bf_fxs_stereo_write(chip, pair);
	if (ret < 0) {
		chip->fxs_stereo[pair] = !on;
		bf_fxs_stereo_write(chip, pair);
		return ret;
	}
	return 1;
}

/* FX return, per output: the "return FX" knob of an output strip.  The
 * return is a stereo source (FX L / FX R, idx 24 and 25) on every output's
 * block; at plain stereo TotalMix FX writes FX L into the left side and FX R
 * into the right one, with the same level.  0 dB is 0x4000, the +6 dB of the
 * mixer's scale (-50 dB 0x0033, -43 dB 0x0074).  Main Mono sums it like any
 * stereo source: all four registers, at half level.
 */
static int bf_fxr_write(struct snd_usb_babyface *chip, int out, u16 v)
{
	u16 base_l = BF_REG_XPOINT_BASE_L + BF_REG_XPOINT_STRIDE * out;
	u16 base_r = BF_REG_XPOINT_BASE_R + BF_REG_XPOINT_STRIDE * out;
	int w = (chip->main_mono && out == chip->main_out) ? 0 : BF_WIDTH_STEREO;
	int ret;

	ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, bf_width_part(v, w),
			      base_l + BF_FXR_IDX_L);
	if (ret < 0)
		return ret;
	ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, bf_width_part(v, -w),
			      base_l + BF_FXR_IDX_R);
	if (ret < 0)
		return ret;
	ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, bf_width_part(v, -w),
			      base_r + BF_FXR_IDX_L);
	if (ret < 0)
		return ret;
	return bf_vendor_write(chip, BF_REQ_CROSSPOINT, bf_width_part(v, w),
			       base_r + BF_FXR_IDX_R);
}

/* Main Out: the output pair that is Main, TotalMix FX's control room
 * "assign > Main Out" (PH3/4 out of the box).  Choosing it writes
 * nothing (usbmon, 2026-12-04); DIM, CUE and Main Mono then act on the
 * chosen pair, as measured with Main on AN1/2.  One that is engaged moves
 * with Main: the old pair gets its own master and submix back, the new
 * one takes DIM, the cued submix and the mono sum.  A CUE of the new Main
 * itself ends.
 */
static const char *const bf_main_out_texts[] = {
	"AN1/2", "PH3/4", "AS1/2", "ADAT3/4", "ADAT5/6", "ADAT7/8", NULL
};

static int bf_main_out_info(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, 6, bf_main_out_texts);
}

static int bf_main_out_get(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.enumerated.item[0] = chip->main_out;
	return 0;
}

/* Main's block (sources and FX return) from the cache: the feed's
 * submix, summed if Main Mono is on.
 */
static int bf_main_block_write(struct snd_usb_babyface *chip)
{
	int ret = bf_cue_write(chip);

	if (ret < 0)
		return ret;
	return bf_fxr_write(chip, chip->main_out, chip->fxr[chip->main_out]);
}

static int bf_main_move(struct snd_usb_babyface *chip, u8 to)
{
	bool dim = chip->dim, mono = chip->main_mono;
	u8 cue = chip->cue, from = chip->main_out;
	bool block = mono || cue;
	int ret;

	if (dim) {
		ret = bf_dim_apply(chip, false);
		if (ret < 0) {
			bf_dim_apply(chip, true);
			return ret;
		}
	}
	if (block) {
		chip->main_mono = false;
		chip->cue = 0;
		ret = bf_main_block_write(chip);
		if (ret < 0)
			goto undo;
	}
	chip->main_out = to;
	chip->cue = cue == to + 1 ? 0 : cue;
	chip->main_mono = mono;
	if (block) {
		ret = bf_main_block_write(chip);
		if (ret < 0)
			goto undo;
	}
	if (dim) {
		ret = bf_dim_apply(chip, true);
		if (ret < 0)
			goto undo;
	}
	return 0;
undo:
	/* Back to the old Main, on the wire too as far as it goes: the new
	 * pair may hold DIM, the cued submix or the mono sum already.
	 */
	chip->main_out = from;
	chip->cue = cue;
	chip->main_mono = mono;
	if (block) {
		bf_mix_write(chip, to);
		bf_fxr_write(chip, to, chip->fxr[to]);
		bf_main_block_write(chip);
	}
	if (dim) {
		bf_master_write(chip, to, chip->muted[to], 0,
				chip->master[to][0], chip->master[to][1]);
		bf_dim_apply(chip, true);
	}
	return ret;
}

static int bf_main_out_put(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	unsigned int item = ucontrol->value.enumerated.item[0];
	u8 cue;
	int ret;

	if (item > 5)
		return -EINVAL;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (item == chip->main_out)
		return 0;
	cue = chip->cue;
	ret = bf_main_move(chip, item);
	if (ret < 0)
		return ret;
	if (chip->cue != cue && chip->cue_kctl)
		snd_ctl_notify(chip->card, SNDRV_CTL_EVENT_MASK_VALUE,
			       &chip->cue_kctl->id);
	return 1;
}

static int bf_fxr_info(struct snd_kcontrol *kctl,
		       struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = BF_FX_RETURN_TOP;
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_fxr_get(struct snd_kcontrol *kctl,
		      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	guard(mutex)(&chip->mutex);
	ucontrol->value.integer.value[0] = chip->fxr[kctl->private_value];
	return 0;
}

static int bf_fxr_put(struct snd_kcontrol *kctl,
		      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int out = kctl->private_value;
	long nv = ucontrol->value.integer.value[0];
	int ret;

	if (nv < 0 || nv > BF_FX_RETURN_TOP)
		return -EINVAL;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (nv == chip->fxr[out])
		return 0;
	ret = bf_fxr_write(chip, out, nv);
	if (ret < 0) {
		bf_fxr_write(chip, out, chip->fxr[out]);
		return ret;
	}
	chip->fxr[out] = nv;
	return 1;
}

/* The FX return is a source of the FX send block as well (idx 24 and 25,
 * as in every output's block), and nothing ever wrote it there.  Measured
 * on a Pro FS (2026-12-18): the unit had FX L -> L and FX R -> R at
 * 0x2000 (0 dB) in that block, so with Host FX Switch on, playback 13/14
 * came straight back on capture 13/14 and a host effect fed its own input
 * (an echo got extra repeats 19.5 ms after each one).  Writing 0 to the
 * four cells removed the loop and left the sends to the FX bus as they
 * were.  TotalMix FX has no control for this path.
 */
static int bf_fx_bus_return_off(struct snd_usb_babyface *chip)
{
	u16 base_l = BF_REG_XPOINT_BASE_L + BF_REG_XPOINT_STRIDE * BF_OUT_FX;
	u16 base_r = BF_REG_XPOINT_BASE_R + BF_REG_XPOINT_STRIDE * BF_OUT_FX;
	const u16 cells[] = {
		base_l + BF_FXR_IDX_L, base_l + BF_FXR_IDX_R,
		base_r + BF_FXR_IDX_L, base_r + BF_FXR_IDX_R,
	};
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(cells); i++) {
		ret = bf_vendor_write(chip, BF_REQ_CROSSPOINT, 0, cells[i]);
		if (ret < 0)
			return ret;
	}
	return 0;
}

/* Write every FX level back, after a reset or a resume.  chip->mutex held. */
int bf_fx_restore(struct snd_usb_babyface *chip)
{
	int i, ret;

	for (i = 0; i < 14; i++) {
		ret = bf_fxs_write(chip, i, chip->fxs[i]);
		if (ret < 0)
			return ret;
	}
	for (i = 0; i < 6; i++) {
		ret = bf_fxr_write(chip, i, chip->fxr[i]);
		if (ret < 0)
			return ret;
	}
	return bf_fx_bus_return_off(chip);
}

int babyface_create_fx_levels(struct snd_usb_babyface *chip)
{
	static const char * const out_names[6] = {
		"AN1/2", "PH3/4", "AS1/2", "ADAT3/4", "ADAT5/6", "ADAT7/8"
	};
	struct snd_kcontrol *kctl;
	char name[SNDRV_CTL_ELEM_ID_NAME_MAXLEN];
	int i, err;

	for (i = 0; i < 14; i++) {
		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "FX Send",
			.info = bf_fxs_info,
			.get = bf_fxs_get,
			.put = bf_fxs_put,
			.private_value = i,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		/* "AN1 FX Send", "PB1 FX Send"... */
		scnprintf(name, sizeof(name), "%s FX Send", bf_sources[i].name);
		strscpy(kctl->id.name, name, sizeof(kctl->id.name));
		if (!kctl)
			return -ENOMEM;
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
	}
	for (i = 0; i < 2; i++) {
		static const char * const stereo_names[2] = {
			"AN1/2 FX Send Stereo Switch",
			"AN3/4 FX Send Stereo Switch",
		};

		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = stereo_names[i],
			.info = snd_ctl_boolean_mono_info,
			.get = bf_fxs_stereo_get,
			.put = bf_fxs_stereo_put,
			.private_value = i,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
	}
	for (i = 0; i < 6; i++) {
		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "FX Return",
			.info = bf_fxr_info,
			.get = bf_fxr_get,
			.put = bf_fxr_put,
			.private_value = i,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		/* "AN1/2 FX Return", "PH3/4 FX Return"... */
		scnprintf(name, sizeof(name), "%s FX Return", out_names[i]);
		strscpy(kctl->id.name, name, sizeof(kctl->id.name));
		if (!kctl)
			return -ENOMEM;
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
	}
	return 0;
}

int babyface_create_flags(struct snd_usb_babyface *chip)
{
	struct snd_kcontrol *kctl;
	int i, err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Varispeed Pitch",
		.info = bf_pitch_info,
		.get = bf_pitch_get,
		.put = bf_pitch_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	for (i = 0; i < 6; i++) {
		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Loopback Switch",
			.index = i,
			.info = snd_ctl_boolean_mono_info,
			.get = bf_loopback_get,
			.put = bf_loopback_put,
			.private_value = i,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
		chip->loopback_kctl[i] = kctl;
	}

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "AN 1>2 Switch",
		.info = snd_ctl_boolean_mono_info,
		.get = bf_an12_get,
		.put = bf_an12_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Sample Clock Source",
		.info = bf_clock_info,
		.get = bf_clock_get,
		.put = bf_clock_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Cue",
		.info = bf_cue_info,
		.get = bf_cue_get,
		.put = bf_cue_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;
	chip->cue_kctl = kctl;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Main Out",
		.info = bf_main_out_info,
		.get = bf_main_out_get,
		.put = bf_main_out_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Optical Out Format",
		.info = bf_optical_info,
		.get = bf_optical_get,
		.put = bf_optical_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Host FX Switch",
		.info = snd_ctl_boolean_mono_info,
		.get = bf_host_fx_get,
		.put = bf_host_fx_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "EQ for Record Switch",
		.info = snd_ctl_boolean_mono_info,
		.get = bf_eq_record_get,
		.put = bf_eq_record_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Meter Post FX Switch",
		.info = snd_ctl_boolean_mono_info,
		.get = bf_meter_post_fx_get,
		.put = bf_meter_post_fx_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "AN1/2 Link Switch",
		.info = snd_ctl_boolean_mono_info,
		.get = bf_link_get,
		.put = bf_link_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Dim Switch",
		.info = snd_ctl_boolean_mono_info,
		.get = bf_dim_get,
		.put = bf_dim_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Dim Level",
		.info = bf_dim_level_info,
		.get = bf_dim_level_get,
		.put = bf_dim_level_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Main Mono Switch",
		.info = snd_ctl_boolean_mono_info,
		.get = bf_main_mono_get,
		.put = bf_main_mono_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "FX Send Volume",
		.info = bf_fx_send_info,
		.get = bf_fx_send_get,
		.put = bf_fx_send_put,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;

	return 0;
}

/* Control indices in chip->panel_kctl[] (for snd_ctl_notify). */
enum {
	BF_PANEL_KCTL_BUTTON,
	BF_PANEL_KCTL_WHEEL,
	BF_PANEL_KCTL_IN,
	BF_PANEL_KCTL_OUT,
	BF_PANEL_KCTL_MIX,
	BF_PANEL_KCTL_DIM,
	BF_PANEL_KCTL_NUM,
};

static const char *const bf_panel_in_texts[] = {
	"Unknown", "Ch 1/2", "Ch 3/4", "Opt", NULL
};

static const char *const bf_panel_out_texts[] = {
	"Unknown", "Ch 1/2", "Phones", "Opt", NULL
};

static const char *const bf_panel_select_texts[] = {
	"Left", "Right", "Both", "None", "Unknown", NULL
};

/* byte3 button flash -> event code (0 = none).  The idle byte3 is 0x40;
 * a press flashes the value below the base for one or two poll frames.
 */
static int bf_panel_button_decode(u8 flash)
{
	switch (flash) {
	case BF_PANEL_FLASH_IN:		return BF_PANEL_BTN_IN;
	case BF_PANEL_FLASH_SET:	return BF_PANEL_BTN_SET;
	case BF_PANEL_FLASH_MIX:	return BF_PANEL_BTN_MIX;
	case BF_PANEL_FLASH_OUT:	return BF_PANEL_BTN_OUT;
	case BF_PANEL_FLASH_SELECT:	return BF_PANEL_BTN_SELECT;
	case BF_PANEL_FLASH_DIM:	return BF_PANEL_BTN_DIM;
	default:			return BF_PANEL_BTN_NONE;
	}
}

/* (byte2 >> 4) & 7 = IN position 4/5/6 -> enum index (0 = not in range). */
static int bf_panel_in_decode(u8 nib)
{
	switch (nib) {
	case BF_PANEL_IN_CH12:		return 1;
	case BF_PANEL_IN_CH34:		return 2;
	case BF_PANEL_IN_OPT:		return 3;
	default:			return 0;
	}
}

/* byte1 & 7 = OUT position.  0/1/2 for physical Ch 1/2 / Phones / Opt,
 * LED-correlated capture, hardware-verified on both an original
 * Babyface Pro and the Pro FS.
 */
static int bf_panel_out_decode(u8 v)
{
	switch (v) {
	case 0x00:
	case BF_PANEL_OUT_CH12:		return 1;
	case 0x01:
	case BF_PANEL_OUT_PHONES:	return 2;
	case 0x02:
	case BF_PANEL_OUT_OPT:		return 3;
	default:			return 0;
	}
}

/* MIX-mode VU display law - monitoring dBx2 -> the 0x1A 0x000A display
 * value.  Piecewise-linear through the captured (dB, display) points
 * (cap_mix.pcap 2026-08-23: (-62,0) (-54,1) (-48,2) (-42.5,3)
 * (-35,4) (-28.4,5); cap_panel.pcap: (-7.4,10) (-6.7,11)
 * (-4.6,12)) - a log-ish VU scale (coarse at the bottom, ~1.4 dB/step
 * near 0).  The -28..-8 dB middle is interpolated: no capture covers
 * it yet.
 */
static int bf_mix_display(int db2)
{
	static const struct {
		s16 db2;
		u8 disp;
	} pts[] = {
		{ -124, 0 }, { -108, 1 }, {  -96, 2 }, {  -85, 3 },
		{  -70, 4 }, {  -57, 5 }, {  -15, 10 }, {  -13, 11 },
		{   -9, 12 },
	};
	int i;

	if (db2 <= pts[0].db2)
		return 0;
	for (i = 0; i < ARRAY_SIZE(pts) - 1; i++) {
		if (db2 <= pts[i + 1].db2) {
			u32 num = (u32)(db2 - pts[i].db2) *
				  (u32)(pts[i + 1].disp - pts[i].disp);
			u32 den = pts[i + 1].db2 - pts[i].db2;

			return pts[i].disp + (int)((num + den / 2) / den);
		}
	}
	/* Above -4.6 dB: keep the last slope (2 dB/step) up to +6 dB. */
	return pts[ARRAY_SIZE(pts) - 1].disp +
	       clamp((db2 - pts[ARRAY_SIZE(pts) - 1].db2) / 4, 0, 12);
}

/* Tell ALSA clients that the front panel changed a mixer control. */
static void bf_panel_notify_kctl(struct snd_usb_babyface *chip,
				 struct snd_kcontrol *kctl)
{
	if (kctl)
		snd_ctl_notify(chip->card, SNDRV_CTL_EVENT_MASK_VALUE, &kctl->id);
}

/* The selection of the IN pair now shown, from panel_sel[]. */
static void bf_panel_sel_load(struct snd_usb_babyface *chip)
{
	int pair = READ_ONCE(chip->panel_in) - 1;
	int sel = pair >= 0 && pair < 3 ? chip->panel_sel[pair] : -1;

	chip->panel_select_known = sel >= 0;
	WRITE_ONCE(chip->panel_select, sel >= 0 ? sel : 3);
}

/* SET and the wheel have no channel to act on while the selection is not
 * known: say so once, since the cause is not visible from the unit.
 */
static void bf_panel_sel_hint(struct snd_usb_babyface *chip)
{
	if (!chip->panel_select_known)
		dev_info_once(&chip->dev->dev,
			      "front panel: the SELECT channel selection is not known (the unit keeps it, and the driver cannot read it), so SET does nothing and the wheel changes nothing; press SELECT to see it, then set the \"Front Panel Selection\" control of the IN pair shown (index 0 = Ch 1/2) to match\n");
}

/* Canonical output pair of the OUT selection (enum 1 = Ch 1/2,
 * 2 = Phones, 3 = Opt): AN1/2, PH3/4, AS1/2.  "Opt" is the first
 * optical pair, and the optical format does not move it: with the port
 * set to ADAT that pair is ADAT 1/2, with it set to S/PDIF it is the
 * S/PDIF pair (bf_sources), the same output register either way.  The
 * ADAT7/8 this used to point at was an assumption - PROTOCOL.md leaves
 * the optical outputs unmeasured.
 */
static int bf_panel_out_pair(struct snd_usb_babyface *chip)
{
	switch (READ_ONCE(chip->panel_out)) {
	case 2:
		return 1;
	case 3:
		return 2;
	default:
		return 0;
	}
}

/* Seed the MIX level from the reference crosspoint of the current
 * IN/SELECT selection.  Called when MIX is engaged, whenever SELECT moves
 * while it is on, and by the wheel when something else has set that
 * crosspoint since.
 */
static void bf_panel_mix_seed(struct snd_usb_babyface *chip)
{
	int out = bf_panel_out_pair(chip);
	int in = READ_ONCE(chip->panel_in);
	int sel = READ_ONCE(chip->panel_select);
	int ref = in == 3 ? 4 : (in == 2 ? 2 : 0) + (sel == 1 ? 1 : 0);
	u16 raw = chip->xpoint[out][ref][0];
	int db2;

	chip->panel_mix_last = raw;
	/* The curve is the mono one: bring a stereo level onto it. */
	if (ref >= BF_SRC_STEREO)
		raw = bf_xpoint_stereo_to_mono(raw);
	db2 = bf_fader_raw_to_db2(raw);

	/* A muted crosspoint reads as -inf, six steps below the curve's
	 * first point; seeding there would burn six clockwise clicks
	 * before anything is audible.  Start at the first point instead.
	 */
	if (db2 < bf_fader_curve[0].db2)
		db2 = bf_fader_curve[0].db2;
	chip->panel_mix_db2 = db2;
}

/* The sources the MIX wheel moves: the SELECT-chosen channel(s) of the
 * IN pair (manual sec. 5.1: SELECT steps left/right/both; none =
 * nothing), or for Opt the AS1/2 pair, a single stereo source that
 * SELECT does not split.  Source indices: AN1/AN2 = 0/1, AN3/AN4 = 2/3,
 * AS1/2 = 4.  Returns how many, 0 when nothing is selected.  Reads the
 * selection once.
 */
static int bf_panel_mix_targets(struct snd_usb_babyface *chip, u8 targets[2])
{
	int in = READ_ONCE(chip->panel_in);
	int sel = READ_ONCE(chip->panel_select);
	int base = in == 2 ? 2 : 0;
	int n = 0;

	if (in == 3) {
		targets[n++] = 4;
	} else if (sel != 3) {
		targets[n++] = base + (sel == 1 ? 1 : 0);
		if (sel == 2)
			targets[n++] = base + 1;
	}
	return n;
}

/* The kernel driver plays the TotalMix role for the MIX button (the
 * standalone emulator is hardware-validated in tuxmix-core/src/panel.rs
 * + usb.rs): one wheel click in fader mode = +/-0.5 dB on the SELECT-
 * chosen channel(s) of the IN-selected pair, into the OUT-selected
 * output's crosspoint block - the STANDARD map only (cap_mix.pcap /
 * cap_select2.pcap, no low-map mirror).  Mirrors the change into the
 * xpoint cache so the ALSA controls follow the wheel.  Takes the mutex.
 */
static void bf_panel_mix_wheel(struct snd_usb_babyface *chip, int delta)
{
	int out = bf_panel_out_pair(chip);
	u8 targets[2];
	int n;
	int db2;
	u16 raw;
	int i;

	/* Locked before the selection is read: a "Front Panel Selection"
	 * write in between would re-seed the level for another channel.
	 */
	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return;
	n = bf_panel_mix_targets(chip, targets);
	if (!n) {
		bf_panel_sel_hint(chip);
		return;
	}
	/* targets[0] is the crosspoint the level was seeded from.  If a
	 * mixer application has moved it since the last click, go on from
	 * where it is now instead of jumping back.
	 */
	if (chip->xpoint[out][targets[0]][0] != chip->panel_mix_last)
		bf_panel_mix_seed(chip);

	db2 = clamp(chip->panel_mix_db2 + delta, BF_FADER_DB2_INF, 12);
	chip->panel_mix_db2 = db2;
	raw = bf_fader_db2_to_raw(db2);
	for (i = 0; i < n; i++) {
		u16 v = targets[i] >= BF_SRC_STEREO ?
			bf_xpoint_mono_to_stereo(raw) : raw;

		if (bf_xpoint_write(chip, out, targets[i], v, v) < 0) {
			bf_xpoint_replay(chip, out, targets[i]);
			continue;
		}
		chip->xpoint[out][targets[i]][0] = v;
		chip->xpoint[out][targets[i]][1] = v;
		if (i == 0)
			chip->panel_mix_last = v;
		bf_panel_notify_kctl(chip, chip->xpoint_kctl[out][targets[i]]);
		/* MIX-mode VU display shadow (0x1A 0x000A+mic): TotalMix
		 * mirrors the monitoring level into the panel display family
		 * (cap_mix/cap_panel.pcap) - the input VU segments follow it.
		 * Written only on change (the captures show TotalMix updating
		 * it on segment crossings).  Law = bf_mix_display(), whose
		 * middle range is interpolated.
		 */
		if (targets[i] < 4) {
			int disp = bf_mix_display(db2);

			if (disp != chip->panel_mix_disp[targets[i]]) {
				bf_vendor_write(chip, BF_REQ_GAIN,
						(u16)disp,
						BF_REG_PANEL_GAIN + targets[i]);
				chip->panel_mix_disp[targets[i]] = disp;
			}
		}
	}
}

/* A muted output ignores the wheel, as it does under TotalMix.  The
 * firmware still moves the analog level by itself, up from the mute
 * code, so the output would become faintly audible while the mute switch
 * still reads off: put the mute back.  Caller holds the mutex.
 */
static void bf_panel_remute(struct snd_usb_babyface *chip, int out)
{
	bf_master_write8(chip, out, BF_MASTER_MUTE, BF_MASTER_MUTE);
}

/* Write an output's L/R masters and mirror them into the cache - used by
 * the balance wheel on an unmuted output.  Caller holds the mutex.
 */
static void bf_panel_write_master(struct snd_usb_babyface *chip, int out,
				  u16 l, u16 r)
{
	bool muted = chip->muted[out];
	u16 dim = (out == chip->main_out && chip->dim) ? chip->dim_steps : 0;

	if (bf_master_write(chip, out, muted, dim, l, r) < 0) {
		bf_master_write(chip, out, muted, dim, chip->master[out][0],
				chip->master[out][1]);
		return;
	}
	chip->master[out][0] = l;
	chip->master[out][1] = r;
	bf_panel_master_set(chip, out);
	if (chip->master_kctl[out])
		snd_ctl_notify(chip->card, SNDRV_CTL_EVENT_MASK_VALUE,
			       &chip->master_kctl[out]->id);
}

/* Front-panel OUT wheel, measured on hardware 2026-09-17 with a tone
 * looped from the headphone output into IN3/IN4:
 *
 *  - The firmware moves an analog output's level by itself when the
 *    wheel turns, with its own ~12 ms smoothing, even when the host
 *    writes nothing.  See bf_out_wheel_step() for the step size.
 *  - A host write to the 8-bit master (the analog gain) overrides that.
 *    Writing it on every poll from the host's own count made the level
 *    saw-tooth by 1-3 dB while turning, heard as heavy zipper noise.
 *  - The 16-bit master does not affect the analog level, but it is the
 *    digital outputs' level.  TotalMix writes only the 16-bit during a
 *    wheel gesture, and the 8-bit once the wheel is at rest.
 *
 * So while the wheel turns, only the 16-bit is written, and the cache
 * follows the firmware's own count so the ALSA controls read the real
 * level.  A muted output ignores the wheel (see bf_panel_remute()).
 * Both sides move by the louder side's step, so a balance (hold-SELECT)
 * is kept.  Same output mapping as the MIX wheel (Phones = canon 1,
 * Opt = canon 2, else AN1/2).
 */
static void bf_panel_out_wheel_write(struct snd_usb_babyface *chip, int out,
				     u16 l, u16 r)
{
	bool muted = chip->muted[out];
	u16 dim = (out == chip->main_out && chip->dim) ? chip->dim_steps : 0;

	/* A failed write changes nothing here: the firmware has moved the
	 * level already, and the cache follows it.
	 */
	bf_vendor_write(chip, BF_REQ_CROSSPOINT, bf_out_reg16(muted, dim, l),
			BF_REG_MASTER_16 + 2 * out);
	bf_vendor_write(chip, BF_REQ_CROSSPOINT, bf_out_reg16(muted, dim, r),
			BF_REG_MASTER_16 + 2 * out + 1);
	chip->master[out][0] = l;
	chip->master[out][1] = r;
	if (chip->master_kctl[out])
		snd_ctl_notify(chip->card, SNDRV_CTL_EVENT_MASK_VALUE,
			       &chip->master_kctl[out]->id);
}

/* A click that follows the previous one within this gap moves twice as
 * far.  In the recordings the firmware doubled clicks up to 58 ms apart
 * and not from 67 ms.  A normal poll every ~21 ms can't tell those
 * apart, so after an OUT wheel click the panel is polled every
 * BF_PANEL_FAST_POLL_MS for BF_PANEL_FAST_HOLD_MS, and each click is
 * dated at the middle of the interval it was seen in.  A wrong guess is
 * fixed by the resync at rest below.
 */
#define BF_OUT_WHEEL_ACCEL_MS	62
#define BF_PANEL_FAST_POLL_MS	5
#define BF_PANEL_FAST_HOLD_MS	200

/* Quiet time after the last click before the resync write. */
#define BF_OUT_WHEEL_RESYNC_MS	150

/* The device's own OUT wheel range: below -90 dB a side is muted.
 * BF_OUT_WHEEL_MUTED is where a muted louder side is kept.
 */
#define BF_OUT_WHEEL_FLOOR	(-180)		/* half-dB */
#define BF_OUT_WHEEL_MUTED	(BF_OUT_WHEEL_FLOOR - 1)
/* Lowest level the 8-bit master is known to take (BF_MASTER_8_MIN). */
#define BF_OUT_WHEEL_8BIT_MIN	(BF_MASTER_8_MIN - BF_MASTER_8_0DB)

/**
 * bf_out_wheel_step - the firmware's OUT wheel step, in half-dB
 * @half_db: the louder side's level before the click, in half-dB
 *
 * Measured on the headphone output (a tone looped into IN3/IN4, the
 * driver writing nothing):
 *
 *	-9.5 dB and up		0.5 dB per click
 *	-10 to -25.5 dB		1 dB
 *	-26 to -41.5 dB		1.5 dB
 *	-42 to -57.5 dB		2 dB
 *	-58 dB and down		3 dB
 *
 * A fast click moves twice as far.  Both sides move by the step of the
 * louder one, so a balance is kept.
 */
static int bf_out_wheel_step(int half_db)
{
	if (half_db >= -19)
		return 1;
	if (half_db >= -51)
		return 2;
	if (half_db >= -83)
		return 3;
	if (half_db >= -115)
		return 4;
	return 6;
}

/* The wheel's view of one side: its own tracked level while the master
 * is still what the wheel wrote, else the master's level.
 */
static int bf_out_wheel_level(struct snd_usb_babyface *chip, int out, int ch)
{
	u16 step = chip->master[out][ch];

	if (step == chip->panel_master_last[out][ch])
		return chip->panel_out_hdb[out][ch];
	if (!step)
		return BF_OUT_WHEEL_MUTED;
	return step - BF_MASTER_STEP_0DB;
}

/* One click on both sides.  They move together, so a balance is kept.
 * When the louder side would go below the floor, both stop there and the
 * louder side mutes; from mute, turning up continues from the floor
 * (-90 dB up one step is -87).  A quieter side below the floor is muted
 * but keeps its offset, so the balance comes back as the level rises.
 */
static void bf_out_wheel_click(int db[2], int step)
{
	int louder = max(db[0], db[1]);
	int shift = step;

	if (louder < BF_OUT_WHEEL_FLOOR) {
		if (step < 0)
			return;
		shift = BF_OUT_WHEEL_FLOOR - louder + step;
	} else if (louder + step < BF_OUT_WHEEL_FLOOR) {
		shift = BF_OUT_WHEEL_MUTED - louder;
	} else if (louder + step > 12) {
		shift = 12 - louder;
	}
	db[0] += shift;
	db[1] += shift;
}

/* Write the wheel's level to the 8-bit (and 16-bit) master, as TotalMix
 * does at the end of a gesture.  The level already follows the firmware's
 * step rule, so this normally changes nothing audible.  It fixes the rare
 * click whose speed the driver guessed wrong: one zone step per such
 * click, smoothed by the firmware.  A side below -64 dB, where the 8-bit
 * codes the device takes are unknown, is left alone, and so is an output
 * whose master a mixer application has set since (that write already set
 * the device).  Caller holds the mutex.
 */
static void bf_panel_out_settle(struct snd_usb_babyface *chip)
{
	int out = chip->panel_out_wheel_out;
	u16 dim = (out == chip->main_out && chip->dim) ? chip->dim_steps : 0;
	int ch;

	if (!chip->panel_out_resync)
		return;
	chip->panel_out_resync = false;
	if (chip->shutdown || chip->muted[out] ||
	    chip->master[out][0] != chip->panel_master_last[out][0] ||
	    chip->master[out][1] != chip->panel_master_last[out][1])
		return;
	for (ch = 0; ch < 2; ch++) {
		u16 step = chip->master[out][ch];

		/* The level on the wire: lower by DIM's cut. */
		if (chip->panel_out_hdb[out][ch] - dim <
		    BF_OUT_WHEEL_8BIT_MIN)
			continue;
		if (out < BF_MASTER_8_OUTS)
			bf_vendor_write(chip, BF_REQ_GAIN,
					bf_out_reg8(false, dim, step),
					BF_REG_MASTER_8 + 2 * out + ch);
		bf_vendor_write(chip, BF_REQ_CROSSPOINT,
				bf_out_reg16(false, dim, step),
				BF_REG_MASTER_16 + 2 * out + ch);
	}
}

/* The same once the wheel has rested, from every poll. */
static void bf_panel_out_resync(struct snd_usb_babyface *chip)
{
	if (!chip->panel_out_resync ||
	    ktime_ms_delta(ktime_get(), chip->panel_out_wheel_t) <
	    BF_OUT_WHEEL_RESYNC_MS)
		return;

	guard(mutex)(&chip->mutex);
	bf_panel_out_settle(chip);
}

static void bf_panel_out_wheel(struct snd_usb_babyface *chip, int delta)
{
	int out = bf_panel_out_pair(chip);
	int dir = delta > 0 ? 1 : -1;
	int clicks = abs(delta);
	ktime_t now = ktime_get();
	bool fast;
	int ch, i, step, louder;
	int db[2];
	u16 next[2];

	chip->panel_fast_until = jiffies +
				 msecs_to_jiffies(BF_PANEL_FAST_HOLD_MS);
	/* The click came some time since the previous poll: take the
	 * middle.  Clicks after the first in this poll came within one
	 * interval, so only the first can be slow.  A reversal starts a
	 * new turn.
	 */
	if (chip->panel_poll_t)
		now = ktime_sub(now,
				ktime_divns(ktime_sub(now, chip->panel_poll_t), 2));

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return;
	/* Turned another output just before: finish that one first. */
	if (out != chip->panel_out_wheel_out)
		bf_panel_out_settle(chip);
	if (chip->muted[out]) {
		bf_panel_remute(chip, out);
		return;
	}
	fast = chip->panel_out_wheel_t &&
	       dir == chip->panel_out_wheel_dir &&
	       out == chip->panel_out_wheel_out &&
	       ktime_ms_delta(now, chip->panel_out_wheel_t) <
	       BF_OUT_WHEEL_ACCEL_MS;
	for (ch = 0; ch < 2; ch++)
		db[ch] = bf_out_wheel_level(chip, out, ch);
	for (i = 0; i < clicks; i++) {
		/* Muted, the louder side counts as the floor. */
		louder = max3(db[0], db[1], BF_OUT_WHEEL_FLOOR);
		step = dir * bf_out_wheel_step(louder);
		if (fast || i)
			step *= 2;
		bf_out_wheel_click(db, step);
	}
	for (ch = 0; ch < 2; ch++)
		next[ch] = db[ch] < BF_OUT_WHEEL_FLOOR ? 0 :
			   db[ch] + BF_MASTER_STEP_0DB;
	bf_panel_out_wheel_write(chip, out, next[0], next[1]);
	for (ch = 0; ch < 2; ch++) {
		chip->panel_master_last[out][ch] = next[ch];
		chip->panel_out_hdb[out][ch] = db[ch];
	}
	chip->panel_out_wheel_t = now;
	chip->panel_out_wheel_dir = dir;
	chip->panel_out_wheel_out = out;
	chip->panel_out_resync = true;
}

/* IN-mode wheel: the gain of the SELECT-chosen channel(s) of the
 * IN-selected pair, +/-1 dB per click (manual sec. 5.1: SELECT steps
 * left/right/both, then the wheel changes the gain).  Writes the PANEL
 * gain registers 0x1A 0x000A+mic (cap_select.pcap 2026-08-24 - the
 * "ADC gain" family, which drives the same preamp as the GUI
 * 0x0000+mic; the cache tracks the raw either way).  Opt has no
 * preamp and SELECT None = no target.
 */
static void bf_panel_gain_wheel(struct snd_usb_babyface *chip, int delta)
{
	int in, sel, base;
	u8 mics[2];
	int n = 0;
	int i;

	guard(mutex)(&chip->mutex);
	in = READ_ONCE(chip->panel_in);
	sel = READ_ONCE(chip->panel_select);
	base = in == 2 ? 2 : 0;
	if (in == 3 || chip->shutdown)
		return;
	if (sel == 3) {
		bf_panel_sel_hint(chip);
		if (chip->panel_select_known)
			return;
		/* The unit moves the gain of the channel it has selected by
		 * itself, without the host (measured: ten clicks raised the
		 * noise floor of AN1 by 10 dB).  The driver does not know
		 * which one, so it puts both back to what the controls show.
		 */
		for (i = 0; i < 2; i++) {
			int mic = base + i;

			bf_vendor_write(chip, BF_REQ_GAIN,
					bf_gain_raw(mic, chip->gain[mic]),
					BF_REG_GAIN + mic);
		}
		return;
	}
	mics[n++] = base + (sel == 1 ? 1 : 0);
	if (sel == 2)
		mics[n++] = base + 1;

	for (i = 0; i < n; i++) {
		int mic = mics[i];
		int db = clamp((int)chip->gain[mic] + delta,
				0, bf_gain_max_db(mic));
		u8 raw = bf_gain_raw(mic, db);

		if (bf_vendor_write(chip, BF_REQ_GAIN, raw,
				    BF_REG_PANEL_GAIN + mic) < 0)
			continue;
		if (db != chip->gain[mic]) {
			chip->gain[mic] = db;
			bf_panel_notify_kctl(chip, chip->gain_kctl[mic]);
		}
	}
}

/* OUT-balance wheel (hold SELECT + wheel - manual sec. 5.1 "Output
 * Balance"): moves the stereo image of the OUT-selected output by
 * attenuating one side.  The louder side stays where it is; the other
 * moves by the OUT wheel's step for its distance below the louder one
 * (bf_out_wheel_step()), so the image moves in 0.5 dB steps near the
 * centre and faster towards one side, and that side mutes below the
 * wheel's floor.  The balance is read from the L/R masters, so the
 * gesture needs no state of its own, and the OUT wheel above moves both
 * sides by the same step, which keeps it.
 */
static void bf_panel_balance_wheel(struct snd_usb_babyface *chip, int delta)
{
	int out = bf_panel_out_pair(chip);
	int db[2], ch, i, louder, bal, lim;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return;
	if (chip->muted[out]) {
		bf_panel_remute(chip, out);
		return;
	}
	/* Read under the lock so the L/R pair is consistent with the
	 * master/mute/dim writers (they update chip->master[] under the
	 * same mutex).
	 */
	for (ch = 0; ch < 2; ch++)
		db[ch] = chip->master[out][ch] ?
			 chip->master[out][ch] - BF_MASTER_STEP_0DB :
			 BF_OUT_WHEEL_MUTED;
	louder = max(db[0], db[1]);
	if (louder < BF_OUT_WHEEL_FLOOR)
		return;
	/* bal > 0: the left side is the quieter one, the image is right. */
	bal = db[1] - db[0];
	for (i = 0; i < abs(delta); i++)
		bal += (delta > 0 ? 1 : -1) * bf_out_wheel_step(-abs(bal));
	lim = louder - BF_OUT_WHEEL_MUTED;
	bal = clamp(bal, -lim, lim);
	db[0] = bal > 0 ? louder - bal : louder;
	db[1] = bal < 0 ? louder + bal : louder;
	for (ch = 0; ch < 2; ch++)
		db[ch] = db[ch] < BF_OUT_WHEEL_FLOOR ? 0 :
			 db[ch] + BF_MASTER_STEP_0DB;

	bf_panel_write_master(chip, out, db[0], db[1]);
}

/* SET press (byte3 0x42 flash): toggle 48V phantom on the
 * SELECT-chosen mic(s) of the IN-selected pair.  The hardware only
 * does this in standalone mode (online, TotalMix ignores SET - no USB
 * write in the captures), but the driver IS the host: it writes the
 * preamp state itself and the P48 LEDs follow (the tuxmix-core
 * emulator, hardware-verified).  Restricted to IN mode + Ch1/2 (the
 * phantom-capable pair); Opt/Ch3/4 and SELECT None = no target.
 */
static void bf_panel_set_phantom(struct snd_usb_babyface *chip)
{
	int sel;
	u16 bits = 0;
	u16 old;
	int m;

	guard(mutex)(&chip->mutex);
	sel = READ_ONCE(chip->panel_select);
	if (chip->shutdown || READ_ONCE(chip->panel_mix) ||
	    READ_ONCE(chip->panel_in) != 1)
		return;
	if (sel == 3) {
		bf_panel_sel_hint(chip);
		return;
	}
	if (sel != 1)
		bits |= BF_PREAMP_48V_MIC1;
	if (sel != 0)
		bits |= BF_PREAMP_48V_MIC2;

	old = chip->preamp;
	/* One channel selected: toggle it.  Both selected: ALIGN both to
	 * the same state, so repeated SET presses cycle all-on <-> all-off
	 * (a mixed phantom state cannot persist with both selected).
	 */
	if (sel == 2) {
		if ((chip->preamp & bits) == bits)
			chip->preamp &= ~bits;
		else
			chip->preamp |= bits;
	} else {
		chip->preamp ^= bits;
	}
	if (bf_preamp_state_write(chip) < 0) {
		/* As in bf_phantom_put(). */
		chip->preamp = old;
		bf_preamp_state_write(chip);
	}
	if ((chip->preamp ^ old) & BF_PREAMP_48V_MIC1)
		bf_panel_notify_kctl(chip, chip->phantom_kctl[0]);
	if ((chip->preamp ^ old) & BF_PREAMP_48V_MIC2)
		bf_panel_notify_kctl(chip, chip->phantom_kctl[1]);
	for (m = 0; m < 4; m++)
		chip->panel_mix_disp[m] = 0;
}

static void bf_panel_notify(struct snd_usb_babyface *chip, int ctl)
{
	if (chip->panel_kctl[ctl])
		snd_ctl_notify(chip->card, SNDRV_CTL_EVENT_MASK_VALUE,
			       &chip->panel_kctl[ctl]->id);
}

/* One 0x17 read + decode.  Called from the poll work.  The decoded state
 * (panel_button/wheel/in/out/select/mix/dim) is also read by the control
 * get callbacks, and panel_select is written by the SELECT control's
 * put(): those fields are shared between the worker and the ALSA control
 * layer, so every access to them goes through READ_ONCE()/WRITE_ONCE(),
 * which keeps the lock-free access defined and tear-free rather than a
 * plain data race (the worker is the only writer of the other fields).
 */
/* A SELECT press: the first one after an IN switch only shows the
 * selection, the next ones step it.  Returns the control to notify.
 * Caller holds chip->mutex, as bf_panel_select_put() does for the same
 * state.
 */
static struct snd_kcontrol *bf_panel_select_press(struct snd_usb_babyface *chip)
{
	int pair = READ_ONCE(chip->panel_in) - 1;
	int sel;

	if (!chip->panel_select_known || pair < 0)
		return NULL;
	if (!chip->panel_select_armed) {
		/* Disarmed (IN switch since the last step): the press only
		 * shows the selection - the device steps it on the NEXT
		 * press (user-verified 2026-08-28).
		 */
		chip->panel_select_armed = true;
		return NULL;
	}
	sel = (READ_ONCE(chip->panel_select) + 1) & 3;
	WRITE_ONCE(chip->panel_select, sel);
	chip->panel_sel[pair] = sel;
	if (READ_ONCE(chip->panel_mix))
		bf_panel_mix_seed(chip);
	return chip->panel_select_kctl[pair];
}

/* SELECT held long enough to be the OUT-balance gesture, not a tap. */
#define BF_PANEL_SEL_HOLD_MS	200

static bool bf_panel_sel_held(struct snd_usb_babyface *chip)
{
	return chip->panel_sel_down &&
	       time_after_eq(jiffies, chip->panel_sel_t +
			     msecs_to_jiffies(BF_PANEL_SEL_HOLD_MS));
}

/* byte2's mode class: 0 = fader (0x0x), 1 = OUT, 2 = IN (0x4x/0x5x/0x6x).
 * The OUT counter is a full byte (cap_set2.pcap) that starts at 0x80:
 * every value with bit 7 is OUT, including a carry past 0x9f, and none
 * of them is an IN position.
 */
static u8 bf_panel_cls(u8 b2)
{
	if (b2 & 0x80)
		return 1;
	return (b2 >> 4) == 0x0 ? 0 : 2;
}

/* The IN position in byte2, 0 when byte2 holds none (fader or OUT). */
static int bf_panel_in_pos(u8 b2)
{
	if (b2 & 0x80)
		return 0;
	return bf_panel_in_decode((b2 >> BF_PANEL_IN_SHIFT) & 0x7);
}

/* One poll.  Returns false when the device did not answer. */
static bool bf_panel_tick(struct snd_usb_babyface *chip)
{
	u8 st[4];
	int delta, in, out;
	bool dim;
	u8 cls, pcls;
	int btn;
	bool mix_flash, fader_now;

	if (bf_vendor_read(chip, BF_REQ_PREAMP, BF_REG_PANEL_READ, st) < 0)
		return false;

	if (!chip->panel_seen) {
		chip->panel_seen = true;
		memcpy(chip->panel_prev, st, sizeof(st));
		/* Seed the state controls from the first snapshot. */
		in = bf_panel_in_pos(st[2]);
		scoped_guard(mutex, &chip->mutex) {
			if (in)
				WRITE_ONCE(chip->panel_in, in);
			/* The IN pair is only known from here on: pick up its
			 * selection (kept across a suspend, or set by alsactl).
			 */
			bf_panel_sel_load(chip);
			out = bf_panel_out_decode(st[1] & 0x07);
			if (out)
				WRITE_ONCE(chip->panel_out, out);
			WRITE_ONCE(chip->panel_mix, !!(st[0] & 0x80));
			/* Already in MIX: start the wheel from the crosspoint,
			 * as a MIX press does, not from 0 dB.
			 */
			if (chip->panel_mix)
				bf_panel_mix_seed(chip);
		}
		WRITE_ONCE(chip->panel_saw_fader, (st[2] >> 4) == 0x0);
		WRITE_ONCE(chip->panel_dim, !!(st[1] & 0x20));
		/* The card is registered before the first poll: tell the
		 * clients that read the state before it was known.
		 */
		bf_panel_notify(chip, BF_PANEL_KCTL_IN);
		bf_panel_notify(chip, BF_PANEL_KCTL_OUT);
		bf_panel_notify(chip, BF_PANEL_KCTL_MIX);
		bf_panel_notify(chip, BF_PANEL_KCTL_DIM);
		return true;
	}

	/* Button flash (byte3 over the 0x40 idle base).  Notify on the
	 * edge, as the other flash-driven controls do, so a subscriber sees
	 * each press once rather than on every poll while it is held.
	 */
	btn = bf_panel_button_decode(st[3]);
	if (btn && chip->panel_prev[3] != st[3]) {
		WRITE_ONCE(chip->panel_button, btn);
		bf_panel_notify(chip, BF_PANEL_KCTL_BUTTON);
	}

	/* Wheel: signed 4-bit wrap delta of the byte2 low nibble - only
	 * while the mode class is unchanged.  A mode switch (IN 0x4x ->
	 * fader 0x0x on a MIX press, or the OUT counter carrying 0x8F ->
	 * 0x90 - the OUT counter is a full byte, cap_set2.pcap) must not
	 * be read as a wheel jump (see bf_panel_cls()).
	 */
	cls = bf_panel_cls(st[2]);
	pcls = bf_panel_cls(chip->panel_prev[2]);
	delta = (int)(st[2] & 0x0f) - (int)(chip->panel_prev[2] & 0x0f);
	if (delta > 8)
		delta -= 16;
	else if (delta < -8)
		delta += 16;
	/* A SELECT released in this same poll no longer holds. */
	if (st[3] != BF_PANEL_FLASH_SELECT)
		chip->panel_sel_down = false;
	/* Nor is a click read as a turn when the IN pair or the output
	 * changed in the same poll: it would go to the one left behind.
	 */
	if (bf_panel_in_pos(st[2]) != bf_panel_in_pos(chip->panel_prev[2]) ||
	    (st[1] & 0x07) != (chip->panel_prev[1] & 0x07))
		delta = 0;
	if (delta && cls == pcls) {
		WRITE_ONCE(chip->panel_wheel,
			   clamp(READ_ONCE(chip->panel_wheel) + delta,
				 SHRT_MIN, SHRT_MAX));
		bf_panel_notify(chip, BF_PANEL_KCTL_WHEEL);
		/* Wheel by mode (LINUX-VALIDATION sec. 12, the TotalMix
		 * emulator): MIX -> monitoring level, OUT (0x8x/0x9x) -> the
		 * selected output master (or its balance while SELECT is
		 * held), IN (0x4x/0x5x/0x6x) -> the SELECT-chosen preamp
		 * gain.
		 */
		if (READ_ONCE(chip->panel_mix))
			bf_panel_mix_wheel(chip, delta);
		else if (bf_panel_sel_held(chip) && cls == 1)
			bf_panel_balance_wheel(chip, delta);
		else if (cls == 1)
			bf_panel_out_wheel(chip, delta);
		else if (cls == 2)
			bf_panel_gain_wheel(chip, delta);
	}
	bf_panel_out_resync(chip);

	/* Selections - keep the previous when the field is not in range
	 * (the fader-mode readback drops the IN position bits).
	 */
	in = bf_panel_in_pos(st[2]);
	if (in && in != READ_ONCE(chip->panel_in)) {
		scoped_guard(mutex, &chip->mutex) {
			WRITE_ONCE(chip->panel_in, in);
			/* The unit keeps one SELECT selection per IN
			 * pair, and an IN switch does not clear it
			 * (hardware-verified 2026-10-02: back on Ch 1/2
			 * after a trip through Ch 3/4, the first SELECT
			 * press showed the L it had left, while Ch 3/4
			 * showed nothing).  Switch to the new pair's.
			 */
			bf_panel_sel_load(chip);
			/* The LEDs go dark on an IN switch: the next
			 * SELECT press only shows the selection again (no
			 * step), the one after that steps it
			 * (user-verified 2026-08-28).
			 */
			chip->panel_select_armed = false;
		}
		bf_panel_notify(chip, BF_PANEL_KCTL_IN);
	}
	out = bf_panel_out_decode(st[1] & 0x07);
	if (out && out != READ_ONCE(chip->panel_out)) {
		WRITE_ONCE(chip->panel_out, out);
		bf_panel_notify(chip, BF_PANEL_KCTL_OUT);
	}

	/* Back from OUT mode to IN: the LEDs went dark, and the next SELECT
	 * press only shows the selection again, as after an IN switch
	 * (checked on the unit 2026-12-09: Left, OUT, a SELECT tap, IN,
	 * then SELECT showed Left).
	 */
	if (pcls == 1 && cls == 2) {
		guard(mutex)(&chip->mutex);
		chip->panel_select_armed = false;
	}

	/* SELECT press cycles the channel selection L -> R -> both -> none
	 * -> L (manual sec. 5.1).  The state is NOT in the readback
	 * (panelprobe 2026-08-24), so it is tracked host-side.  Not in OUT
	 * mode: there SELECT starts the balance gesture and the unit keeps
	 * its selection (same check).
	 */
	if (st[3] == BF_PANEL_FLASH_SELECT &&
	    chip->panel_prev[3] != BF_PANEL_FLASH_SELECT && cls != 1) {
		struct snd_kcontrol *kctl;

		scoped_guard(mutex, &chip->mutex)
			kctl = bf_panel_select_press(chip);
		if (kctl)
			snd_ctl_notify(chip->card, SNDRV_CTL_EVENT_MASK_VALUE,
				       &kctl->id);
	}
	/* SELECT hold (the OUT-balance gesture, manual sec. 5.1 "Output
	 * Balance"): a tap flashes byte3 0x50 for ~2-3 frames at 20 Hz
	 * (~100-150 ms - selhold_probe2), a hold keeps it sustained, and
	 * byte0 does NOT gain the 0x80 engaged bit - so the duration is
	 * the only discriminator, timed rather than counted in polls: the
	 * poll interval is a module parameter and drops to 5 ms after an
	 * OUT wheel click.
	 */
	if (st[3] != BF_PANEL_FLASH_SELECT) {
		chip->panel_sel_down = false;
	} else if (!chip->panel_sel_down) {
		chip->panel_sel_down = true;
		chip->panel_sel_t = jiffies;
	}

	/* SET (A) press: host-side 48V phantom toggle on the
	 * SELECT-chosen mic(s) (see bf_panel_set_phantom).  In IN mode
	 * only: panel_in keeps the last IN pair through OUT mode, and a SET
	 * there must not switch 48V on a mic nobody is looking at.
	 */
	if (st[3] == BF_PANEL_FLASH_SET &&
	    chip->panel_prev[3] != BF_PANEL_FLASH_SET && cls == 2)
		bf_panel_set_phantom(chip);

	/* DIM is a software-assignable button. Report presses without
	 * choosing a monitor output or changing any gain in the driver.
	 */
	if (st[3] == BF_PANEL_FLASH_DIM &&
	    chip->panel_prev[3] != BF_PANEL_FLASH_DIM) {
		WRITE_ONCE(chip->dim_press_count,
			   (chip->dim_press_count + 1) & 0x7fffffff);
		if (chip->dim_press_kctl)
			snd_ctl_notify(chip->card, SNDRV_CTL_EVENT_MASK_VALUE,
				       &chip->dim_press_kctl->id);
	}

	/* MIX (fader mode) - HOST-latched, like TotalMix (cap_mix.pcap,
	 * cap_select2.pcap): the raw press readback is `0D 0D 41 44` -
	 * byte3 flash 0x44, NO engaged bit, byte2 still in the current
	 * mode.  The host acks the flash with `0x17 0x8480 0x8C80` -> the
	 * device latches fader mode (byte0/1 gain the 0x80 bit, byte2 =
	 * 0x00+n counter) and STAYS there after the physical release; the
	 * SECOND 0x44 flash exits it (`0x17 0x0400 0x8000` + `0x8080`).
	 * A mode button (IN/OUT/SET) pressed during MIX makes the device
	 * leave fader mode by itself -> same exit writes (the user: IN
	 * must return to gain control).  `panel_saw_fader` gates the
	 * device-driven exit so a pre-ack readback (byte2 still 0x4x
	 * while the 0x44 flash shows) never ends MIX before it started.
	 */
	mix_flash = st[3] == BF_PANEL_FLASH_MIX &&
		    chip->panel_prev[3] != BF_PANEL_FLASH_MIX;
	fader_now = (st[2] >> 4) == 0x0;

	/* The 0x17 writes below go under the mutex, like every other 0x17
	 * write: a preamp write and its 0x21 commit must not have one of
	 * these in between.
	 */
	if (mix_flash) {
		if (READ_ONCE(chip->panel_mix)) {
			scoped_guard(mutex, &chip->mutex) {
				bf_vendor_write(chip, BF_REQ_PREAMP, 0x0400,
						0x8000);
				bf_vendor_write(chip, BF_REQ_PREAMP, 0x0400,
						0x8080);
			}
			WRITE_ONCE(chip->panel_mix, false);
			WRITE_ONCE(chip->panel_saw_fader, false);
		} else {
			u8 targets[2];
			int disp, m, n;

			guard(mutex)(&chip->mutex);
			bf_vendor_write(chip, BF_REQ_PREAMP, 0x8480, 0x8c80);
			WRITE_ONCE(chip->panel_mix, true);
			/* Seed the monitoring level at the reference
			 * crosspoint's current value so the first wheel
			 * click doesn't jump from -inf (the reference =
			 * the first SELECT-chosen channel of the IN pair;
			 * Opt = the AS1/2 pair).
			 */
			bf_panel_mix_seed(chip);
			/* Seed the VU display shadow at the CURRENT level
			 * (cap_panel.pcap: TotalMix writes the display value
			 * of the current fader on engage - 10 in that
			 * session - not a hard 0; cap_mix's 0 was because the
			 * fader sat at the bottom).  Only the channels the
			 * wheel moves, the same ones it writes on a click.
			 */
			for (m = 0; m < 4; m++)
				chip->panel_mix_disp[m] = 0;
			disp = bf_mix_display(chip->panel_mix_db2);
			n = bf_panel_mix_targets(chip, targets);
			for (m = 0; m < n; m++) {
				if (targets[m] >= 4)
					continue;
				bf_vendor_write(chip, BF_REQ_GAIN, (u16)disp,
						BF_REG_PANEL_GAIN + targets[m]);
				chip->panel_mix_disp[targets[m]] = disp;
			}
		}
		bf_panel_notify(chip, BF_PANEL_KCTL_MIX);
	}
	if (fader_now) {
		/* Do not re-arm the gate on a tick that just left MIX:
		 * the device's byte2 can still show fader mode for a
		 * frame or two after the exit writes.
		 */
		if (READ_ONCE(chip->panel_mix))
			WRITE_ONCE(chip->panel_saw_fader, true);
	} else if (READ_ONCE(chip->panel_mix) && READ_ONCE(chip->panel_saw_fader) &&
		   st[3] != BF_PANEL_FLASH_MIX) {
		/* device left fader mode by itself (IN/OUT/SET press) */
		scoped_guard(mutex, &chip->mutex) {
			bf_vendor_write(chip, BF_REQ_PREAMP, 0x0400, 0x8000);
			bf_vendor_write(chip, BF_REQ_PREAMP, 0x0400, 0x8080);
		}
		WRITE_ONCE(chip->panel_mix, false);
		WRITE_ONCE(chip->panel_saw_fader, false);
		bf_panel_notify(chip, BF_PANEL_KCTL_MIX);
	}

	dim = !!(st[1] & 0x20);
	if (dim != READ_ONCE(chip->panel_dim)) {
		WRITE_ONCE(chip->panel_dim, dim);
		bf_panel_notify(chip, BF_PANEL_KCTL_DIM);
	}

	memcpy(chip->panel_prev, st, sizeof(st));
	return true;
}

/* The longest wait between two polls of a unit that does not answer. */
#define BF_PANEL_POLL_ERR_MS	1000

void babyface_panel_work(struct work_struct *work)
{
	struct snd_usb_babyface *chip = container_of(work,
			struct snd_usb_babyface, panel_work.work);
	unsigned int ms;

	if (READ_ONCE(chip->shutdown))
		return;
	if (bf_panel_tick(chip))
		chip->panel_poll_err_ms = 0;
	else
		/* Gone or busy: ask again, but less and less often. */
		chip->panel_poll_err_ms =
			min_t(unsigned int, BF_PANEL_POLL_ERR_MS,
			      max(2 * chip->panel_poll_err_ms,
				  chip->panel_poll_ms));
	chip->panel_poll_t = ktime_get();
	if (chip->panel_restore &&
	    time_after_eq(jiffies, chip->panel_start + 3 * HZ))
		WRITE_ONCE(chip->panel_restore, false);
	/* Poll fast for a moment after an OUT wheel click.  Once the window
	 * is over, keep its end at "now": left alone it would fall 2^31
	 * jiffies behind and test as in the future again on 32-bit.
	 */
	if (time_before(jiffies, chip->panel_fast_until)) {
		ms = BF_PANEL_FAST_POLL_MS;
	} else {
		chip->panel_fast_until = jiffies;
		ms = chip->panel_poll_ms;
	}
	ms = max(ms, chip->panel_poll_err_ms);
	schedule_delayed_work(&chip->panel_work, msecs_to_jiffies(ms));
}

void babyface_panel_start(struct snd_usb_babyface *chip)
{
	/* The card may be registered, or back from a suspend: the controls
	 * already share this state.
	 */
	guard(mutex)(&chip->mutex);
	chip->panel_seen = false;
	/* No gesture survives a suspend: neither a held SELECT nor an OUT
	 * wheel that had not been written to the 8-bit master yet (the resume
	 * has just written the masters).
	 */
	chip->panel_sel_down = false;
	chip->panel_out_resync = false;
	chip->panel_out_wheel_t = 0;
	chip->panel_poll_err_ms = 0;
	/* The SELECT channel selection is not in the readback, so the
	 * driver follows it from the presses.  The unit keeps one per IN
	 * pair across a driver reload and even a power cycle, with the LEDs
	 * dark until the next SELECT press, which shows it again instead of
	 * stepping (hardware-verified 2026-09-29: after an unplug, the
	 * first press lit both channels).  What panel_sel[] holds comes
	 * from before a suspend, from alsactl after a boot, or is not
	 * known, and an unknown selection targets nothing: SET, the IN
	 * wheel and the MIX wheel then do nothing rather than act on the
	 * wrong channel, until "Front Panel Select" is set to what the LEDs
	 * show.
	 */
	bf_panel_sel_load(chip);
	chip->panel_select_armed = false;
	chip->panel_fast_until = jiffies;
	chip->panel_poll_t = 0;
	/* No master holds 0xffff: the wheel starts from the masters. */
	memset(chip->panel_master_last, 0xff, sizeof(chip->panel_master_last));
	schedule_delayed_work(&chip->panel_work, 0);
}

void babyface_panel_stop(struct snd_usb_babyface *chip)
{
	cancel_delayed_work_sync(&chip->panel_work);
}

/* The button/wheel controls hold the LATEST state and are NOT consumed
 * on read: wireplumber subscribes to every notifying control and reads
 * it, so a clear-on-get would let another reader eat the event.  Each
 * consumer tracks its own baseline and acts on changes (the button is a
 * last-press code, the wheel an accumulated signed delta).  VOLATILE
 * keeps alsactl from caching them.
 */
static int bf_panel_button_info(struct snd_kcontrol *kctl,
				struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = BF_PANEL_BTN_DIM;
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_panel_button_get(struct snd_kcontrol *kctl,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	ucontrol->value.integer.value[0] = READ_ONCE(chip->panel_button);
	return 0;
}

static int bf_panel_wheel_info(struct snd_kcontrol *kctl,
			       struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = SHRT_MIN;
	uinfo->value.integer.max = SHRT_MAX;
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_panel_wheel_get(struct snd_kcontrol *kctl,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	ucontrol->value.integer.value[0] = READ_ONCE(chip->panel_wheel);
	return 0;
}

static int bf_panel_in_info(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, 4, bf_panel_in_texts);
}

static int bf_panel_in_get(struct snd_kcontrol *kctl,
			   struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	ucontrol->value.enumerated.item[0] = READ_ONCE(chip->panel_in);
	return 0;
}

static int bf_panel_out_info(struct snd_kcontrol *kctl,
			     struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, 4, bf_panel_out_texts);
}

static int bf_panel_out_get(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	ucontrol->value.enumerated.item[0] = READ_ONCE(chip->panel_out);
	return 0;
}

static int bf_panel_select_info(struct snd_kcontrol *kctl,
				struct snd_ctl_elem_info *uinfo)
{
	return snd_ctl_enum_info(uinfo, 1, 5, bf_panel_select_texts);
}

static int bf_panel_select_get(struct snd_kcontrol *kctl,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	s8 sel;

	guard(mutex)(&chip->mutex);
	sel = chip->panel_sel[kctl->private_value];

	ucontrol->value.enumerated.item[0] = sel >= 0 ? sel : 4;
	return 0;
}

/* Writable so software (or the user, after a driver reload) can
 * re-sync the host-tracked SELECT state to the physical card - the
 * L/R/both/none state is NOT in the 0x17 readback, and the unit keeps
 * one per IN pair across reloads and power cycles, so the driver cannot
 * know it after a load.  Writing what the LEDs show for the pair now
 * selected tells it (TotalMix parity: it also lets software select
 * channels directly).
 */
static int bf_panel_select_put(struct snd_kcontrol *kctl,
			       struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	unsigned int v = ucontrol->value.enumerated.item[0];
	int pair = kctl->private_value;
	/* alsactl restores the values of its last store shortly after
	 * every probe.
	 */
	bool restore = READ_ONCE(chip->panel_restore);
	s8 sel = v < 4 ? v : -1;

	if (v > 4)
		return -EINVAL;
	/* After a boot they are what there is.  After a re-probe the unit
	 * may have taken SELECT presses since that store, and a wrong
	 * selection makes SET and the wheels act on a channel that is not
	 * the lit one: leave the pair unknown, as for a never-seen pair.
	 */
	if (restore && chip->reprobe)
		return 0;

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (pair == READ_ONCE(chip->panel_in) - 1 && !restore && sel >= 0)
		/* Set while the LEDs show the selection: the next press steps
		 * it.
		 */
		chip->panel_select_armed = true;
	if (sel == chip->panel_sel[pair])
		return 0;
	chip->panel_sel[pair] = sel;
	if (pair == READ_ONCE(chip->panel_in) - 1) {
		bf_panel_sel_load(chip);
		if (READ_ONCE(chip->panel_mix))
			bf_panel_mix_seed(chip);
	}
	return 1;
}

/* Shared boolean get - private_value selects mix (0) / dim (1). */
static int bf_panel_bool_get(struct snd_kcontrol *kctl,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	ucontrol->value.integer.value[0] =
		kctl->private_value ? READ_ONCE(chip->panel_dim) : READ_ONCE(chip->panel_mix);
	return 0;
}

static int bf_dim_press_info(struct snd_kcontrol *kctl,
			     struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = 0x7fffffff;
	return 0;
}

static int bf_dim_press_get(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);

	ucontrol->value.integer.value[0] = READ_ONCE(chip->dim_press_count);
	return 0;
}

int babyface_create_panel(struct snd_usb_babyface *chip)
{
	struct snd_kcontrol *kctl;
	int err, pair;

	memset(chip->panel_kctl, 0, sizeof(chip->panel_kctl));

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Front Panel Button",
		.access = SNDRV_CTL_ELEM_ACCESS_READ |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE,
		.info = bf_panel_button_info,
		.get = bf_panel_button_get,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;
	chip->panel_kctl[BF_PANEL_KCTL_BUTTON] = kctl;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Front Panel Wheel",
		.access = SNDRV_CTL_ELEM_ACCESS_READ |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE,
		.info = bf_panel_wheel_info,
		.get = bf_panel_wheel_get,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;
	chip->panel_kctl[BF_PANEL_KCTL_WHEEL] = kctl;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Front Panel In",
		.access = SNDRV_CTL_ELEM_ACCESS_READ |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE,
		.info = bf_panel_in_info,
		.get = bf_panel_in_get,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;
	chip->panel_kctl[BF_PANEL_KCTL_IN] = kctl;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Front Panel Out",
		.access = SNDRV_CTL_ELEM_ACCESS_READ |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE,
		.info = bf_panel_out_info,
		.get = bf_panel_out_get,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;
	chip->panel_kctl[BF_PANEL_KCTL_OUT] = kctl;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Front Panel Mix",
		.access = SNDRV_CTL_ELEM_ACCESS_READ |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE,
		.info = snd_ctl_boolean_mono_info,
		.get = bf_panel_bool_get,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;
	chip->panel_kctl[BF_PANEL_KCTL_MIX] = kctl;

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Front Panel Dim",
		.access = SNDRV_CTL_ELEM_ACCESS_READ |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE,
		.info = snd_ctl_boolean_mono_info,
		.get = bf_panel_bool_get,
		.private_value = 1,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;
	chip->panel_kctl[BF_PANEL_KCTL_DIM] = kctl;

	/* One per IN pair (index 0 = Ch 1/2, 1 = Ch 3/4, 2 = Opt): the
	 * unit keeps one selection per pair, and a plain control, not a
	 * volatile one, is what alsactl keeps across boots.  Named apart from
	 * the single volatile "Front Panel Select" this replaces, whose stored
	 * value alsactl must not apply.
	 */
	for (pair = 0; pair < 3; pair++) {
		kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = "Front Panel Selection",
			.index = pair,
			.info = bf_panel_select_info,
			.get = bf_panel_select_get,
			.put = bf_panel_select_put,
			.private_value = pair,
		}, chip);
		if (!kctl)
			return -ENOMEM;
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
		chip->panel_select_kctl[pair] = kctl;
	}

	kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "DIM Button Press Count",
		.access = SNDRV_CTL_ELEM_ACCESS_READ |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE,
		.info = bf_dim_press_info,
		.get = bf_dim_press_get,
	}, chip);
	if (!kctl)
		return -ENOMEM;
	err = snd_ctl_add(chip->card, kctl);
	if (err < 0)
		return err;
	chip->dim_press_kctl = kctl;

	return 0;
}

#define BF_EQ_Q27		(1 << 27)
#define BF_EQ_LC_OFF		0x04000000
#define BF_EQ_BLOCK_LEN		64

/* atan(2^-i) x 2^27 (CORDIC). */
static const s64 bf_atan_tab[28] = {
	0x6487ED5, 0x3B58CE1, 0x1F5B760, 0xFEADD5,
	0x7FD56F, 0x3FFAAB, 0x1FFF55, 0xFFFEB,
	0x7FFFD, 0x40000, 0x20000, 0x10000,
	0x8000, 0x4000, 0x2000, 0x1000,
	0x800, 0x400, 0x200, 0x100,
	0x80, 0x40, 0x20, 0x10,
	0x8, 0x4, 0x2, 0x1,
};

/* sin/cos of an angle in [0, pi/2] (Q27).  Simultaneous CORDIC, 28
 * iterations (~1e-8 residual).  eq_selftest.c verifies the whole
 * pipeline against the double-precision reference.
 */
static void bf_sincos(s64 ang, s64 *sn, s64 *cs)
{
	s64 x = 0x4DBA76D;	/* 1/1.64676 x 2^27 (CORDIC gain) */
	s64 y = 0;
	s64 z = ang;
	int i;

	for (i = 0; i < 28; i++) {
		s64 d = z >= 0 ? 1 : -1;
		s64 nx = x - d * (y >> i);
		s64 ny = y + d * (x >> i);

		x = nx;
		y = ny;
		z -= d * bf_atan_tab[i];
	}
	*cs = x;
	*sn = y;
}

/* 2^u for u in Q27, u in [-2, 2] (gain-amplitude range). */
static s64 bf_exp2(s64 u)
{
	s64 n = u >> 27;
	s64 r = u & (BF_EQ_Q27 - 1);	/* u - n.2^27, no left shift of n < 0 */
	s64 rl = (r * 0x58B90C0 + (1 << 26)) >> 27;	/* r.ln2 */
	s64 e = BF_EQ_Q27;
	s64 term = BF_EQ_Q27;
	int k;

	for (k = 1; k <= 10; k++) {
		term = div_s64((term * rl + (1 << 26)) >> 27, k);
		e += term;
	}
	return n >= 0 ? e << n : e >> -n;
}

/* The strip's shared output gain, c4, is the product of its bands' b0/a0:
 * the three biquads are normalised to b0 = 1 and run in cascade, so the
 * levels they take out go into one gain.  acc and band_c4 are Q27, a band
 * that is off has 1.0 (BF_EQ_Q27) and leaves acc alone.
 */
static s32 bf_eq_cascade(s32 acc, s32 band_c4)
{
	s64 v = ((s64)acc * band_c4 + (1 << 26)) >> 27;

	/* Q27 in an s32 tops out near 16.0 (+24 dB): boosts on several
	 * bands can go past it, so saturate rather than wrap to a negative
	 * gain.
	 */
	return (s32)clamp_t(s64, v, 0, S32_MAX);
}

/* The 5 stored words (c0..c3 + shared c4) for one band.
 * type: 1 bell, 2 low shelf, 3 high shelf.  freq_hz, fs in Hz;
 * q100 = Q x 100; gain_x10 = dB x 10.  fs is the stream rate.
 */
static void bf_eq_band_words(s32 *w, int type, s32 freq_hz, s32 q100,
			     s32 gain_x10, s32 fs)
{
	s64 f = freq_hz;
	s64 w0, c, s, u, su, cu, alpha, A, sq;
	s64 b0, b1, b2, a0, a1, a2;
	s64 pi = 0x1921FB54;	/* pi, Q27 */
	s64 hpi = 0xC90FDAA;	/* pi/2, Q27 */
	s64 t;
	int both = 0, cflip = 0;

	if (type == 0 || gain_x10 == 0 || q100 <= 0 || freq_hz <= 0) {
		/* Inactive band (type Off, or no gain/Q yet): identity
		 * words.  Also guards the alpha division below against
		 * the default Q=0 the controls start with - a user
		 * setting gain before Q used to hit a kernel
		 * divide-by-zero oops.  A frequency of 0 Hz, the default
		 * before one is set, would put a double pole at DC.
		 */
		w[0] = 0;
		w[1] = 0;
		w[2] = 0;
		w[3] = 0;
		/* w[4] is the shared scale bf_eq_update_strip() reads when the
		 * band has a type and a gain but no Q yet (Q defaults to 0).
		 * Leaving it unwritten uploaded a garbage shared scale.
		 */
		w[4] = BF_EQ_Q27;
		return;
	}

	/* At 32 kHz the 20 kHz top of the range is past Nyquist: hold the
	 * band 1% below it, where a pole on z = -1 or a folded frequency
	 * cannot happen.  From 44.1 kHz up the whole range is below that.
	 */
	if (f > fs / 2 - fs / 100)
		f = fs / 2 - fs / 100;

	/* w0 = 2.pi.f/fs (Q27), reduced to [0, pi/2]. */
	w0 = div_s64(f * BF_EQ_Q27, fs);
	w0 = (w0 * 0x3243F6A9) >> 27;	/* x 2.pi */
	t = w0;
	if (t > pi) {
		t -= pi;
		both = 1;
	}
	if (t > hpi) {
		t = pi - t;
		cflip = 1;
	}
	bf_sincos(t, &s, &c);
	if (both) {
		s = -s;
		c = -c;
	}
	if (cflip)
		c = -c;

	/* alpha = sin(w0 / (2Q)), the way TotalMix computes it, not the
	 * cookbook's sin(w0) / (2Q): the two agree where w0 is small and
	 * part ways as it grows, which is the effective Q that shrinks above
	 * a few kHz in the captures (tools/usbdump/eq_biquad.md).  Checked
	 * for Q 0.7 to 5 up to 16 kHz.  The angle is held to pi/2: past it
	 * sin() falls again, and towards pi it would make a vanishing alpha,
	 * a resonance with its poles on the unit circle.  It only matters for
	 * a low Q at a high frequency (below Q 1, w0 > pi.Q), where the band
	 * is as wide as it gets.
	 */
	u = div64_s64(w0 * 100 + q100, 2 * (s64)q100);
	if (u > hpi)
		u = hpi;
	bf_sincos(u, &su, &cu);
	alpha = su;
	/* A = 10^(g/40), sqrt(A): g = gain_x10/10 dB */
	A = bf_exp2((s64)gain_x10 * 0x11021E);
	sq = bf_exp2((s64)gain_x10 * 0x8810F);

	if (type == 1) {
		s64 ta = (alpha * A + (1 << 26)) >> 27;

		b0 = BF_EQ_Q27 + ta;
		b1 = -2 * c;
		b2 = BF_EQ_Q27 - ta;
		a0 = BF_EQ_Q27 + div64_s64(alpha * BF_EQ_Q27 + A / 2, A);
		a1 = -2 * c;
		a2 = BF_EQ_Q27 - div64_s64(alpha * BF_EQ_Q27 + A / 2, A);
	} else {
		s64 ap1 = A + BF_EQ_Q27;
		s64 am1 = A - BF_EQ_Q27;
		s64 cp0 = (am1 * c + (1 << 26)) >> 27;	/* (A-1).c */
		s64 cp1 = (ap1 * c + (1 << 26)) >> 27;	/* (A+1).c */
		s64 ab = (2 * sq * alpha + (1 << 26)) >> 27;

		if (type == 2) {	/* low shelf */
			b0 = (A * (ap1 - cp0 + ab) + (1 << 26)) >> 27;
			b1 = (2 * A * (am1 - cp1) + (1 << 26)) >> 27;
			b2 = (A * (ap1 - cp0 - ab) + (1 << 26)) >> 27;
			a0 = ap1 + cp0 + ab;
			a1 = -2 * (am1 + cp1);
			a2 = ap1 + cp0 - ab;
		} else {		/* high shelf */
			b0 = (A * (ap1 + cp0 + ab) + (1 << 26)) >> 27;
			b1 = (-2 * A * (am1 + cp1) + (1 << 26)) >> 27;
			b2 = (A * (ap1 + cp0 - ab) + (1 << 26)) >> 27;
			a0 = ap1 - cp0 + ab;
			a1 = 2 * (am1 - cp1);
			a2 = ap1 - cp0 - ab;
		}
	}

	w[0] = (s32)div64_s64(a1 * BF_EQ_Q27 + a0 / 2, a0);
	w[1] = (s32)div64_s64(a2 * BF_EQ_Q27 + a0 / 2, a0);
	w[2] = (s32)div64_s64(b1 * BF_EQ_Q27 + b0 / 2, b0);
	w[3] = (s32)div64_s64(b2 * BF_EQ_Q27 + b0 / 2, b0);
	w[4] = (s32)div64_s64(b0 * BF_EQ_Q27 + a0 / 2, a0);
}

/* Slope byte: 2^n-1 (n poles) -> 6/12/18/24 dB per oct; 0 = off. */
static u8 bf_eq_lc_slope_byte(s32 slope_db)
{
	switch (slope_db) {
	case 6:  return 0x01;
	case 12: return 0x03;
	case 18: return 0x07;
	case 24: return 0x0F;
	}
	return 0;
}

/* The 0x38 low-cut frequency word.  At 48 kHz it is K.f'.11656/(11656+f')
 * with K = 11508 and f' = f x the slope's factor, which keeps the composite
 * -3 dB point constant (cap_eq9 fit, 0.003%).  That is 2^27.w/(1+w) with w
 * the pole's 2.pi.f/fs, so f' scales with 48000/fs: TotalMix FX sends half
 * the word at 96 kHz and a quarter at 192 kHz for the same frequency.
 */
static u32 bf_eq_lc_freq_raw(s32 freq_hz, s32 slope_db, s32 fs)
{
	s64 num, den;
	s32 factor = 10000;

	if (freq_hz <= 0)
		return BF_EQ_LC_OFF;
	switch (slope_db) {
	case 6:
		factor = 15267;
		break;

	case 18:
		factor = 8061;
		break;

	case 24:
		factor = 6977;
		break;
	}
	/* f' x 48000/fs as a fraction: num / (5.fs), from 48000/10000. */
	num = (s64)freq_hz * factor * 24;
	den = 11656 * 5 * (s64)fs + num;
	return (u32)div64_s64(11508 * 11656 * num + den / 2, den);
}

/* The EQ strips: one control set each, two values for a stereo pair, as
 * the other controls of these channels.  first indexes chip->eq[].
 */
static const struct {
	const char *name;
	u8 first;
	u8 channels;
} bf_eq_strips[14] = {
	{ "AN1",             0, 1 },
	{ "AN2",             1, 1 },
	{ "AN3",             2, 1 },
	{ "AN4",             3, 1 },
	{ "AS1/2",           4, 2 },
	{ "ADAT3/4",         6, 2 },
	{ "ADAT5/6",         8, 2 },
	{ "ADAT7/8",        10, 2 },
	{ "AN1/2 Output",   12, 2 },
	{ "PH3/4 Output",   14, 2 },
	{ "AS1/2 Output",   16, 2 },
	{ "ADAT3/4 Output", 18, 2 },
	{ "ADAT5/6 Output", 20, 2 },
	{ "ADAT7/8 Output", 22, 2 },
};

/* The channel byte of a block: 0x00-0x0b for the inputs and 0x10-0x1b for
 * the outputs, both in the AN, PH/IN, AS, ADAT order (usbmon of TotalMix
 * FX, one channel at a time).
 */
static u8 bf_eq_channel_byte(int ch)
{
	return ch < BF_EQ_INPUTS ? ch : 0x10 + ch - BF_EQ_INPUTS;
}

/* How many EQs the unit runs at a rate.  TotalMix FX shows one mono EQ as
 * 5 %, 10 % and 20 % of the DSP at 48, 96 and 192 kHz (12 as 57 %, 20 as
 * 95 % at 48 kHz) and refuses the one that does not fit.
 */
static int bf_eq_slot_limit(unsigned int rate)
{
	if (rate > 96000)
		return 5;
	if (rate > 48000)
		return 10;
	return 21;
}

/* Byte 0 is the slot and byte 2 the channel it runs for; byte 3 is 0x80
 * for a slot in use and 0 for a free one.
 */
static void bf_eq_build_block(u8 *b, int slot, u8 channel, bool used, u8 slope,
			      const s32 bands[3][4], s32 shared, u32 lc)
{
	int band, k;

	memset(b, 0, BF_EQ_BLOCK_LEN);
	b[0] = slot;
	b[1] = slope;
	b[2] = channel;
	b[3] = used ? 0x80 : 0;
	for (band = 0; band < 3; band++) {
		for (k = 0; k < 4; k++) {
			put_unaligned_le32((u32)bands[band][k],
					   b + 0x04 + band * 0x10 + 4 * k);
		}
	}
	put_unaligned_le32((u32)shared, b + 0x34);
	put_unaligned_le32(lc, b + 0x38);
}

/* Upload one 64-byte block on bulk OUT ep 0x0A (interface 1). */
static int bf_eq_upload(struct snd_usb_babyface *chip, const u8 *block)
{
	u8 *buf;
	int ret, len;

	/* usb_bulk_msg DMA-maps the buffer: it must not be on the stack
	 * (usb_hcd_map_urb_for_dma returns -EAGAIN for stack buffers).
	 */
	buf = kmemdup(block, BF_EQ_BLOCK_LEN, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	ret = usb_bulk_msg(chip->dev, usb_sndbulkpipe(chip->dev, 0x0a),
			   buf, BF_EQ_BLOCK_LEN, &len, 1000);
	kfree(buf);
	if (!ret && len != BF_EQ_BLOCK_LEN)
		ret = -EIO;
	if (ret < 0)
		dev_err_ratelimited(&chip->dev->dev,
				    "EQ bulk upload failed: %d\n", ret);
	return ret;
}

/* A block that filters nothing: what takes a slot and what frees it. */
static int bf_eq_send_neutral(struct snd_usb_babyface *chip, int slot,
			      u8 channel, bool used)
{
	static const s32 identity[3][4];
	u8 b[BF_EQ_BLOCK_LEN];

	bf_eq_build_block(b, slot, channel, used, 0, identity, BF_EQ_Q27,
			  BF_EQ_LC_OFF);
	return bf_eq_upload(chip, b);
}

/* Send one channel's EQ, from its params and the rate, to the slot that
 * runs it.  Without a slot there is nothing to write: the params are used
 * when it gets one.
 */
static int bf_eq_send(struct snd_usb_babyface *chip, int ch)
{
	struct bf_eq_channel *e = &chip->eq[ch];
	s32 fs = chip->rate ? chip->rate : 48000;
	s32 bands[3][4];
	s32 shared = BF_EQ_Q27;
	u8 b[BF_EQ_BLOCK_LEN];
	int band, i;

	if (e->slot < 0)
		return 0;
	for (band = 0; band < 3; band++) {
		s32 w[5];

		bf_eq_band_words(w, e->band_type[band], e->band_freq[band],
				 e->band_q[band], e->band_gain[band], fs);
		for (i = 0; i < 4; i++)
			bands[band][i] = w[i];
		shared = bf_eq_cascade(shared, w[4]);
	}
	/* The slope byte is only valid while the low cut is engaged: a stale
	 * slope with 0x38 = off made the device apply a garbage-frequency cut
	 * (ear-verified: "low cut off" left only highs).
	 */
	bf_eq_build_block(b, e->slot, bf_eq_channel_byte(ch), true,
			  e->lc_hz > 0 ? bf_eq_lc_slope_byte(e->slope_db) : 0,
			  bands, shared,
			  bf_eq_lc_freq_raw(e->lc_hz, e->slope_db, fs));
	return bf_eq_upload(chip, b);
}

/* The slots in use, as a bit mask. */
static u32 bf_eq_slots_used(struct snd_usb_babyface *chip)
{
	u32 used = 0;
	int ch;

	for (ch = 0; ch < BF_EQ_CHANNELS; ch++) {
		if (chip->eq[ch].slot >= 0)
			used |= BIT(chip->eq[ch].slot);
	}
	return used;
}

static int bf_eq_slots_free(struct snd_usb_babyface *chip)
{
	return bf_eq_slot_limit(chip->rate) - hweight32(bf_eq_slots_used(chip));
}

/* Give the channels of a strip that are on the slots they miss: both or
 * none, so a pair never runs an EQ on one side only.  Returns how many
 * stay without, or a negative error.
 */
static int bf_eq_attach(struct snd_usb_babyface *chip, int strip)
{
	int first = bf_eq_strips[strip].first;
	int end = first + bf_eq_strips[strip].channels;
	int ch, err, need = 0;

	for (ch = first; ch < end; ch++)
		need += chip->eq[ch].on && chip->eq[ch].slot < 0;
	if (need > bf_eq_slots_free(chip))
		return need;

	for (ch = first; ch < end; ch++) {
		struct bf_eq_channel *e = &chip->eq[ch];

		if (!e->on || e->slot >= 0)
			continue;
		e->slot = ffz(bf_eq_slots_used(chip));
		/* RME's driver takes the slot with a neutral block first. */
		err = bf_eq_send_neutral(chip, e->slot, bf_eq_channel_byte(ch),
					 true);
		if (err >= 0)
			err = bf_eq_send(chip, ch);
		if (err < 0)
			return err;
	}
	return 0;
}

/* The same for every strip, in channel order.  A strip that does not fit
 * is passed over and the next ones are still tried.
 */
static int bf_eq_attach_all(struct snd_usb_babyface *chip)
{
	int strip, ret, left = 0;

	for (strip = 0; strip < ARRAY_SIZE(bf_eq_strips); strip++) {
		ret = bf_eq_attach(chip, strip);
		if (ret < 0)
			return ret;
		left += ret;
	}
	return left;
}

/* Release every channel and slot of the unit and send the EQs again: at
 * probe and resume, when the unit may hold anything, and at a rate change,
 * where the coefficients and the number of slots both depend on the rate.
 * An EQ that no longer fits stays on in its control and gets a slot when
 * there is room again.  A failure leaves eq_stale set, which retries at the next
 * hw_params.
 *
 * The caller holds chip->mutex, as for every function above that writes.
 */
int bf_eq_reupload(struct snd_usb_babyface *chip)
{
	int i, ret;

	lockdep_assert_held(&chip->mutex);

	chip->eq_stale = true;
	/* The unit keeps which slot a channel runs in, and only a block that
	 * names the channel takes it out.  One that is left there goes silent
	 * or runs the filter of whoever gets the slot next (measured on a
	 * Babyface Pro FS).  RME's driver releases the channels this way at a
	 * rate change, all with slot 0, and empties the slots when it starts.
	 */
	for (i = 0; i < BF_EQ_CHANNELS; i++) {
		chip->eq[i].slot = -1;
		ret = bf_eq_send_neutral(chip, 0, bf_eq_channel_byte(i), false);
		if (ret < 0)
			return ret;
	}
	for (i = 0; i < BF_EQ_SLOTS; i++) {
		ret = bf_eq_send_neutral(chip, i, 0, false);
		if (ret < 0)
			return ret;
	}
	ret = bf_eq_attach_all(chip);
	if (ret < 0)
		return ret;
	chip->eq_stale = false;
	if (ret > 0)
		dev_info(&chip->dev->dev,
			 "%d EQ channel(s) left out: the unit runs %d at %u Hz\n",
			 ret, bf_eq_slot_limit(chip->rate), chip->rate);
	return 0;
}

/* Switch the channels of a strip on or off.  Switching on more than the
 * unit has room for is refused as a whole, as TotalMix FX does.
 */
static int bf_eq_set_enable(struct snd_usb_babyface *chip, int strip,
			    const s32 *on)
{
	struct bf_eq_channel *e = &chip->eq[bf_eq_strips[strip].first];
	int n = bf_eq_strips[strip].channels;
	int free = bf_eq_slots_free(chip);
	bool old[2], changed = false, added = false;
	int i, err = 0, need = 0;

	for (i = 0; i < n; i++) {
		old[i] = e[i].on;
		changed |= on[i] != old[i];
		added |= on[i] && !old[i];
		need += on[i] && e[i].slot < 0;
		free += !on[i] && e[i].slot >= 0;
	}
	if (!changed)
		return 0;
	if (added && need > free)
		return -ENOSPC;

	for (i = 0; i < n; i++) {
		e[i].on = on[i];
		if (on[i] || e[i].slot < 0)
			continue;
		err = bf_eq_send_neutral(chip, e[i].slot,
					 bf_eq_channel_byte(bf_eq_strips[strip].first + i),
					 false);
		if (err < 0)
			goto error;
		e[i].slot = -1;
	}
	err = bf_eq_attach(chip, strip);
	if (err < 0)
		goto error;
	/* A freed slot goes to an EQ that a rate change left out. */
	if (bf_eq_attach_all(chip) < 0)
		chip->eq_stale = true;
	return 1;

error:
	/* What the unit holds is unknown until eq_stale empties it. */
	for (i = 0; i < n; i++) {
		e[i].on = old[i];
		if (!old[i])
			e[i].slot = -1;
	}
	chip->eq_stale = true;
	return err;
}

#define EQ_STRIP(pv)	((pv) >> 8)
#define EQ_PARAM(pv)	((pv) & 0xff)
/* params: 0 enable, 1-3 type, 4-6 freq, 7-9 q, 10-12 gain, 13 lc freq, 14 lc slope */

static const char *const bf_eq_type_texts[] = {
	"Off", "Bell", "Low Shelf", "High Shelf", NULL
};

static const char *const bf_eq_slope_texts[] = {
	"6 dB/oct", "12 dB/oct", "18 dB/oct", "24 dB/oct", NULL
};

/* Type 1-3 and slope 14 are enumerated. */
static bool bf_eq_param_is_enum(int param)
{
	return (param >= 1 && param <= 3) || param == 14;
}

/* The range of a param, as its control shows it. */
static void bf_eq_param_range(int param, int *min, int *max)
{
	*min = 0;
	if (param == 0) {
		*max = 1;
	} else if (bf_eq_param_is_enum(param)) {
		*max = 3;
	} else if (param >= 7 && param <= 9) {
		*min = 5;
		*max = 1000;
	} else if (param >= 10 && param <= 12) {
		*min = -240;
		*max = 240;
	} else {
		*max = 20000;
	}
}

/* Where a param other than 0 is kept. */
static s32 *bf_eq_param_ptr(struct bf_eq_channel *e, int param)
{
	int band = (param - 1) % 3;

	switch (param) {
	case 1 ... 3:
		return &e->band_type[band];
	case 4 ... 6:
		return &e->band_freq[band];
	case 7 ... 9:
		return &e->band_q[band];
	case 10 ... 12:
		return &e->band_gain[band];
	case 13:
		return &e->lc_hz;
	default:
		return &e->slope_db;
	}
}

static int bf_eq_info(struct snd_kcontrol *kctl,
		      struct snd_ctl_elem_info *uinfo)
{
	int param = EQ_PARAM(kctl->private_value);
	int channels = bf_eq_strips[EQ_STRIP(kctl->private_value)].channels;
	int min, max;

	if (bf_eq_param_is_enum(param))
		return snd_ctl_enum_info(uinfo, channels, 4,
					 param == 14 ? bf_eq_slope_texts :
						       bf_eq_type_texts);

	bf_eq_param_range(param, &min, &max);
	uinfo->type = param == 0 ? SNDRV_CTL_ELEM_TYPE_BOOLEAN :
				   SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = channels;
	uinfo->value.integer.min = min;
	uinfo->value.integer.max = max;
	uinfo->value.integer.step = 1;
	return 0;
}

static int bf_eq_get(struct snd_kcontrol *kctl,
		     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int strip = EQ_STRIP(kctl->private_value);
	int param = EQ_PARAM(kctl->private_value);
	struct bf_eq_channel *e = &chip->eq[bf_eq_strips[strip].first];
	int i;

	guard(mutex)(&chip->mutex);
	for (i = 0; i < bf_eq_strips[strip].channels; i++) {
		s32 v = param ? *bf_eq_param_ptr(&e[i], param) : e[i].on;

		/* The slope is kept in dB/oct: 6/12/18/24 are items 0-3. */
		if (param == 14)
			v = v / 6 - 1;
		if (bf_eq_param_is_enum(param))
			ucontrol->value.enumerated.item[i] = v;
		else
			ucontrol->value.integer.value[i] = v;
	}
	return 0;
}

static int bf_eq_put(struct snd_kcontrol *kctl,
		     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	int strip = EQ_STRIP(kctl->private_value);
	int param = EQ_PARAM(kctl->private_value);
	int first = bf_eq_strips[strip].first;
	int n = bf_eq_strips[strip].channels;
	int i, min, max, err = 0;
	bool changed = false;
	s32 new[2], old[2];

	/* Checked here as well: the ALSA core only does it with
	 * CONFIG_SND_CTL_INPUT_VALIDATION, and an out-of-range value would
	 * reach the Q27 coefficient math (bf_eq_band_words/bf_exp2) and
	 * shift by >= width (undefined behaviour).
	 */
	bf_eq_param_range(param, &min, &max);
	for (i = 0; i < n; i++) {
		long v = bf_eq_param_is_enum(param) ?
			 min_t(unsigned int, ucontrol->value.enumerated.item[i],
			       INT_MAX) :
			 ucontrol->value.integer.value[i];

		if (v < min || v > max)
			return -EINVAL;
		new[i] = param == 14 ? (v + 1) * 6 : v;
	}

	guard(mutex)(&chip->mutex);
	if (chip->shutdown)
		return -ENODEV;
	if (param == 0)
		return bf_eq_set_enable(chip, strip, new);

	for (i = 0; i < n; i++) {
		s32 *v = bf_eq_param_ptr(&chip->eq[first + i], param);

		old[i] = *v;
		*v = new[i];
		if (new[i] == old[i])
			continue;
		changed = true;
		if (err >= 0)
			err = bf_eq_send(chip, first + i);
	}
	if (err < 0) {
		for (i = 0; i < n; i++)
			*bf_eq_param_ptr(&chip->eq[first + i], param) = old[i];
		chip->eq_stale = true;
		return err;
	}
	return changed;
}

/* The Q controls declare 5..1000 (Q x 100) and bf_eq_put() rejects
 * anything below 5, so a zeroed band_q would read back out of range -
 * alsactl then fails to restore it (EINVAL) - and could reach the
 * coefficient math.  Seed the neutral Q 1.0 on every channel at probe,
 * before any saved state is applied so a restore still overrides it.
 */
void bf_eq_defaults(struct snd_usb_babyface *chip)
{
	int ch, band;

	for (ch = 0; ch < BF_EQ_CHANNELS; ch++) {
		chip->eq[ch].slot = -1;
		chip->eq[ch].slope_db = 6;
		for (band = 0; band < 3; band++)
			chip->eq[ch].band_q[band] = 100;
	}
}

int babyface_create_eq(struct snd_usb_babyface *chip)
{
	static const char *const params[] = {
		"EQ Enable",
		"EQ Band 1 Type", "EQ Band 2 Type", "EQ Band 3 Type",
		"EQ Band 1 Freq", "EQ Band 2 Freq", "EQ Band 3 Freq",
		"EQ Band 1 Q", "EQ Band 2 Q", "EQ Band 3 Q",
		"EQ Band 1 Gain", "EQ Band 2 Gain", "EQ Band 3 Gain",
		"EQ Low Cut Freq", "EQ Low Cut Slope",
	};
	int strip, i, err;

	for (strip = 0; strip < ARRAY_SIZE(bf_eq_strips); strip++) {
		for (i = 0; i < ARRAY_SIZE(params); i++) {
			struct snd_kcontrol *kctl;
			char name[64];

			snprintf(name, sizeof(name), "%s %s",
				 bf_eq_strips[strip].name, params[i]);
			kctl = snd_ctl_new1(&(struct snd_kcontrol_new){
				.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
				.name = "EQ",
				.index = 0,
				.info = bf_eq_info,
				.get = bf_eq_get,
				.put = bf_eq_put,
				.private_value = (strip << 8) | i,
			}, chip);
			if (!kctl)
				return -ENOMEM;
			strscpy(kctl->id.name, name, sizeof(kctl->id.name));
			err = snd_ctl_add(chip->card, kctl);
			if (err < 0)
				return err;
		}
	}
	return 0;
}
