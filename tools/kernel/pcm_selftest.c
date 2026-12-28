/* pcm_selftest.c - the PCM completion path without the card: the
 * driver's own URB completion handlers and ring copies, fed simulated
 * URBs.  It checks the ring wrap and the period accounting in both
 * directions at every frame size, the silence sent when nothing plays,
 * and the error handling: a run of bad URBs stops the session, a good
 * one in between resets the count, a killed URB is neither counted nor
 * resubmitted, and a failed resubmit is fatal at once.  It also checks the
 * URB size and count chosen for a period, at every rate.
 *
 * The functions are the driver's, pulled out of babyfacepro.c by
 * extract_laws.py against the kernel stand-ins in pcm_shim.h - run
 * through selftests.sh.
 *
 * laws: babyface_complete_in babyface_complete_out BF_URB_ERR_STOP
 * bf_queue_start bf_capture_start babyface_pcm_ack
 * bf_rates bf_urb_frames bf_urb_count bf_session_period bf_delay
 */
#include <stdio.h>
#include <stdlib.h>

static int fails;

static void chk(const char *name, long got, long want)
{
	if (got != want) {
		printf("FAIL %-44s got %ld want %ld\n", name, got, want);
		fails++;
	} else {
		printf("ok   %-44s %ld\n", name, got);
	}
}

/* Frame sizes of the three alternate settings: 14 words at 32-48 kHz,
 * 10 at 64-96 kHz, 8 at 128-192 kHz (babyfacepro.h).
 */
static const unsigned int frame_words[] = { 14, 10, 8 };

#define CHANNELS	12
#define RING_FRAMES	80	/* not a multiple of the URB size: wraps mid-URB */
#define RING_MAX	120	/* the longest of the tests */
#define PERIOD		40
#define URB_FRAMES	32

struct rig {
	struct usb_device udev;
	struct snd_usb_babyface chip;
	struct snd_pcm_runtime rt;
	struct snd_pcm_substream subs;
	struct urb urb;
	u8 ring[RING_MAX * CHANNELS * 4];
	u8 buf[URB_FRAMES * 14 * 4];
};

static void rig_init(struct rig *r, int dir, unsigned int words)
{
	memset(r, 0, sizeof(*r));
	r->chip.dev = &r->udev;
	r->chip.frame_bytes = words * 4;
	r->chip.streaming = true;
	r->rt.dma_area = r->ring;
	r->rt.buffer_size = RING_FRAMES;
	r->rt.period_size = PERIOD;
	r->rt.channels = CHANNELS;
	r->subs.runtime = &r->rt;
	r->subs.running = true;
	r->chip.subs[dir] = &r->subs;
	r->chip.urb_frames = URB_FRAMES;
	r->chip.urbs_active = 1;
	r->urb.context = &r->chip;
	r->urb.transfer_buffer = r->buf;
	r->urb.transfer_buffer_length = URB_FRAMES * r->chip.frame_bytes;
	r->urb.actual_length = r->urb.transfer_buffer_length;
}

/* A sample value that names its frame and word. */
static uint32_t sample(unsigned int frame, unsigned int word)
{
	return (frame << 16 | word << 8 | 0x5a) & 0xffffffff;
}

static uint32_t word_at(const u8 *p, unsigned int i)
{
	uint32_t v;

	memcpy(&v, p + i * 4, 4);
	return v;
}

static void capture_wraps(unsigned int words)
{
	struct rig r;
	unsigned int urb, f, w, frame = 0, bad = 0, ring_pos;
	char name[64];

	rig_init(&r, SNDRV_PCM_STREAM_CAPTURE, words);
	/* Six URBs: 192 frames through an 80-frame ring. */
	for (urb = 0; urb < 6; urb++) {
		for (f = 0; f < URB_FRAMES; f++)
			for (w = 0; w < words; w++) {
				uint32_t v = sample(frame + f, w);

				memcpy(r.buf + (f * words + w) * 4, &v, 4);
			}
		babyface_complete_in(&r.urb);
		frame += URB_FRAMES;
	}
	/* The ring holds the last 80 frames, each at frame % 80. */
	for (f = frame - RING_FRAMES; f < frame; f++) {
		ring_pos = f % RING_FRAMES;
		for (w = 0; w < CHANNELS; w++) {
			uint32_t want = w < words ? sample(f, w) : 0;

			if (word_at(r.ring + ring_pos * CHANNELS * 4, w) != want)
				bad++;
		}
	}
	snprintf(name, sizeof(name), "capture %u words: ring content", words);
	chk(name, bad, 0);
	snprintf(name, sizeof(name), "capture %u words: hw_ptr", words);
	chk(name, r.chip.hw_ptr[SNDRV_PCM_STREAM_CAPTURE], 192 % RING_FRAMES);
	/* Boundaries at 40, 80, 120 and 160: the URBs ending at 64, 96,
	 * 128 and 160 cross one each, and the sixth none.
	 */
	snprintf(name, sizeof(name), "capture %u words: periods elapsed", words);
	chk(name, r.subs.periods_elapsed, 4);
	snprintf(name, sizeof(name), "capture %u words: resubmitted", words);
	chk(name, r.urb.submitted, 6);
}

static void playback_wraps(unsigned int words)
{
	struct rig r;
	unsigned int urb, f, w, frame = 0, bad = 0;
	char name[64];

	rig_init(&r, SNDRV_PCM_STREAM_PLAYBACK, words);
	for (f = 0; f < RING_FRAMES; f++)
		for (w = 0; w < CHANNELS; w++) {
			uint32_t v = sample(f, w);

			memcpy(r.ring + (f * CHANNELS + w) * 4, &v, 4);
		}
	for (urb = 0; urb < 6; urb++) {
		memset(r.buf, 0xee, sizeof(r.buf));
		babyface_complete_out(&r.urb);
		for (f = 0; f < URB_FRAMES; f++)
			for (w = 0; w < words; w++) {
				/* App channels past the frame are dropped;
				 * words past the channels are zero.
				 */
				uint32_t want = w < CHANNELS ?
					sample((frame + f) % RING_FRAMES, w) : 0;

				if (word_at(r.buf, f * words + w) != want)
					bad++;
			}
		frame += URB_FRAMES;
	}
	snprintf(name, sizeof(name), "playback %u words: URB content", words);
	chk(name, bad, 0);
	snprintf(name, sizeof(name), "playback %u words: hw_ptr", words);
	chk(name, r.chip.hw_ptr[SNDRV_PCM_STREAM_PLAYBACK], 192 % RING_FRAMES);
	snprintf(name, sizeof(name), "playback %u words: periods elapsed", words);
	chk(name, r.subs.periods_elapsed, 4);
}

static void playback_idle_sends_silence(void)
{
	struct rig r;
	unsigned int i, nonzero = 0;

	rig_init(&r, SNDRV_PCM_STREAM_PLAYBACK, 14);
	memset(r.ring, 0x77, sizeof(r.ring));
	r.subs.running = false;		/* set up, not started */
	memset(r.buf, 0xee, sizeof(r.buf));
	babyface_complete_out(&r.urb);
	for (i = 0; i < r.urb.transfer_buffer_length; i++)
		nonzero += r.buf[i] != 0;
	chk("idle playback: URB is silence", nonzero, 0);
	chk("idle playback: hw_ptr stays", r.chip.hw_ptr[0], 0);
	chk("idle playback: resubmitted", r.urb.submitted, 1);

	r.chip.subs[SNDRV_PCM_STREAM_PLAYBACK] = NULL;	/* closed */
	memset(r.buf, 0xee, sizeof(r.buf));
	babyface_complete_out(&r.urb);
	nonzero = 0;
	for (i = 0; i < r.urb.transfer_buffer_length; i++)
		nonzero += r.buf[i] != 0;
	chk("closed playback: URB is silence", nonzero, 0);
}

static void error_runs(void)
{
	struct rig r;
	int i;

	rig_init(&r, SNDRV_PCM_STREAM_CAPTURE, 14);
	/* Two bad URBs, then a good one: the run is forgiven. */
	r.urb.status = -EPROTO;
	babyface_complete_in(&r.urb);
	babyface_complete_in(&r.urb);
	chk("2 bad IN URBs: counted", atomic_read(&r.chip.urb_err[SNDRV_PCM_STREAM_CAPTURE]), 2);
	chk("2 bad IN URBs: still resubmitted", r.urb.submitted, 2);
	r.urb.status = 0;
	babyface_complete_in(&r.urb);
	chk("then a good one: count cleared", atomic_read(&r.chip.urb_err[SNDRV_PCM_STREAM_CAPTURE]), 0);
	chk("then a good one: no stop", r.chip.stream_work.scheduled, 0);

	/* BF_URB_ERR_STOP in a row: stop, and no resubmit of the last. */
	r.urb.status = -EPROTO;
	r.urb.submitted = 0;
	for (i = 0; i < BF_URB_ERR_STOP; i++)
		babyface_complete_in(&r.urb);
	chk("a full run of bad URBs: stop queued", r.chip.stream_work.scheduled, 1);
	chk("a full run of bad URBs: last not resubmitted", r.urb.submitted,
	    BF_URB_ERR_STOP - 1);
	/* A good URB after the stop must not clear the count. */
	r.urb.status = 0;
	babyface_complete_in(&r.urb);
	chk("good URB after stop: count stands", atomic_read(&r.chip.urb_err[SNDRV_PCM_STREAM_CAPTURE]),
	    BF_URB_ERR_STOP);
	/* Capture errors between good playback URBs are a run all the same. */
	rig_init(&r, SNDRV_PCM_STREAM_CAPTURE, 14);
	for (i = 0; i < BF_URB_ERR_STOP; i++) {
		r.urb.status = -EPROTO;
		babyface_complete_in(&r.urb);
		r.urb.status = 0;
		babyface_complete_out(&r.urb);
	}
	chk("bad IN between good OUT URBs: stop queued",
	    r.chip.stream_work.scheduled, 1);
}

static void killed_urbs(void)
{
	static const int killed[] = { -ESHUTDOWN, -ENOENT, -ECONNRESET, -ENODEV };
	struct rig r;
	unsigned int i;

	rig_init(&r, SNDRV_PCM_STREAM_CAPTURE, 14);
	for (i = 0; i < 4; i++) {
		r.urb.status = killed[i];
		babyface_complete_in(&r.urb);
		babyface_complete_out(&r.urb);
	}
	chk("killed URBs: not counted", atomic_read(&r.chip.urb_err[SNDRV_PCM_STREAM_CAPTURE]), 0);
	chk("killed URBs: not resubmitted", r.urb.submitted, 0);

	/* A session being stopped: completions retire their URBs. */
	r.urb.status = 0;
	r.chip.streaming = false;
	babyface_complete_in(&r.urb);
	babyface_complete_out(&r.urb);
	chk("stopping session: not resubmitted", r.urb.submitted, 0);
	chk("stopping session: not an error", atomic_read(&r.chip.urb_err[SNDRV_PCM_STREAM_CAPTURE]), 0);
}

static void resubmit_failure(void)
{
	struct rig r;

	rig_init(&r, SNDRV_PCM_STREAM_PLAYBACK, 14);
	r.chip.out_inflight = 2;
	usb_submit_ret = -EPERM;
	babyface_complete_out(&r.urb);
	usb_submit_ret = 0;
	chk("failed OUT resubmit: fatal at once", atomic_read(&r.chip.urb_err[SNDRV_PCM_STREAM_PLAYBACK]),
	    BF_URB_ERR_STOP);
	chk("failed OUT resubmit: stop queued", r.chip.stream_work.scheduled, 1);
	chk("failed OUT resubmit: URB leaves the queue", r.chip.out_inflight, 1);

	/* A run of bad OUT URBs that stops the session also retires it. */
	rig_init(&r, SNDRV_PCM_STREAM_PLAYBACK, 14);
	r.chip.out_inflight = 2;
	r.urb.status = -EPROTO;
	for (int i = 0; i < BF_URB_ERR_STOP; i++)
		babyface_complete_out(&r.urb);
	chk("stopping OUT error run: URB leaves the queue", r.chip.out_inflight, 1);

	rig_init(&r, SNDRV_PCM_STREAM_CAPTURE, 14);
	usb_submit_ret = -EPERM;
	babyface_complete_in(&r.urb);
	usb_submit_ret = 0;
	chk("failed IN resubmit: fatal at once", atomic_read(&r.chip.urb_err[SNDRV_PCM_STREAM_CAPTURE]),
	    BF_URB_ERR_STOP);
}

static void short_capture(void)
{
	struct rig r;

	rig_init(&r, SNDRV_PCM_STREAM_CAPTURE, 14);
	/* A short IN URB moves the pointer by the frames it carries. */
	r.urb.actual_length = 10 * r.chip.frame_bytes + 3;
	babyface_complete_in(&r.urb);
	chk("short IN URB: whole frames only", r.chip.hw_ptr[1], 10);
	r.urb.actual_length = 0;
	babyface_complete_in(&r.urb);
	chk("empty IN URB: pointer stays", r.chip.hw_ptr[1], 10);
	chk("empty IN URB: still resubmitted", r.urb.submitted, 2);
	chk("IN completion stamps in_done", r.chip.in_done != 0, 1);
}

/* The URBs of a session, as hw_params sets them up. */
static unsigned int session(struct snd_usb_babyface *chip,
			    const struct bf_rate *r, unsigned int period)
{
	chip->urb_frames = bf_urb_frames(chip, r, period);
	if (!chip->urb_frames)
		return 0;
	chip->urbs_active = bf_urb_count(chip, r, period, chip->urb_frames);
	return chip->urb_frames * chip->urbs_active;
}

static void session_urbs(void)
{
	static const struct {
		unsigned int rate, period, urb, count;
	} want[] = {
		{ 48000, 32, 16, 4 }, { 48000, 48, 16, 6 },
		{ 48000, 64, 16, 8 }, { 48000, 100, 16, 8 },
		{ 48000, 128, 32, 8 }, { 48000, 256, 32, 8 },
		{ 48000, 1024, 32, 8 }, { 96000, 32, 32, 2 },
		{ 96000, 64, 32, 4 }, { 96000, 128, 32, 8 },
		{ 96000, 256, 64, 8 }, { 192000, 32, 32, 2 },
		{ 192000, 128, 64, 4 }, { 192000, 256, 64, 8 },
		{ 192000, 1024, 128, 8 },
	};
	static const struct {
		unsigned int hi, lo, nurbs;
	} params[] = {
		{ 256, 32, 8 }, { 256, 8, 16 }, { 64, 32, 8 }, { 32, 32, 8 },
		{ 256, 32, 2 }, { 1024, 256, 8 }, { 256, 32, 1 }, { 24, 8, 3 },
	};
	struct snd_usb_babyface chip = { 0 };
	unsigned int i, k, p, bad = 0;
	char name[64];

	chip.frames_per_urb = 256;
	chip.urb_frames_min = 32;
	chip.nurbs = 8;
	for (i = 0; i < ARRAY_SIZE(want); i++) {
		for (k = 0; bf_rates[k].rate != want[i].rate; k++)
			;
		session(&chip, &bf_rates[k], want[i].period);
		snprintf(name, sizeof(name), "%u Hz period %u: URB frames",
			 want[i].rate, want[i].period);
		chk(name, chip.urb_frames, want[i].urb);
		snprintf(name, sizeof(name), "%u Hz period %u: URBs in flight",
			 want[i].rate, want[i].period);
		chk(name, chip.urbs_active, want[i].count);
	}

	/* Whatever the module parameters: whole packets, no longer than the
	 * period, and never more queued than two periods.
	 */
	for (k = 0; k < ARRAY_SIZE(params); k++) {
		chip.frames_per_urb = params[k].hi;
		chip.urb_frames_min = params[k].lo;
		chip.nurbs = max(params[k].nurbs, 2u);
		for (i = 0; i < ARRAY_SIZE(bf_rates); i++)
			for (p = 8; p <= 8192; p++) {
				unsigned int q = session(&chip, &bf_rates[i], p);

				if (!q)
					continue;
				if (chip.urb_frames % bf_rates[i].min_fpu ||
				    chip.urb_frames > p || q > 2 * p ||
				    chip.urb_frames > chip.frames_per_urb ||
				    chip.urbs_active < 2 ||
				    chip.urbs_active > chip.nurbs ||
				    bf_session_period(&chip) > p)
					bad++;
			}
	}
	chk("any module parameters: sessions out of bounds", bad, 0);
}

/* A device playing a queue of URBs, and an application writing to it. */
#define Q_URBS		6
#define Q_FRAMES	16
#define Q_RING		RING_MAX	/* wraps inside a URB */
#define Q_WORDS		14

struct queue {
	struct rig r;
	struct urb urbs[Q_URBS];
	u8 bufs[Q_URBS][Q_FRAMES * Q_WORDS * 4];
	void *buf_out[Q_URBS];
	struct snd_pcm_mmap_status status;
	struct snd_pcm_mmap_control control;
	unsigned int head;		/* the URB the device sends next */
	unsigned long written;		/* frames the application wrote */
	unsigned long start, heard;	/* first and next frame expected */
	unsigned int silent, bad;
};

static void queue_init(struct queue *q, bool free_running)
{
	unsigned int i;

	memset(q, 0, sizeof(*q));
	rig_init(&q->r, SNDRV_PCM_STREAM_PLAYBACK, Q_WORDS);
	q->r.chip.urb_frames = Q_FRAMES;
	q->r.chip.urbs_active = Q_URBS;
	q->r.chip.buf_out = q->buf_out;
	q->r.subs.running = false;
	q->r.subs.private_data = &q->r.chip;
	q->r.rt.buffer_size = Q_RING;
	q->r.rt.boundary = Q_RING * 4;	/* wraps soon */
	q->r.rt.stop_threshold = free_running ? q->r.rt.boundary : Q_RING;
	q->r.rt.status = &q->status;
	q->r.rt.control = &q->control;
	for (i = 0; i < Q_URBS; i++) {
		q->urbs[i].context = &q->r.chip;
		q->urbs[i].transfer_buffer = q->bufs[i];
		q->urbs[i].transfer_buffer_length = sizeof(q->bufs[i]);
		q->buf_out[i] = q->bufs[i];
	}
}

static void queue_write(struct queue *q, unsigned int frames)
{
	unsigned int w;

	for (; frames; frames--, q->written++)
		for (w = 0; w < CHANNELS; w++) {
			uint32_t v = sample(q->written + 1, w);

			memcpy(q->r.ring + ((q->written % Q_RING) * CHANNELS + w) * 4,
			       &v, 4);
		}
	q->control.appl_ptr = q->written % q->r.rt.boundary;
	babyface_pcm_ack(&q->r.subs);
}

/* The device sends the URB at the head: check what it carries. */
static void queue_send(struct queue *q)
{
	const u8 *buf = q->bufs[q->head];
	unsigned int f;

	for (f = 0; f < Q_FRAMES; f++) {
		uint32_t v = word_at(buf, f * Q_WORDS);

		if (!v)
			q->silent++;
		else if (v == sample(q->heard + 1, 0))
			q->heard++;
		else
			q->bad++;
	}
	babyface_complete_out(&q->urbs[q->head]);
	q->head = (q->head + 1) % Q_URBS;
}

static void queue_begin(struct queue *q)
{
	q->r.subs.running = true;
	bf_queue_start(&q->r.chip, &q->r.rt);
}

static void late_queue(void)
{
	static struct queue q;
	unsigned int i, silent;

	/* Two URBs into the session, an application with 40 frames written
	 * starts: they play right after the URB being sent.
	 */
	queue_init(&q, false);
	queue_send(&q);
	queue_send(&q);
	queue_write(&q, 40);
	queue_begin(&q);
	q.silent = 0;
	queue_send(&q);
	chk("late queue: silence before the first frame", q.silent, Q_FRAMES);
	chk("late queue: pointer waits for the first frame",
	    q.r.chip.hw_ptr[0], 0);
	queue_send(&q);
	chk("late queue: first URB played", q.heard, Q_FRAMES);
	chk("late queue: pointer follows what was sent",
	    q.r.chip.hw_ptr[0], Q_FRAMES);
	/* 24 frames left, less than the queue holds: written frames go to
	 * the URBs in flight, in odd steps, across the ring and the boundary.
	 */
	for (i = 0; i < 400; i++) {
		queue_write(&q, 5);
		queue_write(&q, 11);
		queue_send(&q);
	}
	chk("late queue: frames in order", q.bad, 0);
	chk("late queue: no hole", q.silent, Q_FRAMES);
	chk("late queue: every frame sent", q.heard, 401 * Q_FRAMES);
	chk("late queue: pointer", q.r.chip.hw_ptr[0], q.heard % Q_RING);
	chk("late queue: periods elapsed", q.r.subs.periods_elapsed,
	    401 * Q_FRAMES / PERIOD);

	/* The application stops writing: silence, not the old ring. */
	silent = q.silent;
	for (i = 0; i < Q_URBS + 2; i++)
		queue_send(&q);
	chk("late queue: the rest is played", q.heard, q.written);
	chk("late queue: then silence", q.silent - silent,
	    (Q_URBS + 2) * Q_FRAMES - 24);
	chk("late queue: nothing stale", q.bad, 0);

	/* A rewind takes nothing back and copies nothing. */
	q.control.appl_ptr -= 8;
	babyface_pcm_ack(&q.r.subs);
	chk("late queue: rewind seen", q.r.chip.appl_seen,
	    q.control.appl_ptr);

	/* Stopped: silence, and the pointer rests. */
	q.r.subs.running = false;
	i = q.r.chip.hw_ptr[0];
	for (silent = 0; silent < Q_URBS; silent++)
		queue_send(&q);
	q.silent = 0;
	queue_send(&q);
	chk("late queue: silent once stopped", q.silent, Q_FRAMES);
	chk("late queue: pointer rests once stopped", q.r.chip.hw_ptr[0], i);

	/* A stream that runs free is read a whole queue ahead. */
	queue_init(&q, true);
	queue_write(&q, Q_RING);
	queue_begin(&q);
	for (i = 0; i < Q_URBS; i++)
		queue_send(&q);
	chk("free-running: the queue plays out first", q.silent,
	    Q_URBS * Q_FRAMES);
	chk("free-running: pointer moves at once", q.r.chip.hw_ptr[0],
	    Q_URBS * Q_FRAMES);
	queue_send(&q);
	chk("free-running: then the ring", q.heard, Q_FRAMES);
	chk("free-running: in order", q.bad, 0);
}

/* Linked streams started at any moment: playback's first URB, then capture's
 * one URB later, whichever of the two directions completed last.
 */
static void capture_start(void)
{
	struct rig r;
	unsigned int in, out, i, n, bad = 0;

	for (out = 0; out < 40; out++)
		for (in = out; in <= out + 1; in++) {
			rig_init(&r, SNDRV_PCM_STREAM_CAPTURE, CHANNELS);
			r.subs.running = false;
			for (i = 0; i < in; i++)
				babyface_complete_in(&r.urb);
			r.chip.urbs_done[SNDRV_PCM_STREAM_PLAYBACK] = out;
			r.subs.running = true;
			bf_capture_start(&r.chip);
			/* Playback's first URB is number out + 1. */
			for (n = in; !r.chip.hw_ptr[1] && n < out + 9; n++)
				babyface_complete_in(&r.urb);
			if (n - 1 != out + 2 || r.chip.hw_ptr[1] != URB_FRAMES)
				bad++;
		}
	chk("capture starts one URB after playback", bad, 0);

	/* A failed URB counts, and brings nothing. */
	rig_init(&r, SNDRV_PCM_STREAM_CAPTURE, CHANNELS);
	bf_capture_start(&r.chip);
	r.urb.status = -EPROTO;
	babyface_complete_in(&r.urb);
	r.urb.status = 0;
	babyface_complete_in(&r.urb);
	chk("capture start: a failed URB is one of those dropped",
	    r.chip.hw_ptr[1], 0);
	babyface_complete_in(&r.urb);
	chk("capture start: then the frames come", r.chip.hw_ptr[1],
	    URB_FRAMES);
	r.urb.status = -EPROTO;
	babyface_complete_in(&r.urb);
	chk("capture: a failed URB moves nothing", r.chip.hw_ptr[1],
	    URB_FRAMES);
}

/* The delays move smoothly, whenever an application reads them: also between
 * an IN completion and that of the OUT URB of the same number, a little later.
 */
static void delays(void)
{
	static struct queue q;
	struct snd_usb_babyface *chip = &q.r.chip;
	struct urb in = { .context = chip, .transfer_buffer = q.r.buf };
	const long long us = 1000, urb = 16 * 1000000LL / 48;
	struct snd_pcm_substream cap = q.r.subs;
	unsigned int bad = 0, i;
	long base = 0, d;

	queue_init(&q, false);
	q.r.rt.rate = 48000;
	chip->alt = 1;
	cap = q.r.subs;
	cap.stream = SNDRV_PCM_STREAM_CAPTURE;
	in.actual_length = Q_FRAMES * Q_WORDS * 4;
	queue_begin(&q);
	for (i = 0; i < 200; i++) {
		long long t = 1 + i * urb, at;
		bool out = false;

		shim_now = t;
		babyface_complete_in(&in);
		for (at = 0; at < urb; at += 20 * us) {
			shim_now = t + at;
			if (at >= 120 * us && !out) {
				queue_send(&q);
				out = true;
			}
			/* Where playback's hw_ptr is heard, in session time. */
			d = bf_delay(chip, &q.r.subs) -
			    (long)(chip->urbs_done[0] * Q_FRAMES) +
			    (long)((t + at - 1) * 48 / 1000000);
			if (!i && !at)
				base = d;
			if (labs(d - base) > 1)
				bad++;
			if (labs(bf_delay(chip, &cap) - 16 -
				 (long)(at * 48 / 1000000)) > 1)
				bad++;
		}
	}
	chk("delays: a jump between two reads", bad, 0);
}

int main(void)
{
	unsigned int i;

	for (i = 0; i < 3; i++) {
		capture_wraps(frame_words[i]);
		playback_wraps(frame_words[i]);
	}
	playback_idle_sends_silence();
	error_runs();
	killed_urbs();
	resubmit_failure();
	short_capture();
	late_queue();
	capture_start();
	delays();
	session_urbs();
	if (fails) {
		printf("%d FAILED\n", fails);
		return 1;
	}
	printf("ok all\n");
	return 0;
}
