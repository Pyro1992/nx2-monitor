# NX2 Monitor

**Experimental** system monitor overlay for the **Nintendo Switch 2**, running under
[kaiHEN](https://github.com/ouncebrew/kaihen) with the Switch 2 build of
[Ultrahand](https://github.com/ppkantorski/Ultrahand-Overlay) (branch `nx2-develop`).

> **Experimental:** there is no official Ultrahand release for Switch 2 yet. You need a
> self-built Ultrahand / nx-ovlloader from the `nx2-develop` branches, and this overlay is
> built against the same branch. Things can change or break with every kaiHEN or
> Ultrahand update. Use at your own risk.

Made by Pyro1992 together with Claude (Anthropic).

![The four pages: Monitor, Details, Sky-OC, Anzeige](docs/pages.png)

![The bar (Leiste oben)](docs/bar.png)

> **Not everything here is in a release yet.**
> - **FPS and the game's core load** need kaiHEN's attach module with frame counting
>   (`subsdk_fps`). It is public in [ppkantorski/kaihen](https://github.com/ppkantorski/kaihen)
>   `main-sean-attach_fps` (see [FPS](#fps-and-game-core-load-kaihens-attach-module)), but
>   not in a kaiHEN release yet.
> - **The Sky-OC page and every value marked `(Sky OC)`** (CPU / GPU load, power draw, skin /
>   CPU / GPU / RAM temperature, voltages, display Hz) need Sky OC's `sky-clk` kaiHEN plugin
>   for Switch 2, which is **not released yet** either.
>
> Without them the overlay works; those values simply stay empty.

> **Update to 0.8.0 if you use 0.7.x:** 0.7.0 and 0.7.1 keep a handle to the game's
> process while the overlay is hidden. Closing that game and starting it again (or
> starting hbmenu) then freezes the console. 0.8.0 releases it when the overlay hides.

## Features

**Full view**, four pages (D-pad left / right):

- **Monitor:** running game (name and version from its control data, frame rate and frame
  time, load of each of the game's CPU cores as `34 - 27 - 24 - 20 - 8 - 9 %`, title ID,
  build ID);
  CPU / GPU / RAM clocks, SoC and PCB temperature, battery temperature, fan speed and
  battery charge, each with a bar and the peak since the game started; TV or handheld.
- **Details:** play time (this session, total, number of launches); battery voltage,
  health and charger (V / A / W); Wi-Fi name and strength or LAN, IP address, FTP address
  (ftpsrv, sys-ftpd or sphaira's server); firmware, kaiHEN and overlay version.
- **Sky-OC:** the values of [Sky OC](https://github.com/Horizon-OC/Sky-OC)'s `sky-clk`
  plugin (its Switch 2 / kaiHEN build is not released yet), if it is installed: real clocks and voltages of CPU / GPU / RAM, CPU and GPU load,
  SoC / PCB / skin / CPU / GPU / RAM temperature, power draw (now and average), battery,
  SoC voltage, display refresh rate.
- **Anzeige:** pick what the mini panel and the bar show (21 values; up / down picks a
  value, left / right the column, **A** turns it on or off). Values marked `(Sky OC)` need
  Sky OC.

**Mini mode** (**Y**), stays on screen while you play, input goes to the game.
**X** picks where it goes:

- **oben / unten:** a small panel at the top or bottom.
- **Leiste oben:** one line across the top edge of the screen (like Status Monitor's
  micro mode). For this the overlay restarts itself with a 1280x30 frame; a long selection
  gets a smaller font so it still fits.

Both show what the page **Anzeige** picks.

The Ultrahand open combo goes back from the mini mode to the full view. Settings are kept
in `sdmc:/config/nx2-monitor/config.ini`. The UI is in German.

### FPS and game core load (kaiHEN's attach module)

The frame rate and the load of the game's CPU cores are counted **inside the game** by
kaiHEN's attach module in its frame-counting build (`subsdk_fps`, by ppkantorski). The
overlay only reads its two blocks in the game's memory (`HKCPULD1` for the cores,
`HKFPS001` for the frames) through RO's `ro:dmnt`. Colours follow the game's target: 30 in
a 30 fps game is green, drops turn yellow or red.

Builds of [ppkantorski/kaihen](https://github.com/ppkantorski/kaihen) `main-sean-attach_fps`
(tested: e4975e1) ship it as `sdmc:/kaihen/bin/attach/subsdk` and turn it on by default.
With an older kaiHEN the overlay works as before and the FPS row says
`subsdk_fps fehlt (attach = 1?)`.

1. `sdmc:/kaihen/bin/attach/subsdk` = the frame-counting module (in other builds:
   `subsdk_fps` renamed).
2. If your kaiHEN has it off, `sdmc:/kaihen/config/kaihen.ini`:
   ```ini
   [modules]
   attach = 1
   ```
   A game that crashes with the attach module can be left out with its own section,
   for example `[game.0400f2c0115b6000]` + `attach = 0` (Zelda: Tears of the Kingdom).
3. Restart kaiHEN (the ini is read at its start), then start the game.

The `fpsmod/` folder is an older attempt at counting frames from the overlay side. It is
**research only, not built and not needed**: some stages of it hang the console.

### What it can't show (yet)

- **Game resolution:** needs code inside the game.
- **CPU / GPU load in %** (without Sky OC): nx-ovlloader runs the overlay on a single
  core, so the usual per-core idle sampling does not work.
- **RAM usage:** `svcGetSystemInfo` is not allowed in nx-ovlloader's process under kaiHEN
  (calling it ends the loader with every overlay).
- **Power draw** (without Sky OC): the Switch 1 fuel gauge (MAX17050 over i2c) does not
  answer on Switch 2.

Every value is read best effort: what a service does not give shows `-`.

## What you need

- A Switch 2 running **kaiHEN**, for example a build of
  [ppkantorski/kaihen](https://github.com/ppkantorski/kaihen) `main-sean-attach_fps`
  (tested with e4975e1; it brings the attach module for FPS and core load).
- **Ultrahand for Switch 2**: [nx-ovlloader](https://github.com/ppkantorski/nx-ovlloader)
  and [Ultrahand](https://github.com/ppkantorski/Ultrahand-Overlay) from their `nx2-develop`
  branches, nx-ovlloader installed as a kaiHEN plugin.
- Optional: Sky OC's `sky-clk` plugin for the Sky-OC values (not released for Switch 2 yet).

## Install

1. kaiHEN with Ultrahand for Switch 2 (nx-ovlloader as a kaiHEN plugin, `ovlmenu.ovl`)
   working on your console.
2. Copy `nx2-monitor.ovl` to `sdmc:/switch/.overlays/`.
3. Open Ultrahand with its combo and start **NX2 Monitor**.

The overlay writes a short log to `sdmc:/kaihen/nx2-monitor.log` (services it opened),
nothing while it runs.

## Build

> The overlay itself builds with public parts only (the `kaihen.h` calls it uses are in the
> released libkaihen package). Ultrahand for Switch 2 (`nx2-develop`) has no release yet,
> and the FPS module above is not public.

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

## Debug screenshot

The system's screenshot leaves the overlay out on Switch 2 (Ultrahand takes it off the screen
for the capture, which fails with it on). Press **R3** (right stick) while the overlay is open,
in any mode, to save its own picture as a BMP in `sdmc:/config/nx2-monitor/shots/`. The
pictures above are made this way.

## Credits

- **[ppkantorski](https://github.com/ppkantorski):** Ultrahand, libultrahand and
  nx-ovlloader for Switch 2, kaiHEN's attach module with frame counting and core load
  (`subsdk_fps`, the `HKFPS001` / `HKCPULD1` blocks this overlay reads), and a lot of help
  along the way.
- **The kaiHEN developers** ([ouncebrew/kaihen](https://github.com/ouncebrew/kaihen):
  kurumuz, ppkantorski, Eren Doğan, souldbminerr, Malev0, Hinoaaaaaf212, Azkali Manad and
  everyone else): kaiHEN, RO's `ro:dmnt` and libkaihen.
- **The [Sky OC](https://github.com/Horizon-OC/Sky-OC) team:** sky-clk and its plugin
  protocol.
- **[WerWolv](https://github.com/WerWolv):** libtesla, the base of libultrahand.
- **[masagrator](https://github.com/masagrator):** Status Monitor, the model for the
  "Leiste oben" bar.

## License

GPL-2.0, as libultrahand (see [LICENSE](LICENSE)). libultrahand's `libultra` is under
CC-BY-4.0 (see its own `SUB_LICENSE`).
