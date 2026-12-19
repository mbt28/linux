# Building

All builds are out of tree (`O=`), so one checkout serves every board.

## Host tools

On Debian or Ubuntu:

```sh
sudo apt install build-essential bc bison flex libssl-dev libelf-dev \
    device-tree-compiler python3 cpio kmod
```

If the host has no bison and flex, a Buildroot host directory has them.
bison then needs its data directory and m4 named explicitly:

```sh
export PATH=<buildroot output>/host/bin:$PATH
export BISON_PKGDATADIR=<buildroot output>/host/share/bison
export M4=<buildroot output>/host/bin/m4
```

## Toolchains

| Board | ARCH | Toolchain prefix (any of these) |
|---|---|---|
| F1C200s (ARMv5TE, soft-float) | `arm` | `arm-linux-gnueabi-`, Buildroot `arm-buildroot-linux-gnueabi-` |
| T113 (ARMv7, hard-float) | `arm` | `arm-linux-gnueabihf-`, Buildroot `arm-buildroot-linux-gnueabihf-` |
| F133-B (RV64GC) | `riscv` | `riscv64-linux-gnu-`, Buildroot `riscv64-buildroot-linux-gnu-` |

## Configuration

Each board starts from a mainline defconfig. The product options come
from fragments kept with the OS image build (the LEHU-OS repo; until it
takes over, mbt28/f1c200s-linux):

| Board | Branch | Defconfig | Fragments (OS repo) | Device tree |
|---|---|---|---|---|
| F1C200s | `f1c200s` | `sunxi_defconfig` | `board/lctech/pi-f1c200s/linux.fragment`, `linux-sdcard.fragment` | in tree: `allwinner/suniv-f1c200s-lctech-pi-lehu` |
| F133-B | `f133b` | `defconfig` | `board/f133b/linux.fragment` | OS repo: `board/f133b/dts/sun20i-f133b-headunit.dts` |
| DLT113IS | not yet | `sunxi_defconfig` | `board/alientek/dlt113is/linux.fragment` | OS repo: `board/alientek/dlt113is/dts/*.dts` |

The F1C200s fragments were written for 6.18. On 7.4, check each option
after `olddefconfig`: options for drivers that came from product patches
on 6.18 have other names in the upstream series (the TV decoder is
`VIDEO_SUNIV_TVD`, not `VIDEO_SUN4I_TVD`).

```sh
make O=$B ARCH=$A CROSS_COMPILE=$X <defconfig>
scripts/kconfig/merge_config.sh -m -O $B $B/.config <fragment> [<fragment> ...]
make O=$B ARCH=$A CROSS_COMPILE=$X olddefconfig
```

After `olddefconfig`, check that every option in the fragments made it
into `$B/.config`. Kconfig silently drops an option whose dependencies
are not met, and options are renamed between kernel versions.

## Lctech Pi F1C200s (`f1c200s`)

```sh
B=../build-f1c A=arm X=arm-linux-gnueabi-
make O=$B ARCH=$A CROSS_COMPILE=$X -j4 zImage dtbs modules
# $B/arch/arm/boot/zImage
# $B/arch/arm/boot/dts/allwinner/suniv-f1c200s-lctech-pi-lehu.dtb
```

`suniv-f1c200s-lctech-pi-lehu.dts` is the head unit: the upstream board
file plus the panel, touch, the ESP32 radios, USB host, the camera input
and the CPU speeds. The plain `suniv-f1c200s-lctech-pi.dtb` is the bare
board, as upstream has it.

- **Image size:** the boot partition is 8 MiB. Keep an eye on the zImage
  size; the product configuration drops unused subsystems (the
  "kernel diet" in the fragment) to save RAM on a 64 MiB board.
- **CMA:** the kernel's own CMA size is 24 MiB. U-Boot's boot command
  raises it to 28 MiB with `cma=28M`.

## Alientek ATK-DLT113IS (not in this repo yet)

Its kernel is still 6.18 with the patches in the OS repo
(`patches/linux-dlt113is`). Once it moves to 7.4 as `t113-7.4`:

```sh
B=../build-t113 A=arm X=arm-linux-gnueabihf-
cp <OS repo>/board/alientek/dlt113is/dts/*.dts arch/arm/boot/dts/allwinner/
make O=$B ARCH=$A CROSS_COMPILE=$X -j4 zImage modules \
    allwinner/sun8i-t113i-alientek-dlt113is.dtb
```

The board device trees are not part of this repo yet. They include the
mainline `arm/allwinner/sun8i-t113s.dtsi`.

## F133-B head unit (`f133b`)

```sh
B=../build-f133b A=riscv X=riscv64-linux-gnu-
cp <OS repo>/board/f133b/dts/sun20i-f133b-headunit.dts arch/riscv/boot/dts/allwinner/
make O=$B ARCH=$A CROSS_COMPILE=$X -j4 Image modules \
    allwinner/sun20i-f133b-headunit.dtb
# $B/arch/riscv/boot/Image
```

## Checks before pushing

Every commit on a branch must build. For patches meant for mainline, also
with `W=1` and without new warnings in the touched files:

```sh
for c in $(git rev-list --reverse <base>..<branch>); do
    git checkout -q $c
    make O=$B ARCH=$A CROSS_COMPILE=$X W=1 -j4 zImage dtbs modules >$B.log 2>&1 \
        && echo "$(git log -1 --format=%h) ok $(grep -c 'warning:' $B.log) warnings" \
        || echo "$(git log -1 --format=%h) FAILED"
done
```

Device tree and binding checks need `dtschema` (pip):

```sh
make O=$B ARCH=arm dt_binding_check DT_SCHEMA_FILES=<binding>.yaml
make O=$B ARCH=arm CHECK_DTBS=y allwinner/suniv-f1c200s-lctech-pi.dtb
```
