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
