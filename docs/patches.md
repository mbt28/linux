# Porting the product patches

The product kernels before 7.4 were built from patch folders in the OS
build repo (mbt28/f1c200s-linux). Those kernels are not in this repo.
This page says what happened to each of those patches on the way to
`sunxi-7.4`. The port is done: the patches marked "port" below are in it.
- **replaced:** an upstream series here does the same, in a newer,
  reviewed form. The patch is not ported.
- **port:** product only; ported onto the work branch, rewritten where
  needed.
- **not ported:** dropped, or redone from scratch.

Patches whose description of the hardware came from decompiled vendor
libraries are never ported as they are. Their function comes from the
clean series, or is redone from manuals, GPL sources and measurements.
They are marked "vendor-binary".

## F1C200s (6.18.42, `patches/linux-lctech`, 57 patches)

| Patch | 7.4 | Notes |
|---|---|---|
| 0001 480x272 LCD and GT911 touch (board DT) | port | Board DT; the 800x480 panel comes from 11's overlay |
| 0002 VE clock parent | replaced: 01 | |
| 0003 cedrus video engine DT | replaced: 10 | |
| 0004 USB OTG host mode (board DT) | port | Board wiring |
| 0005 DEFE frontend support | replaced: 11 | |
| 0006 H.264 without internal deblocking SRAM | replaced: 10 | vendor-binary |
| 0007 H.264 macroblock position reset | not ported | vendor-binary; redo from measurements only if a stream needs it |
| 0008 VE_MODE DRAM configuration per variant | not ported | vendor-binary; redo from measurements only if needed |
| 0009 cedrus suniv variant | replaced: 10 | vendor-binary |
| 0011 bounded VLD busy poll | replaced: 05 | |
| 0012-0014 ESP32 on SPI1 and UART0, SPI1 DMA (board DT) | port | ESP32 Wi-Fi/Bluetooth wiring |
| 0015 SPI DMA burst limit | replaced: 03 | |
| 0016-0017 MUSB DMA through the DDMA | not ported | Slower than PIO and breaks wired CarPlay. `sunxi-7.4` does it with normal DMA channels instead |
| 0018 MUSB host PIO fallback | replaced: 04 | |
| 0019 DDMA interrupt bit on suniv | replaced: 02 | |
| 0020 cedrus MV column buffers freed in buf_cleanup | replaced: 05 | |
| 0021 usbnet rx_qlen cap | not ported | Measured no effect |
| 0022 MUSB 3+3 endpoints | replaced: 04 | |
| 0023 ipheth URBs killed on close | replaced: 08 | |
| 0024 SPI NAND partitions (board DT) | port | Board layout |
| 0025 EastRising ER-TFT050-6 panel | replaced: 11 | |
| 0026 audio codec enabled (board DT) | replaced: 07 | |
| 0027 codec clock sets its parent rate | replaced: 01 | |
| 0028 codec underrun margin, shared PLL | partly 06, port the rest | 06 has the shared clock rule; the FIFO underrun changes are ported |
| 0029 NDMA high channels for device-to-memory | port | Keeps the DAC on the higher-priority channel |
| 0030 VE sets its PLL rate | replaced: 01 | |
| 0031 PWM backlight dimming | partly 11, port the rest | 11 has the PE6 PWM pin; the board backlight node is ported |
| 0032 PLL video fixed for the TV decoder | replaced: 15 | |
| 0033 TV decoder driver | replaced: 15 | vendor-binary; 15 is a new driver from GPL tables and measurements |
| 0034 composite video input (board DT) | partly 15, port the rest | 15 has the SoC node; the board part is ported |
| 0035 CPU OPP table 408-792 MHz | port | Above-spec speeds for this board |
| 0037 zram pages kept out of CMA | port | Upstream candidate later (mm) |
| 0038 cedrus JPEG decoder (Emmanuel Gil Peyrot) | replaced: 12 | |
| 0039 JPEG on suniv, 4:2:0 | replaced: 13 | |
| 0040 COLOR_ENCODING and COLOR_RANGE | replaced: 11 | |
| 0041 frontend 4-tap scaler filter | replaced: 11 | |
| 0042 hardware cursor plane | replaced: 11 | |
| 0043 palette layers and colour key | replaced: 19, 20 | |
| 0044 writeback connector | replaced: 11 | |
| 0045 JPEG standard Huffman tables | replaced: 12 | |
| 0046 MPEG-1 | replaced: 21 | |
| 0047 MPEG-4 Part 2 | replaced: 22 | |
| 0048 de-interlacer driver | replaced: 09 | |
| 0049 frontend as an m2m scaler | replaced: 18 | |
| 0050 cursor zpos above the layers | replaced: 11 | |
| 0051 engine reset on codec change | replaced: 13 | |
| 0052 writeback encoder clones | replaced: 11 | |
| 0053 colour key between the pipes | replaced: 20 | |
| 0054 de-interlacer at 148.5 MHz | replaced: 09 | |
| 0055 H.263 and Sorenson Spark | replaced: 22 | vendor-binary |
| 0056 MPEG-4 resync markers | replaced: 22 | vendor-binary |
| 0057 JPEG 4:2:2/4:4:4 and scale-down | replaced: 17 | |
| 0058 hardware rotation | replaced: 14 | vendor-binary; 14 is rebuilt from register traces |
| 0059 JPEG encoder | replaced: 14 | vendor-binary; 14 is rebuilt from register traces |

The set has no patches numbered 0010 and 0036.

## DLT113IS (6.18.42, `patches/linux-dlt113is`, 17 patches)

All 17 are on `sunxi-7.4`, with the board's device trees. 0012 and
0014-0016 are there through the F133-B patches and series 12 and 13. The
board booted `sunxi-7.4` for the first time on 2026-12-27, from an extra
boot entry next to the 6.18.42 system.

| Patch | State |
|---|---|
| 0001-0003 LVDS on the D1s/T113 combo D-PHY (Kuba Szczodrzyński, v3) | Their series, unmerged |
| 0004 combo D-PHY setup fix | Goes with their series |
| 0005-0011 D1/T113 TV encoder: mixer YCbCr, TCON TV clock, 240p/288p | Upstream candidate |
| 0012-0013 cedrus SRAM claim optional, video engine node | Upstream candidate |
| 0014-0016 cedrus JPEG decoder on the D1/T113 | After 12 |
| 0017 YCbCr planes for the TV mixer | Upstream candidate |

## F133-B (`f133b` branch, v7.3.6, 31 patches)

These are the commits of the `f133b` branch. `sunxi-7.4` has them too,
except 0009, 0010 and 0023, which the upstream series replace there.

| Patch | State |
|---|---|
| 0001 PLL_DDR0 kept running | Upstream candidate |
| 0002, 0016 JD9365DA panel for the head unit | Product only (board panel) |
| 0003 TCON TOP clocks at probe | Upstream candidate |
| 0004-0005 D1 PWM (Aleksandr Shubin) | Their series, unmerged |
| 0006 MUSB wait after phy_init | Upstream candidate |
| 0007 cedrus SRAM claim optional | Same as DLT113IS 0012 |
| 0008, 0011-0013, 0031 cedrus rotation and secondary output | Upstream candidate |
| 0009-0010 cedrus JPEG decoder on the D1 | After 12 |
| 0014 metadata buffers never movable (fs/buffer) | Upstream candidate |
| 0015, 0030 MMC request completion fixes | Upstream candidate |
| 0017-0018 D1 analog codec, PLL_AUDIO1 rate | Upstream candidate |
| 0019-0020, 0022, 0024 D1 mixer: cursor, second plane, register writes in vblank | Upstream candidate |
| 0021 USB PHY HCI power when phy0 is routed to it | Upstream candidate |
| 0023 cedrus MV column buffers | Same as 05 |
| 0025-0029 D1 G2D rotation (sun8i-rotate) | Upstream candidate |
