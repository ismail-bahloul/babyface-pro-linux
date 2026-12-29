# Latency

## In short

- **Ask your sound server for a small period.** The driver follows it: the
  latency you get is set by the period (PipeWire's *quantum*, a DAW's
  *buffer size*), not by a module option.
- The module options only matter for periods **below 32 frames**. At 64, 128
  or 256 frames they change nothing, so leave them alone.
- A fresh install runs the TotalMix-parity **256 frames (about 5.3 ms at
  48 kHz)** when an application asks for that, and is stable everywhere.

## The words

At 48 kHz, 48 frames are 1 ms.

| word | what it is |
|---|---|
| **frame** | one sample for every channel of the card |
| **period** | how many frames the application handles at a time: PipeWire's quantum, a DAW's buffer size. This is the knob you turn |
| **URB** | one USB transfer, 16 or 32 frames at 48 kHz. The driver keeps several queued at all times, so that a late interrupt does not cut the sound |
| `urb_frames_min` | the **smallest period the card accepts**, in frames (default **32**): ask for less and the application is given this much, so lower it to go lower |
| `frames_per_urb` | the largest URB, in frames (default **256**). No reason to change it |
| `nurbs` | the most URBs queued per direction (default **8**). It is not a latency knob: what an application writes goes straight into the URBs already queued |

So with the defaults, any period from 32 frames (0.67 ms) up is available, and
the options below are only needed to go lower. While another application
already holds the card, it accepts no period shorter than 128 frames, or than
that application's if it is smaller.

## Getting a lower latency

**1. Ask for a smaller period.** For example, with PipeWire:

```sh
# 64 frames for every application, until you put it back:
pw-metadata -n settings 0 clock.force-quantum 64
pw-metadata -n settings 0 clock.force-quantum 0
# or for one application:
PIPEWIRE_LATENCY=64/48000 your-application
```

In a DAW, set its buffer size. In TuxMix, *Device settings* has a *Buffer
size* menu that does the same. Note that a WirePlumber rule pinning
`api.alsa.period-size` keeps the card at that size whatever you ask. The rule
shipped with the driver does not pin it, but older copies of it did: see
[PipeWire settings](install.md#pipewire-settings).

**2. Only to go below 32 frames,** use the module options. Put them in
`/etc/modprobe.d/` (the file under `/usr/lib/modprobe.d/` is a commented
template that a package update may replace):

```
options snd-usb-babyface-pro urb_frames_min=8 nurbs=16
```

**3. Reload the module, and check that it took.** A sound server holds the
card, so `modprobe -r` fails with "in use" until it lets go. Stop it first, or
simply reboot or replug the card:

```sh
systemctl --user stop pipewire.socket pipewire.service wireplumber.service
sudo modprobe -r snd-usb-babyface-pro && sudo modprobe snd-usb-babyface-pro
systemctl --user start pipewire.socket pipewire.service wireplumber.service

cat /sys/module/snd_usb_babyface_pro/parameters/urb_frames_min
cat /sys/module/snd_usb_babyface_pro/parameters/nurbs
```

(Adjust the unit names if your system also runs `pipewire-pulse`.) The
`/sys` files show what the module is really running with.

## What was measured

Stability at small periods, at 48 kHz, full duplex, mmap, 12 playback
channels, a buffer of 2 periods, real-time priority, 10 minutes per row
(2026-10-21, see `KERNEL-DRIVER.md`):

| period | per period | module options | result |
|---|---|---|---|
| 256 | 5.3 ms | defaults | 100 % stable |
| 32 | 0.67 ms | defaults | clean, with rare system xruns that recovered |
| 24 | 0.50 ms | `urb_frames_min=8 nurbs=16` | 0 xruns |
| 16 | 0.33 ms | `urb_frames_min=8 nurbs=16` | 1 capture xrun |
| 8 | 0.17 ms | `urb_frames_min=8 nurbs=16` | loses capture buffers: avoid |

The few xruns at 16 to 32 frames do not grow as the period shrinks: they are
system latency events (CPU frequency, interrupts), so at these sizes tuning
the system matters more than the driver.

These rows measure stability, not latency, and they date from before the
driver 0.2.17, which queues more URBs at these sizes. The round-trip figures in
`KERNEL-DRIVER.md` come from the earlier fixed-size URBs (2026-08-24), where
the latency did not follow the period; they no longer describe the driver.

### Round trip through PipeWire

Measured on 2026-12-28 on a Babyface Pro FS at 48 kHz, with a JACK-API client
under `pw-jack`: an impulse on a playback channel, found on the digital
loopback of its output. The client also kept the processor busy for 40 % of
each period, with no xrun. The two converters add 17 frames that a digital
path does not have: "in all" counts them, to compare with a tool such as Cable
on a cabled output.

| quantum | 0.2.16 | now | in all, now | class-compliant mode |
|---|---|---|---|---|
| 32 | 202 | **90** | 107 frames, 2.2 ms | 122 frames |
| 64 | 298 | **154** | 171 frames, 3.6 ms | 154 frames |
| 128 | 490 | **266** | 283 frames, 5.9 ms | 282 frames |
| 256 | 938 | **522** | 539 frames, 11.2 ms | 538 frames |
| 512 | 2090 | **1034** | 1051 frames, 21.9 ms | not measured |

The last column is what a user measured on their own card, converters
included. The round trip is **2 periods + 10 frames** from a period of 128 up,
and **2 periods + 26 frames** below, the same at every start.

There is a price: 32 frames wait in the unit's own output buffer, so to be as
short as the class-compliant mode the driver asks for the audio that much
earlier. Of each period, an application has about 100 frames out of 128, or
230 out of 256, to compute in. At 64 the driver leaves 54 frames out of 64
rather than match the last 17 frames: with 38, a client that used half of each
period had dropouts.

### Round trip without a sound server

Same day, same card, `looplat`: a buffer of 2 periods, one period read and one
written in lockstep. The round trip is **1 period + 26 frames** for a period
under 128 frames, and **1 period + 10 frames** from 128 up (90, 138 and 266
frames at 64, 128 and 256). The delay the driver reports to applications is
14 frames longer, because it counts the converters, which this digital path
does not have.

## Measuring your own

Be careful what your tool reports. The total round trip (output to input) is
one number. Many tools instead report the **offset left to compensate** once
the sound server has subtracted the delay it knows about. The driver reports
its own delay to ALSA (a fixed delay inside the card, for the most part), so a
sound server already compensates for it, and the residual is smaller than the
total. Compare like with like: total against total, residual against residual,
at the same period and rate.

`sh tools/kernel/delay-sweep.sh` prints the table above for your own card
(stop nothing, but keep the card free of other streams, and turn the monitors
down: it plays a click on playback channels 1/2).

If you compare with the class-compliant mode, which uses the generic USB audio
driver, and find a large difference, please open an issue with the period, the
rate, the tool, and whether it reports a total or a residual.

## Known issues

**Dropouts or silence after changing the quantum under a running DAW (#118).**
A program that then takes longer than one period to compute makes PipeWire
restart the card's stream again and again: `pw-top` counts many errors on the
input node, and the stream says `RUNNING` with an `hw_ptr` that stays close to
zero. The card recovers as soon as the program is on time again. It is not
specific to this driver: a laptop's own sound chip does the same with the same
buffer (3 periods of 64 frames). Change the buffer size in the DAW, or restart
its audio engine after changing the quantum. Bitwig 6.1 is such a program: after
a change from 128 to 64 it goes on with blocks of 128, and the sound is
distorted. It also locks the quantum (`node.lock-quantum`), so putting the old
value back has no effect while it runs: quit it first. If the graph then stays
at 64, force 128 and release it (0).

**One open issue, seen once.** With an early version, which used 32-frame URBs,
the unit stopped exchanging audio altogether (it still answered control
requests) and only came back after being unplugged: a module reload, a USB
re-enumeration and a host reboot did not help. Once, a single 192 kHz session
came up silent and the next one was fine. Neither has been reproduced since.
If the card goes silent, unplug and replug it, and please report it.

**Below 32 frames, capture is the weak side**: 16 frames lost one capture
buffer in ten minutes and 8 frames loses them regularly, while playback holds.
Use these for monitoring, not for recording.
