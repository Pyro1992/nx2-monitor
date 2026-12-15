# NX2 Monitor

**Experimental** system monitor overlay for the **Nintendo Switch 2**, running under
[kaiHEN](https://github.com/ouncebrew/kaihen) with the Switch 2 build of
[Ultrahand](https://github.com/ppkantorski/Ultrahand-Overlay) (branch `nx2-develop`).

> **Experimental:** there is no official Ultrahand release for Switch 2 yet. You need a
> self-built Ultrahand / nx-ovlloader from the `nx2-develop` branches, and this overlay is
> built against the same branch. Things can change or break with every kaiHEN or
> Ultrahand update. Use at your own risk.

Made by Pyro1992 together with Claude (Anthropic).

## Features

**Full view**, two pages (D-pad left / right):

- **Monitor:** running game (name and version from its control data, title ID, build ID);
  CPU / GPU / RAM clocks, SoC and PCB temperature, battery temperature, fan speed and
  battery charge, each with a bar and the peak since the game started; TV or handheld.
- **Details:** play time (this session, total, number of launches); battery voltage,
  health and charger (V / A / W); Wi-Fi name and strength or LAN, IP address, FTP address
  (ftpsrv, sys-ftpd or sphaira's server); firmware, kaiHEN and overlay version.

**Mini mode** (**Y**), stays on screen while you play, input goes to the game.
**X** picks where it goes:

- **oben / unten:** a small panel at the top or bottom.
- **Leiste oben:** one line across the top edge of the screen (like Status Monitor's
  micro mode): time, play time, CPU / GPU / RAM, temperatures, fan, battery, TV/handheld.
  For this the overlay restarts itself with a 1280x30 frame.

The Ultrahand open combo goes back from the mini mode to the full view. Settings are kept
in `sdmc:/config/nx2-monitor/config.ini`. The UI is in German.

### What it can't show (yet)

- **FPS and game resolution:** need code inside the game (like SaltyNX on Switch 1). The
  `fpsmod/` folder holds an attempt at that. It is **research only, not built and not
  needed**: some stages of it hang the console.
- **CPU / GPU load in %:** nx-ovlloader runs the overlay on a single core, so the usual
  per-core idle sampling does not work.
- **RAM usage:** `svcGetSystemInfo` is not allowed in nx-ovlloader's process under kaiHEN
  (calling it ends the loader with every overlay).
- **Power draw:** the Switch 1 fuel gauge (MAX17050 over i2c) does not answer on Switch 2.

Every value is read best effort: what a service does not give shows `-`.

## Install

1. kaiHEN with Ultrahand for Switch 2 (nx-ovlloader as a kaiHEN plugin, `ovlmenu.ovl`)
   working on your console.
2. Copy `nx2-monitor.ovl` to `sdmc:/switch/.overlays/`.
3. Open Ultrahand with its combo and start **NX2 Monitor**.

The overlay writes a short log to `sdmc:/kaihen/nx2-monitor.log` (services it opened),
nothing while it runs.

## Build

You need:

- [devkitPro](https://devkitpro.org/wiki/Getting_Started) with devkitA64 and libnx;
- the Switch 2 devkit [ounce-devkit](https://github.com/ouncebrew/ounce-devkit)
  (`libounce`, from the `[ounce]` pacman repository; its `install.sh` sets that up).

```sh
git clone --recursive https://github.com/Pyro1992/nx2-monitor.git
cd nx2-monitor
export DEVKITPRO=/opt/devkitpro
make ounce          # Switch 2 build -> nx2-monitor.ovl
```

`lib/libultrahand` is a submodule on
[ppkantorski/libultrahand](https://github.com/ppkantorski/libultrahand) `nx2-develop`, at
the commit this overlay was tested with. Newer commits of that branch may need changes here.

The overlay runs in nx-ovlloader's process, which kaiHEN starts with a restricted syscall
list (0x01-0x29, 0x34-0x35, 0x40-0x45, 0x51-0x52). If you change the code, check the
build for other syscalls:

```sh
$DEVKITPRO/devkitA64/bin/aarch64-none-elf-objdump -d nx2-monitor.elf | grep -oE 'svc\s+#0x[0-9a-f]+' | sort -u
```

(`svcUnknown80` from libnx shows up but is never called.)

## License

GPL-2.0, as libultrahand (see [LICENSE](LICENSE)). libultrahand's `libultra` is under
CC-BY-4.0 (see its own `SUB_LICENSE`).
