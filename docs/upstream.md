# Upstream status

The aim is to carry as few patches as possible: everything that is not
specific to our boards goes to mainline Linux.

## F1C100s/F1C200s series (based on v7.4-rc6)

None has been sent. Every series was tested on the Lctech Pi F1C200s, and
all of them together on v7.4-rc7. They were ready on v7.4-rc6; mainline has
moved since, see the next section.

| # | Branch | Patches | Kind | Tree | Needs first |
|---|---|---|---|---|---|
| 01 | `upstream/01-clk-suniv` | 3 | PATCH | clk (sunxi) | |
| 02 | `upstream/02-dmaengine-sun4i-ddma-irq` | 1 | PATCH | dmaengine | |
| 03 | `upstream/03-spi-sun6i-f1c100s-dma` | 3 | PATCH | dmaengine + spi | |
| 04 | `upstream/04-usb-musb` | 2 | PATCH | usb | |
| 05 | `upstream/05-media-cedrus` | 4 | PATCH | media (staging) | |
| 06 | `upstream/06-asoc-sun4i-codec` | 1 | PATCH | ASoC | |
| 07 | `upstream/07-dts-lctech-pi-codec` | 1 | PATCH | sunxi DT | |
| 08 | `upstream/08-net-ipheth` | 1 | PATCH net | net | |
| 09 | `upstream/09-media-suniv-di` | 5 | PATCH | media + sunxi DT | |
| 10 | `upstream/10-media-cedrus-suniv` | 5 | PATCH | media (staging) + sunxi | 01 patch 3 for 297 MHz |
| 11 | `upstream/11-drm-sun4i-f1c100s` | 14 | PATCH | drm-misc + sunxi DT | |
| 12 | `upstream/12-media-cedrus-jpeg-v2` | 5 | PATCH v2 | media (staging) | |
| 13 | `upstream/13-media-cedrus-jpeg-suniv` | 2 | PATCH | media (staging) | 10, 12 |
| 14 | `upstream/14-media-cedrus-enc-rotate-suniv` | 2 | PATCH | media (staging) | 13 |
| 15 | `upstream/15-media-suniv-tvd-RFC` | 5 | RFC | media + clk + sunxi DT | |
| 16 | `upstream/16-drm-sun4i-f1c100s-tve` | 11 | PATCH | drm-misc + clk + sunxi DT | 11 |
| 17 | `upstream/17-media-cedrus-jpeg-422-scale` | 2 | PATCH | media (uAPI + staging) | 14 |
| 18 | `upstream/18-drm-sun4i-frontend-m2m-RFC` | 2 | RFC | drm-misc + media | 11 |
| 19 | `upstream/19-drm-sun4i-palette` | 1 | PATCH | drm-misc | 11 |
| 20 | `upstream/20-drm-colorkey-RFC` | 2 | RFC | drm-misc | 11, 19 |
| 21 | `upstream/21-media-mpeg1-RFC` | 2 | RFC | media (uAPI + staging) | |
| 22 | `upstream/22-media-mpeg4-RFC` | 4 | RFC | media (uAPI + staging) | 10 |

What each series does:
- **01-08:** fixes. Covers the clocks, the DMA interrupt bits, SPI DMA
  bursts, the MUSB endpoint count with a PIO fallback (04, see "Found
  since" below), cedrus leaks and
  H.264 long-term references, codec clock sharing, the board's codec
  node, and the ipheth URBs.
- **09:** a new driver for the F1C100s de-interlacer.
- **10, 13, 14, 17:** the video engine (cedrus) on the F1C100s. JPEG
  decoding (4:2:0, then 4:2:2 and 4:4:4 with scaling), plus a JPEG
  encoder and picture rotation built from register traces.
- **11, 16, 18, 19:** the F1C100s display pipeline:
  - panel output and the hardware cursor
  - writeback, colour encoding and range
  - the TV encoder in every analog standard
  - the frontend as a memory-to-memory scaler
  - palette layers
- **12:** v2 of Emmanuel Gil Peyrot's cedrus JPEG decoder, stalled
  upstream since February 2025. Write to him and Jernej Skrabec before
  sending.
- **15:** RFC, the F1C100s composite video decoder.
- **20:** RFC, a core DRM colour-key plane property.
- **21, 22:** RFC, stateless decoding of MPEG-1 and MPEG-4 Part 2
  (including H.263 and Sorenson Spark), with new uAPI.

A series that needs another one first carries that one's commits below
its own on its branch. The mail files carry only the series' own
patches. When stacked, 10 and 11 conflict in context in
`suniv-f1c100s.dtsi`. So do 15 and 09: in MAINTAINERS, the media Kconfig
and the Makefile. Each applies on its own on v7.4-rc6.

## What mainline merged meanwhile (checked 2026-12-25)

The merge window for 7.5 is open. Compared with mainline of 2026-12-24:

- **Series 05 is mostly done by others.** Jernej Skrabec's fixes for three
  of its four patches are in mainline: the MV column buffers
  (47bea5c5ab81), the buffer sizes on start (8ca527a5e1ac) and the
  long-term references (69afda9200f1). They are marked for stable. Drop
  ours; only the bound on the VLD busy wait is left.
- **Conflicts:** 03 (`spi-sun6i.c`), 05, 10, 13, 14, 17 and 22 (cedrus) no
  longer merge and need a rebase. The other 15 merge without a conflict;
  they have not been built or tested on that base.
- **Also useful to our boards:** Jernej Skrabec's fixes for MPEG-2 field
  pictures and for the sun8i de-interlacer, both marked for stable.

New patches sent now are for 7.6. Rebase the series onto v7.5-rc1 when it
is out, test them again, and send them on that base.

## Found since the series were made (2026-12-26)

- **Series 04 must change before it is sent.** Its table of 3 TX and 3 RX
  endpoints with 512 bytes each asks for 3136 bytes, and the chip has
  2 KiB of FIFO RAM (mainline's table of 5 endpoints has the same fault).
  `sunxi-7.4` has the table that fits, as a fix on top of the commit of
  series 04; in the series it has to be folded in. That table puts all bulk OUT
  endpoints of a device on hardware endpoint 1, which shows three faults
  in the MUSB host code and one in how the glue flushes a TX FIFO, so
  the fixes for those have to go first.
- **New candidates on `sunxi-7.4`** (the 11 commits of the USB work, also in
  the tag `f1c200s-usbdma-rc7`), not yet split into series:
  - usb (musb host): the NAK timeout of a bulk OUT endpoint is never
    cleared; a transfer that was put aside after a NAK timeout starts
    again at its first byte; unlinking a waiting URB takes the endpoint
    from the queue that is on it
  - usb (musb sunxi): the TX FIFO flush, the FIFO table, and DMA in host
    mode on the F1C100s
  - dmaengine (sun4i): old interrupt flags before a transfer, wait
    cycles for the USB request line, a normal channel cleaned after a
    stop
  - net (cdc_ncm): the receive buffer is shifted by NET_IP_ALIGN, which
    takes a USB DMA transfer off its word alignment
- **More candidates on `sunxi-7.4`:**
  - the capture high-pass filter of the F1C100s codec (ASoC)
  - the 3D comb filter of the TV decoder, for series 15 (media)
  - the video PLL rate in the composite overlay of the Lctech Pi: a fix
    for series 16, to be folded in. Without it no TV locks to the
    output
  - TV plug detection, for series 16 (drm): tested on the F1C200s and
    the T113 with a 75 Ohm load
  - the D1/T113 TV decoder driver with its binding: a new media
    series. Tested on the T113: PAL, NTSC, 4:2:0, 4:2:2, both inputs
  - a clock fix for the D1/T113 audio PLL (clk, sunxi-ng): the
    sigma-delta table rate for 44.1 kHz lies below the PLL's minimum
    rate and was never set, so 44.1 kHz audio played at 43.9 kHz. The
    bug is in mainline. Tested on the T113
  - the binding entry for the D1 analog codec, to go with the codec
    driver
- **A clock bug, also in mainline:** the F1C100s CCU has the CSI clock at
  0x120. The manual has it at 0x134; 0x120 is the TV encoder clock. No
  patch yet.

## Before sending

0. **Base:** rebase onto the latest -rc (see above).

1. **Sign-off:** the author adds `Signed-off-by` to every patch
   (`git rebase --signoff`). Then regenerate the mail files.
2. **Recipients:** To/Cc come from `scripts/get_maintainer.pl`. With a
   full clone, `b4 prep --auto-to-cc` also adds the authors of the
   commits named in `Fixes:`.
3. **How to send:** each series separately, to its own recipients. Most
   carry To/Cc on the cover letter, so use
   `git send-email --to-cover --cc-cover` (or `b4 send`). Send 08 as
   `[PATCH net]`.
4. **Taking over someone's series (12):** write to the original authors
   first.
5. **Order:** 10 before 13, 14, 17 and 22; 11 before 16, 18, 19 and 20.
   Send the fixes (01-08) first.

## T113 and F133 (D1s)

Mainline supports both chips, so their fixes can go up too. None is
ready yet. Candidates, all on `sunxi-7.4` (see [patches.md](patches.md)):
- the D1/T113 TV encoder and composite output
- the monochrome TV mode (also for the F1C200s, where it is tested on a
  monochrome CRT with 625 and 525 lines)
- the cedrus SRAM claim made optional and the video engine node
- the D1 G2D rotation (sun8i-rotate)
- the D1 mixer fixes (cursor and second plane, register writes in
  vblank)
- MMC request completion fixes
- the D1 analog codec

Patches taken from others' unmerged series wait for those series. That
covers Kuba Szczodrzyński's LVDS and Aleksandr Shubin's PWM.
