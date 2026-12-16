/* eq_slot_selftest.c - which channel runs its EQ in which slot, without
 * the card: the driver's own control and rate-change code against a
 * simulated unit that keeps the last block of each slot, and the slot each
 * channel runs in until a block that names the channel releases it.
 *
 * The block headers are compared with what TotalMix FX 2.10 sent for the
 * same steps (usbmon of a Babyface Pro FS, 2026-12-16).  After every step
 * the unit and the driver must agree: no slot runs two channels, a channel
 * that is off runs nowhere, and the slots in use fit the rate.
 *
 * The functions are the driver's, pulled out of babyfacepro-ctl.c by
 * extract_laws.py against the kernel stand-ins in eq_shim.h - run through
 * selftests.sh.
 *
 * laws: bf_eq_put bf_eq_get bf_eq_reupload bf_eq_defaults BF_EQ_CHANNELS
 */
#include <stdio.h>

static int fails;

static void chk(const char *name, long got, long want)
{
	if (got != want) {
		printf("FAIL %-52s got %ld want %ld\n", name, got, want);
		fails++;
	} else {
		printf("ok   %-52s %ld\n", name, got);
	}
}

static u8 unit[BF_EQ_SLOTS][BF_EQ_BLOCK_LEN];	/* last block per slot */
static u8 sent[256][BF_EQ_BLOCK_LEN];		/* every block, in order */
static int nsent, fail_at = -1;
static int runs_in[0x1c];			/* per channel byte, -1 = none */

static int usb_bulk_msg(struct usb_device *dev, int pipe, void *data, int len,
			int *actual, int timeout)
{
	const u8 *b = data;

	(void)dev;
	(void)timeout;
	if (pipe != 0x0a || len != BF_EQ_BLOCK_LEN || b[0] >= BF_EQ_SLOTS ||
	    b[2] >= 0x1c ||
	    nsent == 256) {
		printf("FAIL bad transfer (ep %d, len %d)\n", pipe, len);
		exit(1);
	}
	if (nsent == fail_at)
		return -EPIPE;
	memcpy(sent[nsent++], b, len);
	memcpy(unit[b[0]], b, len);
	runs_in[b[2]] = b[3] == 0x80 ? b[0] : -1;
	*actual = len;
	return 0;
}

static struct usb_device udev;
static struct snd_usb_babyface chip;

static void start(unsigned int rate)
{
	int i;

	memset(&chip, 0, sizeof(chip));
	/* Left by another system: something in every slot and channel. */
	memset(unit, 0xff, sizeof(unit));
	for (i = 0; i < 0x1c; i++)
		runs_in[i] = i % BF_EQ_SLOTS;
	chip.dev = &udev;
	chip.rate = rate;
	bf_eq_defaults(&chip);
	nsent = 0;
	bf_eq_reupload(&chip);
}

enum { AN1, AN2, AN3, AN4, AS, AD3, AD5, AD7, OAN, OPH, OAS, OAD3, OAD5, OAD7 };

static int put(int strip, int param, long l, long r)
{
	struct snd_kcontrol k = { strip << 8 | param, &chip };
	struct snd_ctl_elem_value v;

	if (bf_eq_param_is_enum(param)) {
		v.value.enumerated.item[0] = l;
		v.value.enumerated.item[1] = r;
	} else {
		v.value.integer.value[0] = l;
		v.value.integer.value[1] = r;
	}
	nsent = 0;
	return bf_eq_put(&k, &v);
}

static long get(int strip, int param, int side)
{
	struct snd_kcontrol k = { strip << 8 | param, &chip };
	struct snd_ctl_elem_value v;

	memset(&v, 0, sizeof(v));
	bf_eq_get(&k, &v);
	return bf_eq_param_is_enum(param) ? v.value.enumerated.item[side] :
					    v.value.integer.value[side];
}

/* The header of a sent block as one number: slot, slope, channel, use. */
static long hdr(int n)
{
	if (n >= nsent)
		return -1;
	return (long)sent[n][0] << 24 | sent[n][1] << 16 | sent[n][2] << 8 |
	       sent[n][3];
}

static int running(void)
{
	int ch, n = 0;

	for (ch = 0; ch < BF_EQ_CHANNELS; ch++)
		n += runs_in[bf_eq_channel_byte(ch)] >= 0;
	return n;
}

/* The slot that runs a channel byte: -1 for none, -2 when the slot now
 * belongs to another channel.
 */
static int slot_of(int channel)
{
	int s = runs_in[channel];

	if (s >= 0 && (unit[s][3] != 0x80 || unit[s][2] != channel))
		return -2;
	return s;
}

/* Whether the unit runs what the driver believes it does. */
static int agree(void)
{
	int ch;

	for (ch = 0; ch < BF_EQ_CHANNELS; ch++) {
		int s = slot_of(ch < 12 ? ch : ch + 4);

		if (s != chip.eq[ch].slot || (s >= 0 && !chip.eq[ch].on))
			return 0;
	}
	return running() <= bf_eq_slot_limit(chip.rate);
}

static void probe(void)
{
	int i, bad = 0;

	start(48000);
	chk("probe: blocks sent", nsent, 24 + 22);
	for (i = 0; i < 24; i++)
		bad += hdr(i) != (long)bf_eq_channel_byte(i) << 8;
	chk("probe: channels not released", bad, 0);
	for (i = 0; i < 22; i++)
		bad += hdr(24 + i) != (long)i << 24;
	chk("probe: slots not emptied", bad, 0);
	chk("probe: EQs running", running(), 0);
}

/* The capture's order: the inputs, then the outputs until it is full. */
static void capture(void)
{
	static const struct {
		int strip;
		long left, right;
	} steps[] = {
		{ AN1,  0x00000080, 0 },
		{ AS,   0x01000480, 0x02000580 },
		{ AD3,  0x03000680, 0x04000780 },
		{ AD5,  0x05000880, 0x06000980 },
		{ AD7,  0x07000a80, 0x08000b80 },
		{ AN3,  0x09000280, 0 },	/* Instr 3/4: 2 strips here */
		{ AN4,  0x0a000380, 0 },
		{ AN2,  0x0b000180, 0 },
		{ OAN,  0x0c001080, 0x0d001180 },
		{ OAD3, 0x0e001680, 0x0f001780 },
		{ OAD5, 0x10001880, 0x11001980 },
		{ OAD7, 0x12001a80, 0x13001b80 },
	};
	unsigned int i;
	char name[64];

	start(48000);
	for (i = 0; i < ARRAY_SIZE(steps); i++) {
		bool pair = steps[i].right;

		put(steps[i].strip, 0, 1, 1);
		snprintf(name, sizeof(name), "capture: %s on",
			 bf_eq_strips[steps[i].strip].name);
		chk(name, hdr(0), steps[i].left);
		if (pair)
			chk(name, hdr(2), steps[i].right);
		chk(name, nsent, pair ? 4 : 2);
	}
	chk("capture: slots in use", running(), 20);

	chk("full: AS1/2 Output on is refused", put(OAS, 0, 1, 1), -ENOSPC);
	chk("full: nothing is sent", nsent, 0);
	chk("full: the control stays off", get(OAS, 0, 0) + get(OAS, 0, 1), 0);
	chk("full: one channel still fits", put(OPH, 0, 1, 0), 1);
	chk("full: in the last slot", hdr(0), 0x14001280);
	chk("full: and no more", put(OPH, 0, 1, 1), -ENOSPC);
	put(OPH, 0, 0, 0);

	put(OAD3, 0, 0, 0);
	chk("off: left", hdr(0), 0x0e001600);
	chk("off: right", hdr(1), 0x0f001700);
	put(OAS, 0, 1, 1);
	chk("the freed slots are used again: left", hdr(0), 0x0e001480);
	chk("the freed slots are used again: right", hdr(2), 0x0f001580);
	chk("unit and driver agree", agree(), 1);

	/* The rate change of the capture: the inputs, AN1/2 out, then none. */
	chip.rate = 96000;
	nsent = 0;
	bf_eq_reupload(&chip);
	chk("96 kHz: EQs running", running(), 10);
	chk("96 kHz: ADAT3/4 in is in slots 6, 7",
	    slot_of(6) == 6 && slot_of(7) == 7, 1);
	chk("unit and driver agree", agree(), 1);
	chk("96 kHz: one left out still reads on", get(OAS, 0, 0), 1);
	put(AN1, 0, 0, 0);
	chk("96 kHz: one free slot is not half a pair", running(), 9);
	put(AN2, 0, 0, 0);
	chk("96 kHz: two are taken by the next pair", running(), 10);
	chk("unit and driver agree", agree(), 1);
	chip.rate = 192000;
	bf_eq_reupload(&chip);
	chk("192 kHz: EQs running", running(), 4);
	chk("unit and driver agree", agree(), 1);
	chip.rate = 44100;
	bf_eq_reupload(&chip);
	chk("44.1 kHz: all are back", running(), 18);
	chk("unit and driver agree", agree(), 1);
}

static void params(void)
{
	start(48000);
	chk("EQ off: a param is kept", put(AS, 10, 60, -60), 1);
	chk("EQ off: and not sent", nsent, 0);
	put(AS, 1, 1, 1);
	put(AS, 4, 1000, 1000);
	put(AS, 0, 1, 1);
	chk("on: both sides sent", nsent, 4);
	chk("on: neutral first", !memcmp(sent[0] + 4, unit[21] + 4, 60), 1);
	chk("on: then the left gain, above unity",
	    (int32_t)(sent[1][0x34] | sent[1][0x35] << 8 | sent[1][0x36] << 16 |
		      (uint32_t)sent[1][0x37] << 24) > BF_EQ_Q27, 1);
	chk("on: and the right one, below",
	    (int32_t)(sent[3][0x34] | sent[3][0x35] << 8 | sent[3][0x36] << 16 |
		      (uint32_t)sent[3][0x37] << 24) < BF_EQ_Q27, 1);
	chk("one side changed", put(AS, 10, 60, 0), 1);
	chk("one block sent", nsent, 1);
	chk("to the right side", hdr(0), 0x01000580);
	chk("no change", put(AS, 10, 60, 0), 0);

	put(AS, 13, 100, 100);
	put(AS, 14, 1, 1);
	chk("low cut 12 dB/oct", hdr(0), 0x00030480);
	chk("slope reads back", get(AS, 14, 1), 1);
	put(AS, 13, 0, 0);
	chk("low cut off: no slope", hdr(0), 0x00000480);

	chk("gain out of range", put(AS, 10, 241, 0), -EINVAL);
	chk("right side out of range", put(AS, 7, 100, 4), -EINVAL);
	chk("type out of range", put(AS, 1, 4, 0), -EINVAL);
	chk("slope out of range", put(AS, 14, 0, -1), -EINVAL);
	chk("left gain is untouched", get(AS, 10, 0), 60);
	chip.shutdown = true;
	chk("unplugged", put(AS, 0, 0, 0), -ENODEV);
}

/* Every point a step can fail at: the control keeps its value, and the
 * upload that eq_stale asks for puts unit and driver together again.
 */
static void failures(void)
{
	int at, bad = 0, n = 0;

	for (at = 0; at < 4; at++) {
		start(48000);
		put(AN1, 0, 1, 0);
		fail_at = at;
		bad += put(AS, 0, 1, 1) != -EPIPE;
		fail_at = -1;
		bad += get(AS, 0, 0) || get(AS, 0, 1) || !chip.eq_stale;
		/* Trying again before that upload sends everything again. */
		bad += put(AS, 0, 1, 1) != 1 || nsent != 4 || !agree();
		put(AS, 0, 0, 0);
		bf_eq_reupload(&chip);
		bad += chip.eq_stale || !agree() || running() != 1;
		bad += put(AS, 0, 1, 1) != 1 || !agree() || running() != 3;
		n++;
	}
	for (at = 0; at < 2; at++) {
		fail_at = at;
		bad += put(AS, 0, 0, 0) != -EPIPE;
		fail_at = -1;
		bad += !get(AS, 0, 0) || !get(AS, 0, 1) || !chip.eq_stale;
		nsent = 0;
		bf_eq_reupload(&chip);
		bad += chip.eq_stale || !agree() || running() != 3;
		n++;
	}
	for (at = 0; at < 24 + 22 + 6; at++) {
		nsent = 0;
		fail_at = at;
		bad += bf_eq_reupload(&chip) != -EPIPE || !chip.eq_stale;
		fail_at = -1;
		nsent = 0;
		bad += bf_eq_reupload(&chip) || chip.eq_stale || !agree();
		n++;
	}
	printf("     (%d failure points)\n", n);
	chk("failed transfers", bad, 0);
}

/* Any mix of switching and rate changes keeps unit and driver together. */
static void random_walk(void)
{
	static const unsigned int rates[] = { 44100, 48000, 96000, 192000 };
	int i, bad = 0, refused = 0;

	start(48000);
	srand(1);
	for (i = 0; i < 20000; i++) {
		int ret;

		if (rand() % 20 == 0) {
			chip.rate = rates[rand() % 4];
			nsent = 0;
			ret = bf_eq_reupload(&chip);
		} else {
			ret = put(rand() % 14, 0, rand() % 3 > 0, rand() % 3 > 0);
		}
		refused += ret == -ENOSPC;
		bad += (ret < 0 && ret != -ENOSPC) || !agree();
	}
	chk("random walk: disagreements", bad, 0);
	chk("random walk: some were refused", refused > 0, 1);
}

int main(void)
{
	probe();
	capture();
	params();
	failures();
	random_walk();
	printf("%s\n", fails ? "FAILED" : "all ok");
	return fails != 0;
}
