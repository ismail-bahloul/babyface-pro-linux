# Changelog

## 0.2.19 (2026-12-31)

### Added
- Level meters as ALSA controls, `Level Meter Peak` and `Level Meter RMS` on
  the PCM interface: 12 inputs, 14 playback channels, 12 outputs and the FX
  send. The unit measures them itself, with or without a stream, and several
  programs can read them at once, without access to the USB device (by davfre,
  #130). TuxMix 0.5.5 uses them.

## 0.2.18 (2026-12-30)

### Fixed
- The DIM LEDs of the unit also light with the Main Out on another output than
  PH3/4 (reported by noodohs in TuxMix#239).

## 0.2.17 (2026-12-28)

### Changed
- Much lower latency at the same buffer size, now within a frame of the
  class-compliant mode at 128 and 256. The driver used to keep one and a half
  to two periods queued towards the unit, on top of the application's own
  buffer. It now writes the audio straight into the transfers already queued,
  and starts recording and playback in step. Through PipeWire at 48 kHz, round
  trip on the digital loopback: 938 to 522 frames at 256, 490 to 266 at 128,
  298 to 154 at 64, 202 to 90 at 32 (#117). The comparison takes the
  class-compliant figures reported there, measured with a cable, and adds the
  17 frames of the converters to ours.
- The latency is the same at every start: recording and playback could start
  one USB transfer apart, or not, depending on the moment.
- The queue towards the unit no longer shrinks with the period: at 64 frames
  it now holds 2.7 ms in eight transfers, against two before.
- `urb_frames_min` is only the smallest period the card accepts, no longer the
  size of the USB transfers.

### Fixed
- The playback delay reported to applications was one USB transfer off when
  read at some moments (about 50 frames at a period of 128, 114 at 256), which
  shifts what a DAW lines up after recording.

## 0.2.16 (2026-12-26)

### Fixed
- Loading the module sets the four input gains to what the controls show. The
  unit keeps its gains across a reload, so a mic could stay at 35 dB with its
  control at 0, and setting 0 again changed nothing.
- When a write to the unit fails, the control's old value is written back.
  Many controls could leave the unit half way, with a value that no control
  showed: 48 V on with its switch off, for example.
- Loading the module and waking up from a suspend switch the unit's DIM off
  when the control is off: another host may have left it on.
- After a failed change of sample rate or a stalled USB endpoint, the next
  stream sets the unit up again instead of staying without sound.
- USB errors on the recording side alone now restart the stream. The good
  playback transfers hid them, and the recording froze, then failed.
- A failed EQ upload at resume no longer leaves the front panel dead until the
  next resume.
- The MIX wheel of the front panel goes on from the level a mixer application
  has set since the last click, instead of jumping back.
- The OUT wheel's final level is no longer lost when the output is changed
  right after turning it, or when one side is very low.
- With `frames_per_urb=64`, a period of 256 frames or more has two periods in
  flight again.

### Changed
- The front panel is polled less and less often, down to once a second, while
  the unit does not answer.

## 0.2.15 (2026-12-25)

### Fixed
- The volume and mute of the ADAT outputs, and loading the module, no longer
  write into the front panel's gain display registers. TotalMix sets these
  outputs through another register alone.
- The gain wheel of the front panel no longer changes a mic gain behind the
  mixer's back while the channel chosen with SELECT is not known, as after
  plugging the unit in. The unit moved the gain by itself and the control kept
  the old value; the gain now goes back to it. Set "Front Panel Selection" to
  what the LEDs show to use the wheel.

## 0.2.14 (2026-12-24)

### Added
- WirePlumber rule, installed by the AUR package
  (`tools/wireplumber/51-rme-babyface-pro.conf`). On the Pro Audio profile the
  ports are named after the card's channels in qpwgraph, Helvum and JACK
  applications: `playback_PH3` instead of `playback_AUX2`. A patchbay or a DAW
  session that saved the old port names has to be connected again once.
- The same rule sets the 256-frame default latency and the sample rates the
  card runs, which until now needed a file copied by hand from TuxMix. A copy
  in `~/.config/wireplumber/wireplumber.conf.d/51-rme.conf` still wins over
  it: remove it to get the new settings.

The kernel module is the same as in 0.2.13. The new settings apply once
WirePlumber restarts: `systemctl --user restart wireplumber`, or log in again.

## 0.2.13 (2026-12-23)

### Added
- `Phase Switch` on every source: the AS1/2 and ADAT inputs and the six
  playback pairs have one with a left and a right value.
- `Output Phase Switch` on the six outputs, left and right. The FX return is
  not inverted, as in TotalMix FX.
- `Trim Volume` on the AS1/2 and ADAT inputs and on the playbacks, and
  `Output No Trim Switch` for an output whose mix must ignore the trims.
- `MS Processor Switch` on every stereo source and on the AN1/2 and AN3/4
  pairs: the two channels are decoded as mid and side.
- `AN1/2 Width` and `AN3/4 Width`.

The sound of these settings is checked on playbacks and outputs. On the AS1/2
and ADAT inputs only the values sent to the unit are.

### Changed
- `Trim Volume` also acts on the source's FX send, and on both inputs of an
  analog pair whose `FX Send Stereo Switch` is on.
- The global `MS Processor Switch` is gone: it only muted AN2 in two mixes.
  The new switches, one per pair, replace it.

### Fixed
- `Phase Switch` on AN1 to AN4 only inverted the left side of the mixes, so
  an input in the middle was out of phase with itself. Both sides are
  inverted now, and the FX send too.

## 0.2.12 (2026-12-22)

### Added
- `AN1/2 FX Send Stereo Switch` and `AN3/4 FX Send Stereo Switch`: on, the
  pair reaches the FX bus as stereo, the first input on the left and the
  second on the right, as TotalMix FX does with a linked pair. Off by
  default.

### Changed
- The FX send of a single analog input is 3 dB lower on each side of the FX
  bus, TotalMix FX's level for an input in the middle.

## 0.2.11 (2026-12-20)

### Added
- EQ on every channel: the AS1/2 and ADAT inputs and all the outputs have
  the controls AN1 to AN4 had ("AS1/2 EQ Enable", "PH3/4 Output EQ
  Enable"...), with a left and a right value. The unit runs a limited
  number of mono EQs: 21 up to 48 kHz, 10 up to 96 kHz and 5 above.
  Switching on one more fails with "no space left on device", and the EQs
  that a higher rate leaves out come back when there is room again.
  The sound of the AS1/2 and ADAT input EQs is not checked yet: that
  takes an optical source.

### Fixed
- EQ low cut above 48 kHz: it cut at twice the set frequency at 88.2 and
  96 kHz and at four times at 176.4 and 192 kHz, because the driver sent
  the same value at every rate. At 44.1 kHz it was 8 % too low.
- An EQ that TotalMix FX left on, on a channel the driver did not know,
  no longer stays on under Linux: the driver releases all the unit's EQ
  channels and slots at load.
- Host FX: the effect no longer feeds its own input. With Host FX Switch
  on, the FX return (playback 13/14) came back on the FX bus (capture
  13/14) at 0 dB, because the unit routed the return into the FX bus and
  the driver never cleared it. An echo got extra repeats about 20 ms after
  each one and died away slower than set. The driver now writes 0 there.

## 0.2.10 (2026-12-10)

### Fixed
- After a resume, stereo sources keep their width: the driver zeroed the
  cross registers right after restoring them.
- DIM: a fader at its bottom (muted) stays muted when DIM is on, and the
  dimmed output stays dimmed while a resume writes the rest of the state.
- Front panel: SET switches 48 V only in IN mode; in OUT mode it could
  toggle phantom power on the last IN pair.
- Front panel: an OUT wheel count past 0x9f is no longer taken as an IN
  turn (which changed a preamp gain), and a click that arrives with an
  IN, OUT or SELECT change no longer goes to the previous target.
- EQ: several bands boosting together no longer wrap the strip's gain to
  a negative value, a band at 0 Hz is off, and at 32 kHz a band above
  16 kHz is held below Nyquist instead of becoming unstable.
- A failed EQ upload after a rate change no longer fails the stream
  setup; it is retried.
- Stopping a stream no longer reports a false stream error when a URB
  completes during the stop.
- A failed probe gives the USB bandwidth back.
- A master write that fails halfway puts the previous level back.

### Removed
- The `urb_split` module parameter. Its forced mode queued too few URBs
  for large periods; the automatic split stays.

## 0.2.9 (2026-12-09)

### Fixed
- Front panel: SELECT pressed in OUT mode no longer moves the input
  channel selection. The unit does not step it there, and back in IN its
  next press only shows it, so the driver drifted from the LEDs and the
  wheel or SET could act on the wrong channel. Checked with panel presses
  on a Babyface Pro FS and a TotalMix FX capture.
- Front panel: MIX with both channels selected writes the display to both
  of them, as TotalMix FX does (usbmon).
- Front panel: a level set from software while the OUT wheel is turning is
  no longer overwritten by the wheel's next step.
- Front panel: the SELECT hold that sets the balance is timed from the
  press, not from the last poll.
- The four EQs are written "off" to the unit at load. After a reload the
  unit kept the old EQ on while the controls showed Off.
- Every control fails with -ENODEV once the unit is unplugged, instead of
  sending to a device that is gone.
- Suspend and resume move the card's power state, so a control or PCM
  call made during suspend waits for the resume.

Found by the review of the kernel series (v8). Checked on a Babyface Pro
FS: regress.sh 41/41 with mixer restore and disconnect mid-stream.

## 0.2.8 (2026-12-05)

### Added
- `Meter Post FX Switch`: the unit's meters show the level after the
  strips' EQ, as TotalMix FX's "post FX" option (off by default). It writes
  what TotalMix FX does (usbmon: `0x17 0x0040/0x0040` on, `0x0000/0x0040`
  off) and comes back after a resume. Checked on a Babyface Pro FS with
  usbmon.

## 0.2.7 (2026-12-05)

### Added
- `Main Out`: which output pair is the Main, as TotalMix FX's control room
  "assign > Main Out" (PH3/4 by default). `Dim Switch`, `Main Mono Switch`
  and `Cue` act on the chosen pair, with the writes TotalMix FX makes there
  (usbmon, Main on AN1/2: Dim writes AN1/2's masters and clears the 0x2000
  flag, CUE and Mono rewrite AN1/2's block). Choosing it writes nothing;
  one of the three that is on moves with the Main, and a CUE of the new
  Main ends. Checked on a Babyface Pro FS with usbmon.

### Fixed
- `Main Mono Switch` now sums the Main's FX return too, as TotalMix FX does
  (usbmon: the four FX return cells at half level). It used to leave it in
  stereo.
- `PBx Stereo Split Switch` writes nothing to the unit any more (issue
  #76, found by Vyeche). It used to write 0 dB for the pair's left
  channel and silence for its right channel into AN1/2: a playback pair
  turned down or muted there jumped to 0 dB on its left side, and its
  right side went silent. TotalMix FX writes no AN1/2 crosspoint when a
  pair is split or joined (usbmon, 2026-12-01, pair at -26.6 dB): a joined
  pair and the same pair split hard left and hard right feed the same
  cells. Checked on a Babyface Pro FS with usbmon: with PB1 at 2000 into
  AN1/2, 0.2.6 wrote 0x2000 and 0x0000 on split, this version writes
  nothing and the cells stay at 2000. Not measured: a pair split while
  its width is not +1.00.

## 0.2.6 (2026-11-30)

### Changed
- `Instrument Ref Level` has two values, IN3 then IN4, so each instrument
  input takes its own +4dBu, -10dBV or Boost, as in TotalMix FX with the
  pair split (TuxMix issue #20). Bit 2 of the preamp byte is IN3 at +4dBu
  and bit 3 IN4; Boost is bit 0 (IN3) and bit 1 (IN4) of the 0x21 commit.
  Measured on a Babyface Pro FS: each Boost bit raises only its own
  input's noise floor, by 9 dB. A tool that writes one value (amixer)
  still sets both.

### Fixed
- Each input's EQ acts on that input. The driver wrote every strip's EQ
  to two channels, 2n and 2n+1, while the channel byte is 0-3 for
  AN1-AN4 (TuxMix issue #20): AN1's EQ also acted on AN2, AN2's acted on
  IN3 and IN4 instead of AN2, and AN3's and AN4's on none of the inputs.
  Measured on a Babyface Pro FS with a +12 dB bell at 2 kHz on each strip,
  read on the inputs' noise: now each strip raises its own input by about
  10 dB and leaves the other three.
- The mixer writes no longer cycle the two high bits of `wIndex`. They are
  the two lowest bits of the unit's 18-bit gain, not a transaction counter
  (TuxMix issue #20), so the same control value gave a level that moved
  with the write's turn on every output but AN1/2. Measured on a Babyface
  Pro FS through the AS1/2 loopback, PB1 into AS1/2 set to 4 eight times
  with 1 to 4 other values between: 0.2.5 read between -72.5 and -75.2
  dBFS, now -75.24 every time. The cross registers the driver clears at
  session start were also left at up to 3 instead of 0. The bits are now
  always 0.

## 0.2.5 (2026-11-27)

### Added
- The PCMs have 14 channels: capture channels 13/14 carry the FX bus (the
  sum of the FX sends), and playback channels 13/14 the FX return. TotalMix
  FX computes its reverb and echo on the host in the same way: measured with
  usbmon, its reverb knobs send nothing to the unit. `Host FX Switch` makes
  the unit mix the FX return into the outputs (each output's `FX Return`
  sets how much). It is off by default, and sent at every session start
  because the unit keeps it across sessions and driver reloads. Channels
  13/14 work at 44.1 and 48 kHz. With PipeWire, the card's pro-audio devices
  grow from 12 to 14 channels; the two new ones come last, so existing links
  stay.
- `Cue`, TotalMix FX's CUE button on an output strip: Main (PH3/4) plays the
  chosen output pair's submix, and gets its own back with `Off`. Measured
  against TotalMix FX with usbmon: it rewrites Main's crosspoint block with
  the cued output's levels, and Main's own on release. While cued, a change
  to the cued submix reaches Main too, and a change to Main's own waits in
  the cache. Main Mono and MS still apply on Main's block.

### Fixed
- `Trim Volume`, `MS Processor Switch` and the phase invert no longer write
  fixed values into the crosspoint cells behind the crosspoint cache.
  - Trim wrote the trim level itself into the pair's four AN1/2-block
    cells, replacing the faders: a trim of -6 wrote 0x1000 (-3 dB on the
    mono fader curve) with the faders down, and a trim of 0 wrote 0x2000
    (+3 dB). It now scales the cached levels, as TotalMix's fader x trim,
    in every output's mix (the FX send stays as it is). A saved positive
    trim therefore raises the pair in every mix, not only in AN1/2.
  - MS Processor muted AN2's cells, and a later fader write on AN2 unmuted
    them while the switch still read on.
  - A fader or panel-wheel write on a phase-inverted input wrote the plain
    value and dropped the invert until the next toggle.
  All three now live in the crosspoint write path (`bf_mono_cell`), as
  Width and Main Mono do, so faders, the panel wheel and the state restore
  agree with the cache and the switches; the separate replays at resume
  are gone.

## 0.2.4 (2026-11-25)

### Added
- MIDI: the unit's two ports show up as ALSA rawmidi devices
  (`amidi -l`: `Port 1`, `MIDI 2`) in proprietary mode. The driver used to
  leave the MIDI interface to snd-usb-audio, which never binds it there:
  its generic match is the AudioControl interface, which the proprietary
  mode does not have. The driver now claims interface 2 and hands it to
  snd-usbmidi-lib; the ports follow suspend/resume and disconnect. Output
  checked on the unit with usbmon (USB-MIDI packets on bulk 0x07, cable 0
  and 1); input is not checked, nothing was connected to the DIN ports.
  Needs a kernel that exports `__snd_usbmidi_create`.
- `<source> FX Send` for each of the fourteen sources and `<output> FX
  Return` for each output pair, TotalMix FX's per-strip "send FX" and
  "return FX" knobs. A send is the source's crosspoint into the FX bus
  (0 dB = 0x1000), a return a stereo source on the output's block
  (0 dB = 0x4000). The words match TotalMix, checked with usbmon on the
  unit. `FX Send Volume` stays, as the AN1 send.
- `Main Mono Switch`, the control room's mono button: the stereo sources
  are summed into the Main pair (PH3/4) by taking their width to 0 for that
  output only. Switching it on writes the Main crosspoints of a playback
  pair at half level on both sides, as TotalMix does; checked on the unit.
- `Dim Level`, how many dB `Dim Switch` takes off (0 to 65, 20 by default),
  the "Main Out Dim" of TotalMix FX's Mixer Settings. With -9 dB and the
  Phones at -10 dB the unit gets the same 8-bit value as from TotalMix.
- `EQ for Record Switch`, the Windows settings dialog's "EQ for Record"
  box (bit 6 of the settings word, set when it is cleared; on by
  default). The words match RME's driver, checked with usbmon.
- Probe checks that the streaming altsettings have the expected interrupt
  endpoints before using them.

### Fixed
- The stream URBs and their DMA buffers are freed at disconnect, not when
  the last application closes the card, after the host controller that
  allocated them may be gone.
- A stream that failed to start no longer leaves the other direction
  running with no URBs; it is stopped with an xrun.
- At 64 kHz and above, a period shorter than the device's packet (with
  `urb_frames_min` lowered) is no longer offered and then refused in
  hw_params.
- Probe read the 48V, PAD and ref level state at the wrong index, after
  the cold init had cleared it, so it always found everything off and the
  unit lost the state it keeps across power cycles. It now reads it the
  way TotalMix does, before the cold init, and writes it back.
- A high shelf in the EQ was stored with the sign of its a1 coefficient
  wrong, so it did not shelve: +3 dB at 5 kHz came out about 17 dB low
  across the band. The bell and the low shelf were right.
- The EQ strip's shared output gain is the product of its bands' gains, as
  TotalMix writes it, not the last band's: with more than one band on, the
  level of the whole strip was off by the other bands' gain (0.2 dB for two
  bands at +3 dB, more with larger gains).
- Disconnect no longer turns USB autosuspend on for the whole device,
  MIDI interface included.
- Each unit takes its own `index`/`id` module parameter entry.
- `Dim Switch` takes 20 dB off the Phones level instead of setting it to
  -20 dB, which made a quieter level louder. This is what TotalMix writes,
  checked against TotalMix FX on the unit.
- 48V and PAD are sent even when the driver's cached state already matches.
  The cache could be stale, and every request to turn 48V back on was then
  dropped until the unit was reset (#60, thanks to Vyeche).

### Changed
- The crosspoints of the stereo sources (AS1/2, the ADAT pairs, the
  playback pairs) use TotalMix's stereo scale: 0 dB is 0x2000 and the top
  is +6 dB at 0x4000, where they shared the mono inputs' scale (0 dB =
  0x16a0, the pan law's centre). The playback now defaults to TotalMix's
  0 dB, 3 dB above the old default. After the upgrade, check your levels:
  on the unit this was tried on, the state saved with 0.2.3 came back at
  the same dB on the new scale, which is 3 dB louder on every stereo
  source.
- `Width` is replaced by a `<source> Width` control per stereo source,
  applied to the source's crosspoints into every output, as TotalMix does.
  The old control wrote fixed values into the AN1 and AN2 crosspoints of
  two outputs, over the levels set there.

## 0.2.3 (2026-11-05)

### Fixed
- Every probe and resume wrote to the AN1 and AN2 crosspoints, even at width
  0, which opened those inputs after the default mixer had left them muted.
  The cache still said 0, so a later write of 0 could not mute them again.
- Joining a split playback pair came back 6 dB low and lost the level set on
  its AN1/2 crosspoint. It now restores that level (#31).
- DIM, mute, the masters and the front-panel wheels no longer cancel each
  other on the Phones level, and the panel's master writes respect DIM.
- The front panel's MIX wheel lost clicks below the curve's first point; a
  muted input now comes up on the first click.
- Boost fell back to -10 dBV after AN 1>2, an input link or a state replay.
- An EQ band of type Off is now identity rather than a high shelf, and a
  failed strip upload is reported.
- A failed URB or DMA allocation during probe returned success after freeing
  the card. It now returns -ENOMEM.
- A substream prepared before the other direction changed the session can no
  longer start against stale rate and period settings.

### Added
- `tools/kernel/reload.sh` reloads the module and, when it cannot, names the
  processes holding the card. `-a` stops PipeWire and WirePlumber around it.

### Changed
- The driver uses `guard()` and `scoped_guard()` for all its locking, and
  `bf_seen_before()` keeps a fixed table of recent units. Neither changes
  behaviour.
- The series under `patches/` is v8, which answers the review of v7.

## 0.2.2 (2026-10-27)

### Fixed
- The front panel's OUT wheel moved ADAT7/8 when `Opt` was selected. It
  moves AS1/2, the first optical pair, which is the same mixer output in
  ADAT and S/PDIF mode, so the target no longer depends on the Optical
  Out Format setting (#12).

### Changed
- The series under `patches/` is the one submitted upstream on
  2026-10-27, `[PATCH v7 0/8]`, rebased on next-20261026.

## 0.2.1 (2026-10-27)

### Fixed
- The crosspoint map had AN1/2 and PH3/4 swapped and shifted every pair
  after them, so a mix into one output landed in the next pair's submix.
  It is now `0x34 * pair + 0x1A * side + source`, checked on an FS with a
  per-pair loopback matrix (#36, from the captures in #31).
- The EQ's alpha is `sin(w0 / (2Q))`, as TotalMix computes it, which
  removes the high-frequency warping the notes still listed as open (#35,
  #31).

### Changed
- From a 128-frame period the driver keeps one and a half periods of URBs
  in flight, splitting the period in two. Through PipeWire the round trip
  drops from 554 to 490 frames at 128 and from 1066 to 938 at 256 (#37).
- Documentation: the latency page explains the settings and the measured
  round trip, `tools/delay-sweep.sh` measures it, and the places where the
  captures in #31 disagree with ours are marked disputed (#32, #33, #34).

## 0.2.0 (2026-10-23)

### Added
- The PCM core now sees playback underruns, so a late write is reported
  instead of silently swallowed (thanks to davfre, #25). `tools/pcmlate`
  checks it.
- Capture is exposed in the device's own channel order; `tools/` reads the
  AS1/2 loopback on capture channels 4/5.
- The low-latency modprobe template follows the period-following URBs and
  the latest soak results.
- The card defaults to 256 frames through PipeWire and follows the PipeWire
  quantum through the updated WirePlumber rule.

### Changed
- `pcmxrun` primes playback before restarting after an xrun.
- Documentation: shorter README, with install, latency and features moved to
  `docs/`; real-time low-period soak results (32/24/16 frames clean, xruns
  are system events).
- Upstream: the v7 series is cut on next-20261002.

## 0.1.1 (2026-10-18)

Initial tagged release, see the git history.
