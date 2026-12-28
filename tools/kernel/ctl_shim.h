/* ctl_shim.h - the kernel types and helpers the control surface uses,
 * reduced to what rollback_selftest.c needs to compile the whole of
 * babyfacepro-ctl.c, with the real babyfacepro.h, in userspace.
 *
 * selftests.sh gives the compiler empty files for the <linux/...> and
 * <sound/...> headers, and this one in their place.
 */
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned long snd_pcm_uframes_t;
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;
typedef long long ktime_t;
typedef uint64_t dma_addr_t;
typedef int spinlock_t;
typedef int atomic_t;
typedef int snd_pcm_state_t;

#define __rcu
#define ARRAY_SIZE(a)		(sizeof(a) / sizeof((a)[0]))
#define BIT(n)			(1u << (n))
#define S32_MAX			INT32_MAX
#define min(a, b)		({ __auto_type _a = (a); __auto_type _b = (b); \
				   _a < _b ? _a : _b; })
#define max(a, b)		({ __auto_type _a = (a); __auto_type _b = (b); \
				   _a > _b ? _a : _b; })
#define max3(a, b, c)		max(max(a, b), c)
#define min_t(t, a, b)		min((t)(a), (t)(b))
#define max_t(t, a, b)		max((t)(a), (t)(b))
#define clamp(v, lo, hi)	({ __auto_type _v = (v); \
				   _v < (lo) ? (lo) : _v > (hi) ? (hi) : _v; })
#define clamp_t(t, v, lo, hi)	clamp((t)(v), (t)(lo), (t)(hi))
#define ffz(x)			__builtin_ctz(~(x))
#define hweight32(x)		__builtin_popcount(x)
#define ilog2(n)		(63 - __builtin_clzll((unsigned long long)(n)))
#define div_s64(a, b)		((s64)(a) / (s32)(b))
#define div_u64(a, b)		((u64)(a) / (u32)(b))
#define div64_s64(a, b)		((s64)(a) / (s64)(b))
#define READ_ONCE(x)		(x)
#define WRITE_ONCE(x, v)	((x) = (v))
#define GFP_KERNEL		0
#define container_of(p, t, m)	((t *)((char *)(p) - offsetof(t, m)))
#define scnprintf		snprintf

static inline size_t shim_strscpy(char *d, const char *s, size_t n)
{
	size_t l = min(strlen(s), n - 1);

	memcpy(d, s, l);
	d[l] = 0;
	return l;
}
#define strscpy(d, s, n)	shim_strscpy(d, s, n)
#define strlcat(d, s, n)	shim_strlcat(d, s, n)
static inline void shim_strlcat(char *d, const char *s, size_t n)
{
	size_t l = strlen(d);

	shim_strscpy(d + l, s, n - l);
}

/* One thread: a guard has nothing to do. */
struct mutex { int unused; };
#define lockdep_assert_held(l)	((void)(l))
#define guard(type)		guard_##type
#define guard_mutex(l)		((void)(l))
#define scoped_guard(...)	for (int _once = 1; _once; _once = 0)

/* Time stands still. */
#define HZ			1000
#define jiffies			100000UL
#define msecs_to_jiffies(ms)	((unsigned long)(ms))
#define time_after_eq(a, b)	((long)((a) - (b)) >= 0)
#define time_before(a, b)	((long)((a) - (b)) < 0)
#define ktime_get()		((ktime_t)1000000000)
#define ktime_sub(a, b)		((a) - (b))
#define ktime_sub_ns(a, b)	((a) - (b))
#define ktime_divns(a, b)	((a) / (b))
#define ktime_ms_delta(a, b)	(((a) - (b)) / 1000000)

struct list_head { struct list_head *next, *prev; };
struct work_struct { int unused; };
struct delayed_work { struct work_struct work; };
#define schedule_delayed_work(w, d)	((void)(w), (void)(d))
#define cancel_delayed_work_sync(w)	((void)(w))

struct device { int unused; };
struct usb_device { struct device dev; };
struct usb_interface;
struct urb;
struct snd_pcm;
struct snd_pcm_substream;
struct snd_pcm_hw_constraint_list;
#define dev_dbg(d, ...)			((void)(d))
#define dev_info(d, ...)		((void)(d))
#define dev_info_once(d, ...)		((void)(d))
#define dev_err_ratelimited(d, ...)	((void)(d))
#define dev_err(d, ...)			((void)(d))

/* No EQ here: eq_slot_selftest.c has it. */
#define usb_sndbulkpipe(d, ep)	(ep)
static inline int usb_bulk_msg(struct usb_device *dev, int pipe, void *data,
			       int len, int *actual, int timeout)
{
	(void)dev; (void)pipe; (void)data; (void)timeout;
	*actual = len;
	return 0;
}
static inline void put_unaligned_le32(u32 v, u8 *p)
{
	memcpy(p, &v, 4);
}
static inline void *kmemdup(const void *p, size_t len, int flags)
{
	(void)flags;
	return memcpy(malloc(len), p, len);
}
#define kfree(p)		free(p)

/* Controls: snd_ctl_add() keeps them in a list for the test to walk. */
#define SNDRV_CTL_ELEM_ID_NAME_MAXLEN	44
enum { SNDRV_CTL_ELEM_IFACE_MIXER, SNDRV_CTL_EVENT_MASK_VALUE };
enum { SNDRV_CTL_ELEM_TYPE_BOOLEAN = 1, SNDRV_CTL_ELEM_TYPE_INTEGER,
       SNDRV_CTL_ELEM_TYPE_ENUMERATED };
#define SNDRV_CTL_ELEM_ACCESS_READ	1
#define SNDRV_CTL_ELEM_ACCESS_READWRITE	3
#define SNDRV_CTL_ELEM_ACCESS_VOLATILE	4
#define SNDRV_CTL_ELEM_ACCESS_TLV_READ	16
#define DECLARE_TLV_DB_SCALE(n, a, b, c)	unsigned int n[] = { 0 }
#define DECLARE_TLV_DB_LINEAR(n, a, b)		unsigned int n[] = { 0 }

struct snd_ctl_elem_id {
	char name[SNDRV_CTL_ELEM_ID_NAME_MAXLEN];
	unsigned int index;
};
struct snd_ctl_elem_info {
	int type;
	unsigned int count;
	union {
		struct { long min, max, step; } integer;
		struct { unsigned int items; } enumerated;
	} value;
};
struct snd_ctl_elem_value {
	union {
		struct { long value[128]; } integer;
		struct { unsigned int item[128]; } enumerated;
	} value;
};
struct snd_kcontrol;
struct snd_kcontrol_new {
	int iface;
	const char *name;
	unsigned int index;
	unsigned int access;
	int (*info)(struct snd_kcontrol *k, struct snd_ctl_elem_info *i);
	int (*get)(struct snd_kcontrol *k, struct snd_ctl_elem_value *v);
	int (*put)(struct snd_kcontrol *k, struct snd_ctl_elem_value *v);
	union { const unsigned int *p; } tlv;
	unsigned long private_value;
};
struct snd_kcontrol {
	struct snd_ctl_elem_id id;
	struct snd_kcontrol_new n;
	unsigned long private_value;
	void *chip;
};
#define snd_kcontrol_chip(k)	((k)->chip)
struct snd_card { int unused; };

static struct snd_kcontrol *controls[1024];
static int n_controls;

static inline struct snd_kcontrol *snd_ctl_new1(const struct snd_kcontrol_new *n,
						void *chip)
{
	struct snd_kcontrol *k = calloc(1, sizeof(*k));

	shim_strscpy(k->id.name, n->name, sizeof(k->id.name));
	k->id.index = n->index;
	k->n = *n;
	k->private_value = n->private_value;
	k->chip = chip;
	return k;
}
static inline int snd_ctl_add(struct snd_card *card, struct snd_kcontrol *k)
{
	(void)card;
	controls[n_controls++] = k;
	return 0;
}
#define snd_ctl_notify(card, mask, id)	((void)(id))
static inline int snd_ctl_bool(struct snd_ctl_elem_info *i, int count)
{
	i->type = SNDRV_CTL_ELEM_TYPE_BOOLEAN;
	i->count = count;
	i->value.integer.max = 1;
	return 0;
}
static inline int snd_ctl_boolean_mono_info(struct snd_kcontrol *k,
					    struct snd_ctl_elem_info *i)
{
	(void)k;
	return snd_ctl_bool(i, 1);
}
static inline int snd_ctl_boolean_stereo_info(struct snd_kcontrol *k,
					      struct snd_ctl_elem_info *i)
{
	(void)k;
	return snd_ctl_bool(i, 2);
}
static inline int snd_ctl_enum_info(struct snd_ctl_elem_info *i, unsigned int count,
				    unsigned int items, const char *const texts[])
{
	(void)texts;
	i->type = SNDRV_CTL_ELEM_TYPE_ENUMERATED;
	i->count = count;
	i->value.enumerated.items = items;
	return 0;
}
