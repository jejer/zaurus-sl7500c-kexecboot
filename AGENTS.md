# AGENTS.md — zaurus-sl7500c-kexecboot

Guidance for AI agents working on this repo.

## Project

First-stage chainloader for Sharp Zaurus SL-7500C: trimmed
Linux 7.3.1 + embedded initramfs with a single static musl
`/init` (text menu, kexec_load handoff, builtin rescue shell).
Replaces kexecboot v0.6 in the NAND kernel partition. The main
system it boots is zaurus-sl7500c-linux. Credits: jejer
(initiator, hardware testing), Muse (main developer).

## Hard constraints (all hardware-verified, do not regress)

- **zImage body < 983,040 B (960 KiB).** The Sharp loader reads
  only that window; larger images are truncated and boot black
  with no LED. The 1264 KiB partition/updater limit is a trap.
  `build.sh` enforces the body limit; keep builds padded to
  996,480 B total.
- `CONFIG_LCD_CORGI=y` + `corgi_lcd.init_lcdcon=1`: the loader
  does not leave the panel lit. Without it, first stage is black.
- `CONFIG_JFFS2_FS_WRITEBUFFER=y`: without it JFFS2 refuses to
  mount NAND.
- `CONFIG_LD_DEAD_CODE_DATA_ELIMINATION` OFF: hangs before
  userspace on this board.
- NAND read-only in the chainloader (`MTD_BLOCK_RO`, ro mount).
  Never add NAND write tools to the rescue shell; never write
  NAND from Linux. Flashing is OK+Power maintenance only, after
  a D+M .DBK backup (docs/FLASHING.md).
- No BusyBox: it does not fit the size budget. Rescue shell
  stays builtin in `src/chainloader-init.c`.
- ATAGS must sit at `kdest-0x7000` (r2 from
  machine_kexec_prepare), segments page-aligned, kernel target
  in the verified layout. Do not move initrd to the top of RAM.
- SD detection is asynchronous and must not block the menu or
  cancel the NAND countdown. boot.cfg TIMEOUT may only shorten
  the countdown.
- NAND entry is default with no fallback: failure returns to
  the menu and waits.

## Status honesty

rescue-1m4 is hardware-verified. rescue-1m5 (async SD, current
source) is staged but not yet flashed; say so until it is.
Unverified builds must be labelled unverified, with body size
and sha256 to tell builds apart.

## Do not

- Do not commit `updater.sh` (Sharp/OE material), firmware
  binaries, SSH keys, real ESSIDs, LAN IPs, or absolute home
  paths. `config/defconfig` carries a placeholder
  INITRAMFS_SOURCE; build.sh rewrites it.
- Do not commit built zImages; .gitignore covers `out/`.
- Do not suggest dd for SD/CF cards; install is file copying.
- Test flash packages are kernel-only (`zImage` + `updater.sh`,
  no `initrd.bin`) unless the root partition is the target.
