# Install

Four ways to get `snd-usb-babyface-pro` running. The card then works like
any other ALSA / PipeWire device, and its mixer is the normal ALSA control
set: `amixer -c <n> controls`.

## Arch / CachyOS (AUR, DKMS)

```sh
paru -S snd-usb-babyface-pro-dkms
```

DKMS rebuilds the module on every kernel upgrade. To build the packaging
from this tree instead:

```sh
cd aur/snd-usb-babyface-pro-dkms && makepkg -si
```

## Any distribution with DKMS

`dkms.conf` ships in `tools/kernel/`:

```sh
sudo cp -r tools/kernel /usr/src/snd-usb-babyface-pro-0.2.13
sudo dkms add     -m snd-usb-babyface-pro -v 0.2.13
sudo dkms install -m snd-usb-babyface-pro -v 0.2.13
sudo modprobe snd-usb-babyface-pro
```

## NixOS

[babyface-pro-nix](https://codeberg.org/flosse/babyface-pro-nix) packages the
driver and TuxMix, with a NixOS module that builds the driver for the system's
kernel and sets up the PipeWire rules:

```nix
hardware.rme-babyface-pro = {
  enable = true;
  tuxmix.enable = true;
};
```

It is a community project, maintained outside this repository: report
packaging problems there, and driver bugs here.

## Reloading the module

`modprobe -r snd-usb-babyface-pro` fails with "Module is in use" while a sound
server has the card open. `tools/kernel/reload.sh` reloads it, and when it
cannot it lists the processes holding the card. `sh tools/kernel/reload.sh -a`
stops PipeWire and WirePlumber for the reload and starts them again.

## Manual build

For a one-off test without DKMS, see the build, load and hardware-check
walkthrough in [`LINUX-TEST.md`](../LINUX-TEST.md).

## Next

- Tune the latency: [Latency](latency.md).
- Control the mixer from a GUI:
  [TuxMix](https://github.com/ismail-bahloul/TuxMix).
