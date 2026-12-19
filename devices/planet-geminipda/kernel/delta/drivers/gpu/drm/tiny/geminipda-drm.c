// SPDX-License-Identifier: GPL-2.0
/*
 * geminipda-drm - expose the Gemini PDA's bootloader framebuffer as DRM/KMS
 *
 * The LK (Little Kernel) bootloader initialises the NT36672 FHD DSI panel
 * and leaves a framebuffer in DRAM, announced via /chosen atag,videolfb
 * (see geminipda-fb.c for the full atag description).  That buffer is a
 * plain 1080x2160 portrait surface with a 1088-pixel (4352-byte) row
 * pitch, scanned out by the MediaTek OVL.  Until now the only userspace
 * access was the fbdev/dma-buf device (/dev/gemfb) that gemwl composites
 * into.
 *
 * This driver instead presents the same memory as a normal KMS device:
 * /dev/dri/card0 with one CRTC, one primary plane and one DSI connector.
 * That makes the display stack standard, so ordinary Wayland compositors
 * (GNOME Shell/mutter, KWin, …) can drive it without a bespoke
 * framebuffer client.  Modelled on drivers/gpu/drm/tiny/simpledrm.c.
 *
 * Design notes / receipts:
 *
 *  - The panel is physically mounted so that a landscape desktop must be
 *    rendered rotated 90 degrees into this portrait buffer.  Rather than
 *    rotate in the kernel, the driver advertises the standard DRM
 *    "panel orientation" connector property (default Left Side Up = 90,
 *    module parameter panel_orientation).  Mutter's native backend maps
 *    LEFT_UP -> MTK_MONITOR_TRANSFORM_90 and, because our CRTC advertises
 *    no hardware rotation, renders the rotated scene itself — the same
 *    transform gemwl applies with -t 90 today.  Receipts:
 *    mutter-50.4 src/backends/native/meta-kms-connector.c
 *    set_panel_orientation() and meta-renderer-native.c
 *    calculate_view_transform().
 *
 *  - The connector is DRM_MODE_CONNECTOR_DSI so that mutter treats it as
 *    a built-in panel (meta_output_info_is_builtin(), mutter
 *    src/backends/meta-output.c).
 *
 *  - The plane is a shadow plane (DRM_GEM_SHADOW_PLANE_HELPER_FUNCS):
 *    the compositor renders into its own GEM buffer and this driver
 *    blits that into the fixed scanout memory on every atomic update,
 *    exactly like simpledrm.
 *
 *  - The alpha byte is made opaque by the blit itself.  LK leaves the
 *    buffer in eBGRA8888 (byte3 = alpha) and the OVL/scanout path has
 *    been observed to render ARGB8888 content black when the alpha byte
 *    is not 0xff (pkgs/gemwl/gemwl.c "ARGB8888 renders BLACK … panfrost
 *    silently fails").  The primary plane advertises XRGB8888, because
 *    the DRM core's drm_fb_build_fourcc_list() strips the alpha channel
 *    from the native ARGB8888 format ("primary planes usually don't
 *    support alpha").  fb->format is therefore always XRGB8888 while the
 *    scanout format here is ARGB8888, so drm_fb_blit() takes its
 *    XRGB8888 -> ARGB8888 conversion path, which fills alpha with 0xff
 *    as part of the copy (drm_fb_xrgb8888_to_argb8888_line()).  No
 *    separate alpha pass is needed or wanted: the original per-pixel
 *    writeb() loop ran 2.3M barriered byte stores per full-screen update
 *    in the DRM commit worker and pinned it at ~100 % CPU.  [2026-09-10;
 *    rewritten 2026-09-10k]
 *
 *  - Fast single-pass copy + damage-scoped cache sync.  [2026-10-03,
 *    gemini-debian Plasma investigation]  perf under KWin showed the
 *    generic drm_fb_blit() path costing ~20 ms per commit for a small
 *    window (es2gears ~28 fps on glass): __drm_fb_xfrm ~45 %, its line
 *    buffer memmove + __memcpy_toio ~35 %, and the whole-object cache
 *    clean+invalidate of 509bd9e ~20 %.  For XRGB/ARGB8888 sources the
 *    copy is now one loop per damaged row: 8-byte loads, alpha forced to
 *    0xff with one OR per two pixels, 8-byte stores straight into the WC
 *    scanout (memcpy-speed; plain copy of a full frame ≈ 7 ms at the
 *    measured 2.8 GB/s).  The cache sync from 509bd9e (reverted in
 *    063585d) is back but limited to the byte range actually copied:
 *    the GPU renders into our shmem objects with non-coherent DMA while
 *    the blit reads them through a cached vmap, so stale lines are
 *    possible in principle (the X "residue" turned out to be X damage,
 *    not this).  Live switches (/sys/module/geminipda_drm/parameters):
 *    fast_copy, cache_sync; per-commit stats stat_* (copy time incl.
 *    sync, pixels copied, full-frame count) for measuring without
 *    ftrace.  No hardware register is touched (CORE RULE 5).
 *
 *  - Software vblank at refresh_hz (default 60) so flips complete at
 *    panel rate instead of copy rate.  [2026-10-03] See the comment above
 *    geminipda_drm_vblank_tick().
 *
 *  - Hardware vblank + vblank-aligned copy ("vsync1", 2026-10-07).  The
 *    panel runs in DSI VIDEO mode (vendor LCM aeon_ssd2092_fhd_dsi_solomon:
 *    SYNC_PULSE_VDO_MODE): RDMA0 reads the LK buffer from DRAM every frame
 *    and raises its frame-done interrupt (INT_STATUS bit 2, vendor
 *    ddp_irq.c; the vendor kernel maps DISP_PATH_EVENT_IF_VSYNC to
 *    DDP_IRQ_RDMA0_DONE).  When the DT node points at disp_rdma0
 *    (mediatek,rdma) this driver takes that interrupt as its vblank.  The
 *    ONLY registers this driver writes are RDMA0 INT_ENABLE (its own bit or
 *    0; LK leaves 0x3f), INT_STATUS (write-0-to-clear) and OVL0 SRC_CON
 *    bit 3 (see "ovl-l3" below) — no panel, DSI or mutex state.  Measured 2026-10-07: 59.17 Hz (16.90 ms), video
 *    sync-pulse, 120 blank lines (~0.89 ms).  A
 *    probe-time self-test falls back to the software vblank if the
 *    interrupt is silent or storms.
 *    With chase=1 the commit waits for the next frame-done, completes the
 *    flip with that vblank's timestamp and then copies: a full-frame copy
 *    (~7 ms) outruns the scan (~16 ms for 2160 lines), so when it starts in
 *    the vertical blank the beam never overtakes it and the frame is shown
 *    whole — no tearing, no second buffer.  OVL0 (mediatek,ovl) is read
 *    to log which layer scans out the LK buffer (for the later page-flip /
 *    zero-copy steps).
 *
 *  - OVL0 layer 3 off ("ovl-l3", 2026-10-12).  LK leaves a second OVL0
 *    layer enabled on top of ours: L3 = vram page 1 (fb + 0x908000), pitch
 *    4320, fully transparent (0 of 2332800 px with alpha != 0, checked with
 *    bin/scanout-idle-test.py).  It still costs a second full-frame DRAM
 *    read every frame, screen on or blanked (video mode keeps scanning):
 *    ~20 mA in a 4-round on/off A/B.  With ovl_l3_off=1 (default) probe
 *    clears SRC_CON bit 3 if L3 points into LK's vram, is not the layer
 *    showing fb_base, and a sample of its rows is transparent; remove and
 *    shutdown put LK's SRC_CON back.  Nothing visible changes.
 *
 *  - OVL0 layer 0 off while the display is off ("blank-l0", 2026-10-13).
 *    Video mode keeps RDMA0/DSI scanning while blanked, and L0 is then the
 *    only DRAM reader of the pipe (RDMA0 is direct-link).  With blank_l0=1
 *    (default) CRTC disable clears SRC_CON bit 0 (OVL outputs its black
 *    background; DSI timing, RDMA0 and its vblank IRQ keep running) and
 *    CRTC enable sets it again — only if probe saw L0 on and showing
 *    fb_base.  devmem A/B, screen lit: ~50-90 mA.  Also a prerequisite for
 *    SPM DRAM self-refresh (claude/idle-power.md, SPM step 3).  remove /
 *    shutdown turn L0 back on.
 *
 *  - Zero-copy scanout ("zc", 2026-12-14; docs/geminipda-zero-copy.md).
 *    With zero_copy=1 (default 0 = everything above, unchanged) dumb
 *    buffers that can be a whole-screen scanout are allocated physically
 *    contiguous from CMA (dma_alloc_wc; this kernel has no
 *    DRM_GEM_DMA_HELPER, so a minimal GEM object lives here).  KWin/
 *    Panfrost allocate their scanout buffers that way (kmsro: dumb buffer
 *    on card0, imported into the GPU).  A commit on such a buffer is not
 *    copied: OVL0 L0's ADDR/PITCH (and CON without AEN: XRGB alpha is
 *    undefined) are pointed at it in the RDMA0 frame-done IRQ — the
 *    vendor's video-mode slot (primary_display.c waits RDMA0_EOF +
 *    MUTEX0_STREAM_EOF before writing OVL config) — and the flip event and
 *    the release of the old buffer follow that same vblank.  Everything
 *    else (imported/shmem buffers, CMA exhausted, zero_copy switched off
 *    live) takes the copy path into LK's buffer, which first switches L0
 *    back to it with a full-frame copy.  CRTC/plane disable, lastclose,
 *    remove and shutdown put L0 back on LK's buffer.  Writes: OVL0 L0
 *    CON/PITCH/ADDR only.
 *
 * CORE RULE 5: LK initialises the panel at boot.  The one exception is
 * panel-pm (2026-10-21, user-approved): the stock vendor off/on sequence
 * for suspend, re-sending the vendor init table through LK's running DSI
 * setup, with fail-to-off safeguards (see the comment above
 * geminipda_panel_off()).  It is inert unless the DT links it and
 * panel_suspend or the "panel" parameter asks for it.  The
 * banned mediatek-drm/mtk-mmsys/DSI-PHY stack (which WOULD re-drive the
 * panel) stays excluded — see devices/planet-geminipda/kernel/default.nix.
 */

#include <linux/backlight.h>
#include <linux/dma-mapping.h>
#include <linux/delay.h>
#include <linux/hrtimer.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/scatterlist.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/mutex.h>
#include <linux/regmap.h>
#include <asm/unaligned.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_fbdev_generic.h>
#include <drm/drm_format_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_plane_helper.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_vblank.h>

#define DRIVER_NAME	"geminipda-drm"
#define DRIVER_DESC	"Gemini PDA (MT6797) LK framebuffer DRM/KMS driver"
#define DRIVER_DATE	"20261007"
#define DRIVER_MAJOR	1
#define DRIVER_MINOR	0

/*
 * LK panel geometry.  1080x2160 native, ALIGN(1080,32) = 1088 px
 * (4352 B) row pitch, eBGRA8888 == Linux a8r8g8b8 == DRM ARGB8888.
 * Receipts: geminipda-fb.c header (verified on glass 2026-08-31).
 */
#define GEMINIPDA_DRM_WIDTH	1080
#define GEMINIPDA_DRM_HEIGHT	2160
#define GEMINIPDA_DRM_PITCH	(1088 * 4)
#define GEMINIPDA_DRM_FORMAT	DRM_FORMAT_ARGB8888
/* ~5.99" diagonal -> 68 x 136 mm (portrait native). */
#define GEMINIPDA_DRM_WIDTH_MM	68
#define GEMINIPDA_DRM_HEIGHT_MM	136

/*
 * Physical mounting of the panel.  DRM_MODE_PANEL_ORIENTATION_LEFT_UP
 * reproduces gemwl's default output transform of 90 degrees.  Override
 * on the kernel command line with geminipda-drm.panel_orientation=<0..3>
 * (0=normal, 1=upside-down, 2=left-up, 3=right-up) if the glass is
 * rotated/flipped on a given unit.
 */
static int panel_orientation = DRM_MODE_PANEL_ORIENTATION_LEFT_UP;
module_param(panel_orientation, int, 0444);
MODULE_PARM_DESC(panel_orientation,
	"Panel mounting: 0=normal, 1=upside-down, 2=left-up, 3=right-up");

/* Live A/B switches (see the 2026-10-03 note in the file header). */
static bool fast_copy = true;
module_param(fast_copy, bool, 0644);
MODULE_PARM_DESC(fast_copy,
	"Single-pass XRGB/ARGB8888 scanout copy (0 = generic drm_fb_blit)");

static bool cache_sync = true;
module_param(cache_sync, bool, 0644);
MODULE_PARM_DESC(cache_sync,
	"Clean+invalidate the CPU cache over the copied range before the blit");

/*
 * Per-commit statistics, read-only except stat_copy_us_max (write 0 to
 * reset).  Average copy time over an interval = delta(stat_copy_us_total)
 * / delta(stat_commits).  "Copy" includes the cache sync.
 */
static unsigned long stat_commits;
module_param(stat_commits, ulong, 0444);
static unsigned long stat_copy_us_total;
module_param(stat_copy_us_total, ulong, 0444);
static unsigned int stat_copy_us_last;
module_param(stat_copy_us_last, uint, 0444);
static unsigned int stat_copy_us_max;
module_param(stat_copy_us_max, uint, 0644);
static unsigned int stat_px_last;
module_param(stat_px_last, uint, 0444);
static unsigned long stat_full_frames;
module_param(stat_full_frames, ulong, 0444);

/*
 * Display engine registers (vendor ddp_reg.h, gemian/gemini-linux-kernel-3.18
 * drivers/misc/mediatek/video/mt6797/dispsys; same layout as mainline
 * mtk_disp_rdma.c / mtk_disp_ovl.c).  Only RDMA_INT_ENABLE / RDMA_INT_STATUS
 * and OVL_SRC_CON (layer 3 and layer 0 enable bits only) are ever written.
 */
#define RDMA_INT_ENABLE		0x000
#define RDMA_INT_STATUS		0x004	/* write 0 to clear (vendor writes ~sta) */
#define RDMA_GLOBAL_CON		0x010	/* bit0 engine enable, bit1 memory mode */
#define RDMA_SIZE_CON_0		0x014
#define RDMA_SIZE_CON_1		0x018
#define RDMA_OUT_LINE_CNT	0x0fc
#define OVL_STA			0x000	/* bit 0: busy (vendor DISP_REG_OVL_STA) */
#define OVL_SRC_CON		0x02c
#define OVL_L_CON(n)		(0x030 + 0x20 * (n))
#define OVL_L_PITCH(n)		(0x044 + 0x20 * (n))
#define OVL_L_ADDR(n)		(0xf40 + 0x20 * (n))
#define OVL_L_SRC_SIZE(n)	(0x038 + 0x20 * (n))
#define OVL_CON_AEN		BIT(8)	/* per-pixel alpha (L_CON_FLD_AEN) */
#define OVL_PITCH_LSP		0xffffU	/* L_PITCH_FLD_LSP: bytes per line */
#define OVL_L3			3

/* ovl-l3: switch off LK's transparent OVL0 layer 3 (applies at probe). */
static bool ovl_l3_off = true;
module_param(ovl_l3_off, bool, 0444);
MODULE_PARM_DESC(ovl_l3_off,
	"Disable LK's transparent OVL0 layer 3 (saves a full-frame DRAM read per frame; default on)");

/* blank-l0: OVL0 layer 0 off while the CRTC is off (see the header). */
static bool blank_l0 = true;
module_param(blank_l0, bool, 0644);
MODULE_PARM_DESC(blank_l0,
	"Switch OVL0 layer 0 (the LK scanout layer) off while the display is off: no DRAM scanout when blanked (default on)");

/* Hardware vblank (vsync1).  hw_vblank / vblank_irq_bit apply at probe. */
static bool hw_vblank = true;
module_param(hw_vblank, bool, 0444);
MODULE_PARM_DESC(hw_vblank,
	"Use RDMA0's frame interrupt as vblank when the DT provides it (default on)");

static unsigned int vblank_irq_bit = 2;
module_param(vblank_irq_bit, uint, 0444);
MODULE_PARM_DESC(vblank_irq_bit,
	"RDMA0 INT_STATUS bit used as vblank: 2 = frame done (default), 1 = frame start");

static bool chase = true;
module_param(chase, bool, 0644);
MODULE_PARM_DESC(chase,
	"With hw vblank: start each copy at frame-done so it stays ahead of the scan");

/* hw vblank statistics (read-only) */
static unsigned long stat_vblank_irqs;
module_param(stat_vblank_irqs, ulong, 0444);
static unsigned int stat_irq_line;	/* RDMA0 OUT_LINE_CNT seen in the IRQ */
module_param(stat_irq_line, uint, 0444);
static unsigned int stat_chase_line;	/* OUT_LINE_CNT when a chased copy starts */
module_param(stat_chase_line, uint, 0444);
static unsigned int stat_chase_line_max;	/* write 0 to reset */
module_param(stat_chase_line_max, uint, 0644);
static unsigned long stat_chased;
module_param(stat_chased, ulong, 0444);
static unsigned int stat_hw_period_us;	/* measured at probe */
module_param(stat_hw_period_us, uint, 0444);

/* Zero-copy scanout ("zc", see the header).  Live: applies to new buffers / commits. */
static bool zero_copy;
module_param(zero_copy, bool, 0644);
MODULE_PARM_DESC(zero_copy,
	"Scan out contiguous dumb buffers directly (OVL0 L0 flip at vblank) instead of copying (default off)");

static unsigned long stat_flips;	/* L0 switched in the vblank IRQ */
module_param(stat_flips, ulong, 0444);
static unsigned long stat_flip_late;	/* ... with RDMA0 already scanning the next frame */
module_param(stat_flip_late, ulong, 0444);
static unsigned int stat_flip_line;	/* RDMA0 OUT_LINE_CNT right after the last switch */
module_param(stat_flip_line, uint, 0444);
static unsigned long stat_flip_ovl_busy;	/* OVL0 STA busy at the switch (vendor: error) */
module_param(stat_flip_ovl_busy, ulong, 0444);
static unsigned long stat_zc_commits;	/* commits shown without a copy */
module_param(stat_zc_commits, ulong, 0444);
static unsigned long stat_zc_copies;	/* commits copied while zero_copy was on */
module_param(stat_zc_copies, ulong, 0444);
static atomic_t zc_bos = ATOMIC_INIT(0);	/* live contiguous buffers */
module_param_named(stat_zc_bos, zc_bos.counter, int, 0444);
static unsigned long stat_zc_alloc_fail;	/* contiguous allocation failed: shmem instead */
module_param(stat_zc_alloc_fail, ulong, 0444);

struct geminipda_drm_device {
	struct drm_device dev;
	struct drm_plane primary_plane;
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;
	const struct drm_format_info *format;
	unsigned int pitch;
	void __iomem *screen_base;
	struct drm_display_mode mode;
	u32 formats[4];
	/* Software vblank (see geminipda_drm_vblank_tick()). */
	struct hrtimer vblank_timer;
	u64 vblank_period_ns;
	bool vblank_on;
	/* Hardware vblank (RDMA0 frame interrupt), see vsync1 in the header. */
	void __iomem *rdma;
	int rdma_irq;
	u32 rdma_inten_orig;
	bool hw;		/* RDMA0 IRQ is the vblank source */
	bool drm_ready;		/* vblank core initialised: IRQ may report */
	ktime_t hw_last;	/* timestamp of the last frame interrupt */
	unsigned int selftest_irqs;
	ktime_t selftest_first;
	/* OVL0 (mediatek,ovl), see ovl-l3 in the header. */
	void __iomem *ovl;
	u32 ovl_src_orig;
	bool ovl_l3_cleared;	/* SRC_CON bit 3 cleared by us: restore on exit */
	bool ovl_l0_ours;	/* probe: L0 on and showing fb_base -> blank_l0 may use it */
	bool ovl_l0_off;	/* SRC_CON bit 0 cleared by blank_l0 */
	bool crtc_on;		/* CRTC enabled (backlight wanted) */
	/* Zero-copy scanout, see "zc" in the header.  flip_lock guards pend_* / cur_*. */
	bool zc_ok;		/* probe: OVL0 L0 is LK's, hw vblank works */
	u32 lk_addr;		/* LK's buffer (fb_base) */
	u32 l0_con_lk, l0_pitch_lk;	/* LK's L0 CON / PITCH */
	spinlock_t flip_lock;
	bool flip_pending;	/* pend_* go to L0 in the next vblank IRQ */
	u32 pend_addr, pend_pitch, pend_con;
	u32 cur_addr, cur_pitch, cur_con;	/* L0 now, or after the pending switch */
	bool commit_flipped;	/* this commit queued a switch: wait for its vblank */
	/* Panel off/on, see "panel-pm" above geminipda_panel_off(). */
	bool panel_ok;		/* probe found everything: panel-pm usable */
	int panel_state;	/* PANEL_ON / PANEL_OFF / PANEL_FAILED */
	bool panel_abort;	/* set by the guard timer */
	bool panel_resume_on;	/* suspend switched it off: switch on in resume */
	int panel_kind;		/* PANEL_SSD2092 / PANEL_NT36672 (LK lcm name) */
	void __iomem *dsi;
	struct regmap *mmsys;
	struct i2c_client *bias;
	struct gpio_desc *enp, *enn;
	u8 bias_vpos, bias_vneg;	/* LK's values, read at probe */
	struct hrtimer panel_guard;
};

static struct geminipda_drm_device *
geminipda_drm_device_of_dev(struct drm_device *dev)
{
	return container_of(dev, struct geminipda_drm_device, dev);
}

/*
 * Contiguous scanout buffer ("zc").  A minimal drm_gem_dma_object: this
 * kernel is built without DRM_GEM_DMA_HELPER, and shmem objects (the copy
 * path, and every imported dma-buf) must keep working next to these.
 * dma_alloc_wc() takes ~9 MB from CMA (96 MiB at 0xfa000000, below 4 GiB:
 * OVL L_ADDR is 32 bits and the display reads physical addresses here).
 */
struct geminipda_bo {
	struct drm_gem_object base;
	void *vaddr;		/* write-combined kernel mapping */
	dma_addr_t dma_addr;
};

static const struct drm_gem_object_funcs geminipda_bo_funcs;

static struct geminipda_bo *geminipda_bo_of(struct drm_gem_object *obj)
{
	if (!obj || obj->funcs != &geminipda_bo_funcs)
		return NULL;
	return container_of(obj, struct geminipda_bo, base);
}

static void geminipda_bo_free(struct drm_gem_object *obj)
{
	struct geminipda_bo *bo = container_of(obj, struct geminipda_bo, base);

	if (bo->vaddr)
		dma_free_wc(obj->dev->dev, obj->size, bo->vaddr, bo->dma_addr);
	drm_gem_object_release(obj);
	kfree(bo);
	atomic_dec(&zc_bos);
}

static void geminipda_bo_print_info(struct drm_printer *p, unsigned int indent,
				    const struct drm_gem_object *obj)
{
	const struct geminipda_bo *bo = container_of_const(obj, struct geminipda_bo, base);

	drm_printf_indent(p, indent, "dma_addr=%pad\n", &bo->dma_addr);
	drm_printf_indent(p, indent, "vaddr=%p\n", bo->vaddr);
}

/* Exported to Panfrost (kmsro imports our dumb buffers): one segment. */
static struct sg_table *geminipda_bo_get_sg_table(struct drm_gem_object *obj)
{
	struct geminipda_bo *bo = container_of(obj, struct geminipda_bo, base);
	struct sg_table *sgt;
	int ret;

	sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);
	if (!sgt)
		return ERR_PTR(-ENOMEM);
	ret = dma_get_sgtable(obj->dev->dev, sgt, bo->vaddr, bo->dma_addr, obj->size);
	if (ret) {
		kfree(sgt);
		return ERR_PTR(ret);
	}
	return sgt;
}

static int geminipda_bo_vmap(struct drm_gem_object *obj, struct iosys_map *map)
{
	iosys_map_set_vaddr(map, container_of(obj, struct geminipda_bo, base)->vaddr);
	return 0;
}

/* As drm_gem_dma_mmap(): write-combined, the fake offset removed. */
static int geminipda_bo_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
	struct geminipda_bo *bo = container_of(obj, struct geminipda_bo, base);

	vma->vm_pgoff -= drm_vma_node_start(&obj->vma_node);
	vm_flags_mod(vma, VM_DONTEXPAND, VM_PFNMAP);
	vma->vm_page_prot = pgprot_writecombine(vm_get_page_prot(vma->vm_flags));
	return dma_mmap_wc(obj->dev->dev, vma, bo->vaddr, bo->dma_addr,
			   vma->vm_end - vma->vm_start);
}

static const struct vm_operations_struct geminipda_bo_vm_ops = {
	.open = drm_gem_vm_open,
	.close = drm_gem_vm_close,
};

static const struct drm_gem_object_funcs geminipda_bo_funcs = {
	.free = geminipda_bo_free,
	.print_info = geminipda_bo_print_info,
	.get_sg_table = geminipda_bo_get_sg_table,
	.vmap = geminipda_bo_vmap,
	.mmap = geminipda_bo_mmap,
	.vm_ops = &geminipda_bo_vm_ops,
};

static struct geminipda_bo *geminipda_bo_create(struct drm_device *dev, size_t size)
{
	struct geminipda_bo *bo;
	struct drm_gem_object *obj;
	int ret;

	bo = kzalloc(sizeof(*bo), GFP_KERNEL);
	if (!bo)
		return ERR_PTR(-ENOMEM);
	obj = &bo->base;
	obj->funcs = &geminipda_bo_funcs;
	drm_gem_private_object_init(dev, obj, size);
	atomic_inc(&zc_bos);	/* geminipda_bo_free() drops it */

	ret = drm_gem_create_mmap_offset(obj);
	if (!ret) {
		bo->vaddr = dma_alloc_wc(dev->dev, size, &bo->dma_addr,
					 GFP_KERNEL | __GFP_NOWARN);
		if (!bo->vaddr)
			ret = -ENOMEM;
		else if (bo->dma_addr + size > SZ_4G)
			ret = -ERANGE;	/* OVL L_ADDR is 32 bits */
	}
	if (ret) {
		drm_gem_object_put(obj);
		return ERR_PTR(ret);
	}
	return bo;
}

/*
 * With zero_copy on, whole-screen 32 bpp dumb buffers come from CMA, with
 * the stock gralloc / LK pitch: ALIGN(width, 32) pixels (1080 -> 1088 px =
 * 4352 bytes; stock dumpsys SurfaceFlinger "1080x2160:1088").  Anything
 * else, or a failed allocation, is the usual shmem object and simply takes
 * the copy path.
 */
static int geminipda_drm_dumb_create(struct drm_file *file, struct drm_device *dev,
				     struct drm_mode_create_dumb *args)
{
	struct geminipda_drm_device *sdev = geminipda_drm_device_of_dev(dev);
	struct geminipda_bo *bo;
	u32 pitch;
	int ret;

	if (!sdev->zc_ok || !READ_ONCE(zero_copy) || args->bpp != 32 ||
	    args->width < sdev->mode.hdisplay || args->height < sdev->mode.vdisplay ||
	    args->width > OVL_PITCH_LSP / 4 - 32)
		return drm_gem_shmem_dumb_create(file, dev, args);

	pitch = ALIGN(args->width, 32) * 4;
	bo = geminipda_bo_create(dev, PAGE_ALIGN((size_t)pitch * args->height));
	if (IS_ERR(bo)) {
		stat_zc_alloc_fail++;
		drm_dbg(dev, "zero-copy: no contiguous %ux%u buffer (%ld): shmem\n",
			args->width, args->height, PTR_ERR(bo));
		return drm_gem_shmem_dumb_create(file, dev, args);
	}
	args->pitch = pitch;
	args->size = bo->base.size;
	ret = drm_gem_handle_create(file, &bo->base, &args->handle);
	drm_gem_object_put(&bo->base);
	return ret;
}

/*
 * Where L0 must read this plane state's framebuffer, if it can scan it out
 * directly: one of our contiguous buffers, 8888, fitting the 16-bit pitch
 * and the 32-bit address.  The plane is full-screen and unscaled
 * (drm_plane_helper_atomic_check).
 */
static bool geminipda_fb_scanout(struct geminipda_drm_device *sdev,
				 const struct drm_plane_state *ps, u32 *addr, u32 *lsp,
				 bool *aen)
{
	struct drm_framebuffer *fb = ps->fb;
	struct geminipda_bo *bo;
	unsigned int pitch;
	u64 off, end, a;

	if (!sdev->zc_ok || !READ_ONCE(zero_copy) || !fb || !ps->visible)
		return false;
	bo = geminipda_bo_of(drm_gem_fb_get_obj(fb, 0));
	if (!bo)
		return false;
	if (fb->format->format != DRM_FORMAT_XRGB8888 &&
	    fb->format->format != DRM_FORMAT_ARGB8888)
		return false;
	pitch = fb->pitches[0];
	if ((pitch & 3) || pitch > OVL_PITCH_LSP)
		return false;
	off = fb->offsets[0] + (u64)(ps->src.y1 >> 16) * pitch +
	      (u64)(ps->src.x1 >> 16) * 4;
	end = off + (u64)(drm_rect_height(&ps->dst) - 1) * pitch +
	      (u64)drm_rect_width(&ps->dst) * 4;
	if (end > bo->base.size)
		return false;
	a = bo->dma_addr + off;
	if ((a & 15) || bo->dma_addr + end > SZ_4G)
		return false;
	*addr = a;
	*lsp = pitch;
	*aen = fb->format->has_alpha;
	return true;
}

static void geminipda_scanout_write(struct geminipda_drm_device *sdev,
				    u32 addr, u32 pitch, u32 con)
{
	writel(con, sdev->ovl + OVL_L_CON(0));
	writel(pitch, sdev->ovl + OVL_L_PITCH(0));
	writel(addr, sdev->ovl + OVL_L_ADDR(0));
}

/*
 * Point OVL0 L0 at addr (LK's buffer: LK's CON/PITCH; ours: our pitch, AEN
 * as the stock HWC sets it: off for RGBX/XRGB (blend NONE), on for ARGB,
 * mtk_disp_mgr.c _convert_disp_input_to_ovl()).  While the CRTC runs, the registers are written only by the
 * vblank IRQ (geminipda_scanout_latch()), in the vertical blank like the
 * vendor's video-mode config, so a frame never mixes two buffers; returns
 * true then, and the caller's commit waits for that vblank before the old
 * buffer is released.  With the CRTC off they are written now; if L0 is
 * still being scanned (blank_l0=0) wait out the frame that may still read
 * the old buffer.
 */
static bool geminipda_scanout_set(struct geminipda_drm_device *sdev, u32 addr, u32 lsp,
				  bool aen)
{
	bool lk = addr == sdev->lk_addr;
	u32 con = lk ? sdev->l0_con_lk :
		  aen ? sdev->l0_con_lk | OVL_CON_AEN : sdev->l0_con_lk & ~OVL_CON_AEN;
	u32 pitch = (sdev->l0_pitch_lk & ~OVL_PITCH_LSP) | lsp;
	unsigned long flags;
	bool live, moved;

	bool in_blank = true;
	u32 line;

	/*
	 * CRTC off but L0 still scanning (first modeset after boot, or
	 * blank_l0=0): wait for RDMA0's vertical blank (line counter at
	 * vdisplay, as in the frame-done IRQ), at most a frame, and write then.
	 */
	if (!READ_ONCE(sdev->crtc_on) && !sdev->ovl_l0_off && sdev->rdma &&
	    (addr != sdev->cur_addr || lsp != (sdev->cur_pitch & OVL_PITCH_LSP)))
		in_blank = !readl_poll_timeout(sdev->rdma + RDMA_OUT_LINE_CNT, line,
					       (line & 0xffff) >= sdev->mode.vdisplay,
					       100, 25000);

	spin_lock_irqsave(&sdev->flip_lock, flags);
	moved = addr != sdev->cur_addr || pitch != sdev->cur_pitch || con != sdev->cur_con;
	live = READ_ONCE(sdev->crtc_on) && sdev->hw;
	if (moved && live) {
		sdev->pend_addr = addr;
		sdev->pend_pitch = pitch;
		sdev->pend_con = con;
		sdev->flip_pending = true;
	} else if (moved) {
		geminipda_scanout_write(sdev, addr, pitch, con);
		sdev->flip_pending = false;
	}
	sdev->cur_addr = addr;
	sdev->cur_pitch = pitch;
	sdev->cur_con = con;
	spin_unlock_irqrestore(&sdev->flip_lock, flags);

	/* missed the blank: the frame being scanned may still read the old buffer */
	if (moved && !live && !sdev->ovl_l0_off && !in_blank)
		usleep_range(20000, 25000);	/* > one frame (18.5 ms) */
	return moved && live;
}

/*
 * vblank IRQ: apply a pending L0 switch (frame done, vertical blank).  Like
 * the vendor's config (primary_display.c), which backs up OVL STA when it
 * writes and reports "disp ovl status error" in _ovl_fence_release_callback()
 * if the OVL was not idle, count switches that found the OVL busy.
 */
static void geminipda_scanout_latch(struct geminipda_drm_device *sdev)
{
	unsigned int line;

	spin_lock(&sdev->flip_lock);
	if (sdev->flip_pending) {
		if (readl(sdev->ovl + OVL_STA) & 1)
			stat_flip_ovl_busy++;
		geminipda_scanout_write(sdev, sdev->pend_addr, sdev->pend_pitch,
					sdev->pend_con);
		sdev->flip_pending = false;
		line = readl(sdev->rdma + RDMA_OUT_LINE_CNT) & 0xffff;
		WRITE_ONCE(stat_flip_line, line);
		if (line < sdev->mode.vdisplay)
			stat_flip_late++;
		stat_flips++;
	}
	spin_unlock(&sdev->flip_lock);
}

/* CRTC off / resume: no vblank to wait for, apply what is pending now. */
static void geminipda_scanout_apply_now(struct geminipda_drm_device *sdev)
{
	unsigned long flags;

	if (!sdev->zc_ok)
		return;
	spin_lock_irqsave(&sdev->flip_lock, flags);
	if (sdev->flip_pending ||
	    readl(sdev->ovl + OVL_L_ADDR(0)) != sdev->cur_addr ||
	    readl(sdev->ovl + OVL_L_PITCH(0)) != sdev->cur_pitch ||
	    readl(sdev->ovl + OVL_L_CON(0)) != sdev->cur_con)
		geminipda_scanout_write(sdev, sdev->cur_addr, sdev->cur_pitch,
					sdev->cur_con);
	sdev->flip_pending = false;
	spin_unlock_irqrestore(&sdev->flip_lock, flags);
}

static void geminipda_scanout_lk(struct geminipda_drm_device *sdev)
{
	if (sdev->zc_ok && sdev->cur_addr != sdev->lk_addr &&
	    geminipda_scanout_set(sdev, sdev->lk_addr, sdev->l0_pitch_lk & OVL_PITCH_LSP,
				  false))
		sdev->commit_flipped = true;
}

/*
 * Geometry from /chosen.  Kept in sync with geminipda_fb_get_geometry()
 * in drivers/video/fbdev/geminipda-fb.c (that driver and this one are
 * alternative views of the same LK handover).
 */
static int geminipda_drm_get_geometry(u64 *fb_base, u32 *fb_size)
{
	struct device_node *chosen;
	const __be32 *val;
	const u8 *b;
	int len;

	chosen = of_find_node_by_path("/chosen");
	if (!chosen)
		return -ENODEV;

	/* Hardware path: raw LE blob "atag,videolfb". */
	val = of_get_property(chosen, "atag,videolfb", &len);
	if (val && len >= 8 + 4 + 4 + 4) {
		b = (const u8 *)val;
		*fb_base = get_unaligned_le64(b);
		*fb_size = get_unaligned_le32(b + 16);
		of_node_put(chosen);
		return 0;
	}

	/* FPGA-only fallback: separate big-endian props. */
	*fb_base = 0;
	val = of_get_property(chosen, "atag,videolfb-fb_base_h", &len);
	if (!val || len != 4)
		goto err;
	*fb_base = (u64)be32_to_cpu(*val) << 32;

	val = of_get_property(chosen, "atag,videolfb-fb_base_l", &len);
	if (!val || len != 4)
		goto err;
	*fb_base |= be32_to_cpu(*val);

	val = of_get_property(chosen, "atag,videolfb-vramSize", &len);
	if (!val || len != 4)
		goto err;
	*fb_size = be32_to_cpu(*val);

	of_node_put(chosen);
	return 0;
err:
	of_node_put(chosen);
	return -ENODEV;
}

static const uint64_t geminipda_drm_primary_plane_format_modifiers[] = {
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID
};

/*
 * Make GPU writes in [start, start + len) of plane 0's object visible to
 * the CPU blit.  Our own (non-imported) shmem objects are rendered into
 * by panfrost via kmsro with non-coherent DMA but read here through a
 * cached vmap; drm_gem_fb_begin_cpu_access() only syncs IMPORTED objects.
 * Clean first (keeps CPU-written lines from software-rendering clients
 * that mmap the dumb buffer), then invalidate.  Only the byte range the
 * blit reads is touched — 509bd9e did the whole ~9 MB object per commit.
 *
 * The ranges are synced with dma_sync_single_range_*() on the segments
 * of the object's sg mapping; with dma-direct (no IOMMU on this device)
 * DMA segments == CPU segments, so object offsets map 1:1.
 */
static void geminipda_drm_sync_range_for_cpu(struct drm_framebuffer *fb,
					     size_t start, size_t len)
{
	struct device *dmadev = fb->dev->dev;
	struct drm_gem_object *obj = drm_gem_fb_get_obj(fb, 0);
	struct sg_table *sgt;
	struct scatterlist *sg;
	size_t end = start + len, seg_start = 0;
	unsigned int i;

	if (!obj || obj->import_attach || !len)
		return;	/* imported: begin_cpu_access synced it */
	if (geminipda_bo_of(obj))
		return;	/* contiguous, write-combined: nothing cached */

	sgt = drm_gem_shmem_get_pages_sgt(to_drm_gem_shmem_obj(obj));
	if (IS_ERR(sgt))
		return;

	for_each_sgtable_dma_sg(sgt, sg, i) {
		size_t seg_end = seg_start + sg_dma_len(sg);

		if (seg_start >= end)
			break;
		if (seg_end > start) {
			size_t a = max(start, seg_start);
			size_t b = min(end, seg_end);

			dma_sync_single_range_for_device(dmadev, sg_dma_address(sg),
							 a - seg_start, b - a,
							 DMA_TO_DEVICE);
			dma_sync_single_range_for_cpu(dmadev, sg_dma_address(sg),
						      a - seg_start, b - a,
						      DMA_FROM_DEVICE);
		}
		seg_start = seg_end;
	}
}

/*
 * One-pass XRGB/ARGB8888 -> scanout ARGB8888 copy of a w x h rectangle:
 * 8-byte loads from the (cached) shadow mapping, alpha forced to 0xff
 * for both pixels with one OR, 8-byte stores into the write-combined
 * scanout.  Pixels are little-endian u32 0xAARRGGBB, so two pixels in a
 * u64 have their alpha bytes at bits 31:24 and 63:56.
 */
#define GEMINIPDA_ALPHA2	0xff000000ff000000ULL

static void geminipda_drm_copy_rect(u8 __iomem *dst, unsigned int dpitch,
				    const u8 *src, unsigned int spitch,
				    unsigned int w, unsigned int h)
{
	while (h--) {
		u8 __iomem *d = dst;
		const u8 *s = src;
		unsigned int n = w;

		/* Align the destination to 8 bytes (odd start column). */
		if (n && ((unsigned long)(__force void *)d & 7)) {
			__raw_writel(get_unaligned((const u32 *)s) | 0xff000000U, d);
			d += 4;
			s += 4;
			n--;
		}
		while (n >= 8) {
			u64 p0 = get_unaligned((const u64 *)(s + 0));
			u64 p1 = get_unaligned((const u64 *)(s + 8));
			u64 p2 = get_unaligned((const u64 *)(s + 16));
			u64 p3 = get_unaligned((const u64 *)(s + 24));

			__raw_writeq(p0 | GEMINIPDA_ALPHA2, d + 0);
			__raw_writeq(p1 | GEMINIPDA_ALPHA2, d + 8);
			__raw_writeq(p2 | GEMINIPDA_ALPHA2, d + 16);
			__raw_writeq(p3 | GEMINIPDA_ALPHA2, d + 24);
			d += 32;
			s += 32;
			n -= 8;
		}
		while (n >= 2) {
			__raw_writeq(get_unaligned((const u64 *)s) | GEMINIPDA_ALPHA2, d);
			d += 8;
			s += 8;
			n -= 2;
		}
		if (n)
			__raw_writel(get_unaligned((const u32 *)s) | 0xff000000U, d);

		dst += dpitch;
		src += spitch;
	}
}

/*
 * Copy one damaged rectangle of the plane into LK's buffer; returns the
 * pixel count.
 */
static unsigned int geminipda_drm_copy_clip(struct geminipda_drm_device *sdev,
					    struct drm_plane_state *plane_state,
					    struct drm_shadow_plane_state *shadow_plane_state,
					    const struct drm_rect *damage, bool fast,
					    bool *synced_all)
{
	struct drm_framebuffer *fb = plane_state->fb;
	struct drm_rect dst_clip = plane_state->dst;
	unsigned int w, h;

	if (!drm_rect_intersect(&dst_clip, damage))
		return 0;

	w = drm_rect_width(&dst_clip);
	h = drm_rect_height(&dst_clip);
	if (!w || !h)
		return 0;

	if (fast) {
		/*
		 * The plane is unscaled and full-screen (fixed mode,
		 * drm_plane_helper_atomic_check), so source and
		 * destination share coordinates.
		 */
		size_t soff = fb->offsets[0] +
			      (size_t)dst_clip.y1 * fb->pitches[0] +
			      (size_t)dst_clip.x1 * 4;
		size_t slen = (size_t)(h - 1) * fb->pitches[0] +
			      (size_t)w * 4;

		if (cache_sync)
			geminipda_drm_sync_range_for_cpu(fb, soff, slen);

		geminipda_drm_copy_rect((u8 __iomem *)sdev->screen_base +
					(size_t)dst_clip.y1 * sdev->pitch +
					(size_t)dst_clip.x1 * 4,
					sdev->pitch,
					(const u8 *)shadow_plane_state->data[0].vaddr + soff,
					fb->pitches[0], w, h);
	} else {
		struct iosys_map dst = IOSYS_MAP_INIT_VADDR_IOMEM(sdev->screen_base);
		unsigned int offset;

		if (cache_sync && !*synced_all) {
			struct drm_gem_object *obj = drm_gem_fb_get_obj(fb, 0);

			if (obj)
				geminipda_drm_sync_range_for_cpu(fb, 0, obj->size);
			*synced_all = true;
		}

		offset = drm_fb_clip_offset(sdev->pitch, sdev->format, &dst_clip);
		iosys_map_incr(&dst, offset);

		/*
		 * Generic path: drm_fb_blit() runs the XRGB8888 ->
		 * ARGB8888 conversion, which fills alpha with 0xff (see
		 * the file header).  Do NOT add a separate per-pixel
		 * alpha pass: that pinned the commit worker at 100 %.
		 */
		drm_fb_blit(&dst, &sdev->pitch, sdev->format->format,
			    shadow_plane_state->data, fb, damage);
	}
	return w * h;
}

static void
geminipda_drm_primary_plane_helper_atomic_update(struct drm_plane *plane,
						 struct drm_atomic_state *state)
{
	struct drm_plane_state *plane_state = drm_atomic_get_new_plane_state(state, plane);
	struct drm_plane_state *old_plane_state = drm_atomic_get_old_plane_state(state, plane);
	struct drm_shadow_plane_state *shadow_plane_state = to_drm_shadow_plane_state(plane_state);
	struct drm_framebuffer *fb = plane_state->fb;
	struct drm_device *dev = plane->dev;
	struct geminipda_drm_device *sdev = geminipda_drm_device_of_dev(dev);
	struct drm_atomic_helper_damage_iter iter;
	struct drm_rect damage;
	bool fast, full, synced_all = false;
	unsigned int px = 0, us;
	u32 addr, lsp;
	bool aen;
	u64 t0;
	int ret, idx;

	if (!fb)
		return;

	/* zc: a contiguous buffer is shown as it is, from the next vblank. */
	if (geminipda_fb_scanout(sdev, plane_state, &addr, &lsp, &aen)) {
		if (!drm_dev_enter(dev, &idx))
			return;
		if (geminipda_scanout_set(sdev, addr, lsp, aen))
			sdev->commit_flipped = true;
		stat_zc_commits++;
		drm_dev_exit(idx);
		return;
	}

	ret = drm_gem_fb_begin_cpu_access(fb, DMA_FROM_DEVICE);
	if (ret)
		return;

	if (!drm_dev_enter(dev, &idx))
		goto out;

	t0 = ktime_get_ns();

	fast = fast_copy && !shadow_plane_state->data[0].is_iomem &&
	       (fb->format->format == DRM_FORMAT_XRGB8888 ||
		fb->format->format == DRM_FORMAT_ARGB8888);

	/*
	 * zc: L0 still shows one of our buffers, so LK's buffer is stale:
	 * copy the whole frame, then switch L0 back to it.
	 */
	full = sdev->zc_ok && sdev->cur_addr != sdev->lk_addr;
	if (sdev->zc_ok && READ_ONCE(zero_copy))
		stat_zc_copies++;

	if (full) {
		px += geminipda_drm_copy_clip(sdev, plane_state, shadow_plane_state,
					      &plane_state->dst, fast, &synced_all);
	} else {
		drm_atomic_helper_damage_iter_init(&iter, old_plane_state, plane_state);
		drm_atomic_for_each_plane_damage(&iter, &damage)
			px += geminipda_drm_copy_clip(sdev, plane_state, shadow_plane_state,
						      &damage, fast, &synced_all);
	}

	/* Drain the write-combining buffer before the (fake) vblank event. */
	wmb();

	if (full)
		geminipda_scanout_lk(sdev);

	us = div_u64(ktime_get_ns() - t0, 1000);
	stat_commits++;
	stat_copy_us_total += us;
	stat_copy_us_last = us;
	if (us > stat_copy_us_max)
		stat_copy_us_max = us;
	stat_px_last = px;
	if (px >= GEMINIPDA_DRM_WIDTH * GEMINIPDA_DRM_HEIGHT)
		stat_full_frames++;

	drm_dev_exit(idx);
out:
	drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);
}

static void
geminipda_drm_primary_plane_helper_atomic_disable(struct drm_plane *plane,
						  struct drm_atomic_state *state)
{
	struct drm_device *dev = plane->dev;
	struct geminipda_drm_device *sdev = geminipda_drm_device_of_dev(dev);
	int idx;

	if (!drm_dev_enter(dev, &idx))
		return;

	/* Clear screen to black if disabled. */
	memset_io(sdev->screen_base, 0, (size_t)sdev->pitch * sdev->mode.vdisplay);

	/* zc: never leave L0 on a buffer the compositor may free. */
	wmb();
	geminipda_scanout_lk(sdev);

	drm_dev_exit(idx);
}

static const struct drm_plane_helper_funcs geminipda_drm_primary_plane_helper_funcs = {
	DRM_GEM_SHADOW_PLANE_HELPER_FUNCS,
	.atomic_check = drm_plane_helper_atomic_check,
	.atomic_update = geminipda_drm_primary_plane_helper_atomic_update,
	.atomic_disable = geminipda_drm_primary_plane_helper_atomic_disable,
};

static const struct drm_plane_funcs geminipda_drm_primary_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_cleanup,
	DRM_GEM_SHADOW_PLANE_FUNCS,
};

static enum drm_mode_status
geminipda_drm_crtc_helper_mode_valid(struct drm_crtc *crtc,
				     const struct drm_display_mode *mode)
{
	struct geminipda_drm_device *sdev = geminipda_drm_device_of_dev(crtc->dev);

	return drm_crtc_helper_mode_valid_fixed(crtc, mode, &sdev->mode);
}

/*
 * Software vblank.  [2026-10-03]
 *
 * The LK scanout is free-running and this driver never touches the
 * display hardware (CORE RULE 5), so there is no real vblank interrupt.
 * Without one, the DRM core completed every page flip as soon as the
 * blit finished, compositors believed the panel refreshed at copy speed
 * (labwc: ~157 commits/s on a 60 Hz panel — ~100 wasted frames/s) and
 * KWin's frame scheduler worked from irregular timestamps.  An hrtimer
 * now ticks at refresh_hz and drives drm_crtc_handle_vblank(); flip
 * events are armed in atomic_flush and delivered on the next tick, with
 * exact periodic timestamps (as in vkms).  The tick is NOT synchronised
 * to the panel's real scan (that needs the OVL/RDMA frame IRQ), so
 * tearing is unchanged.
 *
 * refresh_hz (0644): 60 = pace like the panel (default; 1..240 accepted);
 * 0 = uncapped: flip events are sent straight from atomic_flush and the
 * commit tail skips its wait-for-vblank (the old behaviour, for measuring
 * headroom) while the tick itself keeps running at 60 Hz for anything
 * that waits on vblank counts.  Changes apply from the next commit/tick.
 *
 * disable_vblank must not hrtimer_cancel(): the core calls it under
 * vblank_time_lock, which drm_handle_vblank() in the callback also takes.
 * Instead the callback checks vblank_on after handling and stops itself.
 */
static unsigned int refresh_hz = 60;
module_param(refresh_hz, uint, 0644);
MODULE_PARM_DESC(refresh_hz,
	"Software vblank rate in Hz (60 = panel; 0 = complete flips immediately)");

static u64 geminipda_drm_vblank_period_ns(void)
{
	unsigned int hz = READ_ONCE(refresh_hz);

	/* 0 = uncapped flips; the tick itself stays at the panel's 60 Hz. */
	return div_u64(NSEC_PER_SEC, hz ? clamp(hz, 1U, 240U) : 60U);
}

/*
 * Keep the vblank core's frame duration equal to the tick period: with no
 * hardware counter it derives vblank counts from timestamp deltas divided
 * by framedur_ns, so a mismatch would make it drop or double-count ticks.
 */
static void geminipda_drm_set_period(struct geminipda_drm_device *sdev, u64 period)
{
	struct drm_vblank_crtc *vblank = &sdev->dev.vblank[drm_crtc_index(&sdev->crtc)];

	WRITE_ONCE(sdev->vblank_period_ns, period);
	WRITE_ONCE(vblank->framedur_ns, (int)period);
}

static enum hrtimer_restart geminipda_drm_vblank_tick(struct hrtimer *timer)
{
	struct geminipda_drm_device *sdev =
		container_of(timer, struct geminipda_drm_device, vblank_timer);
	u64 period = geminipda_drm_vblank_period_ns();

	if (!READ_ONCE(sdev->vblank_on))
		return HRTIMER_NORESTART;

	/* Forward first (as real hw latches before the IRQ); see timestamp. */
	if (period != READ_ONCE(sdev->vblank_period_ns))
		geminipda_drm_set_period(sdev, period);
	hrtimer_forward_now(timer, ns_to_ktime(period));

	drm_crtc_handle_vblank(&sdev->crtc);

	return READ_ONCE(sdev->vblank_on) ? HRTIMER_RESTART : HRTIMER_NORESTART;
}

/*
 * LK leaves RDMA0 INT_ENABLE = 0x3f (every source) with nobody handling the
 * line (probe 2026-10-07: INT_STA 0x26 pending).  Once we request the IRQ,
 * any other enabled source would hold the level line with no handler able
 * to claim it, so this driver owns INT_ENABLE outright: only its own bit, or
 * nothing.
 */
static void geminipda_drm_rdma_irq_mask(struct geminipda_drm_device *sdev, bool on)
{
	if (on) {
		writel(0, sdev->rdma + RDMA_INT_STATUS);	/* drop stale events */
		writel(BIT(vblank_irq_bit), sdev->rdma + RDMA_INT_ENABLE);
	} else {
		writel(0, sdev->rdma + RDMA_INT_ENABLE);
	}
}

static int geminipda_drm_enable_vblank(struct drm_crtc *crtc)
{
	struct geminipda_drm_device *sdev = geminipda_drm_device_of_dev(crtc->dev);
	u64 period = geminipda_drm_vblank_period_ns();

	if (sdev->hw) {
		drm_calc_timestamping_constants(crtc, &crtc->mode);
		geminipda_drm_rdma_irq_mask(sdev, true);
		return 0;
	}

	drm_calc_timestamping_constants(crtc, &crtc->mode);
	geminipda_drm_set_period(sdev, period);
	WRITE_ONCE(sdev->vblank_on, true);
	hrtimer_start(&sdev->vblank_timer, ns_to_ktime(period), HRTIMER_MODE_REL);

	return 0;
}

static void geminipda_drm_disable_vblank(struct drm_crtc *crtc)
{
	struct geminipda_drm_device *sdev = geminipda_drm_device_of_dev(crtc->dev);

	if (sdev->hw) {
		geminipda_drm_rdma_irq_mask(sdev, false);
		return;
	}
	WRITE_ONCE(sdev->vblank_on, false);
	hrtimer_try_to_cancel(&sdev->vblank_timer);
}

static bool geminipda_drm_get_vblank_timestamp(struct drm_crtc *crtc,
					       int *max_error,
					       ktime_t *vblank_time,
					       bool in_vblank_irq)
{
	struct geminipda_drm_device *sdev = geminipda_drm_device_of_dev(crtc->dev);
	struct drm_vblank_crtc *vblank = &crtc->dev->vblank[drm_crtc_index(crtc)];

	if (!READ_ONCE(vblank->enabled)) {
		*vblank_time = ktime_get();
		return true;
	}

	if (sdev->hw) {
		ktime_t t = READ_ONCE(sdev->hw_last);

		*vblank_time = t ? t : ktime_get();
		return true;
	}

	/* The timer was forwarded before handling: back up one period. */
	*vblank_time = ktime_sub_ns(READ_ONCE(sdev->vblank_timer.node.expires),
				    READ_ONCE(sdev->vblank_period_ns));
	return true;
}

/*
 * Display "off" (DPMS / KWin screen blanking, 2026-10-05): the panel
 * itself must stay powered (only LK can initialise it again, CORE RULE
 * 5), so CRTC disable used to leave the LCD backlight lit behind a black
 * frame. Blank the backlight instead (backlight_disable(): pwm-backlight
 * drives 0 while keeping the user's brightness setting) and unblank it
 * on enable. The backlight is looked up by its sysfs name ("backlight",
 * the DT pwm-backlight node) when needed, so no DT link is required.
 */
static bool blank_backlight = true;
module_param(blank_backlight, bool, 0644);
MODULE_PARM_DESC(blank_backlight, "switch the LCD backlight off while the display is off (default on)");

static void geminipda_drm_set_backlight(bool on)
{
	struct backlight_device *bd;

	bd = backlight_device_get_by_name("backlight");
	if (!bd)
		return;
	if (on)
		backlight_enable(bd);
	else
		backlight_disable(bd);
	put_device(&bd->dev);
}

/* blank-l0: L0 off while the CRTC is off, on again before it is shown. */
static void geminipda_drm_ovl_l0(struct geminipda_drm_device *sdev, bool on)
{
	u32 src;

	if (!sdev->ovl || !sdev->ovl_l0_ours)
		return;
	if (!on && (!READ_ONCE(blank_l0) || sdev->ovl_l0_off))
		return;
	if (on && !sdev->ovl_l0_off)
		return;
	src = readl(sdev->ovl + OVL_SRC_CON);
	writel(on ? (src | BIT(0)) : (src & ~BIT(0)), sdev->ovl + OVL_SRC_CON);
	sdev->ovl_l0_off = !on;
}

/*
 * Panel off/on ("panel-pm", 2026-10-21; research: docs/display.md "Panel
 * off/on (stock sequence)").  Stock powers the SSD2092 down on every
 * suspend and re-initialises it on resume; until now this driver left it
 * biased and unrefreshed through every sleep (6 screen burns).  Panel side
 * exactly as the vendor 3.18 lcm driver (aeon_ssd2092_fhd_dsi_solomon.c):
 *   off: DCS 0x28, 50 ms, DCS 0x10, 120 ms, 10 ms, RESET low, ENN low, ENP low
 *   on:  RESET low, ENP high, ENN high, 20 ms, bias regs over I2C (lp3101),
 *        RESET 1, 10 ms, 0, 10 ms, 1, 20 ms, init table (186 vendor commands = 188 packets: 0xC3 split)
 * DSI side: commands go out through the video-mode command slot (VM_CMD,
 * vendor DSI_set_cmdq_V2 video branch, the path bin/sleep-tests/dcs.sh
 * proved for 0x28/0x29); LK's DSI/RDMA/OVL setup keeps running.  Stock
 * instead stops video around the sequence (command mode) — not done here.
 *
 * Safeguards (stock has none of these):
 *  1. any error ends in the safe state (reset held, ENN/ENP low), never half on
 *  2. no automatic retry (FAILED stays dark until "on" is written again)
 *  3. bias values are LK's (read at probe, sanity-checked) and read back after
 *     writing; the bias is never left on after a failed write
 *  4. every command waits for VM_CMD_DONE with a timeout; packets over the
 *     16-byte VM_CMD slot are refused (whole table checked at probe)
 *  5. guard timer: if "on" has not finished panel_guard_ms after the bias
 *     went on, the timer forces the safe state itself (covers a stuck
 *     thread, not a whole-SoC hang)
 *  6. backlight only after a successful init, and only if the CRTC is on
 * Probe writes nothing; it only reads and checks.  panel_suspend (default
 * off until tested) hooks this into system suspend/resume; the "panel"
 * parameter runs it by hand ("off" / "on").
 *
 * CORE RULE 5 exception agreed by the user 2026-10-16/21: targeted panel
 * writes, LK's DSI setup kept; mediatek-drm/tps65132 stay banned.  The DT
 * panel@0 node's panel_pins state (reset/ENP low) must never be applied.
 */
#include "geminipda-ssd2092-init.h"
#include "geminipda-nt36672-init.h"

#define DSI_START		0x000
#define DSI_START_RUN		BIT(0)
#define DSI_START_VM_CMD	BIT(16)
#define DSI_INTSTA		0x00c	/* raw flags; write 0 to clear */
#define DSI_INTSTA_VM_CMD_DONE	BIT(5)
#define DSI_MODE_CTRL		0x014	/* 1 = sync-pulse video (LK) */
#define DSI_VM_CMD_CON		0x130
#define VM_CMD_EN_VFP		0x21	/* VM_CMD_EN | TS_VFP_EN, as LK leaves it */
#define VM_CMD_KEEP		0x3d	/* EN, TIME_SEL, TS_VSA/VBP/VFP_EN */
#define VM_CMD_LONG_PKT		BIT(1)
#define DSI_VM_CMD_DATA		0x134	/* 0x134-0x143 only: 16 bytes (vendor data[4]) */
#define VM_CMD_MAX_LEN		16	/* 0x144 is DSI_CKSM_OUT: never write past */
#define MMSYS_LCM_RST_B		0x150	/* bit 0: 1 = reset released */
/* command mode: command queue and reads (vendor ddp_dsi.c) */
#define DSI_INTSTA_RD_RDY	BIT(0)
#define DSI_INTSTA_CMD_DONE	BIT(1)
#define DSI_INTSTA_BUSY		BIT(31)
#define DSI_CMDQ_SIZE		0x060
#define DSI_RX_DATA0		0x074	/* RX_DATA0..3: 0x74..0x80 */
#define DSI_RACK		0x084	/* bit 0: ack the read */
#define DSI_CMDQ0		0x200
#define LCD_BIAS_VPOS		0x00
#define LCD_BIAS_VNEG		0x01
#define LCD_BIAS_MAX		0x14	/* 4.0 V + 0.1 V * n -> 6.0 V; refuse above */

enum { PANEL_ON, PANEL_OFF, PANEL_FAILED };
static const char * const panel_state_names[] = { "on", "off", "failed" };

/*
 * Panel variant, from the lcm name LK passes in atag,videolfb: the Gemini
 * ships with either the Solomon SSD2092 (aeon_ssd2092_fhd_dsi_solomon) or
 * the Novatek NT36672 TDDI (aeon_nt36672_fhd_dsi_vdo_x600_xinli).
 *
 * NT36672 (2026-12-14): LK leaves DSI0 in burst video mode (MODE 3).  All panel commands go
 * through the DSI command queue inside a command-mode window (video stopped,
 * MODE 0), as the vendor does - never through VM_CMD:
 *   off: backlight off; window: 0x28, 50 ms, 0x10, 120 ms; video back;
 *        10 ms; ENN low, ENP low (stock leaves the reset released)
 *   on:  window: RESET low, ENP/ENN high, 20 ms, VPOS/VNEG (read back),
 *        RESET 1/10/0/10/1/20 ms, the full 183-packet stock table (17-byte
 *        gamma included), 11 + 120 ms, 29 + 10 ms; then the GATE: 0x0A must
 *        be 0x9C and registers read back from pages 0x20/0x21/0x24/0x25 must
 *        hold the table's values, else the safe state at once (reset held,
 *        bias off) - all before the window closes, so a wrongly initialised
 *        panel is never shown and never left biased.
 * The panel loses its registers with the bias, and this module needs the
 * vendor gamma (17-byte packets), so neither a wake-only path nor the
 * 16-byte VM_CMD slot works: both bring it up white.
 * panel_suspend acts on the NT36672 only with nt36672_suspend=1 too; the
 * "panel" parameter works either way.
 */
enum { PANEL_SSD2092, PANEL_NT36672 };
static const char * const panel_kind_names[] = { "ssd2092", "nt36672" };

static DEFINE_MUTEX(panel_lock);
static struct geminipda_drm_device *panel_sdev;	/* under panel_lock */

static bool panel_suspend;
module_param(panel_suspend, bool, 0644);
MODULE_PARM_DESC(panel_suspend,
	"Stock panel off in system suspend, full re-init in resume (default off until tested)");

/* NT36672: panel_suspend applies to it only when this is set as well */
static bool nt36672_suspend;
module_param(nt36672_suspend, bool, 0644);
MODULE_PARM_DESC(nt36672_suspend,
	"NT36672: let panel_suspend switch the panel off/on in system suspend (default off)");

static unsigned int panel_guard_ms = 6000;
module_param(panel_guard_ms, uint, 0644);
MODULE_PARM_DESC(panel_guard_ms,
	"Force the panel safe-off if \"on\" takes longer than this after bias on (ms)");

static unsigned int stat_panel_on_ms;	/* duration of the last "on" */
module_param(stat_panel_on_ms, uint, 0444);
static int stat_panel_err;		/* last error (0 = none) */
module_param(stat_panel_err, int, 0444);
static unsigned int stat_panel_err_cmd;	/* init table index that failed */
module_param(stat_panel_err_cmd, uint, 0444);
static unsigned int stat_panel_cycles;	/* successful "on"s */
module_param(stat_panel_cycles, uint, 0444);

/* Panel lit (or panel-pm not in use): the backlight may be on. */
static bool geminipda_panel_lit(struct geminipda_drm_device *sdev)
{
	return !sdev->panel_ok || READ_ONCE(sdev->panel_state) == PANEL_ON;
}

/* Safe state: reset held, bias off (stock order). Atomic-safe. */
static void geminipda_panel_hw_off(struct geminipda_drm_device *sdev)
{
	regmap_update_bits(sdev->mmsys, MMSYS_LCM_RST_B, BIT(0), 0);
	gpiod_set_value(sdev->enn, 0);
	gpiod_set_value(sdev->enp, 0);
}

static enum hrtimer_restart geminipda_panel_guard_fn(struct hrtimer *t)
{
	struct geminipda_drm_device *sdev =
		container_of(t, struct geminipda_drm_device, panel_guard);

	WRITE_ONCE(sdev->panel_abort, true);
	geminipda_panel_hw_off(sdev);
	return HRTIMER_NORESTART;
}

static void geminipda_panel_reset(struct geminipda_drm_device *sdev, bool release)
{
	regmap_update_bits(sdev->mmsys, MMSYS_LCM_RST_B, BIT(0), release ? 1 : 0);
}

/* LK's DSI0 state: running, its video mode, VM_CMD slot enabled. */
static bool geminipda_panel_dsi_ready(struct geminipda_drm_device *sdev)
{
	/* SSD2092: sync-pulse video (1); NT36672: burst video (3) */
	u32 mode = sdev->panel_kind == PANEL_NT36672 ? 3 : 1;

	return readl(sdev->dsi + DSI_MODE_CTRL) == mode &&
	       (readl(sdev->dsi + DSI_START) & DSI_START_RUN) &&
	       (readl(sdev->dsi + DSI_VM_CMD_CON) & VM_CMD_EN_VFP) == VM_CMD_EN_VFP;
}

/*
 * One packet through the video-mode command slot (vendor ddp_dsi.c
 * DSI_set_cmdq_V2, video branch).  d[0] < 0xB0: DCS 0x05/0x15/0x39;
 * d[0] >= 0xB0: generic 0x13/0x23/0x29 (by length 1 / 2 / > 2).  The
 * packet goes out in the next vertical front porch.
 */
static int geminipda_panel_send(struct geminipda_drm_device *sdev,
				const u8 *d, unsigned int len)
{
	void __iomem *dsi = sdev->dsi;
	bool generic = d[0] >= 0xb0;
	u32 con, st, start;
	unsigned int i;
	int ret;

	if (READ_ONCE(sdev->panel_abort))
		return -ECANCELED;
	if (len < 1 || len > VM_CMD_MAX_LEN)
		return -EINVAL;

	st = readl(dsi + DSI_INTSTA);
	if (st & DSI_INTSTA_VM_CMD_DONE)
		writel(st & ~DSI_INTSTA_VM_CMD_DONE, dsi + DSI_INTSTA);

	con = readl(dsi + DSI_VM_CMD_CON) & VM_CMD_KEEP;
	if (len <= 2) {
		u32 id = generic ? (len == 1 ? 0x13 : 0x23) : (len == 1 ? 0x05 : 0x15);

		con |= id << 8 | (u32)d[0] << 16 | (u32)(len == 2 ? d[1] : 0) << 24;
	} else {
		u8 buf[VM_CMD_MAX_LEN] = { 0 };

		memcpy(buf, d, len);
		for (i = 0; i < DIV_ROUND_UP(len, 4); i++)
			writel(get_unaligned_le32(buf + 4 * i),
			       dsi + DSI_VM_CMD_DATA + 4 * i);
		/* word count = len (CM_DATA_0), high byte (CM_DATA_1) = 0 */
		con |= VM_CMD_LONG_PKT | (generic ? 0x29 : 0x39) << 8 | len << 16;
	}
	writel(con, dsi + DSI_VM_CMD_CON);

	start = readl(dsi + DSI_START);
	writel(start & ~DSI_START_VM_CMD, dsi + DSI_START);
	writel(start | DSI_START_VM_CMD, dsi + DSI_START);

	ret = readl_poll_timeout(dsi + DSI_INTSTA, st,
				 st & DSI_INTSTA_VM_CMD_DONE, 100, 100000);
	if (ret)
		return -ETIMEDOUT;
	writel(st & ~DSI_INTSTA_VM_CMD_DONE, dsi + DSI_INTSTA);
	return 0;
}

static int geminipda_panel_send1(struct geminipda_drm_device *sdev, u8 cmd)
{
	return geminipda_panel_send(sdev, &cmd, 1);
}

static int geminipda_nt_off(struct geminipda_drm_device *sdev);
static int geminipda_nt_on(struct geminipda_drm_device *sdev);

/* Stock lcm_suspend. Always ends in the safe state. Under panel_lock. */
static int geminipda_panel_off(struct geminipda_drm_device *sdev)
{
	struct device *dev = sdev->dev.dev;
	int ret = 0;

	if (sdev->panel_state != PANEL_ON)
		return 0;	/* OFF/FAILED: already in the safe state */
	if (sdev->panel_kind == PANEL_NT36672)
		return geminipda_nt_off(sdev);

	geminipda_drm_set_backlight(false);
	WRITE_ONCE(sdev->panel_abort, false);
	if (geminipda_panel_dsi_ready(sdev)) {
		ret = geminipda_panel_send1(sdev, 0x28);
		msleep(50);
		if (!ret)
			ret = geminipda_panel_send1(sdev, 0x10);
		msleep(120 + 10);
	} else {
		ret = -EIO;
	}
	geminipda_panel_hw_off(sdev);
	WRITE_ONCE(sdev->panel_state, PANEL_OFF);
	if (ret)	/* the panel is unbiased and in reset either way */
		dev_warn(dev, "panel off: DCS 0x28/0x10 not confirmed (%d), bias off anyway\n", ret);
	else
		dev_info(dev, "panel off\n");
	return 0;
}

/* Stock lcm_resume, with the safeguards above. Under panel_lock. */
static int geminipda_panel_on(struct geminipda_drm_device *sdev)
{
	struct device *dev = sdev->dev.dev;
	ktime_t t0 = ktime_get();
	unsigned int i = 0;
	int ret, v;

	if (sdev->panel_state == PANEL_ON)
		return 0;
	if (sdev->panel_kind == PANEL_NT36672)
		return geminipda_nt_on(sdev);
	if (!geminipda_panel_dsi_ready(sdev)) {
		dev_err(dev, "panel on refused: DSI0 not in LK's video mode (MODE %#x START %#x VM_CMD_CON %#x)\n",
			readl(sdev->dsi + DSI_MODE_CTRL), readl(sdev->dsi + DSI_START),
			readl(sdev->dsi + DSI_VM_CMD_CON));
		ret = -EIO;
		goto fail;
	}

	WRITE_ONCE(sdev->panel_abort, false);
	geminipda_panel_reset(sdev, false);
	gpiod_set_value(sdev->enp, 1);
	gpiod_set_value(sdev->enn, 1);
	hrtimer_start(&sdev->panel_guard, ms_to_ktime(panel_guard_ms), HRTIMER_MODE_REL);
	msleep(20);

	/* lp3101_poweron(): VPOS/VNEG, LK's values, read back */
	ret = i2c_smbus_write_byte_data(sdev->bias, LCD_BIAS_VPOS, sdev->bias_vpos);
	if (!ret)
		ret = i2c_smbus_write_byte_data(sdev->bias, LCD_BIAS_VNEG, sdev->bias_vneg);
	if (ret)
		goto fail;
	v = i2c_smbus_read_byte_data(sdev->bias, LCD_BIAS_VPOS);
	ret = i2c_smbus_read_byte_data(sdev->bias, LCD_BIAS_VNEG);
	if (v < 0 || ret < 0 || v != sdev->bias_vpos || ret != sdev->bias_vneg) {
		dev_err(dev, "panel on: bias read-back %d/%d, wanted %#x/%#x\n",
			v, ret, sdev->bias_vpos, sdev->bias_vneg);
		ret = -EIO;
		goto fail;
	}

	geminipda_panel_reset(sdev, true);
	msleep(10);
	geminipda_panel_reset(sdev, false);
	msleep(10);
	geminipda_panel_reset(sdev, true);
	msleep(20);

	for (i = 0; i < ARRAY_SIZE(ssd2092_init); i++) {
		ret = geminipda_panel_send(sdev, ssd2092_init[i].d, ssd2092_init[i].len);
		if (ret)
			goto fail;
		if (ssd2092_init[i].delay_ms)
			msleep(ssd2092_init[i].delay_ms);
	}

	hrtimer_cancel(&sdev->panel_guard);
	if (READ_ONCE(sdev->panel_abort)) {
		ret = -ETIMEDOUT;
		goto fail;
	}

	WRITE_ONCE(sdev->panel_state, PANEL_ON);
	stat_panel_on_ms = ktime_ms_delta(ktime_get(), t0);
	stat_panel_err = 0;
	stat_panel_cycles++;
	dev_info(dev, "panel on (%u ms)\n", stat_panel_on_ms);
	if (READ_ONCE(sdev->crtc_on))
		geminipda_drm_set_backlight(true);
	return 0;

fail:
	hrtimer_cancel(&sdev->panel_guard);
	geminipda_panel_hw_off(sdev);
	WRITE_ONCE(sdev->panel_state, PANEL_FAILED);
	if (READ_ONCE(sdev->panel_abort))
		ret = -ETIMEDOUT;
	stat_panel_err = ret;
	stat_panel_err_cmd = i;
	dev_err(dev, "panel on FAILED (%d at init step %u): left off (reset held, bias off); write \"on\" to retry\n",
		ret, i);
	return ret;
}

/*
 * Command-mode window for the NT36672 (vendor ddp_dsi.c CMDQ_STOP_VDO_MODE /
 * CMDQ_START_VDO_MODE, the same primitive the vendor's video-mode ESD check
 * uses): stop video (MODE_CTRL 0, wait !BUSY), send through the DSI command
 * queue, restore MODE_CTRL and restart.  Unlike the 16-byte VM_CMD slot the
 * command queue carries the 17-byte gamma packets.
 */
static int geminipda_dcs_enter(void __iomem *dsi, u32 *mode, u32 *start)
{
	u32 st;

	*mode = readl(dsi + DSI_MODE_CTRL);
	*start = readl(dsi + DSI_START);
	if (*mode != 3 || !(*start & DSI_START_RUN))
		return -EBUSY;
	/* a VM_CMD send leaves VM_CMD_START set: it is only a trigger */
	*start &= ~DSI_START_VM_CMD;
	writel(*start, dsi + DSI_START);
	writel(0, dsi + DSI_MODE_CTRL);
	return readl_poll_timeout(dsi + DSI_INTSTA, st, !(st & DSI_INTSTA_BUSY), 20, 100000);
}

/* Leave the window (restart as mainline mtk_dsi_host_transfer). */
static void geminipda_dcs_exit(void __iomem *dsi, u32 mode, u32 start)
{
	writel(mode, dsi + DSI_MODE_CTRL);
	writel(start & ~DSI_START_RUN, dsi + DSI_START);
	writel(start, dsi + DSI_START);
}

static void geminipda_dcs_clear(void __iomem *dsi, u32 bits)
{
	u32 st = readl(dsi + DSI_INTSTA);

	if (st & bits)
		writel(st & ~bits, dsi + DSI_INTSTA);
}

/* One packet through the command queue; types as vendor DSI_set_cmdq_V2 (command mode). */
static int geminipda_dcs_cmdq_write(void __iomem *dsi, const u8 *d, unsigned int len)
{
	bool generic = d[0] >= 0xb0;
	u8 buf[20] = { 0 };
	u32 st;
	unsigned int i, words;
	int ret;

	if (len < 1 || len > 17)
		return -EINVAL;
	geminipda_dcs_clear(dsi, DSI_INTSTA_CMD_DONE);
	if (len <= 2) {
		u32 id = generic ? (len == 1 ? 0x13 : 0x23) : (len == 1 ? 0x05 : 0x15);

		writel(0x00 | id << 8 | (u32)d[0] << 16 | (u32)(len == 2 ? d[1] : 0) << 24,
		       dsi + DSI_CMDQ0);
		words = 1;
	} else {
		memcpy(buf, d, len);
		writel(0x02 | (generic ? 0x29 : 0x39) << 8 | len << 16, dsi + DSI_CMDQ0);
		for (i = 0; i < DIV_ROUND_UP(len, 4); i++)
			writel(get_unaligned_le32(buf + 4 * i), dsi + DSI_CMDQ0 + 4 + 4 * i);
		words = 1 + DIV_ROUND_UP(len, 4);
	}
	writel(words, dsi + DSI_CMDQ_SIZE);
	writel(0, dsi + DSI_START);
	writel(DSI_START_RUN, dsi + DSI_START);
	ret = readl_poll_timeout(dsi + DSI_INTSTA, st, st & DSI_INTSTA_CMD_DONE, 10, 50000);
	geminipda_dcs_clear(dsi, DSI_INTSTA_CMD_DONE);
	if (!ret)
		ret = readl_poll_timeout(dsi + DSI_INTSTA, st, !(st & DSI_INTSTA_BUSY), 10, 50000);
	return ret;
}

/* DCS read of up to 10 bytes (max return size n). In the window. */
static int geminipda_dcs_readn(void __iomem *dsi, u8 reg, u8 *out, unsigned int n)
{
	u32 st, rx[4];
	u8 *b = (u8 *)rx;
	unsigned int type, got, i;
	int ret, ret2;

	if (n < 1 || n > 10)
		return -EINVAL;
	geminipda_dcs_clear(dsi, DSI_INTSTA_RD_RDY | DSI_INTSTA_CMD_DONE);
	writel(0x37 << 8 | n << 16, dsi + DSI_CMDQ0);		/* max return size */
	writel(0x04 | 0x06 << 8 | (u32)reg << 16, dsi + DSI_CMDQ0 + 4);	/* BTA, DCS read */
	writel(2, dsi + DSI_CMDQ_SIZE);
	writel(0, dsi + DSI_START);
	writel(DSI_START_RUN, dsi + DSI_START);
	ret = readl_poll_timeout(dsi + DSI_INTSTA, st, st & DSI_INTSTA_RD_RDY, 10, 50000);
	if (!ret) {
		geminipda_dcs_clear(dsi, DSI_INTSTA_RD_RDY);
		for (i = 0; i < 4; i++)
			rx[i] = cpu_to_le32(readl(dsi + DSI_RX_DATA0 + 4 * i));
	}
	writel(1, dsi + DSI_RACK);
	ret2 = readl_poll_timeout(dsi + DSI_INTSTA, st, !(st & DSI_INTSTA_BUSY), 10, 50000);
	geminipda_dcs_clear(dsi, DSI_INTSTA_CMD_DONE);
	if (ret || ret2)
		return ret ? ret : ret2;

	type = b[0];
	if (type == 0x1a || type == 0x1c) {		/* long read response */
		got = b[1] | b[2] << 8;
		if (got != n)
			return -EPROTO;
		memcpy(out, b + 4, n);
	} else if ((type == 0x21 || type == 0x11) && n == 1) {
		out[0] = b[1];
	} else if ((type == 0x22 || type == 0x12) && n == 2) {
		out[0] = b[1];
		out[1] = b[2];
	} else {
		return -EPROTO;			/* 0x02 = error report, or wrong size */
	}
	return 0;
}

/* Registers the gate reads back: page, register, the table's first bytes. */
static const struct { u8 page, reg, n; u8 v[8]; } nt_checks[] = {
	{ 0x20, 0xb0, 8, { 0x00, 0xaa, 0x00, 0xb6, 0x00, 0xc8, 0x00, 0xd9 } },	/* R+ gamma */
	{ 0x21, 0xb8, 8, { 0x00, 0x00, 0x00, 0x34, 0x00, 0x6c, 0x00, 0x92 } },	/* B- gamma */
	{ 0x24, 0x01, 1, { 0x1c } },
	{ 0x25, 0x0b, 1, { 0xcd } },
};

/*
 * The gate: in the window, 0x0A must be 0x9C and the registers above must
 * hold the table's values.  Leaves page 0x10 (CMD1) selected; writes only
 * page selects (FF xx).  log: one line for dmesg.
 */
static int geminipda_nt_verify(void __iomem *dsi, char *log, size_t len)
{
	u8 v[10], pg[2] = { 0xff, 0x10 };
	unsigned int i, k = 0;
	int ret, bad = 0;

	ret = geminipda_dcs_readn(dsi, 0x0a, v, 1);
	k += scnprintf(log + k, len - k, "0A %d:%02x", ret, ret ? 0 : v[0]);
	if (ret || v[0] != 0x9c)
		bad++;
	for (i = 0; i < ARRAY_SIZE(nt_checks); i++) {
		pg[1] = nt_checks[i].page;
		ret = geminipda_dcs_cmdq_write(dsi, pg, 2);
		if (!ret)
			ret = geminipda_dcs_readn(dsi, nt_checks[i].reg, v, nt_checks[i].n);
		k += scnprintf(log + k, len - k, " p%02x/%02x %d:", nt_checks[i].page,
			       nt_checks[i].reg, ret);
		if (!ret)
			k += scnprintf(log + k, len - k, "%*phN", nt_checks[i].n, v);
		if (ret || memcmp(v, nt_checks[i].v, nt_checks[i].n)) {
			bad++;
			k += scnprintf(log + k, len - k, "!");
		}
	}
	pg[1] = 0x10;
	ret = geminipda_dcs_cmdq_write(dsi, pg, 2);
	if (ret)
		bad++;
	return bad ? -EIO : 0;
}

/* Off: stock lcm_suspend through the window.  Always ends with the bias off. Under panel_lock. */
static int geminipda_nt_off(struct geminipda_drm_device *sdev)
{
	static const u8 c28 = 0x28, c10 = 0x10;
	struct device *dev = sdev->dev.dev;
	u32 mode, start;
	int ret;

	geminipda_drm_set_backlight(false);
	ret = geminipda_dcs_enter(sdev->dsi, &mode, &start);
	if (ret != -EBUSY) {
		if (!ret)
			ret = geminipda_dcs_cmdq_write(sdev->dsi, &c28, 1);
		msleep(50);
		if (!ret)
			ret = geminipda_dcs_cmdq_write(sdev->dsi, &c10, 1);
		msleep(120);
		geminipda_dcs_exit(sdev->dsi, mode, start);
	}
	msleep(10);
	if (ret) {
		geminipda_panel_hw_off(sdev);	/* reset held as well */
		dev_warn(dev, "panel off (nt36672): 0x28/0x10 not confirmed (%d), safe state\n", ret);
	} else {
		gpiod_set_value(sdev->enn, 0);	/* stock: reset left released */
		gpiod_set_value(sdev->enp, 0);
		dev_info(dev, "panel off (nt36672)\n");
	}
	WRITE_ONCE(sdev->panel_state, PANEL_OFF);
	return 0;
}

/* On: stock lcm_resume through the window, then the gate. Under panel_lock. */
static int geminipda_nt_on(struct geminipda_drm_device *sdev)
{
	struct device *dev = sdev->dev.dev;
	void __iomem *dsi = sdev->dsi;
	ktime_t t0 = ktime_get();
	char log[200] = "";
	u32 mode, start;
	unsigned int i = 0;
	bool in_window = false;
	int ret, v;

	ret = geminipda_dcs_enter(dsi, &mode, &start);
	if (ret == -EBUSY) {
		dev_err(dev, "panel on refused: DSI0 not in LK's burst video mode (MODE %#x START %#x)\n",
			readl(dsi + DSI_MODE_CTRL), readl(dsi + DSI_START));
		ret = -EIO;
		goto fail;
	}
	in_window = true;
	if (ret)
		goto fail;

	WRITE_ONCE(sdev->panel_abort, false);
	geminipda_panel_reset(sdev, false);
	gpiod_set_value(sdev->enp, 1);
	gpiod_set_value(sdev->enn, 1);
	hrtimer_start(&sdev->panel_guard, ms_to_ktime(panel_guard_ms), HRTIMER_MODE_REL);
	msleep(20);

	ret = i2c_smbus_write_byte_data(sdev->bias, LCD_BIAS_VPOS, sdev->bias_vpos);
	if (!ret)
		ret = i2c_smbus_write_byte_data(sdev->bias, LCD_BIAS_VNEG, sdev->bias_vneg);
	if (ret)
		goto fail;
	v = i2c_smbus_read_byte_data(sdev->bias, LCD_BIAS_VPOS);
	ret = i2c_smbus_read_byte_data(sdev->bias, LCD_BIAS_VNEG);
	if (v < 0 || ret < 0 || v != sdev->bias_vpos || ret != sdev->bias_vneg) {
		dev_err(dev, "panel on: bias read-back %d/%d, wanted %#x/%#x\n",
			v, ret, sdev->bias_vpos, sdev->bias_vneg);
		ret = -EIO;
		goto fail;
	}

	geminipda_panel_reset(sdev, true);
	msleep(10);
	geminipda_panel_reset(sdev, false);
	msleep(10);
	geminipda_panel_reset(sdev, true);
	msleep(20);

	for (i = 0; i < ARRAY_SIZE(nt36672_init); i++) {
		if (READ_ONCE(sdev->panel_abort)) {
			ret = -ETIMEDOUT;
			goto fail;
		}
		ret = geminipda_dcs_cmdq_write(dsi, nt36672_init[i].d, nt36672_init[i].len);
		if (ret)
			goto fail;
		if (nt36672_init[i].delay_ms)
			msleep(nt36672_init[i].delay_ms);
	}

	ret = geminipda_nt_verify(dsi, log, sizeof(log));
	dev_info(dev, "panel on gate: %s\n", log);
	if (ret)
		goto fail;

	hrtimer_cancel(&sdev->panel_guard);
	if (READ_ONCE(sdev->panel_abort)) {
		ret = -ETIMEDOUT;
		goto fail;
	}
	geminipda_dcs_exit(dsi, mode, start);

	WRITE_ONCE(sdev->panel_state, PANEL_ON);
	stat_panel_on_ms = ktime_ms_delta(ktime_get(), t0);
	stat_panel_err = 0;
	stat_panel_cycles++;
	dev_info(dev, "panel on (nt36672, %u ms)\n", stat_panel_on_ms);
	if (READ_ONCE(sdev->crtc_on))
		geminipda_drm_set_backlight(true);
	return 0;

fail:
	hrtimer_cancel(&sdev->panel_guard);
	geminipda_panel_hw_off(sdev);		/* bias off before video comes back */
	if (in_window)
		geminipda_dcs_exit(dsi, mode, start);
	WRITE_ONCE(sdev->panel_state, PANEL_FAILED);
	if (READ_ONCE(sdev->panel_abort))
		ret = -ETIMEDOUT;
	stat_panel_err = ret;
	stat_panel_err_cmd = i;
	dev_err(dev, "panel on FAILED (%d at step %u): left off (reset held, bias off); write \"on\" to retry\n",
		ret, i);
	return ret;
}

/* /sys/module/geminipda_drm/parameters/panel: read state, write off/on */
static int geminipda_panel_param_set(const char *val, const struct kernel_param *kp)
{
	int ret;

	mutex_lock(&panel_lock);
	if (!panel_sdev || !panel_sdev->panel_ok)
		ret = -ENODEV;
	else if (sysfs_streq(val, "off"))
		ret = geminipda_panel_off(panel_sdev);
	else if (sysfs_streq(val, "on"))
		ret = geminipda_panel_on(panel_sdev);
	else
		ret = -EINVAL;
	mutex_unlock(&panel_lock);
	return ret;
}

static int geminipda_panel_param_get(char *buf, const struct kernel_param *kp)
{
	const char *s = "unavailable";

	mutex_lock(&panel_lock);
	if (panel_sdev && panel_sdev->panel_ok)
		s = panel_state_names[panel_sdev->panel_state];
	mutex_unlock(&panel_lock);
	return scnprintf(buf, PAGE_SIZE, "%s\n", s);
}

static const struct kernel_param_ops geminipda_panel_param_ops = {
	.set = geminipda_panel_param_set,
	.get = geminipda_panel_param_get,
};
module_param_cb(panel, &geminipda_panel_param_ops, NULL, 0644);
MODULE_PARM_DESC(panel, "Panel power: read on/off/failed/unavailable; write off or on (stock sequence)");

/*
 * Probe: find the DSI0 registers, MMSYS (reset), the bias chip and the two
 * bias GPIOs, and check LK left everything as expected.  Reads only; any
 * surprise leaves panel-pm unavailable and the panel exactly as LK left it.
 */
/* LK lcm name: atag,videolfb = fb_base (u64), islcmfound, fps, vram, name */
static int geminipda_panel_detect_kind(struct device *dev)
{
	struct device_node *chosen = of_find_node_by_path("/chosen");
	const char *name = NULL;
	const u8 *b;
	int len, kind = -ENODEV;

	b = chosen ? of_get_property(chosen, "atag,videolfb", &len) : NULL;
	if (b && len > 20)
		name = (const char *)b + 20;
	if (name && strnstr(name, "nt36672", len - 20))
		kind = PANEL_NT36672;
	else if (name && strnstr(name, "ssd2092", len - 20))
		kind = PANEL_SSD2092;
	if (kind < 0)
		dev_info(dev, "panel-pm: unknown LK panel '%.*s', unavailable\n",
			 name ? (int)strnlen(name, len - 20) : 0, name ? name : "");
	of_node_put(chosen);
	return kind;
}

static void geminipda_panel_init(struct geminipda_drm_device *sdev)
{
	struct device *dev = sdev->dev.dev;
	struct device_node *np;
	u32 rst = 0;
	unsigned int i;
	int vpos, vneg;

	sdev->panel_state = PANEL_ON;
	hrtimer_init(&sdev->panel_guard, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	sdev->panel_guard.function = geminipda_panel_guard_fn;

	i = geminipda_panel_detect_kind(dev);
	if ((int)i < 0)
		return;
	sdev->panel_kind = i;

	np = of_parse_phandle(dev->of_node, "mediatek,dsi", 0);
	if (!np) {
		dev_info(dev, "panel-pm: no mediatek,dsi in DT, unavailable\n");
		return;
	}
	sdev->dsi = devm_of_iomap(dev, np, 0, NULL);
	of_node_put(np);
	if (IS_ERR(sdev->dsi)) {
		dev_warn(dev, "panel-pm: dsi0 map failed (%ld)\n", PTR_ERR(sdev->dsi));
		sdev->dsi = NULL;
		return;
	}

	sdev->mmsys = syscon_regmap_lookup_by_phandle(dev->of_node, "mediatek,mmsys");
	if (IS_ERR(sdev->mmsys)) {
		dev_warn(dev, "panel-pm: mmsys syscon missing (%ld)\n", PTR_ERR(sdev->mmsys));
		return;
	}

	np = of_parse_phandle(dev->of_node, "mediatek,lcd-bias", 0);
	sdev->bias = np ? of_find_i2c_device_by_node(np) : NULL;
	of_node_put(np);
	if (!sdev->bias) {
		dev_warn(dev, "panel-pm: lcd bias I2C client not found\n");
		return;
	}

	/* GPIOD_ASIS: nothing is driven here */
	sdev->enp = devm_gpiod_get_optional(dev, "enp", GPIOD_ASIS);
	sdev->enn = devm_gpiod_get_optional(dev, "enn", GPIOD_ASIS);
	if (IS_ERR_OR_NULL(sdev->enp) || IS_ERR_OR_NULL(sdev->enn)) {
		dev_warn(dev, "panel-pm: enp/enn GPIOs missing\n");
		goto put_bias;
	}
	if (gpiod_cansleep(sdev->enp) || gpiod_cansleep(sdev->enn) ||
	    gpiod_get_direction(sdev->enp) != 0 || gpiod_get_direction(sdev->enn) != 0 ||
	    gpiod_get_value(sdev->enp) != 1 || gpiod_get_value(sdev->enn) != 1) {
		dev_warn(dev, "panel-pm: ENP/ENN not LK's output-high (enp dir %d val %d, enn dir %d val %d)\n",
			 gpiod_get_direction(sdev->enp), gpiod_get_value(sdev->enp),
			 gpiod_get_direction(sdev->enn), gpiod_get_value(sdev->enn));
		goto put_bias;
	}

	regmap_read(sdev->mmsys, MMSYS_LCM_RST_B, &rst);
	vpos = i2c_smbus_read_byte_data(sdev->bias, LCD_BIAS_VPOS);
	vneg = i2c_smbus_read_byte_data(sdev->bias, LCD_BIAS_VNEG);
	dev_info(dev, "panel-pm: LK state: LCM_RST_B %#x, bias VPOS %#x VNEG %#x, DSI0 MODE %#x START %#x VM_CMD_CON %#x\n",
		 rst, vpos, vneg, readl(sdev->dsi + DSI_MODE_CTRL),
		 readl(sdev->dsi + DSI_START), readl(sdev->dsi + DSI_VM_CMD_CON));
	if (!(rst & BIT(0)) || vpos <= 0 || vpos > LCD_BIAS_MAX ||
	    vneg <= 0 || vneg > LCD_BIAS_MAX || !geminipda_panel_dsi_ready(sdev)) {
		dev_warn(dev, "panel-pm: LK state not as expected, unavailable\n");
		goto put_bias;
	}
	sdev->bias_vpos = vpos;
	sdev->bias_vneg = vneg;

	/* every init packet must fit the 16-byte slot: checked before any bias-on */
	for (i = 0; sdev->panel_kind == PANEL_SSD2092 && i < ARRAY_SIZE(ssd2092_init); i++) {
		if (ssd2092_init[i].len < 1 || ssd2092_init[i].len > VM_CMD_MAX_LEN) {
			dev_err(dev, "panel-pm: init entry %u has length %u (max %u), unavailable\n",
				i, ssd2092_init[i].len, VM_CMD_MAX_LEN);
			goto put_bias;
		}
	}

	sdev->panel_ok = true;
	mutex_lock(&panel_lock);
	panel_sdev = sdev;
	mutex_unlock(&panel_lock);
	dev_info(dev, "panel-pm: ready (%s, panel_suspend=%d)\n",
		 panel_kind_names[sdev->panel_kind], panel_suspend);
	return;

put_bias:
	put_device(&sdev->bias->dev);
	sdev->bias = NULL;
}

static void geminipda_panel_fini(struct geminipda_drm_device *sdev)
{
	mutex_lock(&panel_lock);
	if (panel_sdev == sdev)
		panel_sdev = NULL;
	mutex_unlock(&panel_lock);
	hrtimer_cancel(&sdev->panel_guard);
	if (sdev->panel_ok && sdev->panel_state != PANEL_ON)
		dev_warn(sdev->dev.dev, "panel-pm: leaving with the panel off (LK re-inits it at the next boot)\n");
	if (sdev->bias)
		put_device(&sdev->bias->dev);
	sdev->bias = NULL;
	sdev->panel_ok = false;
}

static void geminipda_drm_crtc_helper_atomic_enable(struct drm_crtc *crtc,
						    struct drm_atomic_state *state)
{
	struct geminipda_drm_device *sdev = geminipda_drm_device_of_dev(crtc->dev);

	geminipda_drm_ovl_l0(sdev, true);
	drm_crtc_vblank_on(crtc);
	WRITE_ONCE(sdev->crtc_on, true);
	/* always unblank (the param may have changed while off), unless panel-pm has the panel off */
	if (geminipda_panel_lit(sdev))
		geminipda_drm_set_backlight(true);
}

static void geminipda_drm_crtc_helper_atomic_disable(struct drm_crtc *crtc,
						     struct drm_atomic_state *state)
{
	WRITE_ONCE(geminipda_drm_device_of_dev(crtc->dev)->crtc_on, false);
	drm_crtc_vblank_off(crtc);
	if (READ_ONCE(blank_backlight))
		geminipda_drm_set_backlight(false);
	geminipda_drm_ovl_l0(geminipda_drm_device_of_dev(crtc->dev), false);
	/* zc: no more vblank IRQs to apply a pending L0 switch */
	geminipda_scanout_apply_now(geminipda_drm_device_of_dev(crtc->dev));
}

/*
 * Runs after the primary plane's atomic_update (the blit), so the flip
 * event fires on the first tick after the copy is complete.  zc: after an
 * L0 switch the event must wait for the vblank IRQ that applies it (the
 * IRQ switches L0 before it handles the vblank), even with refresh_hz=0.
 */
static void geminipda_drm_crtc_helper_atomic_flush(struct drm_crtc *crtc,
						   struct drm_atomic_state *state)
{
	struct geminipda_drm_device *sdev = geminipda_drm_device_of_dev(crtc->dev);
	struct drm_pending_vblank_event *event = crtc->state->event;

	if (!event)
		return;
	crtc->state->event = NULL;

	spin_lock_irq(&crtc->dev->event_lock);
	if ((READ_ONCE(refresh_hz) || sdev->commit_flipped) &&
	    drm_crtc_vblank_get(crtc) == 0)
		drm_crtc_arm_vblank_event(crtc, event);
	else
		drm_crtc_send_vblank_event(crtc, event);
	spin_unlock_irq(&crtc->dev->event_lock);
}

/*
 * Screen updates are performed by the primary plane's atomic_update
 * function; disabling clears the screen in the primary plane's
 * atomic_disable function.  CRTC enable/disable only switch the software
 * vblank on and off.
 */
static const struct drm_crtc_helper_funcs geminipda_drm_crtc_helper_funcs = {
	.mode_valid = geminipda_drm_crtc_helper_mode_valid,
	.atomic_check = drm_crtc_helper_atomic_check,
	.atomic_flush = geminipda_drm_crtc_helper_atomic_flush,
	.atomic_enable = geminipda_drm_crtc_helper_atomic_enable,
	.atomic_disable = geminipda_drm_crtc_helper_atomic_disable,
};

static const struct drm_crtc_funcs geminipda_drm_crtc_funcs = {
	.reset = drm_atomic_helper_crtc_reset,
	.destroy = drm_crtc_cleanup,
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
	.enable_vblank = geminipda_drm_enable_vblank,
	.disable_vblank = geminipda_drm_disable_vblank,
	.get_vblank_timestamp = geminipda_drm_get_vblank_timestamp,
};

static const struct drm_encoder_funcs geminipda_drm_encoder_funcs = {
	.destroy = drm_encoder_cleanup,
};

static int
geminipda_drm_connector_helper_get_modes(struct drm_connector *connector)
{
	struct geminipda_drm_device *sdev = geminipda_drm_device_of_dev(connector->dev);

	return drm_connector_helper_get_modes_fixed(connector, &sdev->mode);
}

static const struct drm_connector_helper_funcs geminipda_drm_connector_helper_funcs = {
	.get_modes = geminipda_drm_connector_helper_get_modes,
};

static const struct drm_connector_funcs geminipda_drm_connector_funcs = {
	.reset = drm_atomic_helper_connector_reset,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

/*
 * Vblank-aligned copy (hw vblank + chase): wait for RDMA0's frame-done,
 * complete the flip with that vblank's timestamp, then let the plane update
 * copy while the panel is still in its vertical blank.  Only for plain page
 * flips on an active CRTC (no modeset).  Returns true when the event was
 * consumed here.
 */
static bool geminipda_drm_chase(struct geminipda_drm_device *sdev,
				struct drm_atomic_state *old_state)
{
	struct drm_crtc *crtc = &sdev->crtc;
	struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(old_state, crtc);
	struct drm_pending_vblank_event *event;
	unsigned int line;

	if (!sdev->hw || !READ_ONCE(chase) || !READ_ONCE(refresh_hz) || !cs ||
	    !cs->active || drm_atomic_crtc_needs_modeset(cs) ||
	    !drm_atomic_get_new_plane_state(old_state, &sdev->primary_plane))
		return false;

	drm_crtc_wait_one_vblank(crtc);

	line = readl(sdev->rdma + RDMA_OUT_LINE_CNT) & 0xffff;
	WRITE_ONCE(stat_chase_line, line);
	if (line > stat_chase_line_max)
		WRITE_ONCE(stat_chase_line_max, line);
	stat_chased++;

	event = cs->event;
	if (event) {
		cs->event = NULL;
		spin_lock_irq(&crtc->dev->event_lock);
		drm_crtc_send_vblank_event(crtc, event);
		spin_unlock_irq(&crtc->dev->event_lock);
	}
	return true;
}

/*
 * drm_atomic_helper_commit_tail() plus the vblank-aligned copy, minus the
 * wait-for-vblank when refresh_hz == 0 (uncapped; see the software vblank
 * comment) or when the flip event was already sent at the chased vblank.
 */
/*
 * zc: will this commit move OVL0 L0 (onto a contiguous buffer, or back to
 * LK's)?  Then it must not chase: the chase sends the flip event at the
 * vblank BEFORE the switch, while the previous buffer is still on screen.
 */
static bool geminipda_commit_moves_l0(struct geminipda_drm_device *sdev,
				      struct drm_atomic_state *old_state)
{
	struct drm_plane_state *ps =
		drm_atomic_get_new_plane_state(old_state, &sdev->primary_plane);
	u32 addr, lsp;
	bool aen;

	if (!sdev->zc_ok || !ps)
		return false;
	return sdev->cur_addr != sdev->lk_addr ||
	       geminipda_fb_scanout(sdev, ps, &addr, &lsp, &aen);
}

/*
 * drm_atomic_helper_commit_tail() plus the vblank-aligned copy, minus the
 * wait-for-vblank when refresh_hz == 0 (uncapped; see the software vblank
 * comment) or when the flip event was already sent at the chased vblank.
 * zc: a commit that switched L0 always waits for the vblank that applied
 * it, so cleanup_planes never releases a buffer that is still scanned.
 */
static void geminipda_drm_commit_tail(struct drm_atomic_state *old_state)
{
	struct drm_device *dev = old_state->dev;
	struct geminipda_drm_device *sdev = geminipda_drm_device_of_dev(dev);
	bool chased = false, flipped;

	drm_atomic_helper_commit_modeset_disables(dev, old_state);
	if (!geminipda_commit_moves_l0(sdev, old_state))
		chased = geminipda_drm_chase(sdev, old_state);
	sdev->commit_flipped = false;
	drm_atomic_helper_commit_planes(dev, old_state, 0);
	flipped = sdev->commit_flipped;
	drm_atomic_helper_commit_modeset_enables(dev, old_state);
	drm_atomic_helper_fake_vblank(old_state);
	drm_atomic_helper_commit_hw_done(old_state);
	if ((READ_ONCE(refresh_hz) && !chased) || flipped)
		drm_atomic_helper_wait_for_vblanks(dev, old_state);
	drm_atomic_helper_cleanup_planes(dev, old_state);
}

static const struct drm_mode_config_helper_funcs geminipda_drm_mode_config_helper_funcs = {
	.atomic_commit_tail = geminipda_drm_commit_tail,
};

static const struct drm_mode_config_funcs geminipda_drm_mode_config_funcs = {
	.fb_create = drm_gem_fb_create_with_dirty,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static struct drm_display_mode geminipda_drm_mode(unsigned int width,
						  unsigned int height,
						  unsigned int width_mm,
						  unsigned int height_mm)
{
	const struct drm_display_mode mode = {
		DRM_MODE_INIT(60, width, height, width_mm, height_mm)
	};

	return mode;
}

/*
 * RDMA0 frame interrupt.  Before the vblank core is up (probe self-test) it
 * only counts; afterwards it is the CRTC's vblank.
 */
static irqreturn_t geminipda_drm_rdma_irq(int irq, void *arg)
{
	struct geminipda_drm_device *sdev = arg;
	u32 sta = readl(sdev->rdma + RDMA_INT_STATUS);
	ktime_t now = ktime_get();

	if (!(sta & BIT(vblank_irq_bit)))
		return IRQ_NONE;
	writel(~sta, sdev->rdma + RDMA_INT_STATUS);

	WRITE_ONCE(sdev->hw_last, now);
	stat_vblank_irqs++;
	WRITE_ONCE(stat_irq_line, readl(sdev->rdma + RDMA_OUT_LINE_CNT) & 0xffff);

	if (READ_ONCE(sdev->drm_ready)) {
		if (sdev->zc_ok)
			geminipda_scanout_latch(sdev);	/* before the event goes out */
		drm_crtc_handle_vblank(&sdev->crtc);
	} else {
		if (!sdev->selftest_irqs++)
			sdev->selftest_first = now;
		/* storm guard: a frame IRQ can't come 100x in 200 ms */
		if (sdev->selftest_irqs > 100)
			writel(0, sdev->rdma + RDMA_INT_ENABLE);
	}
	return IRQ_HANDLED;
}

/*
 * ovl-l3: is LK's layer 3 safe to switch off?  It must point into LK's vram
 * (not at fb_base, which is the layer we draw into), fit inside it, and be
 * transparent: every 4th pixel of every 8th row must have alpha 0 (ARGB8888
 * little-endian, alpha = top byte; ~73k reads through the WC mapping).
 */
static bool geminipda_drm_ovl_l3_idle(struct geminipda_drm_device *sdev,
				      u64 fb_base, u32 fb_size)
{
	struct device *dev = sdev->dev.dev;
	u32 addr = readl(sdev->ovl + OVL_L_ADDR(OVL_L3));
	u32 size = readl(sdev->ovl + OVL_L_SRC_SIZE(OVL_L3));
	u32 pitch = readl(sdev->ovl + OVL_L_PITCH(OVL_L3)) & 0xffff;
	u32 w = size & 0xffff, h = size >> 16, x, y;
	u64 off;

	if (addr == fb_base || addr < fb_base || addr >= fb_base + fb_size) {
		dev_info(dev, "ovl0 L3 at 0x%08x is not LK's spare page: left on\n", addr);
		return false;
	}
	off = addr - fb_base;
	if (!w || !h || w * 4 > pitch || off + (u64)pitch * h > fb_size) {
		dev_info(dev, "ovl0 L3 %ux%u pitch %u doesn't fit LK's vram: left on\n",
			 w, h, pitch);
		return false;
	}
	for (y = 0; y < h; y += 8) {
		void __iomem *row = sdev->screen_base + off + (u64)y * pitch;

		for (x = 0; x < w; x += 4) {
			if (readl(row + x * 4) & 0xff000000) {
				dev_info(dev, "ovl0 L3 not transparent (x %u y %u): left on\n",
					 x, y);
				return false;
			}
		}
	}
	return true;
}

/*
 * Log which OVL0 layer scans out the LK buffer (for the zero-copy work) and,
 * with ovl_l3_off, switch off LK's transparent layer 3 (see the header).
 */
static void geminipda_drm_ovl_init(struct geminipda_drm_device *sdev,
				   u64 fb_base, u32 fb_size)
{
	struct device *dev = sdev->dev.dev;
	struct device_node *np = of_parse_phandle(dev->of_node, "mediatek,ovl", 0);
	void __iomem *ovl;
	u32 src;
	int n;

	if (!np)
		return;
	ovl = devm_of_iomap(dev, np, 0, NULL);
	of_node_put(np);
	if (IS_ERR(ovl)) {
		dev_warn(dev, "ovl0 map failed (%ld): L3 left on\n", PTR_ERR(ovl));
		return;
	}
	sdev->ovl = ovl;
	src = readl(ovl + OVL_SRC_CON);
	sdev->ovl_src_orig = src;
	for (n = 0; n < 4; n++) {
		u32 addr = readl(ovl + OVL_L_ADDR(n));

		dev_info(dev, "ovl0 L%d: en=%u con=0x%08x pitch=%u addr=0x%08x%s\n",
			 n, (src >> n) & 1, readl(ovl + OVL_L_CON(n)),
			 readl(ovl + OVL_L_PITCH(n)) & 0xffff, addr,
			 (addr >= fb_base && addr < fb_base + fb_size) ?
			 " <- LK framebuffer" : "");
	}

	sdev->ovl_l0_ours = (src & BIT(0)) && readl(ovl + OVL_L_ADDR(0)) == fb_base;
	if (!ovl_l3_off || !(src & BIT(OVL_L3)))
		return;
	/* Only ever turn L3 off while our layer (L0) is on and showing fb_base. */
	if (!(src & BIT(0)) || readl(ovl + OVL_L_ADDR(0)) != fb_base) {
		dev_info(dev, "ovl0 L0 is not LK's fb: L3 left on\n");
		return;
	}
	if (!geminipda_drm_ovl_l3_idle(sdev, fb_base, fb_size))
		return;
	writel(src & ~BIT(OVL_L3), ovl + OVL_SRC_CON);
	sdev->ovl_l3_cleared = true;
	dev_info(dev, "ovl0 L3 (transparent) off: SRC_CON 0x%x -> 0x%x\n",
		 src, readl(ovl + OVL_SRC_CON));
}

/*
 * zc: usable when L0 is LK's layer (on, showing fb_base) and the RDMA0 frame
 * IRQ works (the switch must happen in the vertical blank).  Only reads.
 */
static void geminipda_zc_init(struct geminipda_drm_device *sdev, u64 fb_base)
{
	struct device *dev = sdev->dev.dev;

	if (!sdev->ovl || !sdev->ovl_l0_ours || !sdev->hw || fb_base >= SZ_4G) {
		dev_info(dev, "zero-copy unavailable (ovl0 L0 %s, %s vblank): copy only\n",
			 sdev->ovl_l0_ours ? "LK's" : "unknown",
			 sdev->hw ? "hw" : "software");
		return;
	}
	sdev->lk_addr = fb_base;
	sdev->l0_con_lk = readl(sdev->ovl + OVL_L_CON(0));
	sdev->l0_pitch_lk = readl(sdev->ovl + OVL_L_PITCH(0));
	sdev->cur_addr = sdev->lk_addr;
	sdev->cur_pitch = sdev->l0_pitch_lk;
	sdev->cur_con = sdev->l0_con_lk;
	sdev->zc_ok = true;
	dev_info(dev, "zero-copy available (zero_copy=%d): L0 con 0x%x pitch 0x%x addr 0x%x, CMA %s\n",
		 zero_copy, sdev->l0_con_lk, sdev->l0_pitch_lk, sdev->lk_addr,
		 IS_ENABLED(CONFIG_DMA_CMA) ? "on" : "OFF");
}

/* Put LK's SRC_CON back (remove / shutdown). */
static void geminipda_drm_ovl_fini(struct geminipda_drm_device *sdev)
{
	if (sdev->zc_ok) {	/* zc: L0 back on LK's buffer, LK's CON/PITCH */
		WRITE_ONCE(sdev->crtc_on, false);
		geminipda_scanout_lk(sdev);
		geminipda_scanout_apply_now(sdev);
	}
	geminipda_drm_ovl_l0(sdev, true);	/* blank-l0: leave LK's layer on */
	if (!sdev->ovl_l3_cleared)
		return;
	writel(readl(sdev->ovl + OVL_SRC_CON) | BIT(OVL_L3),
	       sdev->ovl + OVL_SRC_CON);
	sdev->ovl_l3_cleared = false;
}

/*
 * Map RDMA0 from the mediatek,rdma phandle, take its interrupt and check it
 * ticks at a plausible frame rate.  Any failure leaves sdev->hw false (the
 * software vblank is used) and RDMA0 INT_ENABLE as it was.
 */
static void geminipda_drm_hw_vblank_init(struct geminipda_drm_device *sdev)
{
	struct device *dev = sdev->dev.dev;
	struct device_node *np;
	u32 con, bit;
	unsigned int n, period_us = 0;
	int ret;

	if (!hw_vblank || vblank_irq_bit > 5)
		return;
	np = of_parse_phandle(dev->of_node, "mediatek,rdma", 0);
	if (!np) {
		dev_info(dev, "no mediatek,rdma in DT: software vblank\n");
		return;
	}
	sdev->rdma = devm_of_iomap(dev, np, 0, NULL);
	sdev->rdma_irq = irq_of_parse_and_map(np, 0);
	of_node_put(np);
	if (IS_ERR(sdev->rdma) || !sdev->rdma_irq) {
		dev_warn(dev, "rdma0 map/irq failed: software vblank\n");
		sdev->rdma = NULL;
		return;
	}

	con = readl(sdev->rdma + RDMA_GLOBAL_CON);
	sdev->rdma_inten_orig = readl(sdev->rdma + RDMA_INT_ENABLE);
	dev_info(dev, "rdma0: global_con=0x%08x size=%ux%u int_en=0x%x line=%u\n",
		 con, readl(sdev->rdma + RDMA_SIZE_CON_0) & 0x1fff,
		 readl(sdev->rdma + RDMA_SIZE_CON_1) & 0xfffff,
		 sdev->rdma_inten_orig,
		 readl(sdev->rdma + RDMA_OUT_LINE_CNT) & 0xffff);
	if (!(con & 1)) {
		dev_warn(dev, "rdma0 not running: software vblank\n");
		return;
	}

	bit = BIT(vblank_irq_bit);
	/* all sources off and acknowledged before the line is requested */
	writel(0, sdev->rdma + RDMA_INT_ENABLE);
	writel(0, sdev->rdma + RDMA_INT_STATUS);
	ret = devm_request_irq(dev, sdev->rdma_irq, geminipda_drm_rdma_irq, 0,
			       "geminipda-drm-vblank", sdev);
	if (ret) {
		dev_warn(dev, "request_irq(%d): %d: software vblank\n",
			 sdev->rdma_irq, ret);
		return;
	}

	/* Self-test: ~200 ms of frame interrupts. */
	writel(bit, sdev->rdma + RDMA_INT_ENABLE);
	msleep(200);
	writel(0, sdev->rdma + RDMA_INT_ENABLE);
	n = READ_ONCE(sdev->selftest_irqs);
	if (n > 1)
		period_us = div_u64(ktime_us_delta(READ_ONCE(sdev->hw_last),
						   sdev->selftest_first), n - 1);
	stat_hw_period_us = period_us;

	if (n < 5 || n > 30 || period_us < 8000 || period_us > 34000) {
		dev_warn(dev, "rdma0 bit %u self-test: %u irqs in 200 ms (period %u us): software vblank\n",
			 vblank_irq_bit, n, period_us);
		devm_free_irq(dev, sdev->rdma_irq, sdev);
		return;
	}

	sdev->hw = true;
	dev_info(dev, "hardware vblank: rdma0 bit %u, %u irqs in 200 ms, period %u us (%u.%02u Hz), line at irq %u\n",
		 vblank_irq_bit, n, period_us, 1000000 / period_us,
		 (100000000 / period_us) % 100, stat_irq_line);
}

static void geminipda_drm_hw_vblank_fini(struct geminipda_drm_device *sdev)
{
	if (!sdev->hw)
		return;
	WRITE_ONCE(sdev->drm_ready, false);
	/*
	 * Not LK's 0x3f: the IRQ stays requested until devm teardown, and
	 * with nobody handling the line afterwards the sources are unused.
	 */
	writel(0, sdev->rdma + RDMA_INT_ENABLE);
}

static struct geminipda_drm_device *
geminipda_drm_device_create(struct drm_driver *drv, struct platform_device *pdev)
{
	struct geminipda_drm_device *sdev;
	struct drm_device *dev;
	struct drm_plane *primary_plane;
	struct drm_crtc *crtc;
	struct drm_encoder *encoder;
	struct drm_connector *connector;
	const struct drm_format_info *format;
	u64 fb_base;
	u32 fb_size;
	unsigned long max_width, max_height;
	size_t nformats;
	int ret;

	sdev = devm_drm_dev_alloc(&pdev->dev, drv, struct geminipda_drm_device, dev);
	if (IS_ERR(sdev))
		return ERR_CAST(sdev);
	dev = &sdev->dev;
	platform_set_drvdata(pdev, sdev);
	spin_lock_init(&sdev->flip_lock);

	/*
	 * 64-bit DMA mask for geminipda_drm_sync_range_for_cpu(): RAM runs
	 * to 0x140000000, and the OF default (32-bit) would bounce shmem
	 * pages above 4 GiB through swiotlb (from 509bd9e).
	 */
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (ret)
		drm_warn(dev, "no 64-bit DMA mask (%d); GPU frames may show stale pixels\n", ret);

	/* --- Hardware settings ------------------------------------- */
	ret = geminipda_drm_get_geometry(&fb_base, &fb_size);
	if (ret) {
		drm_err(dev, "no LK framebuffer geometry in /chosen\n");
		return ERR_PTR(ret);
	}

	/* Sanity: the framebuffer must live inside DRAM. */
	if (!fb_base || fb_base < 0x40000000ULL ||
	    fb_base + fb_size > 0x140000000ULL) {
		drm_err(dev, "implausible LK framebuffer 0x%llx+0x%x\n",
			fb_base, fb_size);
		return ERR_PTR(-ENODEV);
	}

	format = drm_format_info(GEMINIPDA_DRM_FORMAT);
	if (!format)
		return ERR_PTR(-EINVAL);

	sdev->pitch = GEMINIPDA_DRM_PITCH;
	if ((u64)sdev->pitch * GEMINIPDA_DRM_HEIGHT > fb_size) {
		drm_err(dev, "framebuffer too small for 1080x2160x32 (%u bytes)\n",
			fb_size);
		return ERR_PTR(-EINVAL);
	}

	sdev->mode = geminipda_drm_mode(GEMINIPDA_DRM_WIDTH,
					GEMINIPDA_DRM_HEIGHT,
					GEMINIPDA_DRM_WIDTH_MM,
					GEMINIPDA_DRM_HEIGHT_MM);
	sdev->format = format;

	drm_dbg(dev, "display mode={" DRM_MODE_FMT "}\n", DRM_MODE_ARG(&sdev->mode));
	drm_dbg(dev, "framebuffer 0x%llx+0x%x, stride=%u bytes\n",
		fb_base, fb_size, sdev->pitch);

	/* --- Scanout memory ---------------------------------------- */
	/*
	 * A plain ioremap_wc, like geminipda-fb: the region is reserved
	 * by LK's own /reserved-memory node and is not claimed through the
	 * aperture API by any other driver here, so generic
	 * drm_aperture_remove_conflicting_* is unnecessary.
	 */
	sdev->screen_base = devm_ioremap_wc(dev->dev, fb_base, fb_size);
	if (!sdev->screen_base)
		return ERR_PTR(-ENOMEM);

	/* --- Modesetting ------------------------------------------- */
	ret = drmm_mode_config_init(dev);
	if (ret)
		return ERR_PTR(ret);

	max_width = max_t(unsigned long, GEMINIPDA_DRM_WIDTH, DRM_SHADOW_PLANE_MAX_WIDTH);
	max_height = max_t(unsigned long, GEMINIPDA_DRM_HEIGHT, DRM_SHADOW_PLANE_MAX_HEIGHT);

	dev->mode_config.min_width = GEMINIPDA_DRM_WIDTH;
	dev->mode_config.max_width = max_width;
	dev->mode_config.min_height = GEMINIPDA_DRM_HEIGHT;
	dev->mode_config.max_height = max_height;
	dev->mode_config.preferred_depth = format->depth;
	dev->mode_config.funcs = &geminipda_drm_mode_config_funcs;
	dev->mode_config.helper_private = &geminipda_drm_mode_config_helper_funcs;

	/* Primary plane */
	nformats = drm_fb_build_fourcc_list(dev, &format->format, 1,
					    sdev->formats, ARRAY_SIZE(sdev->formats));

	primary_plane = &sdev->primary_plane;
	ret = drm_universal_plane_init(dev, primary_plane, 0,
				       &geminipda_drm_primary_plane_funcs,
				       sdev->formats, nformats,
				       geminipda_drm_primary_plane_format_modifiers,
				       DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret)
		return ERR_PTR(ret);
	drm_plane_helper_add(primary_plane, &geminipda_drm_primary_plane_helper_funcs);
	drm_plane_enable_fb_damage_clips(primary_plane);

	/* CRTC */
	crtc = &sdev->crtc;
	ret = drm_crtc_init_with_planes(dev, crtc, primary_plane, NULL,
					&geminipda_drm_crtc_funcs, NULL);
	if (ret)
		return ERR_PTR(ret);
	drm_crtc_helper_add(crtc, &geminipda_drm_crtc_helper_funcs);

	/* Encoder */
	encoder = &sdev->encoder;
	ret = drm_encoder_init(dev, encoder, &geminipda_drm_encoder_funcs,
			       DRM_MODE_ENCODER_DSI, NULL);
	if (ret)
		return ERR_PTR(ret);
	encoder->possible_crtcs = drm_crtc_mask(crtc);

	/* Connector */
	connector = &sdev->connector;
	ret = drm_connector_init(dev, connector, &geminipda_drm_connector_funcs,
				 DRM_MODE_CONNECTOR_DSI);
	if (ret)
		return ERR_PTR(ret);
	drm_connector_helper_add(connector, &geminipda_drm_connector_helper_funcs);

	ret = drm_connector_set_panel_orientation(connector, panel_orientation);
	if (ret) {
		drm_err(dev, "failed to set panel orientation: %d\n", ret);
		return ERR_PTR(ret);
	}

	ret = drm_connector_attach_encoder(connector, encoder);
	if (ret)
		return ERR_PTR(ret);

	/* Software vblank: one CRTC, timer armed by enable_vblank. */
	hrtimer_init(&sdev->vblank_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	sdev->vblank_timer.function = geminipda_drm_vblank_tick;
	ret = drm_vblank_init(dev, 1);
	if (ret)
		return ERR_PTR(ret);

	/* Hardware vblank from RDMA0 if the DT wires it (falls back above). */
	geminipda_drm_ovl_init(sdev, fb_base, fb_size);
	geminipda_drm_hw_vblank_init(sdev);
	if (sdev->hw && stat_hw_period_us) {
		/*
		 * Report the panel's real rate. The mode said 60 Hz, but the
		 * frame interrupt runs every ~18.5 ms (54 Hz; stock Android:
		 * "2160 x 1080, 53.91 fps"), so KWin scheduled for 60 Hz,
		 * committed ~57 frames/s and the extra ones were replaced
		 * before they reached the panel.
		 */
		sdev->mode.clock = DIV_ROUND_CLOSEST_ULL((u64)sdev->mode.htotal *
						 sdev->mode.vtotal * 1000ULL,
						 stat_hw_period_us);
		drm_info(dev, "mode refresh %d Hz from the measured vblank (%u us)\n",
			 drm_mode_vrefresh(&sdev->mode), stat_hw_period_us);
	}
	geminipda_zc_init(sdev, fb_base);
	geminipda_panel_init(sdev);
	WRITE_ONCE(sdev->drm_ready, true);

	drm_mode_config_reset(dev);

	return sdev;
}

/*
 * Console handback (2026-10-19, "lastclose1").  The text console is fbcon
 * on geminipda-fb, which draws into the same LK buffer but cannot switch
 * the display back on, and DRM fbdev emulation is off in this kernel, so
 * nothing restores the screen when the last DRM client (KWin at logout)
 * exits: its CRTC disable left OVL0 L0 off (blank-l0) and the backlight
 * blanked (backlight_disable() sets BL_CORE_FBBLANK, which userspace's
 * bl_power can't clear) -> greetd/tuigreet ran on a dark panel.  With no
 * DRM client left, show the LK buffer again.  The CRTC state stays "off";
 * the next compositor's modeset enables it as usual (both calls are then
 * no-ops).
 */
static void geminipda_drm_lastclose(struct drm_device *dev)
{
	struct geminipda_drm_device *sdev = geminipda_drm_device_of_dev(dev);
	int idx;

	if (!drm_dev_enter(dev, &idx))
		return;
	/* zc: the plane is disabled by now (fb removal); make sure L0 is LK's */
	if (!READ_ONCE(sdev->crtc_on))
		geminipda_scanout_lk(sdev);
	geminipda_drm_ovl_l0(sdev, true);
	if (geminipda_panel_lit(sdev))
		geminipda_drm_set_backlight(true);
	drm_dev_exit(idx);
}

DEFINE_DRM_GEM_FOPS(geminipda_drm_fops);

static struct drm_driver geminipda_drm_driver = {
	/* DRM_GEM_SHMEM_DRIVER_OPS, with our dumb_create (zc: contiguous when on) */
	.gem_prime_import_sg_table = drm_gem_shmem_prime_import_sg_table,
	.dumb_create		= geminipda_drm_dumb_create,
	.name			= DRIVER_NAME,
	.desc			= DRIVER_DESC,
	.date			= DRIVER_DATE,
	.major			= DRIVER_MAJOR,
	.minor			= DRIVER_MINOR,
	.driver_features	= DRIVER_ATOMIC | DRIVER_GEM | DRIVER_MODESET,
	.fops			= &geminipda_drm_fops,
	.lastclose		= geminipda_drm_lastclose,
};

static int geminipda_drm_probe(struct platform_device *pdev)
{
	struct geminipda_drm_device *sdev;
	struct drm_device *dev;
	int ret;

	sdev = geminipda_drm_device_create(&geminipda_drm_driver, pdev);
	if (IS_ERR(sdev))
		return PTR_ERR(sdev);
	dev = &sdev->dev;

	ret = drm_dev_register(dev, 0);
	if (ret) {
		geminipda_panel_fini(sdev);
		return ret;
	}

	drm_fbdev_generic_setup(dev, 0);

	return 0;
}

static int geminipda_drm_remove(struct platform_device *pdev)
{
	struct geminipda_drm_device *sdev = platform_get_drvdata(pdev);
	struct drm_device *dev = &sdev->dev;

	drm_dev_unplug(dev);
	drm_atomic_helper_shutdown(dev);
	geminipda_panel_fini(sdev);
	geminipda_drm_hw_vblank_fini(sdev);
	geminipda_drm_ovl_fini(sdev);
	sdev->vblank_on = false;
	hrtimer_cancel(&sdev->vblank_timer);

	return 0;
}

static void geminipda_drm_shutdown(struct platform_device *pdev)
{
	struct geminipda_drm_device *sdev = platform_get_drvdata(pdev);

	drm_atomic_helper_shutdown(&sdev->dev);
	geminipda_panel_fini(sdev);
	geminipda_drm_hw_vblank_fini(sdev);
	geminipda_drm_ovl_fini(sdev);
	sdev->vblank_on = false;
	hrtimer_cancel(&sdev->vblank_timer);
}

/*
 * panel-pm in system suspend (panel_suspend=1): stock lcm_suspend before
 * the SoC sleeps, so the panel is unbiased for the whole sleep (and through
 * a hang); full re-init on resume, only if it was on before.  Never fails
 * suspend/resume: off always ends in the safe state, a failed on stays dark.
 */
static int geminipda_drm_pm_suspend(struct device *dev)
{
	struct geminipda_drm_device *sdev = dev_get_drvdata(dev);
	int n;

	/*
	 * zc: like primary_display_suspend(), which waits for frame done before
	 * it stops the path: let a pending L0 switch reach the screen first
	 * (<= 3 frames), else write it now.
	 */
	for (n = 0; sdev->zc_ok && READ_ONCE(sdev->flip_pending) && n < 6; n++)
		msleep(10);
	geminipda_scanout_apply_now(sdev);

	mutex_lock(&panel_lock);
	sdev->panel_resume_on = false;
	if (READ_ONCE(panel_suspend) && sdev->panel_ok &&
	    (sdev->panel_kind != PANEL_NT36672 || READ_ONCE(nt36672_suspend)) &&
	    sdev->panel_state == PANEL_ON) {
		geminipda_panel_off(sdev);
		sdev->panel_resume_on = true;
	}
	mutex_unlock(&panel_lock);
	return 0;
}

static int geminipda_drm_pm_resume(struct device *dev)
{
	struct geminipda_drm_device *sdev = dev_get_drvdata(dev);

	/* zc: in case the OVL lost L0's setting in sleep (it has not so far) */
	if (sdev->zc_ok && readl(sdev->ovl + OVL_L_ADDR(0)) != sdev->cur_addr &&
	    !sdev->flip_pending)
		dev_warn(dev, "zero-copy: L0 addr 0x%x after resume, expected 0x%x: rewritten\n",
			 readl(sdev->ovl + OVL_L_ADDR(0)), sdev->cur_addr);
	geminipda_scanout_apply_now(sdev);

	mutex_lock(&panel_lock);
	if (sdev->panel_resume_on) {
		sdev->panel_resume_on = false;
		geminipda_panel_on(sdev);
	}
	mutex_unlock(&panel_lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(geminipda_drm_pm_ops,
				geminipda_drm_pm_suspend, geminipda_drm_pm_resume);

static const struct of_device_id geminipda_drm_of_match[] = {
	{ .compatible = "planet,geminipda-drm" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, geminipda_drm_of_match);

static struct platform_driver geminipda_drm_platform_driver = {
	.driver = {
		.name = DRIVER_NAME,
		.of_match_table = geminipda_drm_of_match,
		.pm = pm_sleep_ptr(&geminipda_drm_pm_ops),
	},
	.probe = geminipda_drm_probe,
	.remove = geminipda_drm_remove,
	.shutdown = geminipda_drm_shutdown,
};
module_platform_driver(geminipda_drm_platform_driver);

MODULE_AUTHOR("gemini-nixos");
MODULE_DESCRIPTION(DRIVER_DESC);
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:" DRIVER_NAME);
