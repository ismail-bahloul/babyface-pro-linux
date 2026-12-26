/* rollback_selftest.c - what a control leaves on the unit when one of its
 * writes fails, without the card.
 *
 * Every writable control of the driver but the EQ is run against a
 * simulated register file, with each of its USB writes made to fail in
 * turn, once as a write that never landed and once as one that landed and
 * only returned an error.  The put must then return the error, the control
 * must still read its old value, and the registers must hold what they held
 * before: a unit left at a value no control shows is the bug this looks for
 * (48V that stays on and reads off).
 *
 * It runs from the default state and from a busy one (DIM, CUE, Main Mono,
 * trims, phase, widths, MS and mutes on).  The controls are the ones the
 * driver registers, so a new one is covered as soon as it exists.
 *
 * only: bf_rates bf_rate_lookup bf_rate_family
 *	bf_settings_word bf_settings_write bf_clock_write bf_pitch_write
 *	bf_apply_gains babyface_restore_state bf_state_apply_flags
 */
#include "babyfacepro-ctl.c"

static int fails, checks;

/* The unit: every register written so far, by request and index. */
static struct reg {
	u8 req;
	u16 idx;
	u16 val;
	u8 low;
} regs[1024], saved[1024];
static int n_regs, n_saved;

static int writes;		/* since the last reset */
static int fail_at;		/* the write that fails, from 1; 0 = none */
static bool fail_lands;		/* ... after reaching the register */

int bf_vendor_write(struct snd_usb_babyface *chip, u8 req, u16 val, u16 idx)
{
	bool fail = ++writes == fail_at;
	u8 low = 0;
	int i;

	(void)chip;
	if (fail && !fail_lands)
		return -EPIPE;
	/* The DDS index carries the bank below and the word's low byte above. */
	if (req == BF_REQ_DDS) {
		low = idx >> 8;
		idx &= 0xff;
	}
	for (i = 0; i < n_regs; i++)
		if (regs[i].req == req && regs[i].idx == idx)
			break;
	regs[i] = (struct reg){ req, idx, val, low };
	if (i == n_regs)
		n_regs++;
	return fail ? -EPIPE : 0;
}

int bf_vendor_read(struct snd_usb_babyface *chip, u8 req, u16 idx, u8 *buf)
{
	(void)chip; (void)req; (void)idx; (void)buf;
	return -EPIPE;
}

static void save(void)
{
	memcpy(saved, regs, sizeof(regs));
	n_saved = n_regs;
}

/* How many registers differ from the saved ones; the first is printed. */
static int moved(const char *who, const char *when)
{
	int i, n = 0;

	for (i = 0; i < n_regs; i++) {
		if (i < n_saved && !memcmp(&regs[i], &saved[i], sizeof(regs[i])))
			continue;
		if (!n++)
			printf("FAIL %s, %s: %02x %04x holds %04x, was %04x\n",
			       who, when, regs[i].req, regs[i].idx, regs[i].val,
			       i < n_saved ? saved[i].val : 0);
	}
	return n;
}

static void get(struct snd_kcontrol *k, struct snd_ctl_elem_value *v)
{
	memset(v, 0, sizeof(*v));
	k->n.get(k, v);
}

/* Another valid value than the one the control has. */
static bool other(struct snd_kcontrol *k, const struct snd_ctl_elem_value *v,
		  struct snd_ctl_elem_value *w)
{
	struct snd_ctl_elem_info info = {};
	unsigned int i;

	k->n.info(k, &info);
	*w = *v;
	for (i = 0; i < info.count; i++) {
		if (info.type == SNDRV_CTL_ELEM_TYPE_ENUMERATED) {
			w->value.enumerated.item[i] =
				(v->value.enumerated.item[i] + 1 + i) %
				info.value.enumerated.items;
		} else {
			long lo = info.value.integer.min, hi = info.value.integer.max;
			long x = lo + (hi - lo) * (i + 1) / 3;

			if (hi - lo == 1)
				x = !v->value.integer.value[i];
			else if (x == v->value.integer.value[i])
				x++;
			w->value.integer.value[i] = x;
		}
	}
	return memcmp(v, w, sizeof(*v)) != 0;
}

static void try_control(struct snd_kcontrol *k, const char *state)
{
	struct snd_ctl_elem_value old, new, now;
	char who[128];
	int n, at, lands, ret;

	snprintf(who, sizeof(who), "%s: %s,%u", state, k->id.name, k->id.index);
	get(k, &old);
	if (!other(k, &old, &new))
		return;

	save();
	writes = 0;
	ret = k->n.put(k, &new);
	n = writes;
	if (ret != 1) {
		printf("FAIL %s: put returns %d\n", who, ret);
		fails++;
	}
	k->n.put(k, &old);
	/* One loopback at a time: setting one ended another. */
	if (k->n.put != bf_loopback_put)
		fails += !!moved(who, "set and set back");

	for (at = 1; at <= n; at++) {
		for (lands = 0; lands < 2; lands++) {
			char when[64];

			snprintf(when, sizeof(when), "write %d of %d %s", at, n,
				 lands ? "landed but failed" : "failed");
			save();
			writes = 0;
			fail_at = at;
			fail_lands = lands;
			ret = k->n.put(k, &new);
			fail_at = 0;
			checks++;
			if (ret >= 0) {
				printf("FAIL %s, %s: put returns %d\n", who, when, ret);
				fails++;
			}
			get(k, &now);
			if (memcmp(&now, &old, sizeof(now))) {
				printf("FAIL %s, %s: reads another value\n", who, when);
				fails++;
			}
			if (moved(who, when)) {
				fails++;
				/* Back in step for the next one. */
				k->n.put(k, &new);
				k->n.put(k, &old);
				return;
			}
		}
	}
}

static struct snd_kcontrol *named(const char *name, unsigned int index)
{
	int i;

	for (i = 0; i < n_controls; i++)
		if (!strcmp(controls[i]->id.name, name) &&
		    controls[i]->id.index == index)
			return controls[i];
	printf("FAIL no control \"%s\"\n", name);
	exit(1);
}

static void set(const char *name, unsigned int index, long a, long b)
{
	struct snd_kcontrol *k = named(name, index);
	struct snd_ctl_elem_info info = {};
	struct snd_ctl_elem_value v = {};

	k->n.info(k, &info);
	if (info.type == SNDRV_CTL_ELEM_TYPE_ENUMERATED) {
		v.value.enumerated.item[0] = a;
		v.value.enumerated.item[1] = b;
	} else {
		v.value.integer.value[0] = a;
		v.value.integer.value[1] = b;
	}
	if (k->n.put(k, &v) < 0) {
		printf("FAIL cannot set \"%s\"\n", name);
		exit(1);
	}
}

/* What a resume sends, but the cold init and the EQ. */
static void write_all(struct snd_usb_babyface *chip)
{
	if (babyface_restore_state(chip) < 0 || bf_state_apply_flags(chip) < 0) {
		printf("FAIL cannot write the state\n");
		exit(1);
	}
}

/* The registers are what the cache says: writing it all again moves none. */
static void in_step(struct snd_usb_babyface *chip, const char *who, const char *when)
{
	save();
	write_all(chip);
	checks++;
	fails += !!moved(who, when);
}

static void try_gesture(struct snd_usb_babyface *chip, const char *who,
			void (*fn)(struct snd_usb_babyface *chip))
{
	int at, lands;

	for (at = 1; at <= 12; at++) {
		for (lands = 0; lands < 2; lands++) {
			char when[64];

			snprintf(when, sizeof(when), "write %d %s", at,
				 lands ? "landed but failed" : "failed");
			writes = 0;
			fail_at = at;
			fail_lands = lands;
			fn(chip);
			fail_at = 0;
			in_step(chip, who, when);
		}
	}
}

static void gesture_mix(struct snd_usb_babyface *chip) { bf_panel_mix_wheel(chip, 1); }
static void gesture_balance(struct snd_usb_babyface *chip) { bf_panel_balance_wheel(chip, 1); }

static void walk(const char *state)
{
	int i, tried = 0;

	for (i = 0; i < n_controls; i++) {
		if (!controls[i]->n.put)
			continue;
		try_control(controls[i], state);
		tried++;
	}
	printf("ok   %s: %d controls\n", state, tried);
}

int main(void)
{
	static struct snd_usb_babyface c;
	static struct usb_device udev;
	static struct snd_card card;
	int i;

	c.dev = &udev;
	c.card = &card;
	c.rate = 48000;
	c.preamp = BF_PREAMP_BASE;
	c.linked = true;
	c.dim_steps = BF_DIM_STEPS;
	c.main_out = BF_OUT_MAIN;
	memset(c.panel_sel, -1, sizeof(c.panel_sel));
	for (i = 0; i < 14; i++)
		c.xwidth[i] = BF_WIDTH_STEREO;

	babyface_write_default_mixer(&c);
	babyface_create_masters(&c);
	babyface_create_xpoints(&c);
	babyface_create_xwidths(&c);
	babyface_create_trim(&c);
	babyface_create_preamp(&c);
	babyface_create_flags(&c);
	babyface_create_fx_levels(&c);
	/* Everything written once, then compared against. */
	bf_pitch_write(&c, 0);
	bf_meter_post_fx_write(&c);
	write_all(&c);
	walk("default");

	for (i = 0; i < 14; i++) {
		int out = i % 6;

		c.xpoint[out][i][0] = 0x0800 + 0x100 * i;
		c.xpoint[out][i][1] = 0x1000 - 0x080 * i;
	}
	for (i = 0; i < 4; i++) {
		c.xpoint[1][i][0] = 0x1200 + i;
		c.xpoint[1][i][1] = 0x0900 + i;
	}
	c.trim[0] = -6;		/* a pair sent as stereo has one trim */
	c.trim[1] = -6;
	c.trim[9] = 3;
	c.phase[1][0] = true;
	c.phase[9][1] = true;
	c.out_phase[2][0] = true;
	c.no_trim[3] = true;
	c.xwidth[0] = 40;
	c.xwidth[9] = -30;
	c.ms[2] = true;
	c.muted[2] = true;
	c.fxs[1] = 0x400;
	c.fxs_stereo[0] = true;
	c.fxr[1] = 0x1000;
	write_all(&c);
	set("Dim Switch", 0, 1, 0);
	set("Cue", 0, 1, 0);
	set("Main Mono Switch", 0, 1, 0);
	set("Loopback Switch", 3, 1, 0);
	set("Instrument Ref Level", 0, 2, 1);
	walk("busy");

	/* The front panel changes the cache itself: compare against it. */
	c.panel_in = 1;
	c.panel_out = 2;
	c.panel_select = 2;
	c.panel_select_known = true;
	try_gesture(&c, "SET on both mics", bf_panel_set_phantom);
	c.panel_mix = true;
	try_gesture(&c, "MIX wheel on both mics", gesture_mix);
	c.panel_mix = false;
	try_gesture(&c, "balance wheel", gesture_balance);

	printf("%d failed writes tried\n", checks);
	if (fails) {
		printf("%d FAIL\n", fails);
		return 1;
	}
	printf("ok all\n");
	return 0;
}
