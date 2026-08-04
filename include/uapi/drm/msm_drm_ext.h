/* CAF MSM DRM extensions stub for 5.15 compat */
#ifndef _UAPI_MSM_DRM_EXT_H
#define _UAPI_MSM_DRM_EXT_H
struct drm_msm_ext_hdr_metadata {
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
};
#endif
