# geminipda-drm: zero-copy scanout (design, 2026-12-14)

Status: implemented behind `zero_copy` (default **off**), built, **not yet
tested on the device**. Branch `geminipda-zero-copy` (local).

## Problem

KWin (Panfrost via kmsro) renders every frame into a dumb buffer of
geminipda-drm. The driver then copies the whole frame (1080x2160x4 = 9.3 MB)
with the CPU into LK's framebuffer, the buffer OVL0 layer 0 scans out:

* measured on the NT36672 unit (2026-12-14, 347 commits): 3.5 ms average,
  14.9 ms maximum, every commit a full frame (`stat_full_frames == stat_commits`);
  earlier measurements 3-8 ms average, up to 21 ms;
* with `chase=1` the commit first waits for the next RDMA0 frame-done and only
  then copies, so the frame is shown one vblank after the commit at best;
* the copy time made KWin miss vblanks, so `/etc/environment` sets
  `KWIN_DRM_OVERRIDE_SAFETY_MARGIN=12000`: KWin starts compositing 12 ms
  before the vblank instead of ~1.5 ms. That is input-to-photon latency too.

Together this is the "one beat late" feel when dragging or tapping.

## What the hardware does (receipts)

* Pipe left running by LK (probe log): OVL0 L0 on, `con=0x21ff`
  (CFMT 2 = 8888 as in memory, AEN=1, alpha 0xff), `pitch=4352`,
  `addr=0x7dfb0000` (LK framebuffer, 0x1f90000 bytes reserved
  "mblock-3-framebuffer"); OVL0 -> ... -> RDMA0 (direct link) -> DSI0, video
  mode (NT36672: MODE 3 burst). RDMA0 frame-done IRQ (INT_STATUS bit 2) runs
  as this driver's hardware vblank: 54 Hz, 18.5 ms period, line counter 2160
  at the IRQ.
* Layer registers (vendor `ddp_reg.h` / `ddp_ovl.c ovl_layer_config()`, 3.18
  mt6797): `L0_CON 0x030` (AEN bit 8, alpha 7:0, CFMT 15:12, BTSW 24),
  `L0_PITCH 0x044` (LSP 15:0 = bytes per line, SUR_ALFA 31:16, CONST_BLD 28),
  `L0_SRC_SIZE 0x038`, `L0_ADDR 0xf40`. Layer n is +0x20*n. The address
  register is 32 bits; with no M4U in this port it holds a physical address.
  LK's layer 3 used pitch 4320, so a non-4352 pitch is fine.
* When the vendor changes layer config in video mode
  (`primary_display.c _cmdq_insert_wait_frame_done_token_mira()`): the CMDQ
  thread waits for `CMDQ_EVENT_DISP_RDMA0_EOF` and
  `CMDQ_EVENT_MUTEX0_STREAM_EOF`, then writes. No shadow registers on this
  SoC (no `*_SHADOW` / bypass-shadow bits in mt6797 dispsys). So the slot is
  the vertical blank right after RDMA0's frame done, which is exactly when
  this driver's vblank IRQ fires. Nothing else (mutex, trigger) is needed in
  video mode: the pipe keeps streaming and picks the new address up on the
  next frame.
* Memory: `CONFIG_DMA_CMA=y`, 96 MiB CMA at 0xfa000000-0xffffffff (below
  4 GiB, ~94 MiB free at runtime). `CONFIG_DRM_GEM_DMA_HELPER` is **not**
  built, only `drm_shmem_helper`, so the DRM GEM DMA helpers cannot be used
  from a module without a kernel rebuild.
* KWin: compositing OpenGL, "Mali-T880 (Panfrost)", output backend DRM on
  card0. Mesa 25 uses kmsro for the unknown KMS driver: scanout buffers are
  `DRM_IOCTL_MODE_CREATE_DUMB` on card0, exported and imported into Panfrost.
  So the buffers KWin flips are this driver's own dumb objects.

## Design

### Buffers

* A minimal contiguous GEM object in the driver (`struct geminipda_bo`):
  `dma_alloc_wc()` (CMA), `drm_gem_private_object_init()`, mmap like
  `drm_gem_dma_mmap()` (write-combined), `get_sg_table` (one segment, for
  the Panfrost import), `vmap` (the WC kernel mapping, used only by the copy
  fallback). The object's `funcs` pointer identifies it.
* `dumb_create`: with `zero_copy=1` and a probe that found the hardware
  usable, a 32 bpp buffer at least the panel size (1080x2160) gets a
  contiguous object, pitch aligned to 64 bytes (4352 for 1080 px, like LK).
  Anything else (small buffers, other bpp, allocation failure, address
  >= 4 GiB) falls back to the existing shmem object.
* Imported dma-bufs stay shmem (`drm_gem_shmem_prime_import_sg_table`), so
  e.g. a client buffer KWin wants to scan out directly still works: copy path.
* Budget: KWin's swapchain is 3-4 buffers = 28-38 MB of the 96 MiB CMA.
  `stat_zc_bos` shows how many are alive, `stat_zc_alloc_fail` the fallbacks.

### Flip and vblank

* `atomic_update`: if the new fb is a contiguous object (8888, pitch <= 0xffff,
  inside the object, address < 4 GiB), no copy: store
  `pend_{addr,pitch,con}` under `flip_lock` and set `commit_flipped`.
  CON is LK's value without AEN (XRGB alpha bytes are undefined; L0 is the
  bottom layer over a black background, so the layer is opaque). PITCH keeps
  LK's upper bits.
* RDMA0 frame-done IRQ: first `geminipda_scanout_latch()` writes CON, PITCH,
  ADDR (address last) if a switch is pending, then `drm_crtc_handle_vblank()`.
  So the flip event armed in `atomic_flush` goes out in the same IRQ that
  switched the buffer, and the buffer is on screen from the frame that starts
  right after.
* `atomic_flush`: when the commit switched L0 the event is always armed
  (even with `refresh_hz=0`).
* `commit_tail`: a commit that switches L0 never chases (the chase sends the
  event a vblank before the switch) and always runs
  `drm_atomic_helper_wait_for_vblanks()`, so `cleanup_planes` only releases
  the old buffer after the IRQ has moved L0 away from it.
* Implicit sync: the atomic helper waits for the dma-resv fences of the new
  fb (Panfrost's render job) before `commit_tail`, as before.

### Tearing

* The switch happens in the vertical blank (~0.9 ms window after frame done,
  120 blank lines). If the IRQ is late (IRQs off longer than the blank), one
  frame shows the top of the old buffer and the rest of the new one; the
  next frame is whole. `stat_flip_line` / `stat_flip_late` record RDMA0's
  line counter right after the write (2160 = still in the blank).
* No buffer is ever written while scanned: KWin only reuses a buffer after
  its flip event, and that event follows the switch away from it.

### DPMS, CRTC off, lastclose, remove

* CRTC disable: L0 off (blank_l0) as before, then any pending switch is
  written at once (no more vblank IRQs).
* Plane disable (compositor removes its fb, KWin exit): LK's buffer is
  cleared (as before) and L0 goes back to it with LK's CON/PITCH. While the
  CRTC is on this goes through the vblank IRQ and the commit waits for it;
  with the CRTC off it is written at once. If L0 is still scanning then
  (first modeset after boot, or blank_l0=0) the driver first polls RDMA0's
  line counter for the vertical blank (<= 25 ms) and writes there; only if
  that times out does it wait one more frame before the old buffer can go.
* DPMS off/on keeps the fb on the plane: L0 just stays on the buffer, off
  while blanked.
* lastclose / remove / shutdown: L0 forced back to LK's buffer and registers
  before the console takes over.

### Suspend / resume, panel off/on

* panel-pm (NT36672 / SSD2092) does not touch OVL. The OVL kept its state
  through sleep so far (blank_l0 and ovl-l3 rely on that); resume compares
  L0 ADDR/PITCH/CON with what the driver set and rewrites them (with a
  warning) if they differ.
* NT36672 panel on/off stops video mode briefly (command-mode window): no
  RDMA0 IRQs then. It runs with the CRTC off (suspend or panel param), so no
  switch is pending.

### Fallback and switches

* `zero_copy` (0644): read at `dumb_create` (new buffers) and at every
  commit. 0 = default: everything as before (shmem buffers, copy, chase);
  the new code only reads registers it already read.
* Turning it off live: contiguous buffers are then copied (from WC memory,
  slower than shmem), and the first such commit copies the whole frame and
  switches L0 back to LK's buffer. KWin keeps its contiguous buffers until it
  re-creates its swapchain.
* Turning it on live affects buffers allocated afterwards (e.g. after a
  KWin restart or a mode/scale change); the clean A/B is a module option +
  reboot.
* Not available (log "zero-copy unavailable"): no OVL0 node, L0 not on LK's
  buffer at probe, or software vblank. Then only the copy path exists.

### Stats (`/sys/module/geminipda_drm/parameters/`)

`stat_zc_commits` (commits shown without copy), `stat_flips` (switches done
in the IRQ), `stat_flip_late`, `stat_flip_line`, `stat_zc_copies` (commits
copied while zero_copy=1), `stat_zc_bos`, `stat_zc_alloc_fail`; the old
`stat_commits` / `stat_copy_us_*` count only copies.

## Expected effect

* Commit cost: ~3.5 ms (up to 15-21 ms) CPU copy -> a few register writes.
* Latency: chase+copy shows a frame one vblank after the commit plus the
  copy; zero-copy shows it at the first vblank after the GPU fence.
* `KWIN_DRM_OVERRIDE_SAFETY_MARGIN=12000` is then no longer needed for the
  copy; try the KWin default (remove the line) or a small value. That alone
  removes ~10 ms of KWin's pipeline latency.
* DRAM traffic: no 9.3 MB read + write per frame (~1 GB/s at 54 fps).

## Risks

* OVL reading from CMA at 0xfa000000: physical addressing works for LK's
  buffer (0x7dfb0000); an EMI MPU region over CMA would show up as a blank
  or garbage screen and an EMI MPU violation in dmesg. SSH stays usable.
* Late IRQ -> one torn frame (see stats).
* CMA fragmentation after long uptime -> shmem fallback (copy), visible in
  `stat_zc_alloc_fail`.
