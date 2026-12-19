# Linux for Allwinner F1C200s, T113 and F133 boards

This is a fork of [Linux](https://github.com/torvalds/linux) holding the
kernels for the boards LEHU OS runs on, and the patch series we send to
mainline from them.

| Board | SoC | Branch | Base |
|---|---|---|---|
| Lctech Pi F1C200s with an 800x480 panel | F1C200s (ARM926, suniv) | `f1c200s` | v7.4-rc7 |
| F133-B car head unit | F133-B / D1s (RISC-V C906, sun20i) | `f133b` | v7.3.6 |
| Alientek ATK-DLT113IS | T113-i (Cortex-A7, sun8i R528) | not yet (`t113-7.4` planned) | |

The images in use today still build their 6.18 kernels from the patch
folders of the OS build repo (mbt28/f1c200s-linux). Those kernels are
deliberately not in this repo: the F1C200s one carries old patches that
the upstream series here replace.

This branch (`docs`) holds only documentation. The code is on the
branches below.

## Branches

| Branch | What it is | Rule |
|---|---|---|
| `docs` | This documentation; the default branch | Documentation only, no kernel code |
| `master` | Mainline Linux, untouched | Updated only from torvalds/linux ("Sync fork") |
| `f133b` | v7.3.6 plus the F133-B patches, as the image builds them | Product branch; tagged before each rebase |
| `f1c200s` | `f1c200s-7.4` plus the F1C200s product commits (board device tree, codec FIFO margin, DMA channel order, zram out of CMA) | Product branch; board-tested with LEHU 2026-12-19 |
| `f1c200s-7.4` | The 22 upstream series stacked on v7.4-rc7 | Work branch; the base of `f1c200s` |
| `upstream/01-…` to `upstream/22-…` | One branch per patch series for mainline, on v7.4-rc6 | The commits as mailed |

Stable bases (v7.3.6) come from the stable tree (git.kernel.org
stable/linux.git); their tags are pushed here too.

## Documentation

- [docs/branches.md](docs/branches.md): branch rules, syncing, moving to a new kernel
- [docs/building.md](docs/building.md): toolchains and build commands for each board
- [docs/testing.md](docs/testing.md): how changes are tested before they are used or sent
- [docs/upstream.md](docs/upstream.md): the 22 series, their state and what is left before sending
- [docs/patches.md](docs/patches.md): porting the 6.18 product patches: which a series replaces, which are ported, which are not
- Boards:
  - [Lctech Pi F1C200s](docs/boards/lctech-pi-f1c200s.md)
  - [Alientek ATK-DLT113IS](docs/boards/alientek-dlt113is.md)
  - [F133-B head unit](docs/boards/f133b-headunit.md)

## Quick start (F1C200s)

```sh
git clone -b f1c200s https://github.com/mbt28/linux.git
cd linux
make O=../build-f1c ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- sunxi_defconfig
# add the product options (see docs/building.md), then:
make O=../build-f1c ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- -j4 zImage dtbs modules
```

## License

Linux is GPL-2.0, see `COPYING` on any code branch. The documentation on
this branch is under the same license.
