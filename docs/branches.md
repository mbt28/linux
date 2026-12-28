# Branches

## Kinds of branch

**The mirror branch** `master` follows Linus's tree. We never commit to
it. Update it with GitHub's "Sync fork" button, or:

```sh
gh repo sync mbt28/linux -b master
```

Stable releases (v7.3.y, ...) are not in Linus's tree. Fetch them from
the stable tree when a product branch moves to a new point release:

```sh
git fetch https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git tag v7.3.7
```

**Product branches** are what the board images build. `sunxi-7.4` is the
one for all three boards; `f1c200s` and `f133b` are the older branches per
board, which it replaces.
- Each commit is one change with a full commit message: what was wrong,
  how it was found, and how it was tested.
- They are rebased, not merged, so the patches on top of the base always
  read as one series. A rebase is force-pushed.
- Before rebasing, tag the old state so older images can still be
  rebuilt:
  ```sh
  git tag sunxi-7.4-rc7 sunxi-7.4
  git push origin sunxi-7.4-rc7
  ```
- After a rebase, compare it with the old state patch by patch:
  ```sh
  git range-diff v7.4-rc7..sunxi-7.4-rc7 v7.4..sunxi-7.4
  ```

`sunxi-7.4` started from the 22 upstream series stacked on v7.4-rc7, then
the F1C200s product commits (board-tested with LEHU on 2026-12-19), the
F133-B patches and the DLT113IS patches and device trees. It moved to
v7.4 on 2026-12-25: all 125 patches applied without a conflict or a
change. On 2026-12-26 the 11 commits of the USB work for the F1C200s
were added on top, picked from the work branch `f1c200s-usbdma` without
a conflict; they
were board-tested on that branch (v7.4-rc7), not on v7.4. The same day
brought three more commits: the capture high-pass filter of the F1C200s
codec, the 3D comb filter of its TV decoder (both from work branches),
and a fix for its composite overlay, which did not set the video PLL.
On 2026-12-27 TV plug detection followed, tested on the F1C200s and the
T113, a fix for gigabit Ethernet on the T113 board, and a capture
driver for the TV decoder of the D1/T113 with its binding and the node
for the Alientek board. On 2026-12-28 four more: a wait for the status
of that decoder to settle, the binding and the Alientek node of the
D1/T113 audio codec, and a clock fix for 44.1 kHz audio on the D1 and
T113: 149 commits.

**Work branches** prepare something that is not ready for the product
branch. They are short-lived: once their commits are in a product branch,
the branch is deleted.
None at present.

`sun20i-d1-tvd` ended on 2026-12-27 with its three commits in
`sunxi-7.4`, after PAL and NTSC, 4:2:0 and 4:2:2 and both inputs were
tested on the T113.

`sunxi-tv-detect` ended on 2026-12-27 with its commit in `sunxi-7.4`. Its
first version reported a connected TV as missing on the F1C200s: it wrote
the test pulse registers, which that chip does not have. A CRT with a
high impedance input could not show this; the 75 Ohm video input of the
T113 board as the load did.

Three work branches ended on 2026-12-27, with their commits in
`sunxi-7.4`:
- `f1c200s-usbdma`: `f1c200s` plus the USB work for the F1C200s: the FIFO
  table that fits the 2 KiB of FIFO RAM, four host fixes for bulk
  endpoints that share a hardware endpoint, three `sun4i-dma` fixes, DMA
  in host mode (off by default) and a `cdc_ncm` receive buffer fix.
  Board-tested on 2026-12-26. Its last commit is kept as the tag
  `f1c200s-usbdma-rc7`, because the F1C200s image builds that commit
  until it builds `sunxi-7.4`.
- `f1c200s-codec-hpf` and `suniv-tvd-comb3d`: the capture high-pass
  filter and the 3D comb filter, one commit each.

**Upstream branches** (`upstream/NN-topic`) hold patch series for
mainline, exactly as they are mailed.
- A series that needs another series first carries that one's commits
  below its own. The mail files carry only the series' own patches.
- Each version sent is tagged (`upstream/05-media-cedrus-v1`, `-v2`, ...).
- When a series is merged in mainline, its branch is deleted, and the
  product branches lose those commits at their next rebase.

## Moving a product branch to a new kernel

1. Tag the current state of the branch (see above).
2. On a new point release of the same stable line (7.4 -> 7.4.1):
   `git rebase --onto v7.4.1 v7.4 sunxi-7.4`.
3. On a new kernel version, rebase the same way and rename the branch
   (`sunxi-7.5`). Drop the patches that mainline has merged, in the same
   or another form (see [upstream.md](upstream.md)).
4. Check each commit (see [testing.md](testing.md)), boot it on the board,
   then push and update the image's kernel reference.

## Naming

| Pattern | Example | Meaning |
|---|---|---|
| `sunxi-<version>` | `sunxi-7.4` | Product branch of all boards |
| `<board>` | `f133b` | Older product branch of one board |
| `upstream/NN-<topic>` | `upstream/05-media-cedrus` | Series for mainline |
| `<branch>-<base>` (tag) | `sunxi-7.4-rc7`, `f133b-7.3.6`, `f1c200s-usbdma-rc7` | Product state before a rebase, or the last state of a deleted branch that an image still builds |
| `upstream/NN-<topic>-vN` (tag) | `upstream/05-media-cedrus-v1` | Series version as mailed |

## Commits

- **Author:** the person who wrote the change. Patches taken from
  elsewhere keep their author and Signed-off-by, and the commit message
  says where they came from. That covers:
  - Emmanuel Gil Peyrot's JPEG decoder
  - Aleksandr Shubin's PWM driver
  - Kuba Szczodrzyński's LVDS on the D1s/T113
- **Patches for mainline** follow
  `Documentation/process/submitting-patches.rst`:
  - a `subsystem: Summary` subject
  - a message saying why the change is needed
  - `scripts/checkpatch.pl --strict` clean
  - one change per patch
  - `Fixes:` for bug fixes
- **Product commits** made from the old patch files end with a line
  naming the file they came from, for example
  `[Product patch 0002-... from f1c200s-linux feature/f133-b]`.
- **No vendor-binary knowledge:** nothing worked out by decompiling or
  disassembling vendor binaries goes into this repo. The allowed sources
  are manuals, public GPL sources, register traces of a running system
  and measurements on the board. This is why the 6.18 F1C200s kernel is
  not here.
