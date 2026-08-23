#ifndef _DRM_COMPAT_5_15_H
#define _DRM_COMPAT_5_15_H

#include <linux/dma-resv.h>
#include <drm/drm_bridge.h>
#include <drm/drm_vblank.h>
#include <drm/drm_crtc.h>
#include <drm/drm_panel.h>
#include <drm/drm_encoder.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_irq.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_gem.h>
#include <drm/sde_drm.h>

#define drm_debug __drm_debug
#ifndef DRM_MODE_FLAG_SEAMLESS
#define DRM_MODE_FLAG_SEAMLESS (1<<31)
#endif
#ifndef DRM_MODE_FLAG_CMD_MODE_PANEL
#define DRM_MODE_FLAG_CMD_MODE_PANEL (1<<30)
#endif
#ifndef DRM_MODE_FLAG_VID_MODE_PANEL
#define DRM_MODE_FLAG_VID_MODE_PANEL (1<<29)
#endif

/* drm_encoder->bridge removed in 5.15; use bridge chain API */
#define encoder_bridge(e) drm_bridge_chain_get_first_bridge(e)

/* reservation_object → dma_resv (5.15 rename) */
#define reservation_object dma_resv
#define reservation_object_list dma_resv_list
#define reservation_object_wait_timeout_rcu dma_resv_wait_timeout
#define reservation_object_get_excl_rcu dma_resv_get_excl_unlocked
#define reservation_object_init dma_resv_init
#define reservation_object_fini dma_resv_fini

/* CAF-specific DRM events (not in upstream 5.15) */
#define DRM_EVENT_AD_BACKLIGHT    0x80000001
#define DRM_EVENT_CRTC_POWER      0x80000002
#define DRM_EVENT_IDLE_NOTIFY     0x80000003
#define DRM_EVENT_HISTOGRAM       0x80000004
#define DRM_EVENT_SDE_POWER       0x80000005
#define DRM_EVENT_LTM_HIST        0x80000006
#define DRM_EVENT_LTM_WB_PB       0x80000007
#define DRM_EVENT_LTM_OFF         0x80000008
#define DRM_EVENT_BLANK           0x80000009
#define DRM_EVENT_PANEL_DEAD      0x8000000A
#define DRM_EVENT_SDE_HW_RECOVERY 0x8000000B
#define DRM_EVENT_SYS_BACKLIGHT   0x8000000C

/* DRM panel blank states (CAF → 5.15 compat) */
#define DRM_PANEL_BLANK_UNBLANK      0
#define DRM_PANEL_BLANK_LP           1
#define DRM_PANEL_BLANK_POWERDOWN    2
#define DRM_PANEL_BLANK_FPS_CHANGE   3
#define DRM_PANEL_EARLY_EVENT_BLANK  0xF0
#define DRM_PANEL_EVENT_BLANK        0xF1

/* Stub structs for CAF-specific types */
struct drm_msm_event_req {
	int object_id;
	int object_type;
	int event;
	int data[16];
};
struct drm_msm_event_info {
	int object_id;
	int object_type;
	int event;
	int data[16];
};
static inline struct drm_msm_event_req *to_event_req(struct drm_msm_event_info *i) { return (struct drm_msm_event_req *)i; }
struct drm_msm_event_resp {
	struct drm_event base;
	struct drm_msm_event_info info;
	int data[32];
};
struct drm_msm_power_ctrl {
	int enable;
	int dummy[7];
};
/* 5.15 DRM compat */
#define DRIVER_PRIME 0
struct drm_msm_ext_hdr_metadata {
	unsigned int hdr_state;
	unsigned int hdr_supported;
	unsigned int eotf;
	unsigned int display_primaries_x[3];
	unsigned int display_primaries_y[3];
	unsigned int white_point_x;
	unsigned int white_point_y;
	unsigned int max_luminance;
	unsigned int min_luminance;
	unsigned int max_content_light_level;
	unsigned int max_average_light_level;
	unsigned int hdr_plus_payload_size;
	unsigned char *hdr_plus_payload;
	unsigned int hdr_plus_app_ver;
	unsigned int dynamic_hdr_update;
	unsigned int dynamic_hdr_payload_size;
	unsigned char dynamic_hdr_payload[256];
};
#define HDR_PRIMARIES_COUNT 3
struct drm_msm_ext_hdr_properties {
	unsigned int hdr_metadata_type_one;
	unsigned int hdr_eotf;
	unsigned int hdr_max_luminance;
	unsigned int hdr_avg_luminance;
	unsigned int hdr_min_luminance;
	unsigned int hdr_supported;
	unsigned int hdr_plus_app_ver;
	unsigned int color_enc_fmt;
	unsigned int hdr_plus_supported;
};
/* drm_dp_link was removed from upstream 5.15; keep the pre-removal layout
 * that the CAF DP code uses (link rate/lanes/capabilities) */
#define DP_LINK_CAP_ENHANCED_FRAMING	(1 << 0)
#define DP_LINK_CAP_UPSUPPORT		(1 << 1)
/* CAF-only input values; 16+ to avoid clashing with the 5.15 CEA enum
 * (these cases are never hit by userspace, which uses standard values) */
#define DRM_MODE_DP_COLORIMETRY_SRGB		0x10
#define DRM_MODE_DP_COLORIMETRY_RGB_WIDE_GAMUT	0x11
#define DRM_MODE_DP_COLORIMETRY_SCRGB		0x12
struct drm_dp_link {
	unsigned char revision;
	unsigned int rate;
	unsigned int num_lanes;
	unsigned long capabilities;
};
struct drm_hdr_meta { int __dummy; };
#define DISPLAY_PRIMARIES_MAX 3
struct drm_panel_hdr_properties {
	unsigned int hdr_enabled;
	unsigned int display_primaries[DISPLAY_PRIMARIES_MAX];
	unsigned int peak_brightness;
	unsigned int blackness_level;
};
struct drm_panel_notifier {
	void *data;
	unsigned int refresh_rate;
	unsigned int id;
	struct notifier_block nb;
};

#define SDE_PIX_FMT_RGB_565_UBWC      0x1012
#define SDE_PIX_FMT_RGBA_8888_UBWC    0x1013
#define SDE_PIX_FMT_RGBX_8888_UBWC    0x1014
#define SDE_PIX_FMT_Y_CBCR_H2V2_UBWC  0x1015
#define SDE_PIX_FMT_RGBA_1010102_UBWC 0x1016
#define V4L2_CID_SDE_ROTATOR_SECURE        0x0A046000
#define V4L2_CID_SDE_ROTATOR_SECURE_CAMERA 0x0A046001
static inline void dmac_flush_range(const void *s, const void *e) {}
#define unmap_kernel_range vunmap_range

/* ION compat stubs (ION removed in 5.15) */
#define ION_FLAG_SECURE            0x1
#define ION_FLAG_CP_PIXEL          0x2
#define ION_FLAG_CP_SEC_DISPLAY    0x4
#define ION_FLAG_CP_CAMERA_PREVIEW 0x8
/* Guarded: linux/ion.h (kgsl port) also defines ION_FLAG_CACHED and msm_gem.c
 * includes it before msm_drv.h, so an unconditional #define here redefines it.
 * Keep the first definition (linux/ion.h's 1 == the real 4.19 value). */
#ifndef ION_FLAG_CACHED
#define ION_FLAG_CACHED            0
#endif

/* DMA attr compat */
#define DMA_ATTR_DELAYED_UNMAP 0
#define DMA_ATTR_IOMMU_USE_UPSTREAM_HINT 0

/* CAF FPS enum */
enum fps {
	FPS0 = 0, FPS30 = 30, FPS48 = 48, FPS60 = 60,
	FPS90 = 90, FPS120 = 120, FPS144 = 144
};

/*
 * CAF MIPI DSI compat.
 *
 * PORT-FIX(2026-08-22): these must match the 4.19 bit layout, not be 0.
 * The DSI command DMA path in dsi_ctrl.c keys FETCH_MEMORY kickoff on
 * MIPI_DSI_MSG_LASTCOMMAND; stubbing it to 0 made dsi_message_tx() take
 * the "not last command" branch forever, so read/DC commands were never
 * kicked off to the panel (DSI_RDBK read_cnt==0 -> "no data read").
 * BIT(0)/BIT(1) are REQ_ACK/USE_LPM (mainline 5.15 drm_mipi_dsi.h);
 * BIT(4)/BIT(5) are ASYNC_OVERRIDE/CMD_DMA_SCHED (dsi_panel.h).  DT command
 * headers (data[3]) also encode these bits, so the layout must stay 4.19's.
 */
#define MIPI_DSI_MSG_UNICAST BIT(2)
#define MIPI_DSI_MSG_LASTCOMMAND BIT(3)
#define MIPI_DSI_MSG_USE_LATEST_CONFIG 0
#define MIPI_DSI_MODE_VIDEO_HSA 0
#define MIPI_DSI_MODE_VIDEO_HBP 0
#define MIPI_DSI_MODE_VIDEO_HFP 0
#define MIPI_DSI_MODE_VIDEO_BLLP 0
#define MIPI_DSI_MODE_VIDEO_EOF_BLLP 0

/* drm_connector compat - panel and encoder_ids removed in 5.15 */
#define drm_panel_notifier_call_chain(p, e, d) do { } while (0)



/* iommu_attr compat */
enum iommu_attr {
	DOMAIN_ATTR_EARLY_MAP,
	DOMAIN_ATTR_MAX,
};

/* Stub for of_fdt_get_ddrtype */
static inline int of_fdt_get_ddrtype(void) { return 0; }

/* QCOM DRM format modifiers */
/* distinct bits so every OR-combination is unique (CAF values removed in 5.15) */
#define DRM_FORMAT_MOD_QCOM_TIGHT fourcc_mod_code(QCOM, 2)
#define DRM_FORMAT_MOD_QCOM_TILE  fourcc_mod_code(QCOM, 4)
#define DRM_FORMAT_MOD_QCOM_DX    fourcc_mod_code(QCOM, 8)

/* vrefresh removed from drm_display_mode in 5.15 */
#define mode_vrefresh(m) drm_mode_vrefresh(m)

/* CAF rotator defines */
#define SDE_PIX_FMT_Y_CBCR_H2V2               0x32315659
#define SDE_PIX_FMT_RGBX_1010102_UBWC         0x1020
#define SDE_PIX_FMT_Y_CBCR_H2V2_TP10_UBWC     0x1021
#define SDE_PIX_FMT_Y_CBCR_H2V2_P010_UBWC     0x1022
#define SDE_PIX_FMT_Y_CBCR_H2V2_VENUS         0x1023
#define SDE_PIX_FMT_Y_CBCR_H2V2_P010_VENUS    0x1024
#define VIDIOC_S_SDE_ROTATOR_FENCE            0xC05C6F01
#define VIDIOC_G_SDE_ROTATOR_FENCE            0xC05C6F02
#define VIDIOC_S_SDE_ROTATOR_COMP_RATIO       0xC05C6F03
struct msm_sde_rotator_fence {
	int type;
	int index;
	int fd;
	u32 flags;
};
struct msm_sde_rotator_comp_ratio {
	u32 session_id;
	u32 index;
	u64 comp_ratio;
};

#endif
