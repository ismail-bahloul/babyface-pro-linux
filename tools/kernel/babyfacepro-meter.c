// SPDX-License-Identifier: GPL-2.0-only
/*
 * RME Babyface Pro / Pro FS - proprietary-mode USB audio driver
 *
 * Level meters.  The unit measures its own levels and answers a read
 * of bulk IN endpoint 0x85 (interface 1) with one struct
 * bf_meter_block, with or without a stream and with no enable command.
 *
 * "Level Meter Peak" and "Level Meter RMS" have one value per slot of
 * the block, as linear magnitudes from 0 to 0x7fffff (0 dBFS):
 *
 *    0-11  inputs, in the order of the capture channels
 *   12-23  playback channels
 *   24-25  the FX return
 *   26-37  outputs
 *   38-39  the FX send
 *
 * The inputs are the physical ones: a capture channel with its output
 * looped back records something else.
 */
#include <linux/array_size.h>
#include <linux/ktime.h>
#include <linux/lockdep.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/usb.h>
#include <sound/control.h>
#include <sound/core.h>
#include <sound/tlv.h>

#include "babyfacepro.h"

#define BF_METER_IFACE		1
#define BF_METER_EP		0x85
#define BF_METER_FULL_SCALE	0x7fffff

/* A read asks for a whole packet, and a block answers in about 40 us. */
#define BF_METER_PACKET_BYTES	512
#define BF_METER_TIMEOUT_MS	20
/* Reads closer together than this share a block. */
#define BF_METER_CACHE_MS	5
/* No other transfer for this long after one that failed. */
#define BF_METER_RETRY_MS	250
/* A peak is kept for at least this long, see bf_meter_age(). */
#define BF_METER_HOLD_MS	50
/* After a pause this long the unit's peaks are too old to show. */
#define BF_METER_STALE_MS	2000
/* A peak above full scale may be false this long after a clock change. */
#define BF_METER_SETTLE_MS	1000

/* The power is acc >> 8, where each sample x does
 * acc = acc - (acc >> 13) + 16 * x^2: 512 times the mean square over
 * about 8192 samples.  The peak is 16 times the largest magnitude since
 * the last read, whoever did that.
 */
struct bf_meter_block {
	__le64 power[BF_METER_SLOTS];
	__le32 peak[BF_METER_SLOTS];
};

#define BF_METER_POWER_SHIFT	9
#define BF_METER_PEAK_SHIFT	4
/* What a single sample at full scale adds to the power. */
#define BF_METER_POWER_OVER	(1ULL << 42)

static const DECLARE_TLV_DB_LINEAR(bf_meter_tlv, TLV_DB_GAIN_MUTE, 0);

static int bf_meter_fetch(struct snd_usb_babyface *chip)
{
	int len, err;

	err = usb_bulk_msg(chip->dev, usb_rcvbulkpipe(chip->dev, BF_METER_EP),
			   chip->meter.block, BF_METER_PACKET_BYTES, &len,
			   BF_METER_TIMEOUT_MS);
	if (!err && len != sizeof(*chip->meter.block))
		err = -EIO;
	return err;
}

/* A read resets the peaks in the unit, for every program.  So keep them
 * here for a hold time or more: programs that read at least that often
 * all see every peak, however many they are.  The peaks move to
 * ->peak_old after one hold time and go after two.
 */
static void bf_meter_age(struct bf_meter *m, ktime_t now)
{
	s64 age = ktime_ms_delta(now, m->hold_start);

	if (age < BF_METER_HOLD_MS)
		return;
	if (age < 2 * BF_METER_HOLD_MS)
		memcpy(m->peak_old, m->peak, sizeof(m->peak_old));
	else
		memset(m->peak_old, 0, sizeof(m->peak_old));
	memset(m->peak, 0, sizeof(m->peak));
	m->hold_start = now;
}

/* The unit has 12 channels each way at 48 kHz, 8 at 96 and 6 at 192.  The
 * power of the others stays as it was when the rate changed.
 */
static bool bf_meter_slot_unused(struct snd_usb_babyface *chip, int slot)
{
	/* The frame has the FX pair on top. */
	int channels = READ_ONCE(chip->frame_bytes) / 4 - 2;

	if (slot < 24)
		return slot % 12 >= channels;
	return slot >= 26 && slot < 38 && slot - 26 >= channels;
}

/* Bring the levels up to date.  A failed transfer gives silence and no
 * error: alsactl stores no state, for any card, when a control fails to
 * read.
 */
static void bf_meter_update(struct snd_usb_babyface *chip)
{
	struct bf_meter *m = &chip->meter;
	/* Counts in suspend, so that no peak is held across one. */
	ktime_t now = ktime_get_boottime();
	bool stale;
	int i, err;

	lockdep_assert_held(&m->mutex);
	if (ktime_before(now, m->next_read))
		return;

	err = bf_meter_fetch(chip);
	if (err) {
		/* An unplug is no news. */
		if (!m->failed && err != -ENODEV && err != -ESHUTDOWN)
			dev_warn(&chip->dev->dev,
				 "level meter read failed: %d\n", err);
		m->failed = true;
		memset(m->power, 0, sizeof(m->power));
		memset(m->peak, 0, sizeof(m->peak));
		memset(m->peak_old, 0, sizeof(m->peak_old));
		m->next_read = ktime_add_ms(ktime_get_boottime(),
					    BF_METER_RETRY_MS);
		return;
	}

	m->failed = false;
	m->next_read = ktime_add_ms(now, BF_METER_CACHE_MS);
	/* The unit keeps a peak until it is read: count from the first read
	 * after the change, however late that is.
	 */
	if (READ_ONCE(m->clock_changed)) {
		WRITE_ONCE(m->clock_changed, false);
		m->settled = ktime_add_ms(now, BF_METER_SETTLE_MS);
	}
	stale = ktime_ms_delta(now, m->last_read) >= BF_METER_STALE_MS;
	m->last_read = now;
	bf_meter_age(m, now);
	for (i = 0; i < BF_METER_SLOTS; i++) {
		u32 peak = le32_to_cpu(m->block->peak[i]) >> BF_METER_PEAK_SHIFT;

		m->power[i] = le64_to_cpu(m->block->power[i]);
		if (bf_meter_slot_unused(chip, i))
			m->power[i] = 0;
		if (stale)
			continue;
		/* Switching the sample rate from 48 or 96 to 192 kHz leaves
		 * one peak above full scale in some inputs, without the power
		 * that such a sample would bring.  At any other time it is an
		 * overload.
		 */
		if (peak > BF_METER_FULL_SCALE &&
		    m->power[i] < BF_METER_POWER_OVER &&
		    ktime_before(now, m->settled))
			continue;
		m->peak[i] = max(m->peak[i], min(peak, BF_METER_FULL_SCALE));
	}
}

static int bf_meter_info(struct snd_kcontrol *kctl,
			 struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = BF_METER_SLOTS;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = BF_METER_FULL_SCALE;
	return 0;
}

static int bf_meter_peak_get(struct snd_kcontrol *kctl,
			     struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	struct bf_meter *m = &chip->meter;
	int i;

	guard(mutex)(&m->mutex);
	if (READ_ONCE(chip->shutdown))
		return -ENODEV;
	bf_meter_update(chip);
	for (i = 0; i < BF_METER_SLOTS; i++)
		ucontrol->value.integer.value[i] =
			max(m->peak[i], m->peak_old[i]);
	return 0;
}

static int bf_meter_rms_get(struct snd_kcontrol *kctl,
			    struct snd_ctl_elem_value *ucontrol)
{
	struct snd_usb_babyface *chip = snd_kcontrol_chip(kctl);
	struct bf_meter *m = &chip->meter;
	int i;

	guard(mutex)(&m->mutex);
	if (READ_ONCE(chip->shutdown))
		return -ENODEV;
	bf_meter_update(chip);
	for (i = 0; i < BF_METER_SLOTS; i++)
		ucontrol->value.integer.value[i] =
			min(int_sqrt64(m->power[i] >> BF_METER_POWER_SHIFT),
			    BF_METER_FULL_SCALE);
	return 0;
}

static const struct snd_kcontrol_new bf_meter_ctls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_PCM,
		.name = "Level Meter Peak",
		.access = SNDRV_CTL_ELEM_ACCESS_READ |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE |
			  SNDRV_CTL_ELEM_ACCESS_TLV_READ,
		.info = bf_meter_info,
		.get = bf_meter_peak_get,
		.tlv.p = bf_meter_tlv,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_PCM,
		.name = "Level Meter RMS",
		.access = SNDRV_CTL_ELEM_ACCESS_READ |
			  SNDRV_CTL_ELEM_ACCESS_VOLATILE |
			  SNDRV_CTL_ELEM_ACCESS_TLV_READ,
		.info = bf_meter_info,
		.get = bf_meter_rms_get,
		.tlv.p = bf_meter_tlv,
	},
};

int babyface_create_meters(struct snd_usb_babyface *chip)
{
	static const u8 eps[] = { BF_METER_EP, 0 };
	struct usb_interface *intf = usb_ifnum_to_if(chip->dev, BF_METER_IFACE);
	int i, err;

	if (!intf || !usb_check_bulk_endpoints(intf, eps)) {
		dev_dbg(&chip->dev->dev, "no level meter endpoint\n");
		return 0;
	}
	/* usb_bulk_msg() maps it for DMA.  Freed with the card. */
	chip->meter.block = kmalloc(BF_METER_PACKET_BYTES, GFP_KERNEL);
	if (!chip->meter.block)
		return -ENOMEM;

	for (i = 0; i < ARRAY_SIZE(bf_meter_ctls); i++) {
		struct snd_kcontrol *kctl = snd_ctl_new1(&bf_meter_ctls[i], chip);

		if (!kctl)
			return -ENOMEM;
		err = snd_ctl_add(chip->card, kctl);
		if (err < 0)
			return err;
	}
	return 0;
}
