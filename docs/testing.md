# Testing

Every change goes through these steps before an image uses it or it is
mailed to mainline. A step that could not be run is written down in the
commit message or the series cover letter, not skipped silently.

## 1. Build every commit

- Each commit builds on its own, with `W=1` for anything meant for
  mainline: the loop in [building.md](building.md#checks-before-pushing).
- A series must apply on a clean base on its own. If it needs another
  series first, the cover letter says which.

## 2. Static checks

```sh
git format-patch -o /tmp/p <base>..<branch>
scripts/checkpatch.pl --strict /tmp/p/*.patch
```

- Only "Missing Signed-off-by" is expected before the author signs.
  Anything else is fixed, or explained under the `---` line.
- Bindings: `make dt_binding_check DT_SCHEMA_FILES=...`.
- Device trees: `make CHECK_DTBS=y <board>.dtb`. Compare against the same
  check on the base, so warnings that already exist upstream are not
  counted.
- Documentation changes: build the touched part with
  `make SPHINXDIRS=<dir> htmldocs`.

## 3. On the board, without changing its normal boot

A test kernel is booted once from the board's own U-Boot, so a kernel
that hangs costs a reset, not a re-flash:

1. Copy the zImage and DTB to a directory on the root file system (for
   example `/boot/upstream-test/`), then `sync`.
2. Reboot, stop U-Boot on the serial console, and boot them by hand with
   the normal kernel arguments plus `nolehu`. `nolehu` keeps the
   application from starting, so tests run on an idle system.
3. The next reboot comes back to the normal kernel.

Delete the test files from the board afterwards.

The USB serial adapter's DTR and RTS lines reset the F1C200s board. Open
the console with both deasserted.

## 4. What to measure

| Area | Test |
|---|---|
| Video decoding (cedrus) | Conformance streams (JVT for H.264, ISO 14496-4 for MPEG-4) decoded on the board, and the frames compared with FFmpeg's software decoder (PSNR per frame, or MD5 where exact) |
| V4L2 drivers | `v4l2-compliance -s` on every video node, before and after the change |
| Display (sun4i DRM) | Writeback captures compared pixel by pixel with the expected picture; panel and TV output checked by eye |
| TV decoder and encoder | Encoder output looped into the decoder; colour bars measured in each standard |
| Audio | Playback and capture at both clock families (44.1 and 48 kHz) at the same time |
| USB | iPhone in host mode (CarPlay, usbmux, ipheth), each patch tested with and without. For the controller itself: a second computer as the device, bulk data looped back and compared in both directions at once, with stalls, short packets and cancelled transfers, with and without DMA |
| Memory | `cma_alloc` failures, page cache refaults, a pattern test for DRAM changes |
| Unbind/bind | `echo <dev> > unbind; echo <dev> > bind` for every new driver, and kill loops for leaks |

Test streams that may only be used locally (the ISO conformance
streams) are named in the commit message, never committed.

## 5. Before an image uses it

The product kernel runs the full product test: CarPlay (wired and
wireless), Android Auto, reverse camera, sound, Bluetooth and Wi-Fi.
