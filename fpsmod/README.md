# fpsmod (research, not used)

An attempt at counting a game's frames from inside the game, as a replacement for kaiHEN's
`attach` module (`sdmc:/kaihen/bin/attach/subsdk`). It wraps the game's NVN bootstrap /
present functions through their import slots.

**Do not install it.** Redirecting the bootstrap import slots (stage 2 and later) hung
the whole console in Zelda: Ocarina of Time. NX2 Monitor does not use it; the overlay shows
no FPS.

Build stages for debugging: `make STAGE=n OUT=build-sn` (1 = attach and find modules only,
2 = bootstrap wrapper, 3 = GetProcAddress wrapper, 4 = full). Based on kaiHEN's attach.c
(GPL-2.0, ouncebrew).
