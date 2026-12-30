// SPDX-License-Identifier: GPL-2.0-only
/* Run babyfacepro-meter.c with the real driver header and ctl_shim.h.
 * selftests.sh supplies the kernel header stubs.
 *
 * only:
 */
#include <assert.h>
#include <math.h>

#define SNDRV_CTL_ELEM_IFACE_PCM 2
#undef TLV_DB_GAIN_MUTE
#define TLV_DB_GAIN_MUTE -9999999

typedef u32 __le32;
typedef u64 __le64;
#define le32_to_cpu(x)		(x)
#define le64_to_cpu(x)		(x)

struct usb_interface { bool has_meter; };
static struct usb_interface intf = { true };
static struct usb_interface *iface1 = &intf;
#define usb_ifnum_to_if(dev, n)	((void)(dev), (n) == 1 ? iface1 : NULL)

static bool usb_check_bulk_endpoints(const struct usb_interface *i, const u8 *eps)
{
	assert(eps[0] == 0x85 && !eps[1]);
	return i->has_meter;
}

static inline u32 int_sqrt64(u64 x)
{
	u64 r = (u64)sqrtl((long double)x);

	while (r * r > x)
		r--;
	while ((r + 1) * (r + 1) <= x)
		r++;
	return (u32)r;
}

static ktime_t now_ms;
#define ktime_get_boottime()	(now_ms * 1000000)
#define ktime_before(a, b)	((a) < (b))
#define ktime_add_ms(a, ms)	((a) + (ms) * 1000000LL)

static bool no_memory;
#define kmalloc(n, flags)	(assert((n) == 512), no_memory ? NULL : malloc(n))

static int add_fails_at = -1;
#define snd_ctl_add(card, k)	\
	(n_controls == add_fails_at ? (free(k), -EBUSY) : snd_ctl_add(card, k))

static int new_fails_at = -1;
#define snd_ctl_new1(n, chip)	\
	(n_controls == new_fails_at ? NULL : snd_ctl_new1(n, chip))

static int warnings;
#undef dev_warn
#define dev_warn(d, ...)	((void)(d), warnings++)

/* The meter lock, for real: everything below checks that it is held. */
static struct mutex *held;
static inline struct mutex *lock(struct mutex *m)
{
	assert(!held);
	held = m;
	return m;
}

static inline void unlock(struct mutex **m)
{
	assert(held == *m);
	held = NULL;
}

#undef guard_mutex
#define guard_mutex(l)	\
	struct mutex *_guard __attribute__((cleanup(unlock), unused)) = lock(l)
#undef lockdep_assert_held
#define lockdep_assert_held(l)	assert(held == (l))

/* The unit.  A transfer sends the loudest peaks since the last one and
 * resets them; the level that is playing sets them again as time passes.
 */
static struct { u64 power[40]; u32 peak[40]; u8 more[32]; } block;
static u32 playing[40];
static ktime_t played_until;
static int reply, fail, transfers;
static struct snd_usb_babyface chip;

/* A level on the wire: the mean square 512 x x^2, the peak 16 x x. */
static void put_level(int slot, u32 rms, u32 peak)
{
	block.power[slot] = 512ULL * rms * rms;
	block.peak[slot] = peak * 16;
}

#undef usb_sndbulkpipe
#define usb_rcvbulkpipe(dev, ep)	((void)(dev), 0x1000 | (ep))
#define usb_sndbulkpipe(dev, ep)	((void)(dev), 0x2000 | (ep))

static inline int unit_bulk_msg(void *dev, int pipe, void *data, int size,
				int *len, int timeout)
{
	int i;

	(void)dev;
	assert(held == &chip.meter.mutex);
	assert(pipe == 0x1085 && size == 512 && timeout == 20);
	transfers++;
	if (fail)
		return fail;
	for (i = 0; i < 40; i++)
		if (playing[i] && now_ms > played_until)
			block.peak[i] = max(block.peak[i], playing[i] * 16);
	played_until = now_ms;
	memcpy(data, &block, reply);
	*len = reply;
	memset(block.peak, 0, sizeof(block.peak));
	return 0;
}
#define usb_bulk_msg unit_bulk_msg

#include "babyfacepro-meter.c"

#define FS		0x7fffff
#define HOLD		50

static struct usb_device dev;

enum { PEAK, RMS };

static int rd(int kind, long *out)
{
	static struct snd_ctl_elem_value v;
	int i, err;

	memset(&v, 0, sizeof(v));
	err = controls[kind]->n.get(controls[kind], &v);
	assert(!held);
	for (i = 0; i < 40; i++)
		out[i] = v.value.integer.value[i];
	return err;
}

static long level0(int kind)
{
	long v[40];

	assert(!rd(kind, v));
	return v[0];
}
#define peak0()	level0(PEAK)
#define rms0()	level0(RMS)

/* A unit that is being read already. */
static void reset(void)
{
	struct bf_meter_block *b = chip.meter.block;

	memset(&chip.meter, 0, sizeof(chip.meter));
	chip.meter.block = b;
	memset(&block, 0, sizeof(block));
	memset(playing, 0, sizeof(playing));
	reply = 480;
	fail = 0;
	now_ms = 1000000;
	played_until = 0;
	peak0();
	now_ms += 500;
	transfers = 0;
	warnings = 0;
}

static void drop_controls(void)
{
	while (n_controls)
		free(controls[--n_controls]);
	free(chip.meter.block);
	chip.meter.block = NULL;
}

static void check_controls(void)
{
	static const char * const names[] = {
		"Level Meter Peak", "Level Meter RMS",
	};
	int i;

	/* Without the endpoint there are no controls, and no error. */
	iface1 = NULL;
	assert(!babyface_create_meters(&chip) && !n_controls);
	iface1 = &intf;
	intf.has_meter = false;
	assert(!babyface_create_meters(&chip) && !n_controls);
	intf.has_meter = true;

	no_memory = true;
	assert(babyface_create_meters(&chip) == -ENOMEM && !n_controls);
	no_memory = false;
	for (i = 0; i < 2; i++) {
		add_fails_at = i;
		assert(babyface_create_meters(&chip) == -EBUSY);
		assert(n_controls == i);
		drop_controls();
	}
	add_fails_at = -1;
	new_fails_at = 1;
	assert(babyface_create_meters(&chip) == -ENOMEM && n_controls == 1);
	drop_controls();
	new_fails_at = -1;

	assert(!babyface_create_meters(&chip));
	assert(n_controls == ARRAY_SIZE(names));
	for (i = 0; i < n_controls; i++) {
		struct snd_kcontrol *k = controls[i];
		struct snd_ctl_elem_info info;

		assert(!strcmp(k->id.name, names[i]));
		assert(k->n.iface == SNDRV_CTL_ELEM_IFACE_PCM);
		assert(k->n.access == (SNDRV_CTL_ELEM_ACCESS_READ |
				       SNDRV_CTL_ELEM_ACCESS_VOLATILE |
				       SNDRV_CTL_ELEM_ACCESS_TLV_READ));
		assert(!k->n.put && k->n.tlv.p && !k->n.info(k, &info));
		assert(info.type == SNDRV_CTL_ELEM_TYPE_INTEGER);
		assert(info.count == 40 && info.value.integer.min == 0);
		assert(info.value.integer.max == FS);
	}
}

static void check_block(void)
{
	long v[40];
	int i;

	/* Every slot, in the order of the block. */
	reset();
	for (i = 0; i < 40; i++)
		put_level(i, 1000 + i, 2000 + i);
	assert(!rd(PEAK, v));
	for (i = 0; i < 40; i++)
		assert(v[i] == 2000 + i);
	assert(!rd(RMS, v));
	for (i = 0; i < 40; i++)
		assert(v[i] == 1000 + i);

	/* Reads less than 5 ms apart share a transfer. */
	assert(transfers == 1);
	now_ms += 4;
	rms0();
	assert(transfers == 1);
	now_ms += 1;
	rms0();
	assert(transfers == 2);

	/* Full scale exactly, and the silent floor of raw 31. */
	reset();
	put_level(0, FS, FS);
	block.power[1] = 31;
	assert(peak0() == FS && rms0() == FS);
	assert(!rd(RMS, v) && v[1] == 0);

	/* Above full scale both clamp. */
	reset();
	block.power[0] = UINT64_MAX;
	block.peak[0] = UINT32_MAX;
	assert(rms0() == FS && peak0() == FS);
	reset();
	block.power[0] = 1ULL << 42;
	block.peak[0] = (FS + 1) * 16;
	assert(peak0() == FS);

	/* One sample above full scale in silence, read late: an overload. */
	reset();
	put_level(0, 100, FS + 1);
	assert(peak0() == FS);
}

/* After a change to 192 kHz: a peak above full scale that is not a level.
 * In a capture the slot had no power; on 2026-12-30 AN1 had an RMS of
 * -53 dBFS at most and AN3 -108.  The other slots of the block still count.
 */
static void check_clock_change(void)
{
	static const int late[] = { 0, 15, 900, 1900 };
	unsigned int i;
	long v[40];

	reset();
	chip.meter.clock_changed = true;
	block.peak[0] = 0x6b000000;
	put_level(2, 18781, 0);
	block.peak[2] = 0x6b000000;
	block.power[3] = (1ULL << 42) - 1;
	block.peak[3] = 0x6b000000;
	put_level(1, 0, 77);
	block.power[4] = 1ULL << 42;
	block.peak[4] = (FS + 1) * 16;
	put_level(5, 0, FS);
	assert(!rd(PEAK, v));
	assert(v[0] == 0 && v[1] == 77 && v[2] == 0 && v[3] == 0);
	/* With its power, or not above full scale, it is one. */
	assert(v[4] == FS && v[5] == FS);

	/* However long nobody has read since the change, and for a second
	 * from the first read.
	 */
	for (i = 0; i < ARRAY_SIZE(late); i++) {
		reset();
		chip.meter.clock_changed = true;
		now_ms += late[i];
		block.peak[0] = 0x6b000000;
		assert(peak0() == 0);
		now_ms += 999;
		block.peak[0] = 0x6b000000;
		assert(peak0() == 0);
		now_ms += 5;
		block.peak[0] = 0x6b000000;
		assert(peak0() == FS);
	}

	/* A failed read has not seen it. */
	reset();
	chip.meter.clock_changed = true;
	fail = -EPIPE;
	peak0();
	fail = 0;
	now_ms += 1100;
	block.peak[0] = 0x6b000000;
	assert(peak0() == 0);
}

/* The channels that a rate does not have keep an old power in the unit. */
static void check_rates(void)
{
	static const struct { int frame_bytes, channels; } rates[] = {
		{ 56, 12 }, { 40, 8 }, { 32, 6 },
	};
	unsigned int r;
	long v[40];
	int i;

	for (r = 0; r < ARRAY_SIZE(rates); r++) {
		int n = rates[r].channels;

		reset();
		chip.frame_bytes = rates[r].frame_bytes;
		for (i = 0; i < 40; i++)
			put_level(i, 1000 + i, 0);
		assert(!rd(RMS, v));
		for (i = 0; i < 12; i++) {
			assert(v[i] == (i < n ? 1000 + i : 0));
			assert(v[12 + i] == (i < n ? 1012 + i : 0));
			assert(v[26 + i] == (i < n ? 1026 + i : 0));
		}
		/* The FX pairs are there at every rate. */
		assert(v[24] == 1024 && v[25] == 1025);
		assert(v[38] == 1038 && v[39] == 1039);
	}
	chip.frame_bytes = 56;
}

/* A click of one read is seen by every reader that comes often enough,
 * whatever the other one does, and is gone after two holds and two of
 * the longest read intervals.
 */
static void check_readers(void)
{
	int fast, slow, start, t;

	for (fast = 5; fast <= HOLD; fast += 5) {
		for (slow = 5; slow <= HOLD; slow += 5) {
			for (start = 0; start < HOLD; start += 10) {
				bool a = false, b = false;

				reset();
				for (t = 0; t < 1100; t++, now_ms++) {
					if (t == 200 + start)
						put_level(0, 0, 9000);
					if (t % fast == 0 && peak0() == 9000)
						a = true;
					if (t % slow == 3 % slow && peak0() == 9000)
						b = true;
				}
				assert(a && b);
				assert(peak0() == 0);
			}
		}
	}

	/* From the read that finds it a peak stays for one hold time, wherever
	 * that read falls in it, and for two and a read at most.
	 */
	for (start = 0; start < HOLD + 5; start++) {
		reset();
		for (t = 0; t < 500; t++, now_ms++)
			peak0();
		for (t = 0; t < start; t++, now_ms++)
			peak0();
		put_level(0, 0, 9000);
		while (peak0() != 9000)
			now_ms++;
		for (t = 0; t <= HOLD; t++, now_ms++)
			assert(peak0() == 9000);
		for (; t <= 2 * HOLD + 10; t++, now_ms++)
			peak0();
		assert(peak0() == 0);
	}

	/* A steady level reads steady, at any rate. */
	for (fast = 1; fast < 1500; fast += 13) {
		reset();
		playing[0] = 4321;
		for (t = 0; t < 40; t++, now_ms += fast)
			assert(peak0() == 4321);
	}

	/* A slow reader sees what came since its last read, and no more. */
	reset();
	peak0();
	put_level(0, 0, 600);
	now_ms += 1999;
	assert(peak0() == 600);
	now_ms += 250;
	assert(peak0() == 0);
}

/* Nobody read for two seconds: the old thump is not shown, by the first
 * read or a later one, and what plays now is.
 */
static void check_pause(void)
{
	int ms;

	for (ms = 2000; ms < 100000; ms += 7000) {
		reset();
		peak0();
		put_level(0, 100, FS);
		now_ms += ms;
		assert(peak0() == 0 && rms0() == 100);
		playing[0] = 300;
		now_ms += 5;
		assert(peak0() == 300 && rms0() == 100);
	}
}

/* A failed read is silence, not an error, and is not tried again for
 * 250 ms.  The log has one line per failure, not per try, and none for
 * an unplug.
 */
static void check_failure(void)
{
	static const int errors[] = {
		-ETIMEDOUT, -EPIPE, -EIO, -ENODEV, -ESHUTDOWN,
	};
	unsigned int e;
	int t, round;

	for (e = 0; e < ARRAY_SIZE(errors); e++) {
		bool quiet = errors[e] == -ENODEV || errors[e] == -ESHUTDOWN;

		reset();
		for (round = 1; round <= 2; round++) {
			/* One peak in either half of the hold. */
			put_level(0, 100, 500);
			assert(peak0() == 500);
			now_ms += HOLD;
			put_level(0, 100, 400);
			assert(peak0() == 500);
			now_ms += 10;

			fail = errors[e];
			transfers = 0;
			for (t = 0; t < 1000; t++, now_ms++) {
				assert(peak0() == 0 && rms0() == 0);
				assert(transfers == t / 250 + 1);
			}
			assert(warnings == (quiet ? 0 : round));

			/* Back, with nothing left from before. */
			fail = 0;
			now_ms += 250;
			assert(peak0() == 0 && rms0() == 100);
			now_ms += 1000;
		}
	}

	/* Neither a short block nor a long one is decoded. */
	for (e = 479; e <= 512; e += 33) {
		reset();
		put_level(0, 100, 500);
		reply = e;
		assert(peak0() == 0 && rms0() == 0 && warnings == 1);
	}
}

static void check_disconnect(void)
{
	long v[40];

	reset();
	chip.shutdown = true;
	assert(rd(PEAK, v) == -ENODEV && rd(RMS, v) == -ENODEV);
	assert(transfers == 0);
	chip.shutdown = false;
}

int main(void)
{
	chip.dev = &dev;
	chip.frame_bytes = 56;
	check_controls();
	check_block();
	check_clock_change();
	check_rates();
	check_readers();
	check_pause();
	check_failure();
	check_disconnect();
	drop_controls();
	printf("ok meter_selftest\n");
	return 0;
}
