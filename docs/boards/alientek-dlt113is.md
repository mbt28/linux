# Alientek ATK-DLT113IS

- **SoC:** Allwinner T113-i (sun8i R528): dual Cortex-A7, 256 or 512 MiB
  DDR3.
- **Storage:** eMMC and a TF card.
- **Device tree:** in tree on `sunxi-7.4`, on mainline's `sun8i-t113s.dtsi`. There are three variants: plain,
  `-lvds` and `-composite`.
- **Branch:** `sunxi-7.4`. It builds, but has not booted on this board yet.
  The image in use has 6.18.42 with the 17 patches in the OS repo
  (`patches/linux-dlt113is`), and the table below is from that kernel.

## What works

| Block | State |
|---|---|
| Composite out (TV encoder) | Tested: NTSC and PAL, 240p/288p, NTSC is the default |
| Video engine (cedrus) | Tested: H.264, H.265, MPEG-2 bit-exact; 1080p H.264 105 fps, H.265 153 fps |
| JPEG decode (cedrus) | Tested: 4:2:0 output; the T113 engine turns 4:2:2/4:4:4 into 4:2:0 |
| LVDS | Built, not tested (no panel attached) |
| Wi-Fi (RTL8733BU) | No mainline driver |
| Bluetooth (RTL8733BU) | Works as hci0 |
| Sound | No sound card yet |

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

## Video engine

The T113 engine has no SRAM section to claim, so the cedrus SRAM claim
is optional (6.18 patch 0012). The video engine node (patch 0013) follows the
one Samuel Holland posted in 2023, which never reached mainline. CMA is
128 MiB: 1080p allocations failed at 32.

## Storage numbering

Linux numbers MMC devices from the device tree aliases, so the eMMC is
always `mmcblk1`, whatever card is in the slot.
