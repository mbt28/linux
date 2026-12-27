# Lctech Pi F1C200s

- **SoC:** Allwinner F1C200s (suniv): ARM926EJ-S, 64 MiB in-package DDR1.
- **Panel:** 5.0" 800x480 EastRising ER-TFT050-6, 16-bit RGB565, GT911
  touch.
- **Device tree:** in tree. `suniv-f1c200s-lctech-pi.dts` is the bare
  board (upstream); `suniv-f1c200s-lctech-pi-lehu.dts` is the head unit.
- **Branch:** `f1c200s` (v7.4-rc7), board-tested with LEHU on 2026-12-19.
  LEHU-OS builds the tag `f1c200s-usbdma-rc7`, which is that branch plus
  the USB work. `sunxi-7.4` has the same patches on v7.4 and replaces
  it after a board test. [patches.md](../patches.md) says what happened to
  the patches of the 6.18 kernel.

## Hardware blocks and their drivers

What the chip can do comes from the F1C200s User Manual V1.2. The rest was
checked against v7.4 and `sunxi-7.4` on 2026-12-25, and updated on
2026-12-26 for the USB work, which is in `sunxi-7.4` since that day. The
tests ran on v7.4-rc7 or earlier (the USB tests on the tag `f1c200s-usbdma-rc7`,
which the product image builds). The composite output is the exception:
it was tested on v7.4 (`sunxi-7.4`) on 2026-12-26, the first boot of
v7.4 on this board.

- **Mainline:** the first mainline release that has the block for this
  chip, driver and device tree. "No" means only our branch has it, or
  nobody does; the status tells which.
- **Status** is about `sunxi-7.4` and this board. The notes say where
  another branch has more:
  - Tested: what the board uses of it works
  - Partial: part of it works; the notes say what does not
  - Not tested: driver and device tree are there, nobody has tried it
  - Missing: no driver for this chip, or no device tree node

| Block | What the hardware can do | Driver | Mainline | Status | Notes |
|---|---|---|---|---|---|
| CPU | ARM926EJ-S | `cpufreq-dt` | CPU 5.0, no OPPs | Tested | 408-792 MHz table is product only, see CPU speed |
| Clocks and resets (CCU) | 6 PLLs, gates and resets for every block | `ccu-suniv-f1c100s` | 5.0 | Tested | The CSI clock is defined at 0x120; the manual has it at 0x134 (0x120 is the TV encoder clock). Also wrong in mainline |
| DMA | 4 normal + 4 dedicated channels | `sun4i-dma` | 6.14 | Tested | Interrupt bit fix in series 02. Three fixes for normal channels on a USB endpoint: old interrupt flags, wait cycles for the request line, and a clean-up after a stop |
| Timers, watchdog | 3 timers, watchdog up to 16 s | `timer-sun4i`, `sunxi_wdt` | 5.0 | Tested | The watchdog does the reboot |
| Panel output (TCON) | RGB 24/18/16-bit up to 1280x720@60; serial RGB, CCIR656, i80; dithering | `sun4i-drm` | No | Partial | Tested: 16-bit RGB at 800x480. Missing: serial RGB, CCIR656 and i80 |
| Display backend (DEBE) | 4 layers up to 2048x2048, alpha, colour key, palette, hardware cursor, write-back | `sun4i-drm` | No | Tested | Colour encoding and range too |
| Display frontend (DEFE) | Scaling 1/16x to 32x, YUV input, write-back | `sun4i-drm` | No | Tested | Also a memory-to-memory scaler (series 18) |
| De-interlacer | NV12 up to 720x576 | `suniv-di` | No | Tested | Module clock 148.5 MHz; at 297 MHz it puts stray pixels on the interpolated lines |
| Composite out (TV encoder) | NTSC, PAL; plug detection | `sun4i_tv` | No | Partial | Tested on a monochrome CRT: PAL, NTSC, monochrome with 625 and with 525 lines, and 288p and 240p in colour and monochrome. Tested through the TV decoder only: NTSC-443, PAL-M, PAL-N, PAL-60. The overlay sets the video PLL to 297 MHz; without that the line rate is 7.4 % low and no TV locks. Plug detection works while the output is on ("unknown" while it is off): tested with the 75 Ohm video input of the T113 board as the load, Linux follows the cable within six seconds. A monitor with a high impedance input, like the CRT of the tests, reads as disconnected; the connector can be forced on |
| Composite in (TV decoder) | 2 inputs, NTSC and PAL, 3D comb filter | `suniv-tvd` | No | Tested | The reverse camera. The 3D comb filter is off by default (control `comb_filter_3d`); it needs two field buffers, and with only one it corrupted memory in the 6.18 driver. Tested on a still picture; not with a camera or NTSC yet |
| Video engine (0x1663) | Decodes MPEG-1/2/4, H.263, H.264, JPEG; encodes JPEG | `cedrus` | No | Tested | All of these, plus Sorenson Spark and rotation. JPEG encoder and rotation are built from register traces |
| Camera input (CSI) | 8-bit parallel, CCIR656 | `sun4i-csi` | No | Missing | The register layout matches the driver. Needs a variant, a device tree node and the clock fix above |
| Audio codec | Stereo DAC up to 192 kHz, one mono ADC; microphone, line and FM inputs; AGC | `sun4i-codec` | 6.14 | Partial | Tested: headphone output, microphone. Line and FM inputs not tested. The capture high-pass filter is tested with tones and with speech. No AGC. Both directions share one clock family (44.1 or 48 kHz) |
| I2S/PCM | 2 channels in and out, 16-24 bit, up to 192 kHz | `sun4i-i2s` | No | Missing | The register layout matches the A31 variant. Needs a device tree node and a test |
| S/PDIF out (OWA) | Transmitter only, 16-24 bit | `sun4i-spdif` | No | Missing | The register layout matches the A31 variant. Needs a device tree node and a test |
| USB OTG | High speed, host or device, 3 TX + 3 RX endpoints, 2 KiB of FIFO RAM, DMA | `musb-sunxi` | 6.4 | Tested | Host mode with a phone (CarPlay, usbmux) and device mode against a computer, by PIO. The FIFO table fits the 2 KiB of FIFO RAM. Mainline's table of 5 endpoints does not: the addresses wrap, the receive FIFO of endpoint 2 shares its last 64 bytes with endpoint 0, and in host mode a control request during a bulk IN transfer damages both (measured with our earlier table of 3 endpoints, which is the same for these). With the table that fits, both bulk OUT endpoints of a phone share hardware endpoint 1. That needs four host fixes, three in the MUSB core and one for how this controller flushes a TX FIFO: with the table alone the phone's network link stalled for 5 s at a time. DMA in host mode is there and off by default; it passed the stress tests in both directions and made CarPlay no faster. No DMA in device mode: the first DMA driver failed there, the new one is host only |
| SD/MMC | 2 controllers: SD 2.0, SDIO 2.0, eMMC 4.41 | `sunxi-mmc` | 5.19 | Partial | Tested: SD card on MMC0. MMC1 not tested |
| SPI | 2 controllers, controller or target | `spi-sun6i` | 5.19 | Tested | SPI0: on-board NAND. SPI1: ESP32 Wi-Fi, with DMA (series 03). No target mode |
| UART | 3, with DMA; IrDA | `8250_dw` | 5.0 | Partial | Tested: UART1 (console), UART0 (ESP32 Bluetooth). UART2 not tested. No DMA in the device tree, no IrDA |
| I2C (TWI) | 3, up to 400 kbit/s, controller or target | `i2c-mv64xxx` | 6.2 | Partial | Tested: I2C0 (touch controller). The others not tested. No target mode |
| PWM | 2 channels, up to 24 MHz | `pwm-sun4i` | 6.2 | Partial | Tested: PWM1 on PE6 (backlight). PWM0 not tested |
| Infrared receiver (CIR) | Remote controls | `sunxi-cir` | 6.2 | Not tested | - |
| Key ADC | 6-bit, for resistor-ladder keys | `sun4i-lradc-keys` | 6.2 | Not tested | - |
| Touch ADC (TP) | 4-wire resistive touch, 12-bit ADC | `sun4i-ts` | No | Missing | The register layout matches the A31 variant, without a temperature sensor. The touch on this board is a GT911 on I2C |
| RSB | Two-wire bus up to 20 MHz, for power chips | `sunxi-rsb` | No | Missing | Resembles the A23 variant. Nothing on this board uses it |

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
- **USB FIFO RAM:** 2 KiB for all endpoints together. The FIFOs lie in
  the order of the table, and a packet loaded past the end of one lands
  in the next.
- **USB TX flush:** FLUSHFIFO alone removes a packet that is ready to
  send. A packet that is still being loaded, as after a DMA transfer
  stopped inside it, only goes with FLUSHFIFO and TXPKTRDY together, and
  FIFONOTEMPTY does not show it.

## Memory

- **CMA:** 24 MiB in the kernel configuration, raised to 28 MiB by
  U-Boot (`cma=28M`). That only fits because U-Boot also sets
  `fdt_high=0x81800000`, see the U-Boot docs.
- **Watermarks:** keep the defaults. Raising `min_free_kbytes` and the
  watermark scale with 28 MiB of CMA keeps about 12 MB free, and kswapd
  then evicts code all the time (it ignores free CMA).
- **zram:** optional, with its compressed pages kept out of CMA.
- **Swap:** a swap partition on the SD card is the default. Without it,
  CarPlay at connect time thrashed the page cache.

## CPU speed

`cpufreq-dt` with OPPs from 408 to 792 MHz and the userspace governor
(product patch). The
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
- `musb_hdrc.use_dma=0` keeps USB on PIO.
  `musb_hdrc.use_dma=1 musb_hdrc.sunxi_dma=3` turns DMA on in host mode
  (1: receive only, 2: send only); it needs `CONFIG_USB_SUNXI_DMA`.
- `prealloc_buffer_size_kbytes=64` keeps the audio DMA buffers from
  taking 1 MiB of CMA at boot.
