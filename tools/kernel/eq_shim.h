/* eq_shim.h - the kernel types and helpers the EQ slot code uses, reduced
 * to what eq_slot_selftest.c needs to run it in userspace.
 *
 * As pcm_shim.h does for the completion path: the structures hold only the
 * fields the extracted functions touch, under the driver's names, so a
 * field renamed in the driver breaks the build here.
 */
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define BIT(n)			(1u << (n))
#define ffz(x)			__builtin_ctz(~(x))
#define hweight32(x)		__builtin_popcount(x)
#define min_t(t, a, b)		((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define GFP_KERNEL		0

struct mutex { int unused; };
#define lockdep_assert_held(l)	((void)(l))
#define guard(type)		guard_##type
#define guard_mutex(l)		((void)(l))

struct device { int unused; };
struct usb_device { struct device dev; };
#define dev_err_ratelimited(d, ...)	((void)(d))
#define dev_info(d, ...)	((void)(d))

static inline void put_unaligned_le32(uint32_t v, uint8_t *p)
{
	p[0] = v;
	p[1] = v >> 8;
	p[2] = v >> 16;
	p[3] = v >> 24;
}

static inline void *kmemdup(const void *p, size_t len, int flags)
{
	void *q = malloc(len);

	(void)flags;
	if (q)
		memcpy(q, p, len);
	return q;
}
#define kfree(p)		free(p)

/* The simulated unit (eq_slot_selftest.c). */
static int usb_bulk_msg(struct usb_device *dev, int pipe, void *data, int len,
			int *actual, int timeout);
#define usb_sndbulkpipe(d, ep)	(ep)

struct snd_kcontrol {
	unsigned long private_value;
	void *chip;
};
#define snd_kcontrol_chip(k)	((k)->chip)

struct snd_ctl_elem_value {
	union {
		struct { long value[2]; } integer;
		struct { unsigned int item[2]; } enumerated;
	} value;
};

struct bf_eq_channel {
	bool on;
	int8_t slot;
	int32_t slope_db;
	int32_t lc_hz;
	int32_t band_type[3];
	int32_t band_freq[3];
	int32_t band_q[3];
	int32_t band_gain[3];
};

struct snd_usb_babyface {
	struct usb_device *dev;
	struct mutex mutex;
	unsigned int rate;
	bool shutdown;
	struct bf_eq_channel eq[24];
	bool eq_stale;
};
