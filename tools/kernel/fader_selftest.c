/* fader_selftest.c - check of the bf_fader_* helpers (the crosspoint
 * and MIX-mode monitoring curve): the table + interpolation must
 * round-trip exactly and stay monotonic, and the calibrated anchors
 * (cap_calib.pcap 2026-08-22) must hit.
 *
 * The helpers are the driver's own, pulled out of babyfacepro-ctl.c by
 * extract_laws.py - run through selftests.sh.
 *
 * laws: bf_fader_curve bf_fader_raw_to_db2 bf_fader_db2_to_raw
 *	 BF_FADER_DB2_INF bf_width_part bf_fxs_side
 *	 bf_pair_cells
 */
#include <stdio.h>
#include <stdlib.h>

static int fails;

static void chk(const char *name, long got, long want)
{
	if (got != want) {
		printf("FAIL %-26s got 0x%04lx want 0x%04lx\n", name, got, want);
		fails++;
	} else {
		printf("ok   %-26s 0x%04lx\n", name, got);
	}
}

int main(void)
{
	int i;
	uint16_t r;
	int prev;

	/* round-trip through every table point */
	for (i = 0; i < ARRAY_SIZE(bf_fader_curve); i++) {
		r = bf_fader_db2_to_raw(bf_fader_curve[i].db2);
		if (r != bf_fader_curve[i].raw) {
			printf("FAIL db2_to_raw(%d) = 0x%04x want 0x%04x\n",
			       bf_fader_curve[i].db2, r, bf_fader_curve[i].raw);
			fails++;
		}
		if (bf_fader_raw_to_db2(bf_fader_curve[i].raw) !=
		    bf_fader_curve[i].db2) {
			printf("FAIL raw_to_db2(0x%04x) = %d want %d\n",
			       bf_fader_curve[i].raw,
			       bf_fader_raw_to_db2(bf_fader_curve[i].raw),
			       bf_fader_curve[i].db2);
			fails++;
		}
	}
	/* calibrated anchors (cap_calib.pcap 2026-08-22) */
	chk("db(-20dB)->raw", bf_fader_db2_to_raw(-40), 0x0243);
	chk("raw(0x0243)->db", bf_fader_raw_to_db2(0x0243), -40);
	chk("db(0dB)->raw", bf_fader_db2_to_raw(0), 0x16a0);
	chk("db(+6dB)->raw", bf_fader_db2_to_raw(12), 0x2d41);
	chk("db(-65)->raw", bf_fader_db2_to_raw(BF_FADER_DB2_INF), 0);
	chk("db(-63)->raw", bf_fader_db2_to_raw(-126), 0);
	chk("db(-62)->raw", bf_fader_db2_to_raw(-124), 0x0003);
	chk("raw(0)->db", bf_fader_raw_to_db2(0), BF_FADER_DB2_INF);
	chk("raw(0x0002)->db", bf_fader_raw_to_db2(0x0002), BF_FADER_DB2_INF);
	/* +0.5 dB (one MIX wheel click) from 0 dB = the 0..1 dB midpoint */
	chk("wheel 0dB +1click", bf_fader_db2_to_raw(1), 0x1802);
	/* monotonic across the whole raw range */
	prev = BF_FADER_DB2_INF - 1;
	for (r = 0; r <= 0x2d41; r += 0x11) {
		int d = bf_fader_raw_to_db2(r);

		if (d < (int)prev) {
			printf("FAIL non-monotonic at 0x%04x (%d < %u)\n",
			       r, d, prev);
			fails++;
		}
		prev = d;
	}

	/* The MIX wheel keeps its level in dB2, so a click below the
	 * curve's first point is no longer lost.  A muted crosspoint
	 * seeds at the first point, and one CW click leaves mute; two
	 * CCW clicks from the old -52 dB (0x000e) sticking point move.
	 */
	{
		int db2 = BF_FADER_DB2_INF;

		if (db2 < bf_fader_curve[0].db2)
			db2 = bf_fader_curve[0].db2;
		chk("mix seed db2", db2, -124);
		db2 += 1;
		chk("mix +1 leaves mute", bf_fader_db2_to_raw(db2) != 0, 1);

		db2 = -104;	/* -52 dB, the old 0x000e sticking point */
		db2 -= 1;	/* one CCW click may round to the same raw */
		db2 -= 1;
		chk("mix -2 clicks move", bf_fader_db2_to_raw(db2) <
		    bf_fader_db2_to_raw(-104), 1);
	}
	/* A stereo source's width, against the TotalMix FX captures of
	 * 2026-11-11: a 0 dB pair (0x2000) at +0.99, +0.98 and +0.97, and
	 * the side attenuated by the pan (0x1e14) at +0.99. */
	chk("width 0.99 direct", bf_width_part(0x2000, 99), 0x1fd7);
	chk("width 0.99 cross", bf_width_part(0x2000, -99), 0x0029);
	chk("width 0.98 direct", bf_width_part(0x2000, 98), 0x1fae);
	chk("width 0.98 cross", bf_width_part(0x2000, -98), 0x0052);
	chk("width 0.97 cross", bf_width_part(0x2000, -97), 0x007b);
	chk("width 0.99 panned", bf_width_part(0x1e14, 99), 0x1dee);
	/* 0x1e14 / 200 is 38.5: TotalMix wrote 0x0026, from a pan gain
	 * it keeps as a float; one step either way is the rounding. */
	chk("width 0.99 panned x",
	    abs(bf_width_part(0x1e14, -99) - 0x0026) <= 1, 1);
	chk("width 1.00 is plain", bf_width_part(0x4000, 100), 0x4000);
	chk("width 1.00 no cross", bf_width_part(0x4000, -100), 0);
	chk("width 0 is mono", bf_width_part(0x2000, 0), 0x1000);
	/* A pair's cells through width and MS, against the TotalMix FX
	 * captures of 2026-12-23 (stereo playback at 0 dB).  TotalMix keeps
	 * two more bits and cuts, hence one step either way at 0.80.
	 */
	{
		static const struct {
			const char *name;
			int w;
			bool ms;
			int want[4];	/* a -> L, a -> R, b -> L, b -> R */
		} t[] = {
			{ "pair plain",    100, false, { 0x2000, 0, 0, 0x2000 } },
			{ "pair 0.98",      98, false,
			  { 0x1fae, 0x0052, 0x0052, 0x1fae } },
			{ "pair 0.80",      80, false,
			  { 0x1ccc, 0x0333, 0x0333, 0x1ccc } },
			{ "pair swapped", -100, false, { 0, 0x2000, 0x2000, 0 } },
			{ "pair MS",       100, true,
			  { 0x1000, 0x1000, 0x1000, -0x1000 } },
			{ "pair MS 0.80",   80, true,
			  { 0x1000, 0x1000, 0x0ccc, -0x0ccd } },
		};
		static const u16 a[2] = { 0x2000, 0 }, b[2] = { 0, 0x2000 };
		static const u16 ma[2] = { 0x16a0, 0x16a0 }, mb[2] = { 0, 0x100 };
		s32 ca[2], cb[2];
		size_t n;

		for (n = 0; n < ARRAY_SIZE(t); n++) {
			bf_pair_cells(a, b, t[n].w, t[n].ms, ca, cb);
			chk(t[n].name, abs(ca[0] - t[n].want[0]) <= 1 &&
			    abs(ca[1] - t[n].want[1]) <= 1 &&
			    abs(cb[0] - t[n].want[2]) <= 1 &&
			    abs(cb[1] - t[n].want[3]) <= 1, 1);
		}
		/* Two inputs that are not a pair: untouched. */
		bf_pair_cells(ma, mb, 100, false, ca, cb);
		chk("mono inputs untouched", ca[0] == 0x16a0 &&
		    ca[1] == 0x16a0 && cb[0] == 0 && cb[1] == 0x100, 1);
	}
	/* The FX send of the analog inputs, as TotalMix FX writes it at 0 dB
	 * (cap_an2.pcap: AN1/2 split, then linked). */
	for (i = 0; i < 4; i++) {
		chk("fx send mono L", bf_fxs_side(i, 0x1000, false, true), 0x0b5c);
		chk("fx send mono R", bf_fxs_side(i, 0x1000, false, false), 0x0b5c);
		chk("fx send pair L", bf_fxs_side(i, 0x1000, true, true),
		    i % 2 ? 0 : 0x1000);
		chk("fx send pair R", bf_fxs_side(i, 0x1000, true, false),
		    i % 2 ? 0x1000 : 0);
	}
	chk("fx send -62.6 dB mono", bf_fxs_side(0, 0x0003, false, true), 0x0002);
	chk("fx send off", bf_fxs_side(0, 0, false, true), 0);
	chk("fx send PB1 L", bf_fxs_side(8, 0x1000, false, true), 0x1000);
	chk("fx send PB1 R", bf_fxs_side(8, 0x1000, false, false), 0x1000);
	if (fails)
		printf("== %d FAILURES ==\n", fails);
	else
		printf("== ALL OK ==\n");
	return fails != 0;
}
