# Linux for Allwinner F1C200s, T113 and F133 boards

This is a fork of [Linux](https://github.com/torvalds/linux) holding the
kernels for the boards LEHU OS runs on, and the patch series we send to
mainline from them.

| Board | SoC | Kernel in use | Next |
|---|---|---|---|
| Lctech Pi F1C200s with an 800x480 panel | F1C200s (ARM926, suniv) | tag `f1c200s-usbdma-rc7` (v7.4-rc7), in LEHU-OS | `sunxi-7.4` |
| F133-B car head unit | F133-B / D1s (RISC-V C906, sun20i) | `sunxi-7.4` on v7.4-rc7, on the test unit | `sunxi-7.4` on v7.4 |
| Alientek ATK-DLT113IS | T113-i (Cortex-A7, sun8i R528) | 6.18.42 with patches (mbt28/f1c200s-linux) | `sunxi-7.4` |

`sunxi-7.4` carries all three boards on one kernel, v7.4. It replaces the
kernel per board once each board has passed its tests on it. The 6.18
kernels are deliberately not in this repo: the F1C200s one carries old
patches that the upstream series here replace.

This branch (`docs`) holds only documentation. The code is on the
branches below.

## Branches

| Branch | What it is | Rule |
|---|---|---|
| `docs` | This documentation; the default branch | Documentation only, no kernel code |
| `master` | Mainline Linux, untouched | Updated only from torvalds/linux ("Sync fork") |
| `sunxi-7.4` | v7.4 plus the 22 upstream series, the patches of all three boards and the USB work for the F1C200s, 142 commits | Product branch of all boards; tagged before each rebase |
| `f1c200s` | v7.4-rc7 plus the 22 upstream series and the F1C200s product commits | What LEHU-OS built until 2026-12-26; goes when LEHU-OS builds `sunxi-7.4` |
| `f1c200s-usbdma-rc7` (tag) | `f1c200s` plus 11 commits of USB work: a FIFO table that fits the chip, host fixes, DMA in host mode | What LEHU-OS builds today, by commit. The same 11 commits are in `sunxi-7.4` |
| `f133b` | v7.3.6 plus the F133-B patches | The F133-B kernel before 7.4; goes with it |
| `sun20i-d1-tvd` | Work: a driver for the TV decoder (composite input) of the D1/T113, three commits on `sunxi-7.4`. Captures PAL and NTSC on the T113 | Stays until the remaining tests are done, then goes into `sunxi-7.4` |
| `upstream/01-…` to `upstream/22-…` | One branch per patch series for mainline, on v7.4-rc6 | The commits as mailed |

Stable bases (v7.3.6) come from the stable tree (git.kernel.org
stable/linux.git); their tags are pushed here too.

## Which kernel version

7.4 is not a long-term kernel. kernel.org lists 7.3, 6.18, 6.12, 6.6 and
6.1 as long-term (checked 2026-12-25). So the boards follow the releases:
7.4.y while it is maintained, then 7.5 and so on, until the next long-term
kernel. Each step also drops the patches mainline has merged by then.

## Documentation

- [docs/branches.md](docs/branches.md): branch rules, syncing, moving to a new kernel
- [docs/building.md](docs/building.md): toolchains and build commands for each board
- [docs/testing.md](docs/testing.md): how changes are tested before they are used or sent
- [docs/upstream.md](docs/upstream.md): the 22 series, what mainline has merged meanwhile, and what is left before sending
- [docs/patches.md](docs/patches.md): porting the 6.18 product patches: which a series replaces, which are ported, which are not
- Boards, each with a table of every hardware block, its driver and its
  support status:
  - [Lctech Pi F1C200s](docs/boards/lctech-pi-f1c200s.md)
  - [Alientek ATK-DLT113IS](docs/boards/alientek-dlt113is.md)
  - [F133-B head unit](docs/boards/f133b-headunit.md)

## Quick start (F1C200s)

```sh
git clone -b sunxi-7.4 https://github.com/mbt28/linux.git
cd linux
make O=../build-f1c ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- sunxi_defconfig
# add the product options (see docs/building.md), then:
make O=../build-f1c ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- -j4 zImage dtbs modules
```

## License

Linux is GPL-2.0, see `COPYING` on any code branch. The documentation on
this branch is under the same license.
