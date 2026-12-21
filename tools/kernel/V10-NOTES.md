# v10: answers to the Sashiko review of v9

The review of v9 (2026-12-09, 8 mails, about 70 points, many repeated
across patches) and what v10-code does with each point.

## Fixed in upstream/v10-code

- disconnect: `->shutdown` is tested and set under the mutex
  (WRITE_ONCE, the panel work reads it with READ_ONCE). Patches 1-4, 7.
- The get callbacks of the cached controls take the mutex (OSS emulation
  and the panel work write without `controls_rwsem`). Patches 2-4, 6.
- DIM: step 0 (fader mute) stays muted (`bf_dim_step()`). Patches 4, 6.
- Resume: the masters are written with DIM applied (`bf_apply_masters()`
  through `bf_master_write()`). Patches 4, 5.
- Resume: the cross-register clear after the crosspoints wiped every
  stereo width; the crosspoint write already sets those registers, so
  the clear is gone (also from the default mixer, where it was
  redundant). Patches 4, 5.
- Masters: one write helper, and a failed write puts the cached level
  back. Patch 2 (partial write, duplicated sequence).
- URB: an -EPERM from a racing kill is not an error; the kill clears
  `urb_err`. Patch 1.
- Probe failure returns interface 5 to alt 0. Patch 1.
- Include guard, `static` for `bf_sources`, the master law helpers and
  `bf_eq_band_words()`. Patches 1, 2, 7.
- Comments: pitch range, re-probe wording, URB split, appl_ptr. Patches
  1, 2, 8.
- Panel: byte2 with bit 7 is the OUT counter, never an IN position
  (carry past 0x9f). Patch 6.
- Panel: SET toggles 48V only in IN mode. Patch 6.
- Panel: a SELECT release, IN pair switch or output switch in the same
  poll as a wheel click drops the click. Patch 6.
- Panel: the wheel and SET helpers lock before reading the selection;
  the MIX enter/exit 0x17 writes are under the mutex. Patch 6.
- Panel: the OUT resync tests the dimmed level against the 8-bit floor.
  Patch 6.
- Panel: the fast-poll window and the alsactl restore window cannot
  reopen after a 32-bit jiffies wrap. Patch 6.
- `urb_split` module parameter removed (it was a test knob, undisclosed
  in the commit message, and its forced mode under-queued large
  periods). Patch 6.
- EQ: no left shift of a negative value in `bf_exp2()`; the cascaded
  shared gain saturates; 0 Hz is an inactive band; a band past Nyquist
  at 32 kHz is held 1% below it. A failed EQ upload no longer fails
  hw_params after the rate changed: it is retried. Patch 7.
- Doc: caiaq, the class-compliant mixer quirk, PipeWire and usbfs,
  the URB sizing, appl_ptr, the section name, the OUT wheel. Patch 8.
- UAPI settled (the user's call, second round): the "Stereo Split
  Switch" controls are dropped (patch 3) - they changed nothing in
  the hardware, TotalMix writes nothing for a split either, and the
  cache was read nowhere else. The crosspoint controls are named
  with their destination ("PB1 to AN1/2 Playback Volume", patch 2).
  "Front Panel Button" is enumerated (None/IN/SET/MIX/OUT/SELECT/
  DIM, patch 6). "Front Panel Selection" writes in the re-probe
  restore window fail with -EAGAIN instead of being silently
  dropped (patch 6).

## To do when the series is cut

- MAINTAINERS: add `F: Documentation/sound/cards/babyface-pro.rst` to
  the entry (patch 8, or patch 1 with the doc).
- Patch 1 commit message: describe the 1.5-period split of 128/256-frame
  periods, not "two periods".
- Patch 6 commit message: no `urb_split` any more.

## Rejected, with the evidence

- Link bit and wIndex 0x1000 (patch 4): TotalMix writes the stereo
  button as `0x17` wIndex 0x1000 with 0x0000 / 0x0400 / 0x1400
  (LINUX-VALIDATION.md sec. 11, capture). The driver sends the same.
- "Mic 1" control names (patch 3): kept, the user's decision for v9.

## Open: needs a capture or the card

- Phase invert negates only the L register (patch 3). The v1 check only
  heard the stereo image flip. Needs a TotalMix capture of a phase
  toggle on a mono input routed to both sides.
- Trim on a mono input also sets its sibling (patch 3): check what
  TotalMix does when the pair is split.
- AN3/AN4 gain in 0.5 dB steps (patch 3): the class-compliant quirk has
  0..18; check the steps TotalMix writes for the instrument inputs.

## Not done (low value)

- `bf_seen_keys` not rolled back when the first probe fails (patch 6).
- `hw_ptr` 32-bit wrap after 2^32 frames (patch 1): needs a u64 pointer
  or a wrap at buffer_size with separate period tracking.
- Memory ordering between hw_params and trigger (patch 1).
- Probe skips the preamp write when the readback fails (patch 3).
- `bf_xwidth_put()` wire rollback, preamp commit rollback (patches 3, 4).
- EQ interface 1 not claimed (patch 7): claiming it was what wedged the
  stream before; needs a test on the card.
