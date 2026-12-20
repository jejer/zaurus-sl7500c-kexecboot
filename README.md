# zaurus-sl7500c-kexecboot

A tiny first-stage chainloader for the Sharp Zaurus **SL-7500C**
(PXA255 "Corgi", 640x480, 64 MB RAM): a Linux **7.3.1** kernel with
an embedded initramfs whose `/init` is a single static musl C
program — text boot menu, `kexec_load` handoff, and a builtin
rescue shell. No GUI, no BusyBox. It replaces the old kexecboot
v0.6 in the NAND kernel partition.

Companion project (the main system it boots):
[zaurus-sl7500c-linux](https://github.com/jejer/zaurus-sl7500c-linux) — Linux 7.3.1 +
BusyBox rootfs for the same machine. The chainloader kernel is
built from that project's patched 7.3.1 tree with the trimmed
config in `config/defconfig`.

## Status

| Build | State |
|---|---|
| rescue-1m4 (body 972,320 B) | **Hardware-verified**: flashed to NAND, boots NAND root + SD entries, rescue shell works |
| rescue-1m5 (body 975,448 B, this source) | **Hardware-verified** (2026-12-20): flashed to NAND, SD detection overlaps the countdown instead of blocking ~5 s before the menu, NAND default boot works |

## Why it looks like this

- **The Sharp loader only loads ~960 KiB.** The NAND kernel
  partition is 1264 KiB and the updater happily writes that much,
  but the first-stage loader reads only the 960 KiB
  (983,040 B) normal-kernel window. A larger zImage is silently
  truncated and the machine stays black with no LED. Every build
  here keeps the zImage body **below 983,040 B** (zero-padded to
  996,480 B total) and `build.sh` enforces it.
- **No BusyBox.** At ~300 KB compressed it does not fit the
  budget alongside MTD/JFFS2/MMC/VFAT. The rescue shell is
  builtin (~90 KB musl init total).
- **`CONFIG_LCD_CORGI` must be in.** The Sharp loader does not
  leave the panel lit; without the corgi LCD driver and
  `corgi_lcd.init_lcdcon=1` on the cmdline the first stage is
  black. (Second-stage boots inherit a lit panel, which hid this
  for a long time.)
- **`CONFIG_JFFS2_FS_WRITEBUFFER` must be in**, or JFFS2 refuses
  to mount NAND at all ("Cannot operate on NAND flash unless
  jffs2 NAND support is compiled in").
- **`CONFIG_LD_DEAD_CODE_DATA_ELIMINATION` must stay off** — with
  it on, the kernel hangs before userspace on this board.
- **NAND is mounted read-only** (`MTD_BLOCK_RO`); the chainloader
  never writes NAND. Updates go through the Sharp maintenance
  updater (OK+Power).

## Boot behaviour

Menu entries, in order:

1. **Linux NAND (mtd2 root)** — default. Read-only JFFS2 mount of
   the `root` partition, loads `/boot/zImage` and optional
   `/boot/initramfs.cpio.gz`, appends
   `root=/dev/mtdblockN rootfstype=jffs2 ro`. If it fails, it
   returns to the menu and waits (no fallback).
2. **SD entries** from `boot/boot.cfg` on the FAT SD card
   (see `boot.cfg.example`). SD detection is asynchronous:
   the menu and countdown start immediately, entries appear
   when the card is found, without cancelling the countdown.
   `TIMEOUT` in boot.cfg may only shorten the remaining
   countdown (`TIMEOUT=0` disables it).
3. **Rescue shell** — builtin shell, `exit` returns to the menu.

Any key stops the countdown. Selecting an entry prints
`Loading <label>...` immediately. The handoff uses
`kexec_load` with a hand-built ATAGS block (CORE/MEM/INITRD2/
CMDLINE) placed at `kdest-0x7000`, where the running kernel's
`machine_kexec_prepare` points r2.

## Rescue shell

`help` lists everything: ls/cat/cp/mv/rm/mkdir/touch/ln/chmod,
mount/umount (`mount sd`, `mount nand` shortcuts), dmesg,
mtdinfo, dd, sha256sum, grep, head/tail, hexdump, df, free,
loadkmap, reboot/poweroff/halt (immediate). Quotes, `;`,
globs and `>`/`>>` redirection work; no pipes or variables.
The Corgi Fn keymap (`initramfs/etc/corgi.bmap`) is loaded on
entry, so Fn+7=`-` etc. work as printed.

## Layout

- `src/chainloader-init.c` — the whole userspace (menu, kexec
  handoff, rescue shell)
- `config/defconfig` — trimmed 7.3.1 config (XZ kernel,
  uncompressed embedded initramfs)
- `initramfs/etc/corgi.bmap` — binary console keymap
  (Fn = AltGr symbol layer)
- `build.sh` — compile init, build kernel, size-check, pad
- `boot.cfg.example` — SD boot menu format
- `docs/FLASHING.md` — NAND layout, backup, flashing, rollback

## Build

Needs: an ARM musl cross compiler (`arm-linux-musleabi-gcc`),
an ARM glibc cross compiler for the kernel
(`arm-linux-gnueabi-gcc`), and the patched linux-7.3.1 tree
from zaurus-sl7500c-linux.

```sh
KERNEL_SRC=/path/to/linux-7.3.1-patched ./build.sh
# produces out/zImage (padded, ready to flash) and prints sizes
```

## Flashing

**Read `docs/FLASHING.md` first.** Short version: back up NAND
with the D+M diagnostic menu (.DBK to CF card), then flash
`zImage` + Sharp `updater.sh` from a FAT16 CF/small SD card via
OK+Power maintenance update. SDXC cards do not work in the
Sharp maintenance system. `updater.sh` is Sharp/OE material and
is **not** included in this repo.

## Credits

jejer (initiator, hardware testing) and Muse (main developer).
Chainloader init and scripts: MIT (see `LICENSE`). The kernel
itself is GPL-2.0; patches live in zaurus-sl7500c-linux.
