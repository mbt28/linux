# F133-B car head unit

- **SoC:** Allwinner F133-B (= D1s, sun20i): one RISC-V C906 core,
  64 MiB in-package DDR2.
- **Panel:** 9.3" MIPI DSI, 4 lanes, 600x1600 portrait, used as 1600x600
  landscape. JD9365DA-class controller.
- **Touch:** Goodix GT927 on I2C3.
- **Device tree:** in tree on `sunxi-7.4`, on mainline's
  `sun20i-d1s.dtsi`.
- **Branch:** `sunxi-7.4`. The unit runs it, on v7.4-rc7, since December
  2026. The older `f133b` (v7.3.6, 31 patches) has the patch numbers used
  below.

## Hardware blocks and their drivers

What the chip can do comes from the D1s User Manual V1.0. The rest was
checked against v7.4 and `sunxi-7.4` on 2026-12-25. The tests ran on
v7.3.6 or v7.4-rc7; v7.4 itself has not booted on the unit yet.

- **Mainline:** the first mainline release that has the block for this
  chip, driver and device tree. "No" means only our branch has it, or
  nobody does; the status tells which.
- **Status** is about `sunxi-7.4` and this board:
  - Tested: what the board uses of it works
  - Partial: part of it works; the notes say what does not
  - Not tested: driver and device tree are there, nobody has tried it
  - Not used: the board has nothing connected to it
  - Missing: no driver for this chip, or no device tree node

| Block | What the hardware can do | Driver | Mainline | Status | Notes |
|---|---|---|---|---|---|
| CPU | 1x RISC-V C906 | `cpufreq-dt` | 6.3 | Tested | - |
| MIPI DSI | 4 lanes, up to 1920x1200@60 | `sun6i-dsi` | 6.3 | Tested | 600x1600 panel at 60 Hz. The TCON TOP clock fix (0003) is needed |
| RGB, LVDS output | RGB and dual-link LVDS up to 1920x1080@60 | `sun4i-drm` | RGB 6.3, no LVDS | Not used | The unit has a DSI panel |
| Composite out (TV encoder) | NTSC, PAL | `sun4i_tv` | No | Not used | Tested on the T113 board, which has the same block |
| Composite in (TV decoder) | 2 inputs, 3D comb filter | - | No | Missing | The driver on the work branch `sun20i-d1-tvd` fits this chip; no node for this board, not tested here |
| Camera input (CSI) | 8-bit parallel, BT656, BT601 | - | No | Missing | - |
| Display engine (DE2) | Mixers with alpha blending, scaling and write-back | `sun8i-mixer` | 6.3 | Tested | Hardware cursor and second plane are ours. No write-back |
| De-interlacer (DI) | Up to 2048x1280 | - | No | Missing | `sun8i-di` has no D1 support |
| 2D engine (G2D) | Rotation, scaling, blending, colour conversion | `sun8i-rotate` | No | Partial | Tested: rotation by 90, 180 and 270 degrees, exact to the byte. Scaling and blending have no driver |
| Video engine | Decodes H.265, H.264, H.263, MPEG-1/2/4, VC-1, JPEG up to 1080p; encodes JPEG | `cedrus` | Driver 5.17, no node | Partial | Tested: H.264 and H.265 (bit-exact), rotated H.264, JPEG. MPEG-2 is only tested on the T113. Missing: MPEG-1/4, H.263, VC-1, JPEG encoding |
| Audio codec | Stereo DAC, ADCs; microphone, line and FM inputs | `sun4i-codec` | No | Partial | Tested: headphone output, which feeds the amplifier. Recording not tested |
| I2S/PCM | 2 interfaces, TDM up to 16 channels | `sun4i-i2s` | 6.3 | Not used | - |
| Digital microphones (DMIC) | Up to 8 | `sun50i-dmic` | 6.3 | Not used | - |
| S/PDIF (OWA) | Input and output | `sun4i-spdif` | No | Missing | No D1 variant or node |
| USB | 1 OTG port, 1 host port | `musb-sunxi`, EHCI/OHCI | 6.3 | Tested | OTG port in both roles; host mode with a hub and a mouse |
| SD/MMC | 3 controllers: SD 3.0, SDIO 3.0, eMMC 5.0 | `sunxi-mmc` | 6.3 | Tested | MMC0: SD card. MMC1: Wi-Fi module. MMC2 not used |
| Ethernet (EMAC) | 10/100/1000, RGMII and RMII | `dwmac-sun8i` | 6.3 | Not used | - |
| UART | 6 | `8250_dw` | 6.3 | Tested | UART1: front-panel controller. The rest not used |
| I2C (TWI) | 4 | `i2c-mv64xxx` | 6.3 | Tested | I2C2: authentication chip. I2C3: touch |
| SPI | 2, one with a display mode (DBI) | `spi-sun6i` | 6.5 | Not used | DBI mode has no driver |
| PWM | 8 channels, input capture | `pwm-sun8i` | No | Partial | Tested: PWM7 (backlight). Aleksandr Shubin's driver |
| GPADC | 1 channel, 12-bit | `sun20i-gpadc-iio` | 6.6 | Not used | - |
| Touch ADC (TPADC) | 4-wire resistive touch, 4 inputs | - | No | Missing | The unit's touch is on I2C |
| Infrared (CIR) | Receiver and transmitter | - | No | Missing | No node for either |
| LED controller (LEDC) | Up to 1024 addressable LEDs | `leds-sun50i-a100` | 7.0 | Not used | - |
| Temperature sensor (THS) | 1 sensor in the CPU | `sun8i_thermal` | 7.0 | Not tested | - |
| Crypto engine (CE) | AES, DES, hashes, RSA, random numbers | `sun8i-ce` | 6.4 | Not tested | Built in |
| IOMMU | For the video and display blocks | - | No | Missing | `sun50i-iommu` has no D1 variant |
| Watchdog | - | `sunxi_wdt` | 6.3 | Tested | - |

## Display

- **DSI timing:** non-burst sync-pulse mode with a continuous clock.
  In burst mode the panel stays black, even though its DCS reads answer.
- **TCON TOP clocks:** must be registered at probe time (patch 0003), or
  the DSI start deadlocks.
- **Rotation:** the display engine can't rotate. The application draws
  rotated itself, and the console uses `fbcon=rotate:1`.
- **Mixer writes in vblank:** the D1 mixer applies its registers in the
  middle of a frame. Patch 0024 queues the writes and applies them in the
  vblank interrupt, which fixed bands on the pointer plane.
- **Planes:** a hardware cursor on the VI layer (0019) and a second plane
  on the UI channel (0020).

## Video

- **H.264 rotation:** the video engine rotates H.264 while decoding
  (patch 0008, `sunxi_cedrus.rotation=90`). It keeps unrotated reference
  pictures in a slot pool that is allocated at the first picture
  (patch 0013). Allocating them later, mid-stream, ran out of CMA.
- **H.265:** the engine cannot rotate it.
- **JPEG:** decoded by cedrus, and rotated through the same rotate pass
  (0031).
- **G2D rotation:** the G2D block's rotate unit has the same register map
  as mainline's sun8i-rotate. Patches 0025-0029 add a D1 variant and the
  device tree node.

## Memory

- **FLATMEM, not SPARSEMEM:** SPARSEMEM needs a 16 MiB `mem_section`
  array.
- **CMA:** 20 MiB, 64 KiB aligned.
- **Metadata buffers out of CMA:** buffers of block-device metadata
  (exFAT bitmap, ext4/jbd2 superblocks) were allocated movable and
  pinned in CMA, which made CMA allocations fail with -EBUSY. Patch 0014
  keeps them out.

## Other fixes

- **PLL_DDR0** must keep running (0001).
- **MMC:** a request the controller never finishes is ended by a
  software timeout (0015), and a read whose IDMAC interrupt went
  missing is finished (0030).
- **USB:** the MUSB waits for the controller after `phy_init` (0006).
  The PHY powers up the HCI side when phy0 is routed to it, which makes
  the USB host work (0021).
- **Audio:** the D1 analog codec (0017), with PLL_AUDIO1 at 3072 MHz
  (0018). The codec's headphone output feeds the unit's amplifier.
- **Backlight:** PWM from Aleksandr Shubin's D1 PWM driver (0004-0005,
  his unmerged v13).
