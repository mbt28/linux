# Alientek ATK-DLT113IS

- **SoC:** Allwinner T113-i (sun8i R528): dual Cortex-A7, 256 or 512 MiB
  DDR3.
- **Storage:** eMMC and a TF card.
- **Device tree:** in tree on `sunxi-7.4`, on mainline's `sun8i-t113s.dtsi`. There are three variants: plain,
  `-lvds` and `-composite`.
- **Branch:** `sunxi-7.4`. The board's eMMC boots it by default since
  2026-12-27. Tested on it: console, eMMC, Ethernet at 1 Gbit/s,
  composite out and in, the video engine, the speakers, Bluetooth, and
  LEHU without a phone (see "LEHU on 7.4" below). The other blocks are
  not tested on 7.4 yet.
  The 6.18.42 system with the 17 patches in the OS repo
  (`patches/linux-dlt113is`) is still on the eMMC as a second boot
  entry, and the test results below are from that kernel unless they
  say 7.4.

## Hardware blocks and their drivers

What the chip can do comes from the T113x Datasheet V1.2. The rest was
checked against v7.4 and `sunxi-7.4` on 2026-12-25. The tests ran on
the 6.18.42 image, except where 7.4 is named.

- **Mainline:** the first mainline release that has the block for this
  chip, driver and device tree. "No" means only our branch has it, or
  nobody does; the status tells which.
- **Status** is about `sunxi-7.4` and this board:
  - Tested: what the board uses of it works
  - Partial: part of it works; the notes say what does not
  - Not tested: driver and device tree are there, nobody has tried it
  - Not enabled: there is a driver, but this board does not switch it on
  - Missing: no driver for this chip, or no device tree node

| Block | What the hardware can do | Driver | Mainline | Status | Notes |
|---|---|---|---|---|---|
| CPU | 2x Cortex-A7 | - | 6.5 | Partial | Boots. No OPP table: the CPU stays at U-Boot's clock |
| HiFi4 DSP | Audio DSP | - | No | Missing | - |
| RGB output | Up to 1920x1080@60; serial RGB, i8080, BT656 | `sun4i-drm` | 6.3 | Not tested | 480x272 panel described; no panel attached |
| LVDS | Single link to 1366x768, dual link to 1920x1080 | `sun4i-drm` | No | Not tested | Kuba Szczodrzyński's series plus a D-PHY fix. No panel attached |
| MIPI DSI | 4 lanes, up to 1920x1200@60 | `sun6i-dsi` | 6.3 | Not enabled | Tested on the F133-B. No DSI panel described here |
| Composite out (TV encoder) | NTSC, PAL; plug detection | `sun4i_tv` | No | Partial | Tested: NTSC, PAL, 240p, 288p. Monochrome written, not tested. Plug detection tested on 7.4: "disconnected" with nothing on the output, "connected" with a cable to the board's own video input |
| Composite in (TV decoder) | 2 inputs, 3D comb filter | `sun20i-d1-tvd` | No | Tested | Tested on 7.4: PAL from an F1C200s on both inputs, NTSC from the board's own TV output, 4:2:0 and 4:2:2. No 3D comb filter |
| Camera input (CSI) | 8-bit parallel, BT656, BT601 | - | No | Missing | - |
| Display engine (DE2) | Mixers with alpha blending, scaling and write-back | `sun8i-mixer` | 6.3 | Tested | YCbCr planes for composite. No write-back |
| De-interlacer (DI) | Up to 2048x1280 | - | No | Missing | `sun8i-di` has no D1/T113 support |
| 2D engine (G2D) | Rotation, scaling, blending, colour conversion | `sun8i-rotate` | No | Not tested | Rotation only; tested on the F133-B |
| Video engine | Decodes H.265, H.264, H.263, MPEG-1/2/4, VC-1, JPEG up to 1080p; encodes JPEG | `cedrus` | Driver 5.17, no node | Partial | Tested: H.264, H.265 and MPEG-2, bit-exact; 1080p H.264 at 105 fps, H.265 at 153 fps; JPEG with 4:2:0 output (4:2:2 and 4:4:4 are converted). Missing: MPEG-1/4, H.263, VC-1, JPEG encoding |
| Audio codec | Stereo DAC, ADCs; microphone, line and FM inputs | `sun4i-codec` | No | Partial | Tested on 7.4: playback on the two speaker amplifiers (line outputs, amplifier enable on PG15), 48 kHz and 44.1 kHz at the right rate. The driver has only the line outputs: no headphone socket, no microphones, no line or FM input |
| I2S/PCM | 2 interfaces, TDM up to 16 channels | `sun4i-i2s` | 6.3 | Not enabled | - |
| Digital microphones (DMIC) | Up to 8 | `sun50i-dmic` | 6.3 | Not enabled | - |
| S/PDIF (OWA) | Digital sound output | `sun4i-spdif` | No | Missing | No D1/T113 variant or node |
| USB | 1 OTG port, 1 host port | `musb-sunxi`, EHCI/OHCI | 6.3 | Tested | OTG as a network gadget, host port with the on-board hub |
| SD/MMC | 3 controllers: SD 3.0, SDIO 3.0, eMMC 5.0 | `sunxi-mmc` | 6.3 | Partial | Tested: eMMC. The TF slot is not confirmed |
| Ethernet (EMAC) | 10/100/1000, RGMII and RMII | `dwmac-sun8i` | 6.3 | Tested | YT8531C PHY. Tested on 7.4 at 1 Gbit/s: 100 MB in each direction unchanged, no lost pings. Sending at 1 Gbit/s needs the RGMII pins at 40 mA and a PHY transmit delay of 0.6 to 1.95 ns (measured); the device tree sets 1.2 ns. The 6.18.42 image lacks this fix and sends at 100 Mbit/s only |
| CAN | 2 controllers, CAN 2.0A/B | `sun4i_can` | 6.6 | Not tested | - |
| UART | 6 | `8250_dw` | 6.3 | Partial | Tested: UART0 (console). RS-485 on UART3 and UART4 not tested |
| I2C (TWI) | 4 | `i2c-mv64xxx` | 6.3 | Not tested | Clock chip on I2C3; touch on I2C2, off with composite |
| SPI | 2, one with a display mode (DBI) | `spi-sun6i` | 6.5 | Not enabled | DBI mode has no driver |
| PWM | 8 channels, input capture | `pwm-sun8i` | No | Not enabled | Aleksandr Shubin's driver; the backlight is a GPIO here |
| GPADC | 1 channel in the manual, 12-bit | `sun20i-gpadc-iio` | 6.6 | Not tested | - |
| Key ADC (LRADC) | Resistor-ladder keys | `sun4i-lradc-keys` | 5.19 (driver) | Not tested | The node is in the board's device tree |
| Touch ADC (TPADC) | 4-wire resistive touch, 4 inputs | - | No | Missing | - |
| Infrared (CIR) | Receiver and transmitter | - | No | Missing | No node for either |
| LED controller (LEDC) | Up to 1024 addressable LEDs | `leds-sun50i-a100` | 7.0 | Not enabled | - |
| Temperature sensor (THS) | 1 sensor in the CPU | `sun8i_thermal` | 7.0 | Not tested | - |
| Crypto engine (CE) | AES, DES, hashes, RSA, random numbers | `sun8i-ce` | 6.4 | Not tested | - |
| IOMMU | For the video and display blocks | - | No | Missing | `sun50i-iommu` has no D1/T113 variant |
| Watchdog, SoC clock (RTC) | - | `sunxi_wdt`, `rtc-sun6i` | 6.3 | Partial | Tested: watchdog (it does the reboot). The SoC clock has no backup battery |

On the board, outside the SoC: the RTL8733BU module's Bluetooth works as
`hci0`; its Wi-Fi has no mainline driver.

## Composite output

- The composite output runs on mixer 0, which is set to YUV output
  (`allwinner,yuv-output`).
- The VI plane is the primary plane, with its colour converter doing
  RGB to BT.601.
- The UI plane is an overlay that takes only AYUV/XYUV8888, passed
  through unchanged. The blender is linear, so blending in YUV gives the
  same result as in RGB.
- Measured dead ends:
  - The DE2 output colour converter at mixer+0xB0000 does not exist on
    the T113.
  - Any setting of the TV TCON's colour enhancement unit turns the
    picture green.

### Monochrome

`sunxi-7.4` has the TV mode `Mono` (not in the 6.18 image, and not tested
on a screen yet): 480i, 576i, 240p and 288p without the colour burst and
the colour. In a composite signal the colour is a pattern on top of the
picture, so a monochrome CRT shows finer detail without it.

```
video=Composite-1:720x480ie,tv_mode=Mono
```

The same "TV mode" property of the connector switches it at run time.

## LEHU on 7.4

Tested on 2026-12-27 with the installed LEHU, over SSH, without a phone:

- The UI comes up on the composite output; its display test runs
  without errors.
- LEHU finds the video engine by itself (it is `/dev/video2` on 7.4;
  `/dev/video0` is the rotation core and `/dev/video1` the TV decoder).
  H.264 and H.265 at 720x480 and 60 frames a second: no frame dropped.
- Both inputs of the TV decoder open and stream. No camera was
  connected.
- Bluetooth is up. The speakers play.

Not tested: CarPlay and Android Auto with a phone, a camera picture in
LEHU. Missing: a driver for the board's Wi-Fi chip, so no wireless
CarPlay.

The kernel needs options that `sunxi_defconfig` of 7.4 no longer turns
on: `IPV6` (CarPlay's sockets), `UHID` (Bluetooth keyboards),
`USB_IPHETH` and the HID vendor drivers. They are in the board's
fragment (see [building.md](../building.md)).

## Video engine

The T113 engine has no SRAM section to claim, so the cedrus SRAM claim
is optional (6.18 patch 0012). The video engine node (patch 0013) follows the
one Samuel Holland posted in 2023, which never reached mainline. CMA is
128 MiB: 1080p allocations failed at 32.

## Storage numbering

Linux numbers MMC devices from the device tree aliases, so the eMMC is
always `mmcblk1`, whatever card is in the slot.
