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
sudo cp -r tools/kernel /usr/src/snd-usb-babyface-pro-0.2.19
sudo dkms add     -m snd-usb-babyface-pro -v 0.2.19
sudo dkms install -m snd-usb-babyface-pro -v 0.2.19
sudo modprobe snd-usb-babyface-pro
```

Then install the [PipeWire settings](#pipewire-settings), which DKMS does not
copy.

## PipeWire settings

`tools/wireplumber/51-rme-babyface-pro.conf` is a WirePlumber (0.5 or later)
rule that names the ports after the card's channels, sets a 256-frame default
latency and lists the sample rates the card runs. The AUR package installs it.
Otherwise, copy it:

```sh
sudo install -Dm644 tools/wireplumber/51-rme-babyface-pro.conf \
    /usr/share/wireplumber/wireplumber.conf.d/51-rme-babyface-pro.conf
systemctl --user restart wireplumber
```

The port names need the card's *Pro Audio* profile, which exposes every
channel:

| ports | playback | capture |
|---|---|---|
| 1-4 | `AN1` `AN2` `PH3` `PH4` | `AN1` `AN2` `AN3` `AN4` |
| 5-6 | `AS1` `AS2` | `AS1` `AS2` |
| 7-12 | `ADAT3` to `ADAT8` | `ADAT3` to `ADAT8` |
| 13-14 | `FX_L` `FX_R`: FX return, with `Host FX Switch` on | `FX_L` `FX_R`: FX send, with `Host FX Switch` on |

The names are the card's playback channels: what reaches each output is set
in the mixer.

Your own rules go in `~/.config/wireplumber/wireplumber.conf.d/`. If you have
an older copy there, usually `51-rme.conf`, it wins over this one: remove it.

### WirePlumber 0.4

WirePlumber 0.4 (Linux Mint 22, for example) does not read that file: its rules
are in Lua. This one selects the *Pro Audio* profile, and nothing else: the
ports keep their generic names. Save it as
`~/.config/wireplumber/main.lua.d/51-babyface-pro-audio.lua`:

```lua
table.insert(alsa_monitor.rules, {
  matches = {
    {
      { "device.name", "matches", "alsa_card.usb-RME_Babyface*" },
    },
  },
  apply_properties = {
    ["device.profile"] = "pro-audio",
  },
})
```

Then run `systemctl --user restart wireplumber`. A profile picked by hand wins
over the rule: if it does not apply, delete the card's line in
`~/.local/state/wireplumber/default-profile`.

QutritLogic uses it with WirePlumber 0.4.17 on Linux Mint 22.3 (#118).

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
