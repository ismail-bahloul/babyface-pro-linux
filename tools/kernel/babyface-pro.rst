.. SPDX-License-Identifier: GPL-2.0

=================================================
RME Babyface Pro / Pro FS (snd-usb-babyface-pro)
=================================================

This document describes the design of the ``snd-usb-babyface-pro``
driver - what problem the driver solves, why it is a standalone
driver instead of a snd-usb-audio quirk, and the four design
decisions (protocol shape, stream model, mixer state across re-probes
and resume, front-panel emulation) that shape most of the code.

Two USB personalities, one device
==================================

The RME Babyface Pro and Babyface Pro FS present two different USB
configurations depending on a physical/firmware switch: a
class-compliant one, already handled by ``snd-usb-audio``, and a
proprietary one (USB ID ``2a39:3fc0``) that this driver covers.  The
two hardware models share the same USB ID, ``bcdDevice`` and
``iProduct`` string shape; nothing in the descriptors tells them
apart, and the driver runs unmodified on both.

In proprietary mode, interface 5 carries the PCM stream on two
INTERRUPT endpoints (``0x01`` OUT, ``0x82`` IN) instead of the
isochronous endpoints the USB Audio Class specifies.  Isochronous
transfers are rejected there with ``-EINVAL``.  ``snd-usb-audio`` has
no interrupt-PCM transport, so this mode cannot be a quirk on top of
it; the driver is standalone and runs its own interrupt URBs.

Why interrupt endpoints and not isochronous is a hardware/firmware
choice on RME's side, not something this driver can change.  In
class-compliant mode ``snd-usb-audio`` already drives the device, and
its mixer quirk (``snd_bbfpro_controls_create()``) exposes the
crosspoint matrix, the main-out volumes and the input gains and
switches.  This driver is for the proprietary mode, which adds what
the class-compliant mode lacks: the hardware DSP EQ, the front-panel
handling, varispeed and the rest of the routing flags.

The vendor protocol: the mixer is write-only
============================================

Every mixer and clock function is one of a handful of USB vendor
control requests (``bmRequestType 0x40``, i.e. host-to-device,
vendor, device-recipient), each identified by its request number and
a 16-bit value/index pair - there is no larger command structure.
The commonly used ones are:

======  ========================================
0x10    settings word, rate family, stream trigger
0x12    16-bit crosspoint and output-master writes
0x14    stream session arm
0x16    cold-init register clear
0x17    front-panel + preamp state (read and write)
0x1a    8-bit gain / output-master writes
0x1b    varispeed (DDS quad)
0x1d    stream session start
======  ========================================

The full register map, decoded from Windows USB captures and
cross-checked against hardware, lives in the driver's own development
repository (not shipped in-tree) - the constants and the comments
next to each vendor write in the source are the authoritative
in-tree reference.

The one property that shapes the rest of the driver: **almost nothing
here can be read back**.  The 0x17 request returns the front-panel
and preamp state, but the crosspoint matrix, the output masters, the
routing flags and the clock all have to be tracked host-side - the
device will accept a write blindly and never confirm what it actually
holds.  Two consequences follow directly from this:

* The ``struct snd_usb_babyface`` device state (see
  ``babyfacepro.h``) is not a cache in the usual sense of "avoid a
  slow read" - it is the *only* record of what the hardware should
  currently hold.  Every mixer control's ``.get`` callback reads this
  state directly; only the level meters read the device.

* A full reset of the device's registers - which the cold init does -
  has to be followed by writing a complete state back, in the right
  order, or the card comes back silent or at the wrong levels.  At
  probe that is the default mixer; at resume it is the cached state,
  which ``babyface_restore_state()`` and ``bf_state_apply_flags()``
  replay (see "Mixer state across re-probes and resume" below).

The stream model
================

Playback and capture share one physical stream: the device only
advances it while both interrupt endpoints have a pending URB, so the
IN and OUT URBs are always submitted as a pair, and both directions run
at one sample rate.  The driver runs one stream *session* for both
substreams:

* ``hw_params`` counts a substream as a user of the session;
* ``prepare`` starts the session if it is not running - the rate write,
  the session trigger pair, the IN/OUT URBs, then the arm - which is
  what the RME Windows driver sends at a stream start;
* trigger START/STOP only decides whether the URB handlers move that
  substream's audio.  The URBs keep running either way, carrying
  silence while nothing plays, so an xrun restart does not restart the
  session;
* ``hw_free`` drops the user, and the last one stops the session.

The device keeps its mixer registers between sessions, so a session
start writes no mixer state.  A session triggered within about 15 ms of
the previous one stopping comes up with the outputs silent, so a
session start waits until 50 ms have passed since the last stop.

Both directions share one clock, so while another application has the
other direction set up, the rate belongs to it: ``open()`` offers that
rate alone, and the sound server resamples, rather than the device
changing rate under a running stream - as with RME's own drivers, which
grey the sample rate out while a stream runs.  The application that
holds both directions may change the rate or the buffer size itself, as
a DAW does from its settings; the direction it left running then stops
with an xrun and is set up again.

The device needs URBs pending at all times, and a queue long enough to
ride out late interrupts, but audio that waits behind that queue is
latency.  So the session keeps small URBs in flight, two or four of the
device's IN packets each (16 or 32 frames at 48 kHz) and up to 5.3 ms in
all, and the ``ack`` callback copies what the application writes into the
URBs that are already in flight.  The hardware pointer moves when a URB
has been sent, so the queue is part of the ring and adds no latency to
it.  The buffers are coherent, and the controller reads a packet when it
sends it.  A frame that was not written in time is sent as silence, and
the pointer passes the application's: an underrun, as usual.

An application that lets the stream run free (a stop threshold at the
boundary, as dmix does on the hardware PCM it opens) does not say how far
it has written.  Its ring is read a whole queue ahead, and the pointer
moves at that moment, as with a DMA engine.  The ring can be mapped by
the application, which JACK requires; ``SNDRV_PCM_INFO_SYNC_APPLPTR``
makes it report its writes.

The IN and OUT URBs of the same number complete 0.13 ms apart.  A capture
stream takes its first frames from the IN URB after playback's first OUT
URB, whatever the moment of the START, so both pointers stand at the same
frame when a capture period ends.  Without that, linked streams would start
one or two URBs apart, and the application would carry the difference as
latency.

``runtime->delay`` reports the audio queued in the URBs plus the fixed
delay of the converters and of the device, per speed, so that an
application that uses ALSA directly can line up what it records.

The playback handler moves the pointer on by the whole URB, whatever the
application has written; an underrun is the PCM core's to detect and
report.

Capture exposes the device's twelve input words in the device's own
order, one channel per word: AN1-4, AS1/2, then ADAT3-8.  AS1/2 is the
first optical pair, so it carries ADAT 1/2 when the input receives ADAT
and S/PDIF when it receives S/PDIF.  At 96/192 kHz the frame has fewer
words and the channels past them read zero.

URB completions run in interrupt context; the work that needs to sleep
(stopping the session after repeated URB errors) runs from
``stream_work``.

Level meters
============

The unit measures its own levels, with or without a stream.  Two
read-only, volatile controls on the PCM interface give them,
``Level Meter Peak`` and ``Level Meter RMS``.  Each has 40 values, linear
magnitudes from 0 to 0x7fffff (0 dBFS):

======  ================================================================
Values  Level
======  ================================================================
0-3     analog inputs AN1-AN4
4-11    digital inputs AS1/2 and ADAT3-ADAT8
12-23   playback channels 1-12, before the mixer
24-25   the FX return
26-37   outputs AN1/2, PH3/4, AS1/2 and ADAT3-ADAT8, after their faders
38-39   the FX send bus
======  ================================================================

The inputs are metered at the unit's inputs, before or after their EQ as
``Meter Post FX Switch`` says.  A capture channel whose output loopback is
on records that output, which the input meters do not show.

At 88.2 and 96 kHz the unit has the first eight channels of each kind,
at 176.4 and 192 kHz the first six; the values of the others are zero.
The FX return is the last pair of the frame: playback channels 13/14 up to
48 kHz, 9/10 at 88.2 and 96 kHz, 7/8 at 176.4 and 192 kHz.  Up to 48 kHz
its values stay at zero while ``Host FX Switch`` is off.

RMS is the unit's running average over about 8192 samples: 170 ms at
48 kHz, 43 ms at 192 kHz.  It is the plain root mean square, so a sine
with its peaks at full scale reads -3 dBFS.

A read of a control transfers one block from bulk IN endpoint ``0x85``.
Reads less than 5 ms apart share a block, and nothing is transferred
while nobody reads.  The unit resets its peaks at each transfer, so the
driver keeps a peak for at least 50 ms: several programs can meter at once if
each reads that often, but none can tell two peaks within that time
apart.  After two seconds without a read the unit's peaks are too old
to show, and the first read gives no peaks; the next one does.

When a transfer fails the levels read zero, and the driver tries again
after 250 ms.

The driver does not claim interface 1, so a program can still read the
endpoint through ``usbfs``.  It then takes peaks away from the controls.

Mixer state across re-probes and resume
=======================================

A userspace program can claim the proprietary interface directly
through ``usbfs`` (``USBDEVFS_DISCONNECT_CLAIM``), as a libusb-based
mixer does.  That detaches the kernel driver and the ALSA card
disappears for the duration; when the program releases the interface,
the driver re-probes.  Sound servers such as PipeWire do not do this:
they use the ALSA card.  The cold init the probe runs clears the mixer
registers, and the driver does not carry its cached state across the
re-probe: alsactl restores the settings stored at the last shutdown
once the card is registered again, as for any other card.  A resume
that follows a device reset goes through ``reset_resume`` instead of a
re-probe, so a reset does not lose the state that way.

A system suspend does lose the registers.  On resume the driver re-runs
the cold init and replays the in-memory state (masters, crosspoints,
routing flags, EQ) through the same paths the controls use.  Since
almost nothing can be read back (see above), that in-memory state is
still the only record of what the hardware should hold.

The front-panel SELECT selection is the exception: it is not in the
0x17 readback, so the driver has to be told it once and cannot know
whether it changed meanwhile.  The driver tracks whether a unit has
been probed since the module was loaded.  After a boot it takes the
values alsactl restores; a re-probe of an already-seen unit ignores
them and leaves the pairs unknown, because SELECT may have been pressed
since the last store.  The "Front Panel Selection" controls let
software correct the selection (see below).

DSP EQ: more channels than slots
================================

Every input and output channel has a three-band EQ with a low cut, but
the unit runs them in a limited number of slots: 21 up to 48 kHz, 10 up
to 96 kHz and 5 above.  Each coefficient block names its slot and its
channel separately, and the host does the bookkeeping.  The driver gives
a channel the first free slot when its "EQ Enable" is switched on and
takes it back when it is switched off; a stereo pair takes two, or none.
Switching on more than there is room for fails with ``-ENOSPC``.

A rate change releases every channel and hands the slots out again in
channel order.  The release has to name each channel: the unit remembers
the slot a channel runs in, and would go on running whatever filter that
slot gets next.  The EQs that no longer fit keep their control on and are sent
when a slot frees up or the rate goes back down.

Front-panel emulation: the driver plays TotalMix's role
==========================================================

The front panel (IN/OUT/SET/MIX/SELECT/DIM buttons, the rotary
wheel) has no on-device intelligence of its own for turning a wheel
click into a mixer change - on Windows/Mac, RME's TotalMix
application polls the same 0x17 status register this driver polls,
decodes button/wheel deltas, and performs the resulting mixer writes
itself.  Standalone (no host software) mode exists on the hardware,
but the proprietary USB mode this driver targets always has a host
attached, so this driver has to do what TotalMix does: poll 0x17 on
a delayed work item (``panel_poll_ms`` module parameter, default
20 ms to match TotalMix's own ~50 Hz), decode the button flash and
signed wheel delta, and apply the resulting change (an output level
step, a preamp gain step, a monitoring level step, a phantom toggle)
to the same cached state the corresponding ALSA control's ``.put``
uses.  The OUT wheel is the exception in how it writes: the firmware
already moves an analog output on each click, with its own smoothing,
so while the wheel turns the driver writes only the digital (16-bit)
master and sets the analog (8-bit) one 150 ms after the wheel stops,
which avoids zipper noise.  A DIM press is only counted, for a mixer
application to act on.  The
front-panel ALSA
controls this driver exposes are the read side of this: a way for
userspace (WirePlumber, TuxMix) to observe what the physical panel is
doing, not a way to drive the hardware.

Some panel state - which channel SELECT currently has chosen, for
instance - is not part of the 0x17 readback at all and exists only on
the device's own internal state machine, which the driver cannot
read.  The unit keeps one such selection for each IN pair, across IN
switches and even across a power cycle; its LEDs stay dark until the
next SELECT press, which only shows the selection again, and later
presses step it.  The driver follows the presses and exposes the
selection of each pair as a "Front Panel Selection" control (index 0
is Ch 1/2), so that alsactl keeps it across boots like any other
mixer setting.  It cannot know what the unit holds before it has been
told once, so a pair starts out unknown, and SET and the wheel then do
nothing instead of acting on a channel that may not be the lit one;
setting the control to what the LEDs show for the pair tells it.  The
values alsactl restores right after a probe are the ones of its last
store: after a boot that is the newest record there is, but a re-probe
of a unit already seen may follow SELECT presses made since, so the
driver ignores them then and leaves the pairs unknown.  The stored
values can be wrong only if the selection was changed while the driver
was not running (the unit used on its own, or with another host).  The relevant code
comments (``babyface_panel_start()``, the ``panel_select_armed``
handling in ``bf_panel_tick()``) explain the details.
