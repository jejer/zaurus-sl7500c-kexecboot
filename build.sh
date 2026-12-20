#!/bin/sh
# Build the SL-7500C chainloader zImage.
#
# Needs:
#   KERNEL_SRC   patched linux-7.3.1 tree (see zaurus-sl7500c-linux)
#   MUSL_CC      arm musl cross gcc   (default arm-linux-musleabi-gcc)
#   CROSS_COMPILE kernel cross prefix (default arm-linux-gnueabi-)
set -eu
cd "$(dirname "$0")"
KERNEL_SRC=${KERNEL_SRC:?set KERNEL_SRC to the patched linux-7.3.1 tree}
MUSL_CC=${MUSL_CC:-arm-linux-musleabi-gcc}
CROSS_COMPILE=${CROSS_COMPILE:-arm-linux-gnueabi-}
VARIANT=${VARIANT:-chain-rescue-1m5 sd-async}
LIMIT=983040        # 960 KiB: Sharp loader first-stage read window
PAD_TOTAL=996480    # padded size of the hardware-verified builds

rm -rf out/rootfs
mkdir -p out/rootfs/etc out/rootfs/dev out/rootfs/proc out/rootfs/sys \
         out/rootfs/mnt out/rootfs/nand2 out/rootfs/root out/rootfs/tmp \
         out/rootfs/bin
cp initramfs/etc/corgi.bmap out/rootfs/etc/corgi.bmap

"$MUSL_CC" -Os -mthumb -mthumb-interwork -march=armv5te -static \
    -fno-pie -no-pie -ffunction-sections -fdata-sections \
    -Wl,--gc-sections -fno-unwind-tables \
    -fno-asynchronous-unwind-tables \
    -DVARIANT="\"$VARIANT\"" \
    -o out/rootfs/init src/chainloader-init.c
"${MUSL_CC%gcc}strip" out/rootfs/init
chmod +x out/rootfs/init
ls -l out/rootfs/init

# Point the embedded initramfs at our rootfs, whatever the
# defconfig placeholder says.
sed "s|^CONFIG_INITRAMFS_SOURCE=.*|CONFIG_INITRAMFS_SOURCE=\"$PWD/out/rootfs\"|" \
    config/defconfig > out/defconfig
make -C "$KERNEL_SRC" O="$PWD/out/kernel" ARCH=arm \
     CROSS_COMPILE="$CROSS_COMPILE" defconfig \
     KCONFIG_ALLCONFIG="$PWD/out/defconfig" >/dev/null
make -C "$KERNEL_SRC" O="$PWD/out/kernel" ARCH=arm \
     CROSS_COMPILE="$CROSS_COMPILE" -j"$(nproc)" zImage

python3 - "$LIMIT" "$PAD_TOTAL" <<'PY'
import hashlib, pathlib, struct, sys
limit, pad_total = int(sys.argv[1]), int(sys.argv[2])
src = pathlib.Path("out/kernel/arch/arm/boot/zImage").read_bytes()
magic, = struct.unpack_from("<I", src, 0x24)
assert magic == 0x016f2818, hex(magic)
n = len(src)
print(f"body={n} limit={limit} spare={limit-n}")
assert n < limit, "zImage body exceeds the 960 KiB loader window; trim the config"
padded = src + b"\0" * (pad_total - n)
pathlib.Path("out/zImage").write_bytes(padded)
print(f"out/zImage total={len(padded)} sha256={hashlib.sha256(padded).hexdigest()}")
PY
