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

**Product branches** (`f133b`, `f1c200s`, later `t113`) are what the
board images build.
- Each commit is one change with a full commit message: what was wrong,
  how it was found, and how it was tested.
- They are rebased, not merged, so the patches on top of the base always
  read as one series. A rebase is force-pushed.
- Before rebasing, tag the old state so older images can still be
  rebuilt:
  ```sh
  git tag f133b-7.3.6 f133b
  git push origin f133b-7.3.6
  ```

**Work branches** (`f1c200s-7.4`) prepare a product branch on a new kernel.
`f1c200s-7.4` starts from the upstream series stacked on v7.4-rc7. The
product-only patches are ported onto it one by one (see
[patches.md](patches.md)). When it passes the full board test (CarPlay,
Android Auto, camera, sound, Bluetooth, Wi-Fi), it becomes the product
branch `f1c200s`. That happened on 2026-12-19: `f1c200s` is
`f1c200s-7.4` plus four product commits.

**Upstream branches** (`upstream/NN-topic`) hold patch series for
mainline, exactly as they are mailed.
- A series that needs another series first carries that one's commits
  below its own. The mail files carry only the series' own patches.
- Each version sent is tagged (`upstream/05-media-cedrus-v1`, `-v2`, ...).
- When a series is merged in mainline, its branch is deleted, and the
  product branches lose those commits at their next rebase.

## Moving a product branch to a new kernel

1. Tag the current state of the branch (see above).
2. On a new point release of the same stable line (7.3.6 -> 7.3.7):
   `git rebase --onto v7.3.7 v7.3.6 f133b`.
3. On a new kernel version: start a work branch from the upstream series
   on that version. Port the product-only patches listed in
   [patches.md](patches.md); patches whose series is already in the
   branch are not ported.
4. Check each commit (see [testing.md](testing.md)), boot it on the board,
   then push and update the image's kernel reference.

## Naming

| Pattern | Example | Meaning |
|---|---|---|
| `<board>` | `f133b` | Product branch |
| `<board>-<version>` | `f1c200s-7.4` | Work branch for a new kernel |
| `upstream/NN-<topic>` | `upstream/05-media-cedrus` | Series for mainline |
| `<board>-<base>` (tag) | `f133b-7.3.6` | Product state before a rebase |
| `upstream/NN-<topic>-vN` (tag) | `upstream/05-media-cedrus-v1` | Series version as mailed |

## Commits

- **Author:** the person who wrote the change. Patches taken from
  elsewhere keep their author and Signed-off-by, and the commit message
  says where they came from. That covers:
  - Emmanuel Gil Peyrot's JPEG decoder
  - Aleksandr Shubin's PWM driver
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
