/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * RME Babyface Pro / Pro FS - proprietary-mode USB audio driver
 *
 * The Babyface Pro (and Pro FS) present two personalities on the USB
 * bus: a class-compliant one (handled by snd-usb-audio) and a
 * proprietary one (VID 0x2a39 / PID 0x3fc0) whose PCM stream runs on
 * INTERRUPT endpoints (interface 5, ep 0x01 OUT / 0x82 IN).
 * Isochronous transfers are rejected there with EINVAL, and
 * snd-usb-audio has no interrupt-PCM path, so this driver is
 * standalone, with interrupt URBs of its own, instead of an
 * snd-usb-audio quirk.
 *
 * babyfacepro.c holds the card lifecycle, the PCM stream and the
 * mixer-state replay on resume (a probe writes the defaults, and
 * alsactl restores the user's settings);
 * babyfacepro-ctl.c holds the ALSA control surface - the hardware
 * mixer, the front panel and the DSP EQ;
 * babyfacepro-meter.c holds the level meters.
 *
 * The protocol (vendor requests + 14x32-bit frame layout) was
 * reverse-engineered from Windows captures and validated on hardware -
 * tools/usbdump/PROTOCOL.md in the driver's development repository is
 * the authoritative reference.
 *
 * Stream notes (hardware-validated 2026-08):
 *   - The session keeps up to 5.3 ms of small URBs in flight
 *     (bf_urb_frames(), bf_urb_count()), and an application's audio goes
 *     into those already queued as it is written (babyface_pcm_ack()), so
 *     the queue adds next to no latency.  Module parameters: URBs of at most
 *     frames_per_urb frames, at most nurbs of them.
 *     A URB must be a whole number of alt packets - the device delivers IN
 *     data in alt-sized packets (448/640/1024 B, 8/16/32 frames for
 *     alt 1/2/3), and smaller URBs get -EOVERFLOW (babble).
 *   - Measured with fixed URBs, sweep 256->128->64->32->16
 *     (<= 128 kHz): with nurbs=8 the period floor is 32 frames
 *     (0.67 ms @ 48 kHz) without glitches;
 *     nurbs=16 drops it to 16 frames (0.33 ms).  Soaks (5-15 min,
 *     2026-08-25) refine this: period 32 is the zero-glitch floor
 *     (0 xruns both directions); period 16 is rock-solid on playback
 *     but the capture side drops ~1 buffer per 7 s (0.67 ms each -
 *     any scheduler hiccup overruns a 0.33 ms ring) - fine for
 *     monitoring, not for clean recording.
 *   - The device only advances the stream while BOTH endpoints have a
 *     pending URB - IN and OUT are always submitted as a pair.
 *   - SET_INTERFACE(5, alt) selects single/double/quad speed and USB
 *     packet capacity; the BASE rate is the family register (request
 *     0x10, index 0x0030: 32k / 44.1k / 48k family), from which the
 *     firmware derives its own DDS word.  Three families times three
 *     speeds give all nine rates.  The 0x1B DDS quad is varispeed: a
 *     pitch RATIO applied on top of the family rate, sticky until
 *     rewritten, with the 48 kHz cold-plug quad meaning x1.0.  See
 *     bf_clock_write / bf_pitch_write.
 */

#ifndef __BABYFACEPRO_H
#define __BABYFACEPRO_H

#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/unaligned.h>
#include <linux/usb.h>
#include <linux/workqueue.h>
#include <sound/core.h>
#include <sound/initval.h>
#include <sound/pcm.h>

#define USB_VENDOR_RME			0x2a39
#define USB_PRODUCT_BABYFACE_PRO_FS	0x3fc0

/* The proprietary audio interface (interface 5, interrupt endpoints). */
#define BF_IFACE			5
#define BF_MIDI_IFACE			2	/* MIDIStreaming, no AudioControl */
#define BF_EP_OUT			0x01
#define BF_EP_IN			0x82

#define BF_ALT_1			1	/* x1: 32/44.1/48 kHz, 448-B packets */
#define BF_ALT_2			2	/* x2: 64/88.2/96 kHz, 640-B packets */
#define BF_ALT_3			3	/* x4: 128/176.4/192 kHz, 1024-B packets */

/* Upper limits of the stream geometry: the largest URB and the most
 * URBs in flight.  The application's period and buffer choose the
 * values actually used below these; both are module params.
 */
#define BF_FRAMES_PER_URB_DEFAULT	256
#define BF_NURBS_DEFAULT		8
#define BF_NURBS_MAX			16

#define BF_WORDS_PER_FRAME		14	/* 14 x 32-bit words per frame */

/* Consecutive URB errors (CRC/babble/protocol or a failed resubmit)
 * before the stream is stopped and the apps get a clean -EPIPE.
 */
#define BF_URB_ERR_STOP			3

/* Minimum time from the end of one stream session to the next session
 * trigger.  A session triggered within about 15 ms of the previous one's
 * URBs stopping comes up with the outputs silent (measured on the
 * hardware); this leaves a margin.
 */
#define BF_SESSION_GAP_MS		50

/* Vendor requests (bmRequestType 0x40, value in wValue, no data phase). */
#define BF_REQ_KEEPALIVE		0x10	/* settings word / stream trigger */
#define BF_REQ_CROSSPOINT		0x12	/* 16-bit crosspoint / master */
#define BF_REQ_REG_CLEAR		0x16	/* cold-init register clear */
#define BF_REQ_PREAMP			0x17	/* 48V/PAD state + readback */
#define BF_REQ_GAIN			0x1a	/* 8-bit gain / master companion */
#define BF_REQ_DDS			0x1b	/* clock quads */
#define BF_REQ_STATUS_2			0x1c	/* read 4 B */
#define BF_REQ_SESSION_START		0x1d
#define BF_REQ_SESSION_ARM		0x14
#define BF_REQ_SESSION_DISARM		0x13
/* With BF_REQ_SESSION_ARM/DISARM: the unit mixes OUT words 12/13 into the
 * outputs as the FX return.  TotalMix FX sends it when its reverb or echo
 * goes on, and those effects run on the host: the FX bus comes in on IN
 * words 12/13 and the effect goes back out on OUT words 12/13 (usbmon
 * against TotalMix FX, 2026-11-26).
 */
#define BF_ARM_HOST_FX			0x0c00
#define BF_REQ_PREAMP_COMMIT		0x21	/* commit after 0x17 */

#define BF_REG_RATE_FAMILY		0x0030	/* family << 4 (bReq 0x10) */
/* 0x05ff = 0x05cf | 0x0030: the settings word and the family register
 * written together (measured 2026-09-16: bits 4-5 of the value land in
 * the family register).  The cold-plug capture writes 0x0021 here, i.e.
 * family 48 kHz + clock internal - which is why replaying it after a
 * family write used to reset the rate to 48 kHz.
 */
#define BF_REG_KEEPALIVE_INIT		0x05ff
#define BF_REG_KEEPALIVE_SETTINGS	0x05cf

/* Host settings-state word carried by the BF_REG_KEEPALIVE_SETTINGS
 * keepalive (PROTOCOL.md "keepalive 0x10 0x05CF wVal = host settings-
 * state register", hardware-verified 2026-08-22/23): clock source is
 * NOT a register write at all, only this flag word changes.  Bit 2 =
 * clock Optical (bit clear = Internal, the default); bit 10 = Optical-Out
 * S/PDIF (bit clear = ADAT, the default); bit 6 = EQ for Record turned
 * off (bit clear = on, the default).  bf_settings_word() OR's in every
 * tracked bit.
 */
#define BF_SETTINGS_CLOCK_INTERNAL	0x0001
#define BF_SETTINGS_CLOCK_OPTICAL	0x0004
#define BF_SETTINGS_OPTICAL_SPDIF	0x0400
/* "EQ for Record" in the Windows settings dialog: bit 6 is set when the
 * box is cleared (TotalMix FX, 2026-11-11: cleared 0x0041, set 0x0001).
 */
#define BF_SETTINGS_EQ_NOT_RECORDED	0x0040

/* Preamp state byte (0x17, wIdx 0x003F - full state, verified).  This
 * is the write index; the state reads back at BF_REG_PREAMP_READ (a read
 * at 0x003F returns 0).
 * NOTE 2026-08-26 (cap_reflevel3.pcap): the 0x0C "base" is NOT a
 * constant - it is the Instr 3/4 REF-LEVEL bits (bits 2-3, +4dBu =
 * 0x0C set; -10dBV/Boost = clear; Boost additionally commits 0x21
 * wVal 0x0003).  "Instrument Ref Level" sets them, +4dBu by default.
 */
#define BF_REG_PREAMP			0x003f
#define BF_REG_PREAMP_READ		0x0000
#define BF_REG_GAIN			0x0000	/* + mic 0-3 (bReq 0x1a) */
#define BF_PREAMP_REF_4DBU		0x000c
#define BF_PREAMP_REF_MASK		0x000c
#define BF_PREAMP_REF_IN3		0x0004	/* IN3 at +4dBu */
#define BF_PREAMP_REF_IN4		0x0008	/* IN4 at +4dBu */
#define BF_PREAMP_BASE			BF_PREAMP_REF_4DBU
#define BF_PREAMP_48V_MIC1		0x0001
#define BF_PREAMP_48V_MIC2		0x0002
#define BF_PREAMP_PAD_MIC1		0x0010
#define BF_PREAMP_PAD_MIC2		0x0020
/* Meters after the strips' EQ ("post FX" in TotalMix FX's options), with
 * its own mask: TotalMix writes 0x17 0x0040/0x0040 on, 0x0000/0x0040 off.
 */
#define BF_PREAMP_METER_POST_FX		0x0040

/* Ref Level (Instr 3/4) - PROTOCOL.md "Ref level (Instr 3/4) - LABELED"
 * (cap_reflevel2.pcap, hardware-verified), one per input, as RME's
 * driver writes them.  +4dBu is bit 2 of the preamp byte for IN3 and bit 3
 * for IN4 (TotalMix FX with the pair split writes 0x0008 for IN3 alone
 * at -10dBV); Boost shares -10dBV's bits and is set by the 0x21 commit
 * value, bit 0 for IN3 and bit 1 for IN4 (measured on a Pro FS: each bit
 * raises only its own input's noise floor, by 9 dB).  The commit is not
 * a persisted register bit, so it must be tracked host-side
 * (chip->ref_level[]) and re-asserted on every preamp write, not just
 * the one that engaged it (see bf_preamp_state_write).
 */
#define BF_REF_LEVEL_4DBU		0
#define BF_REF_LEVEL_MINUS10DBV		1
#define BF_REF_LEVEL_BOOST		2

/* Preamp gain: 0-65 dB in 1 dB steps, packed coarse/fine (see the
 * gain-scale comment above bf_gain_max_db).
 */
#define BF_GAIN_MAX_DB			65
/* Mic gain is packed: bits 0-4 coarse (3 dB), bits 5-7 the 0-2 dB rest. */
#define BF_GAIN_COARSE_MASK		0x1f
#define BF_GAIN_COARSE_MAX		20
#define BF_GAIN_FINE_SHIFT		5

/* Register addresses (masters + crosspoint matrix). */
#define BF_REG_MASTER_16		0x03e0	/* + 2*out (bReq 0x12) */
/* + 2*out (bReq 0x1a), for AN1/2, PH3/4 and AS1/2 only: the next
 * addresses are BF_REG_PANEL_GAIN.  TotalMix writes the three ADAT
 * outputs through the 16-bit register alone (cap_sessionstart.pcap).
 */
#define BF_REG_MASTER_8			0x0004
#define BF_MASTER_8_OUTS		3
/* The crosspoint map, one block per output pair, in the canonical order
 * (AN1/2, PH3/4, AS1/2, ADAT3/4, ADAT5/6, ADAT7/8), then the FX send bus:
 *
 *	left side  = 0x0000 + 0x34 * pair + idx_l
 *	right side = 0x001a + 0x34 * pair + idx_r		(bReq 0x12)
 *
 * Measured on a Pro FS through the six digital loopbacks (2026-10-26, and
 * captures of RME's own driver): the block at 0x0034 feeds
 * PH3/4, 0x0068 AS1/2, 0x009c ADAT3/4, 0x00d0 ADAT5/6, 0x0104 ADAT7/8 and
 * 0x0138 the FX send.  AN1/2 is the block at 0x0000, the one this file
 * used to call the "low map": it is not a layer beside a standard map but
 * the first pair of the one map.  The map used to start at 0x0034 with
 * the blocks swapped, which fed every pair from AS1/2 on the wrong output.
 */
#define BF_REG_XPOINT_BASE_L		0x0000	/* + 0x34*pair + idx_l */
#define BF_REG_XPOINT_BASE_R		0x001a	/* + 0x34*pair + idx_r */
#define BF_REG_XPOINT_STRIDE		0x0034

#define BF_REQ_LOOPBACK			0x15	/* per-output-channel flag */

/* Loopback map width (captured 2026-08-25, cap_loopback2.pcap):
 * TotalMix writes the FULL 30-channel 0x15 map on every toggle (ON =
 * the pair at 0x0001 + the other 28 at 0x0000; OFF = all 0x0000).
 * wIdx = 2xout_index: AN1/2 = 0/1, PH3/4 = 2/3, AS1/2 = 4/5, ...
 */
#define BF_LOOPBACK_CHANNELS		30

/* Front-panel poll interval default - Windows polls the 5-register
 * status set at ~50 cycles/s (20 ms); match that.  Tunable via the
 * panel_poll_ms module param for reviewers/distros who want a slower
 * (or faster) rate than the Windows-matching default.
 */
#define BF_PANEL_POLL_MS_DEFAULT	20

/* Front-panel readback (babyfacepro-ctl.c): 0x17 read at wIdx 0x0000 - the index
 * the Windows driver polls (cap_buttons2.pcap).  byte0 = preamp 48V/PAD,
 * byte1 = OUT sel + DIM/MIX bits, byte2 = IN sel + wheel counter,
 * byte3 = button flash (see babyfacepro-ctl.c for the full layout).
 */
#define BF_REG_PANEL_READ		0x0000
#define BF_PANEL_IN_SHIFT		4
#define BF_PANEL_IN_CH12		0x04
#define BF_PANEL_IN_CH34		0x05
#define BF_PANEL_IN_OPT			0x06
/* OUT selection - the gain-display-mode encoding (cap_dim.pcap);
 * babyfacepro-ctl.c also accepts the base-mode 0x01/0x02 (cap_buttons.pcap).
 */
#define BF_PANEL_OUT_CH12		0x04
#define BF_PANEL_OUT_PHONES		0x05
#define BF_PANEL_OUT_OPT		0x06
#define BF_PANEL_FLASH_IN		0x41
#define BF_PANEL_FLASH_SET		0x42
#define BF_PANEL_FLASH_MIX		0x44
#define BF_PANEL_FLASH_OUT		0x48
#define BF_PANEL_FLASH_SELECT		0x50
#define BF_PANEL_FLASH_DIM		0x60
#define BF_PANEL_BTN_NONE		0
#define BF_PANEL_BTN_IN			1
#define BF_PANEL_BTN_SET		2
#define BF_PANEL_BTN_MIX		3
#define BF_PANEL_BTN_OUT		4
#define BF_PANEL_BTN_SELECT		5
#define BF_PANEL_BTN_DIM		6

/* The front-panel gain/display family (0x1A, wIdx 0x000A + mic 0-3;
 * cap_panel/cap_mix.pcap): in gain mode the wheel writes the "ADC
 * gain" here (drives the same preamp as the GUI 0x0000+mic); in MIX
 * (fader) mode the same registers carry the VU DISPLAY shadow -
 * TotalMix writes the monitoring level display value (0..~31) and the
 * card lights the input VU segments accordingly (hardware-verified
 * 2026-08-26 live: sweeping 0x1A values moved the input VU).
 */
#define BF_REG_PANEL_GAIN		0x000a

/* Calibrated master value: 0 dB = 0x2000 (+6 dB = 0x4000).  See
 * CALIBRATION.md.  The crosspoint fader curve is DIFFERENT (0 dB =
 * 0x16a0, top 0x2d41 - see below).
 */
#define BF_MASTER_0DB			0x2000

/* The first BF_MASTER_8_OUTS outputs have two master registers, and
 * TotalMix writes both; the ADAT ones have the 16-bit one alone.  The
 * 8-bit one is the analog level (hardware-verified 2026-08-24: writing
 * it changes the level of an analog output, the 16-bit does not), in
 * 0.5 dB steps: 0xf3 = 0 dB (the scene-load default), bottom 0x73 =
 * -64 dB (silence), top 0xff = +6 dB, mute 0x3B.  The 16-bit one is
 * linear (BF_MASTER_0DB) and is the level of the digital outputs.
 */
#define BF_MASTER_8_0DB			0xf3
#define BF_MASTER_8_MIN			0x73
#define BF_MASTER_MUTE			0x3b
#define BF_MASTER_UNMUTE		0xf3
/* -20 dB master, 8-bit and 16-bit: the pair DIM writes on a 0 dB
 * master (cap_dim2.pcap), used as the power-on default.
 */
#define BF_MASTER_MINUS20_8		0xcb
#define BF_MASTER_MINUS20_16		0x0333

/* The output master controls count the 8-bit register's 0.5 dB steps,
 * over the front-panel OUT wheel's range: 0 is mute, 1 is -90 dB and
 * BF_MASTER_STEP_MAX is +6 dB.  Below -64 dB the 8-bit register stays
 * at its bottom and only the 16-bit one goes lower.
 */
#define BF_MASTER_STEP_0DB		181
#define BF_MASTER_STEP_MAX		193
#define BF_MASTER_STEP_MINUS20		(BF_MASTER_STEP_0DB - 40)
/* DIM's default cut, in master steps: 20 dB (TotalMix FX's default
 * "Main Out Dim"); "Dim Level" changes it, up to BF_DIM_LEVEL_MAX_DB.
 */
#define BF_DIM_STEPS			40
#define BF_DIM_LEVEL_MAX_DB		65
/* The output pair TotalMix FX calls Main by default (PH3/4); "Main Out"
 * moves it, see chip->main_out.
 */
#define BF_OUT_MAIN			1
/* The block after the six outputs is the FX send bus: a source's send is
 * its crosspoint into it, 0 dB = 0x1000 (checked against TotalMix FX).
 */
#define BF_OUT_FX			6
#define BF_FX_SEND_TOP			0x1000
/* What a mono input sends to each side of that bus at 0 dB: TotalMix FX
 * centres it with its -3 dB pan law (cap_an2.pcap, splitting AN1/2).
 */
#define BF_FX_SEND_CENTER		0x0b5c
/* FX return: a stereo source on every output block, at idx 24 / 25, and
 * 0 dB = 0x4000, not the 0x2000 of the mixer.
 */
#define BF_FXR_IDX_L			24
#define BF_FXR_IDX_R			25
#define BF_FX_RETURN_TOP		0x4000

/* Crosspoint fader curve of a mono source (AN1-4): 0 dB = 0x16a0,
 * +6 dB = 0x2d41, the -3 dB centre of the pan law (see CALIBRATION.md).
 */
#define BF_FADER_0DB			0x16a0
#define BF_FADER_TOP			0x2d41
/* A stereo source (AS1/2, the ADAT pairs, the playback pairs) has no
 * pan law: TotalMix FX writes 0x2000 for 0 dB and 0x4000 for +6 dB
 * (measured 2026-11-11 against TotalMix in a Windows VM).
 */
#define BF_FADER_STEREO_0DB		0x2000
#define BF_FADER_STEREO_TOP		0x4000

/* The crosspoint matrix sources (14 controls per output). */
struct bf_source {
	const char *name;
	u8 idx_l;
	u8 idx_r;
};

/* The first playback source in bf_sources[]: the four analog inputs, the
 * optical input and the three ADAT pairs come first, the six playback
 * channels last.  babyface_write_default_mixer() routes only the
 * playback out of the box; a hardware input is not monitored into any
 * output until a mixer raises its crosspoint.
 */
#define BF_SRC_PB1			8
/* The first stereo source in bf_sources[]: AS1/2.  The four analog
 * inputs before it are mono.
 */
#define BF_SRC_STEREO			4
#define BF_WIDTH_STEREO			100	/* width: +1.00, plain stereo */

/* The DSP EQ (babyfacepro-ctl.c).  Every input and output channel can
 * have one, but the unit only runs as many as it has slots for: a channel
 * takes a slot when its EQ is switched on and gives it back when it is
 * switched off.
 */
#define BF_EQ_INPUTS			12
#define BF_EQ_CHANNELS			24	/* the inputs, then 12 outputs */
#define BF_EQ_SLOTS			22	/* slots RME's driver clears */

struct bf_eq_channel {
	bool on;		/* what the user asked for */
	s8 slot;		/* the unit's slot that runs it, -1 = none */
	s32 slope_db;		/* low-cut slope 6/12/18/24 */
	s32 lc_hz;		/* low-cut freq, 0 = off */
	s32 band_type[3];	/* 0 off, 1 bell, 2 low shelf, 3 high shelf */
	s32 band_freq[3];	/* Hz */
	s32 band_q[3];		/* Q x 100 */
	s32 band_gain[3];	/* dB x 10 */
};

/* The MIDI helpers of snd-usbmidi-lib (sound/usb/midi.h, not installed
 * with the kernel headers).  Built in-tree, this block becomes
 * #include "midi.h".  A NULL quirk means a standard MIDIStreaming
 * interface, whose ports and endpoints come from its descriptors.
 */
struct snd_usb_audio_quirk;
int __snd_usbmidi_create(struct snd_card *card, struct usb_interface *iface,
			 struct list_head *midi_list,
			 const struct snd_usb_audio_quirk *quirk,
			 unsigned int usb_id, unsigned int *num_rawmidis);
void snd_usbmidi_disconnect(struct list_head *p);
void snd_usbmidi_suspend(struct list_head *p);
void snd_usbmidi_resume(struct list_head *p);

/* An OUT URB in flight: the frames of the ring it carries, from @ptr. */
struct bf_out_slot {
	snd_pcm_uframes_t ptr;
	bool fed;
};

/* Level meters (babyfacepro-meter.c).  They have a lock of their own so
 * that a slow read does not hold up a stream start.  A write to any
 * control still waits for it: the control core reads and writes under
 * one lock.
 */
#define BF_METER_SLOTS			40

struct bf_meter_block;

struct bf_meter {
	struct mutex mutex;		/* guards the rest; taken alone */
	struct bf_meter_block *block;	/* transfer buffer, one packet */
	u64 power[BF_METER_SLOTS];	/* from the last block */
	u32 peak[BF_METER_SLOTS];	/* largest since ->hold_start */
	u32 peak_old[BF_METER_SLOTS];	/* largest in the hold time before */
	ktime_t hold_start;
	ktime_t last_read;		/* the last block that came */
	ktime_t next_read;		/* no transfer before this */
	ktime_t settled;		/* the peaks are reliable from here */
	bool failed;			/* the last transfer failed */
	bool clock_changed;		/* set without the mutex */
};

struct snd_usb_babyface {
	struct snd_card *card;
	struct snd_pcm *pcm;
	struct usb_device *dev;
	struct usb_interface *iface;
	struct usb_interface *midi_iface;	/* claimed, or NULL */
	struct list_head midi_list;		/* snd-usbmidi-lib's ports */

	struct mutex mutex;		/* controls + stream geometry */
	spinlock_t lock;		/* hw_ptr / subs */

	/* stream */
	struct urb **urbs_in;
	struct urb **urbs_out;
	void **buf_in;
	void **buf_out;
	dma_addr_t *dma_in;
	dma_addr_t *dma_out;
	unsigned int nurbs;
	unsigned int frames_per_urb;	/* URB buffer size: the largest URB */
	unsigned int urb_frames_min;	/* smallest URB a period may choose */
	unsigned int urb_frames;	/* this session's URB size */
	unsigned int urbs_active;	/* this session's URBs in flight */
	int session_dir;		/* the direction that chose them */
	unsigned int frame_bytes;	/* 56/40/32 for alt 1/2/3 */
	unsigned int rate;
	unsigned int alt;
	bool alt_stale;			/* select the altsetting again */
	int pitch;			/* varispeed in 0.1% (-50..+50) */
	int stream_users;		/* substreams set up (hw_params..hw_free) */
	bool stream_setup[2];		/* per direction, counted in stream_users */
	pid_t owner[2];			/* per direction: tgid that opened it */
	bool streaming;			/* URBs actually in flight */
	ktime_t stream_stopped;		/* when the last session's URBs stopped */
	bool shutdown;
	unsigned int slot;		/* index[]/id[] entry, see probe() */
	atomic_t urb_err[2];		/* per direction: consecutive bad URBs (stops
					 * the stream)
					 */
	struct work_struct stream_work;

	/* Set in open() and cleared in close() under ->lock.  The URB
	 * handlers and babyface_pcm_stop_both() read it under
	 * rcu_read_lock(); close() waits them out with synchronize_rcu().
	 */
	struct snd_pcm_substream __rcu *subs[2];
	unsigned int hw_ptr[2];		/* in the ring, in frames */
	unsigned int period_pos[2];	/* since the last period boundary */
	/* For runtime->delay: when the last IN URB completed, and the OUT
	 * URBs in flight.  Under ->lock.
	 */
	ktime_t in_done;
	unsigned int out_inflight;
	/* URBs completed in this session, per direction, and those that a
	 * capture stream still drops: see bf_capture_start().  Under ->lock.
	 */
	unsigned int urbs_done[2];
	unsigned int capture_skip;
	/* The playback queue: which URB completes next, and per URB the ring
	 * position it carries, if any.  Under ->lock.
	 */
	unsigned int out_head;
	struct bf_out_slot out_slot[BF_NURBS_MAX];
	snd_pcm_uframes_t fill_ptr;	/* next frame to queue, as appl_ptr */
	snd_pcm_uframes_t appl_seen;	/* appl_ptr at the last ack */
	bool late;			/* see babyface_pcm_ack() */

	/* mixer state (no gain readback exists - host-side mirror) */
	struct snd_kcontrol *master_kctl[6];
	u16 master[6][2];		/* cached masters, in BF_MASTER_STEP_* */
	bool muted[6];
	u16 xpoint[6][14][2];		/* cached crosspoints (out, src, L/R) */
	/* The controls the front panel changes on its own (the MIX wheel,
	 * the IN wheel, SET), for snd_ctl_notify.
	 */
	struct snd_kcontrol *xpoint_kctl[6][14];
	struct snd_kcontrol *gain_kctl[4];
	struct snd_kcontrol *phantom_kctl[2];
	u16 preamp;			/* 48V/PAD bits, base 0x0c */
	u8 gain[4];			/* preamp gain in dB 0-65/9 (raw derived
					 * at write: mic packed coarse/fine,
					 * instr 0.5 dB/step)
					 */
	/* The strips' settings: the crosspoint cache keeps the plain levels,
	 * these are applied on the way to the wire (bf_xpoint_wire).
	 */
	bool phase[14][2];		/* polarity invert per channel; AN1-4
					 * use [0]
					 */
	bool out_phase[6][2];		/* polarity invert of an output side */
	bool ms[14];			/* MS processing; AN1/2 at 0, AN3/4 at 2 */
	int trim[14];			/* Trim (T), dB (-65..+6) */
	bool no_trim[6];		/* outputs whose mix ignores Trim */
	bool split[6];			/* stereo split, playback pairs PB1-PB6
					 * (bf_sources idx 8-13); a state for
					 * the mixer applications only, it
					 * writes nothing (TotalMix FX does
					 * not either, see bf_split_put).
					 */
	int ref_level[2];		/* IN3, IN4 ref level, each one of
					 * the BF_REF_LEVEL_* values
					 * (0 = +4dBu, the default)
					 */
	struct snd_kcontrol *trim_kctl[14]; /* for snd_ctl_notify */
	bool loopback[6];
	struct snd_kcontrol *loopback_kctl[6]; /* for snd_ctl_notify */
	bool an12;			/* AN 1>2 copy */
	bool linked;			/* AN1/2 input link */
	bool clock_optical;		/* clock source: false = Internal (default) */
	bool optical_spdif;		/* Optical Out: false = ADAT (default) */
	bool eq_not_recorded;		/* EQ for Record off (default: on) */
	bool meter_post_fx;		/* meters after EQ (default: before) */
	bool host_fx;			/* FX return from the host (BF_ARM_HOST_FX) */
	s8 xwidth[14];			/* width, -100..100; AN1/2 at 0, AN3/4 at 2 */
	u16 fxs[14];			/* FX send per source, 0..0x1000 */
	bool fxs_stereo[2];		/* AN1/2, AN3/4 sent left and right */
	u16 fxr[6];			/* FX return per output, 0..0x4000 */
	bool dim;			/* DIM engaged (-20 dB on Main) */
	u16 dim_steps;			/* DIM's cut in master steps (2 per dB) */
	bool main_mono;			/* Main Mono: stereo sources summed on Main */
	u8 cue;				/* CUE: output pair + 1 fed to Main, 0 off */
	u8 main_out;			/* output pair that is Main (Main Out) */

	/* front panel (babyfacepro-ctl.c) - 0x17 readback poll */
	struct delayed_work panel_work;
	unsigned int panel_poll_ms;	/* front-panel poll interval, module param */
	u8 panel_prev[4];		/* last 0x17 snapshot */
	bool panel_seen;		/* first snapshot taken */
	bool panel_select_armed;	/* the LEDs show the selection: the next SELECT
					 * press steps it (an IN switch clears this)
					 */
	bool panel_select_known;	/* panel_select matches the unit */
	s8 panel_sel[3];		/* the SELECT selection of each IN pair (Ch 1/2,
					 * Ch 3/4, Opt): -1 not known, else as
					 * panel_select.  The unit keeps one per pair,
					 * across IN switches and power cycles; the
					 * "Front Panel Select" controls expose them
					 * so that alsactl can keep them across boots.
					 */
	unsigned long panel_start;	/* jiffies at probe: the alsactl restore
					 * window of "Front Panel Selection"
					 */
	bool panel_restore;		/* still in that window; the panel work
					 * clears it, so that a jiffies wrap on
					 * 32-bit cannot reopen it
					 */
	bool reprobe;			/* the unit was probed before since the
					 * module was loaded
					 */
	int panel_button;		/* latched button event (consumed on get) */
	int panel_wheel;		/* running wheel count, clamped to s16 */
	int panel_in;			/* enum: 0 unknown, 1 Ch1/2, 2 Ch3/4, 3 Opt */
	int panel_out;			/* enum: 0 unknown, 1 Ch1/2, 2 Phones, 3 Opt */
	bool panel_mix;			/* MIX engaged - HOST-latched (like TotalMix):
					 * set by the 0x44 flash ack, NOT by the readback
					 * 0x80 bit (the raw press has none)
					 */
	bool panel_dim;			/* DIM sticky (byte1 bit 0x20) */
	bool panel_saw_fader;		/* device observed in fader mode (byte2 0x0x)
					 * - gates the device-driven MIX exit
					 */
	int panel_select;		/* SELECT state of the IN pair shown: 0 L, 1 R,
					 * 2 both, 3 none (3 too when not known);
					 * host-tracked, not in the readback
					 */
	bool panel_sel_down;		/* byte3 = 0x50 (SELECT flash) on the last
					 * poll
					 */
	unsigned long panel_sel_t;	/* jiffies when that flash was first seen:
					 * held 200 ms = the OUT-balance gesture
					 * (a tap flashes only ~100-150 ms,
					 * selhold_probe2 - no engaged bit)
					 */
	/* The OUT wheel's own level per side, in half-dB, valid while the
	 * master still holds the value the wheel last wrote (a muted side
	 * below the floor keeps its offset here, which the master can't
	 * hold).  0xffff = nothing written yet.
	 */
	u16 panel_master_last[6][2];
	s16 panel_out_hdb[6][2];
	/* OUT wheel acceleration and resync at rest (babyfacepro-ctl.c) */
	ktime_t panel_out_wheel_t;	/* estimated time of the last count */
	ktime_t panel_poll_t;		/* when the previous poll ran */
	unsigned long panel_fast_until;	/* jiffies: poll fast until then */
	unsigned int panel_poll_err_ms;	/* poll interval while reads fail */
	int panel_out_wheel_dir;	/* its direction, +1 or -1 */
	int panel_out_wheel_out;	/* the output it moved */
	bool panel_out_resync;		/* 8-bit write due once at rest */
	int panel_mix_db2;		/* MIX-mode monitoring level (dB x2) */
	u16 panel_mix_last;		/* the crosspoint value it stands for */
	u8 panel_mix_disp[4];		/* MIX-mode VU display shadow per mic
					 * (0x1A 0x000A+mic - written on change
					 * so the input VU follows the wheel)
					 */
	struct snd_kcontrol *panel_kctl[6]; /* for snd_ctl_notify */
	struct snd_kcontrol *panel_select_kctl[3]; /* per IN pair, likewise */
	struct snd_kcontrol *dim_press_kctl;
	struct snd_kcontrol *cue_kctl;	/* Main Out can end a CUE */
	u32 dim_press_count;		/* front-panel DIM presses, wraps */

	/* DSP EQ (babyfacepro-ctl.c), params kept in state */
	struct bf_eq_channel eq[BF_EQ_CHANNELS];
	bool eq_stale;			/* an EQ upload failed: send them all again */

	struct bf_meter meter;
};

struct bf_rate {
	unsigned int rate;
	unsigned int alt;
	unsigned int frame_bytes;
	unsigned int min_fpu;	/* frames/URB floor = one alt packet (448/640/1024 B) */
};

/* babyfacepro.c */
const struct bf_rate *bf_rate_lookup(unsigned int rate);
/* The family register value for a rate: 0 / 1 / 2 for the 32k / 44.1k /
 * 48k family (rate >> (alt - 1)).
 */
unsigned int bf_rate_family(const struct bf_rate *r);
int bf_vendor_write(struct snd_usb_babyface *chip, u8 req, u16 val, u16 idx);
int bf_vendor_read(struct snd_usb_babyface *chip, u8 req, u16 idx, u8 *buf);
u16 bf_settings_word(struct snd_usb_babyface *chip);
int bf_settings_write(struct snd_usb_babyface *chip);
int bf_clock_write(struct snd_usb_babyface *chip);
int bf_pitch_write(struct snd_usb_babyface *chip, int pitch);
int bf_cold_init(struct snd_usb_babyface *chip);
void babyface_stream_kill(struct snd_usb_babyface *chip);
void babyface_pcm_stop_both(struct snd_usb_babyface *chip, snd_pcm_state_t state);
void babyface_stream_work(struct work_struct *work);
extern const struct snd_pcm_hw_constraint_list bf_rates_constraint;

/* Mixer-state replay on resume. */
int babyface_restore_state(struct snd_usb_babyface *chip);
int bf_state_apply_flags(struct snd_usb_babyface *chip);

/* babyfacepro-ctl.c */
int babyface_write_default_mixer(struct snd_usb_babyface *chip);
int bf_apply_masters(struct snd_usb_babyface *chip);
int bf_xpoint_write(struct snd_usb_babyface *chip, int out, int src,
		    u16 l, u16 r);
int babyface_create_masters(struct snd_usb_babyface *chip);
int babyface_create_xpoints(struct snd_usb_babyface *chip);
int babyface_create_xwidths(struct snd_usb_babyface *chip);
int babyface_create_trim(struct snd_usb_babyface *chip);
int babyface_create_preamp(struct snd_usb_babyface *chip);
int bf_preamp_state_write(struct snd_usb_babyface *chip);
int bf_preamp_commit(struct snd_usb_babyface *chip);
int bf_gain_max_db(int mic);
u8 bf_gain_raw(int mic, int db);
int bf_loopback_write_map(struct snd_usb_babyface *chip, int out, bool on);
int bf_routing_write(struct snd_usb_babyface *chip, bool linked, bool an12);
int bf_dim_apply(struct snd_usb_babyface *chip, bool on);
int bf_fx_restore(struct snd_usb_babyface *chip);
int babyface_create_fx_levels(struct snd_usb_babyface *chip);
int babyface_create_flags(struct snd_usb_babyface *chip);
int bf_host_fx_write(struct snd_usb_babyface *chip);
int babyface_create_panel(struct snd_usb_babyface *chip);
void babyface_panel_start(struct snd_usb_babyface *chip);
void babyface_panel_stop(struct snd_usb_babyface *chip);
void babyface_panel_work(struct work_struct *work);
int bf_eq_reupload(struct snd_usb_babyface *chip);
void bf_eq_defaults(struct snd_usb_babyface *chip);
int babyface_create_eq(struct snd_usb_babyface *chip);

/* babyfacepro-meter.c */
int babyface_create_meters(struct snd_usb_babyface *chip);

#endif /* __BABYFACEPRO_H */
