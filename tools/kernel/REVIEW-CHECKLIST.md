# Upstream review checklist

Every remark made on the upstream series so far, the rule it implies,
and where the v9 draft stands on it. Read it before each new version,
and add the remarks of each new round.

Sources (lore.kernel.org sits behind a bot check; the ratatoskr.run
mirror of linux-sound serves the same messages):

| Round | Date | Thread |
|---|---|---|
| RFC v1 | 2026-08-29 | https://ratatoskr.run/linux-sound/2026/08/17477809/t |
| RFC v2 | 2026-09-01 | https://ratatoskr.run/linux-sound/2026/09/17490470/t |
| RFC v3 | 2026-09 | https://ratatoskr.run/linux-sound/2026/09/17497129/t |
| RFC v4 | 2026-09-14 | https://ratatoskr.run/linux-sound/2026/09/17574894/t |
| RFC v5 | 2026-09-18 | https://ratatoskr.run/linux-sound/2026/09/17603918/t |
| v6 | 2026-10 | https://ratatoskr.run/linux-sound/2026/10/17688692/t |
| v7 | 2026-10-27 | https://ratatoskr.run/linux-sound/2026/10/17810069/t |
| v8 | 2026-11-05 | https://ratatoskr.run/linux-sound/2026/11/17871470/t |
| snd-usb-audio odd value fix | 2026-11-30 | https://ratatoskr.run/linux-sound/2026/12/18057442/t |

Sashiko's v8 review: https://sashiko.dev/#/patchset/20261105151553.223722-1-i.bahloul01@gmail.com

Status: OK = respected in v9. FIXED = was wrong in the draft, fixed on
2026-12-09. OPEN = still to do before sending. ASKED = a decision
for the author. N/A = no longer applies.

## Takashi Iwai

| # | Round | Remark (quote) | Rule | v9 |
|---|---|---|---|---|
| T1 | v1 | "Splitting would be better in general for this level of the code size" | Split a large driver into reviewable patches. | OK, 8 patches since v5. |
| T2 | v1 | "do we have to handle the volume conversions in the driver? Doing such in the kernel driver is usually avoided" | Keep dB math out of the kernel unless the hardware needs it; expose raw steps with a TLV. | OK. Answered in the v2 cover letter; the master conversion table is gone since v7. The remaining laws serve the front-panel emulation, which the design doc explains. |
| T3 | v1 | "The implementation with work might need more consideration" | Justify every work item and its locking. | OK, design doc "stream model" section. |
| T4 | v1 | "If LLM is used for coding, please add a proper Assisted-by tag" | Disclose tool use as the maintainer asks. | ASKED. Assisted-by tags were dropped from v5 on, at the author's request; only the cover letter paragraph remains. Documentation/process/generated-content.rst asks to say which tools, which parts and how it was tested, in cover letters and changelogs. |
| T5 | v2 | "You don't have to put Reported-by / Closes tags here" | No Reported-by/Closes for a robot report on an unmerged series. | OK, none in v9. |
| T6 | v2, v4 | "please try to give some 'big picture' of the design"; "This isn't for AI but for" humans | A design document for reviewers. | OK, patch 8. It is the v8 text; the repository copy follows the main branch and must not replace it. |
| T7 | v2 | "SPDX tag is missing in Makefile?" | SPDX on every new file, Makefiles included. | OK. |
| T8 | v2 | "Avoid non-ASCII letters as much as possible" | ASCII only in code and comments. | OK (checked on every added line; only the author's name). |
| T9 | v2 | "Avoid the unneeded separator like this" | No decorative comment separators. | OK. |
| T10 | v2 | "Avoid magic 1000. It's a timeout for 1000ms, so define it." | Name every constant. | OK, BF_CTL_TIMEOUT. |
| T11 | v2 | "Those L and R registers should be defined properly" | No register numbers in loop bounds. | OK, BF_CROSS_L/R_FIRST/LAST. |
| T12 | v2 | "Maybe it should be better in a helper, e.g. bf_vendor_write_cycle()" | Factor repeated write patterns. | N/A, the counter bits were level bits and are gone in v9. |
| T13 | v2 | "this could be done by alsactl restore, in general, too?" | Do not duplicate what userspace restores. | OK, answered by mail in v3; the design doc covers the persistence choice. |
| T14 | v2 | "You can use S32_LE with msbits ... just copy the data as-is" | Use the standard format, no conversion. | OK. |
| T15 | v2 | playback clamp to appl_ptr: "this sounds weird ... this doesn't look good" | Let the PCM core detect underruns. | OK, the clamp is gone. |
| T16 | v4 | "try to start with a very minimalistic core ... The suspend/resume comes mostly last" | Core first, features piece by piece, PM late. | OK. |
| T17 | v7 | "please check them again, and fix if they are valid. If they are to be ignored, just explain." | Answer every Sashiko finding, fixed or explained, in the next cover letter. | OPEN. The v9 cover letter now answers all 36 findings on v8, but seven points wait for a measurement on the unit (see S8 below). |
| T18 | v7 | "Please try to use the new guard & co macros ... careful not to mix up with guard() and goto" | guard()/scoped_guard() everywhere; never a goto across a guard. | FIXED. Patches 5 and 6 carried a manual mutex_lock() and goto in resume; resume now calls a helper under scoped_guard(). No manual lock or unlock is left in the added lines. |
| T19 | v7 | "The inner loop of babyface_playback_copy() and *_capture_copy() can be simple memcpy()" | No per-sample loop where a memcpy() does. | OK. |
| T20 | v7 | "The bf_seen_before() may lead to unlimited amount of list contents" | No unbounded allocation driven by events. | OK, a fixed table of 8. |
| T21 | odd value fix | "Some strange suffix at the beginning?" | Read the mail as sent; no stray text in the body. | OPEN, the fix has not been resent. |
| T22 | odd value fix | "Don't fold, a Fixes tag should be a single line." | Fixes: on one line, whatever its length. | OPEN, same. |
| T23 | odd value fix | "Please give the mail address to Signed-off-by line." | Name and address in every Signed-off-by. | OPEN, same; v9 has it. |
| T24 | odd value fix | "the mailer broke spaces/tabs" | Send with git send-email only. | OPEN, same. |

## Randy Dunlap

| # | Round | Remark | Rule | v9 |
|---|---|---|---|---|
| R1 | v5 | wording nit in the design doc ("can be read back") | Apply doc nits in the next version. | OK. |

## Kernel test robot

| # | Round | Remark | Rule | v9 |
|---|---|---|---|---|
| K1 | v1 | build failures reported on other configurations | Build every patch on its own, W=1, and on a 32-bit target. | OK. Each patch builds in the sound tree with W=1, and the driver builds for i386 with no 64-bit division helper. |

## Sashiko (AI review bot)

40 findings on v7, 36 on v8. Its v8 run repeated some open v7 findings
("As reported by Sashiko on v7"), but not all of them: the unchecked
snd_ctl_new1() results flagged on v7 were still there in the v9 draft.
Do not assume a v7 finding is fixed because v8 did not repeat it.

### Bug classes it keeps finding

| # | Class | Rule | v9 |
|---|---|---|---|
| S1 | get callback writes value[1] on a count 1 control (CONFIG_SND_CTL_DEBUG fails the read) | A get writes exactly the count its info declares. | FIXED (mute, loopback). |
| S2 | put callback without the shutdown check | Every put checks chip->shutdown under the mutex. | FIXED, all 21 puts. |
| S3 | snd_ctl_new1() result not checked | Check every snd_ctl_new1(). | FIXED, 18 places. |
| S4 | duplicated boolean info callbacks | Use snd_ctl_boolean_mono_info(). | FIXED, 4 callbacks and the EQ switch. |
| S5 | long value narrowed before the range check | Check the long, then narrow. | FIXED (EQ put, preamp gain put). |
| S6 | plain 64-bit division | div_s64()/div64_s64() for any s64 / or %. | FIXED (EQ low cut). |
| S7 | cache updated, write failed, cache kept | Restore the cache when the device write fails. | FIXED (EQ put). |
| S8 | state shared by the poll work and the control puts without the lock, or read several times | Change shared state under chip->mutex; read a shared field once. | FIXED for the selection (tick, SELECT press, IN switch, MIX seed, SET, wheels). |
| S9 | ignored error returns | Propagate every error a caller can act on. | FIXED (EQ re-upload in hw_params and resume). |
| S10 | suspend without snd_power_change_state(), walking card->devices | D3hot on suspend, D0 on resume; keep the snd_pcm pointer. | FIXED. |
| S11 | stale or contradicting comments, project issue numbers, TODO tags | Comments describe the code as it is; no tracker references. | FIXED. |
| S12 | open-coded copy of an existing helper | Reuse the helper. | FIXED (MIX wheel through bf_xpoint_write()). |
| S13 | hardcoded per-channel names in a loop | One name per control kind, or format it per channel. | ASKED, "Mic 1" names kept (see below). |
| S14 | module parameters not documented | Explain, or document them. | Explained in the cover letter. |

### Each finding on v8

| Patch | Finding | v9 |
|---|---|---|
| 1 | URB and coherent DMA teardown after disconnect | Fixed in the draft (f61c526). |
| 1 | endpoint types not checked | Fixed (f61c526). |
| 1 | running substreams not stopped on start error | Fixed (f61c526). |
| 1 | period floor not tied to the rate | Fixed (f61c526). |
| 1 | autosuspend enabled at teardown | Fixed (f61c526). |
| 1 | module parameters not in kernel-parameters.txt | Explained. |
| 1 | index/id not per card | Fixed (f61c526). |
| 2 | value[1] written in bf_mute_get() | Fixed. |
| 2 | no shutdown check in the puts | Fixed. |
| 3 | trim and phase overwrite the crosspoints | Fixed (9dba270, through bf_mono_cell()). |
| 3 | "Mic 1" in every name | Explained, decision asked. |
| 3 | unchecked snd_ctl_new1() | Fixed. |
| 3 | duplicate info callbacks | Fixed. |
| 4 | value[1] written in bf_loopback_get() | Fixed. |
| 4 | leftover comment above bf_out_reg8() | Fixed in the draft. |
| 5 | no snd_power_change_state() | Fixed. |
| 5 | walks card->devices | Fixed. |
| 6 | unlocked selection and MIX state in the tick (High) | Fixed. |
| 6 | panel_start reset on resume, restore window | Fixed (16dc88d): set once at probe, before the card is registered. Logic only. |
| 6 | counter bits in the MIX wheel | Fixed (the bits are gone; the wheel uses bf_xpoint_write()). |
| 6 | MIX wheel: no selection, and the optical pair | Fixed: no selection does nothing. Explained: Opt is one stereo source, SELECT does not split it (same as the TuxMix emulator). |
| 6 | stale OUT wheel state | Fixed (16dc88d): any other master write drops the wheel's level. Explained: resync per last output and skipped below -64 dB. |
| 6 | selection put while panel_in is unknown | Explained: stored per pair, loaded at the first IN readback; nothing acts on a guess meanwhile. |
| 6 | panel_mix_db2 not seeded when MIX is on at the first poll; no notify | Fixed: notify, and the seed (16dc88d, cache read only). The engage display now goes to the wheel's targets (None: none, Both: both). On the unit (2026-12-09): in MIX only the left VU ever lights, whatever is written to 0x000B; TotalMix FX (VM capture, same day) writes the engage value to both 0x000A and 0x000B and moves only the left channel, ignoring SELECT. So the 0x000B write is one TotalMix makes too. |
| 6 | SELECT hold counted in ticks | Fixed (16dc88d): timed, 200 ms. SELECT in OUT mode: checked on the unit 2026-12-09, it does not step, and back in IN the next press only shows; fixed (fa8b412), checked again with presses. |
| 6 | panel_poll_ms and urb_split undocumented | Explained. |
| 6 | wheel counter saturates | Explained; the wrong comment is fixed. |
| 7 | shared biquad gain overwritten | Fixed (f04c28f). |
| 7 | high shelf a1 sign | Fixed (f04c28f). |
| 7 | EQ cache not rolled back, re-upload errors ignored | Fixed. |
| 7 | no freq_hz <= 0 guard | Explained: w0 = 0 gives alpha = 0 and a non-zero a0. |
| 7 | boolean min/max not set | Fixed. |
| 7 | plain 64-bit division | Fixed. |
| 7 | no EQ reset at probe | Fixed (16dc88d): four off blocks at probe; usbmon on the unit: 4 x 64 bytes on ep 0x0A, status 0. regress.sh 41/41 on this code. |
| 7 | ignored error in bf_eq_reupload() | Fixed. |
| 7 | long truncated before the range check | Fixed. |

Count: 24 fixed, 5 explained, 5 open, 2 partly fixed with an open rest.

## Decisions for the author

- Assisted-by (T4): Takashi asked for the tag on v1; v5 to v9 carry only
  the cover letter paragraph, at the author's request, and it does not
  name the tools.
- "Mic 1" control names (S13): Sashiko raised them on v7 and v8.
  Renaming is free before the merge and costs a userspace change after
  it; TuxMix depends on the current names.
- The seven OPEN panel and probe points: measure on the unit, then fix
  or explain each before sending.
- The snd-usb-audio odd value fix (T21-T24): Takashi asked on
  2026-12-01 for a resend; nothing has gone out since.

## Before each send

1. Every remark of the last round is in this file, with its status.
2. Every Sashiko finding of the last round is fixed or explained in the
   cover letter.
3. Each patch builds in a current sound tree with W=1, plus an i386
   build; sparse is clean.
4. checkpatch --strict in the tree: no errors, only the known notes.
5. get_maintainer.pl without the git fallback (a shallow clone credits
   its root commit with every file).
6. regress.sh on the unit with the exact code of the series.
7. No DRAFT marker left in the cover letter; git send-email only.
