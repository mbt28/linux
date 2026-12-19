# Lctech Pi F1C200s

- **SoC:** Allwinner F1C200s (suniv): ARM926EJ-S, 64 MiB in-package DDR1.
- **Panel:** 5.0" 800x480 EastRising ER-TFT050-6, 16-bit RGB565, GT911
  touch.
- **Device tree:** in tree. `suniv-f1c200s-lctech-pi.dts` is the bare
  board (upstream); `suniv-f1c200s-lctech-pi-lehu.dts` on `f1c200s` is the
  head unit.
- **Branch:** `f1c200s` (7.4), board-tested with LEHU on 2026-12-19. The
  images in use today still run 6.18 from the OS repo's patch folders,
  which are not in this repo. [patches.md](../patches.md) says what
  happens to each of those patches.

## Hardware blocks and their drivers

| Block | Driver | Notes |
|---|---|---|
| Display: TCON, frontend (DEFE), backend (DEBE) | `sun4i-drm` | Panel, hardware cursor, writeback, palette layers, colour key, COLOR_ENCODING/RANGE |
| TV encoder | `sun4i_tv` | Composite out in NTSC, NTSC-443, PAL, PAL-M, PAL-N, PAL-60, 240p and 288p |
| TV decoder | `suniv-tvd` | Composite in (reverse camera). No 3D comb filter: with it on (6.18 driver), the page cache was corrupted |
| Video engine (VE, revision 0x1663) | `cedrus` | MPEG-1/2/4, H.263, Sorenson Spark, H.264, JPEG decode, JPEG encode, rotation |
| De-interlacer | `suniv-di` | Module clock 148.5 MHz (at 297 MHz it puts stray pixels on the interpolated lines) |
| Audio codec | `sun4i-codec` | One DAC, one mono ADC; playback and capture share PLL_AUDIO, so both directions stay in one clock family (44.1 or 48 kHz) |
| USB OTG (MUSB) | `musb-sunxi` | Host mode. 3 TX + 3 RX endpoints. PIO only: the DMA path breaks wired CarPlay |
| SPI1 | `spi-sun6i` | ESP32 Wi-Fi (ESP-Hosted) |
| UART0 | `8250` | ESP32 Bluetooth (HCI) |
| SPI0 | `spi-sun6i` | On-board SPI NAND |

## Facts the drivers depend on

These were measured on the board:
- **Video engine addresses:** the engine takes full physical addresses;
  never add a DMA or MBUS offset.
- **Video engine SRAM:** this engine has no deblocking or intra-prediction
  SRAM, so the driver gives it buffers in DRAM.
- **Backend YUV layers:** the backend takes the YUV buffer address in
  bits, not bytes.
- **Frontend enable bit:** the frontend scans out black until bit 31 of
  its enable register is cleared.
- **TV decoder:** register 0xF10 bit 22 must be clear.
- **Gated blocks:** reading registers of a gated block (video engine,
  de-interlacer) with its clock off hangs the bus, and only a power cycle
  recovers.
- **DMA channels:** NDMA channels arbitrate by index. Device-to-memory
  transfers take the high channels, so the audio DAC keeps priority.

## Memory

- **CMA:** 24 MiB in the kernel configuration, raised to 28 MiB by
  U-Boot (`cma=28M`). That only fits because U-Boot also sets
  `fdt_high=0x81800000`, see the U-Boot docs.
- **Watermarks:** keep the defaults. Raising `min_free_kbytes` and the
  watermark scale with 28 MiB of CMA keeps about 12 MB free, and kswapd
  then evicts code all the time (it ignores free CMA).
- **zram:** optional, with its compressed pages kept out of CMA (6.18
  product patch 0037, to be ported).
- **Swap:** a swap partition on the SD card is the default. Without it,
  CarPlay at connect time thrashed the page cache.

## CPU speed

`cpufreq-dt` with OPPs from 408 to 792 MHz and the userspace governor
(6.18 product patch 0035, to be ported). The
core rail is already at 1.2 V, with no software voltage control. 792 MHz
runs stable on this board but is above the SoC's rating, so the OPP table
is product only. AHB and APB come from PLL_PERIPH, so changing the CPU
clock leaves the SPI, MMC, LCD and TV decoder clocks alone.

## Boot arguments used by the product

```
console=ttyS0,115200 rootwait musb_hdrc.use_dma=0
snd_soc_core.prealloc_buffer_size_kbytes=64 cma=28M
```

- `ttyS0` is UART1 on PA2/PA3, through the on-board USB serial.
- `prealloc_buffer_size_kbytes=64` keeps the audio DMA buffers from
  taking 1 MiB of CMA at boot.
