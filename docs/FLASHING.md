# Flashing the chainloader to NAND

The chainloader lives in the NAND kernel partition and is written
only by the Sharp maintenance updater. **Never write NAND from
Linux.** The chainloader itself mounts NAND read-only.

## NAND layout (SL-7500C)

| Region | Contents | Policy |
|---|---|---|
| mtd0 / Boot PROM | Sharp loader + param (factory LCD calibration) | never write |
| mtd1 `smf` 7 MiB | Sharp maintenance/diagnostic firmware, .DBK backup/restore | never write |
| kernel partition | this chainloader; updater allows 1264 KiB, loader reads only 960 KiB | maintenance updater only |
| mtd2 `root` 25 MiB | JFFS2 with `/boot/zImage` + `/boot/initramfs.cpio.gz` (main system) | maintenance updater only |
| mtd3 `home` 32 MiB | persistent user config (wifi.conf, host keys, apps) | writable from the main system |

## 1. Back up first (.DBK)

No backup, no flash. D+M diagnostic menu:

1. Insert a CF card, remove AC, open the battery cover, remove
   the battery, wait 5 s.
2. **Hold D+M first**, keep holding while you refit the battery,
   close/lock the cover and reconnect AC. The diagnostic menu
   appears (do not press Power). Holding D+M after the battery
   is back is too late.
3. Page 3 (Up twice), Enter = NAND Flash Back Up. Writes a
   ~69 MB `SYST7500.DBK` to the CF card.

Keep the .DBK safe; it is the rollback path (same menu,
restore).

## 2. Prepare the flash card

- **FAT16 CF card or small SD only.** The Sharp maintenance
  system (2.4-era kernel) does not support SDXC; a 64 GB card
  hangs at "Please wait" and flashes nothing.
- Card root contains **only** what you intend to flash:
  - chainloader only: `zImage` + `updater.sh`
  - main system only: `initrd.bin` + `updater.sh`
    (`initrd.bin` = 16-byte header + root JFFS2 image; the
    updater strips the header and writes the rest to `root`)
  - both: all three files
- Delete stale files from previous flashes — a leftover
  `zImage` will be reflashed, a leftover `initrd.bin` rewrites
  the root partition.
- Insert **one** card only (remove the WiFi CF and the daily SD).
- `updater.sh` is Sharp/OE material, not included in this repo;
  use the Universal Zaurus Updater r20 script for c7x0.

## 3. Flash

Battery in, AC connected. Hold **OK + Power** to enter the
maintenance update, confirm, and wait for "Finish!
Rebooting". Do not touch the machine while it writes.

## 4. Verify

Power on: the chainloader menu appears immediately (NAND
default + Rescue shell, SD entries when a card is detected).
Let the countdown boot NAND, or press any key to stop it and
pick an entry. Black screen with no LED means the zImage body
exceeded the 960 KiB loader window — see README.

## Rollback

Reflash the previous chainloader `zImage` the same way, or
restore the .DBK from the D+M menu. There is no hardware reset
button; a hung machine is recovered by removing AC and battery
for ~5 s.
