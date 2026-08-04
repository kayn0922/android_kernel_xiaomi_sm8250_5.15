/* Compatibility shim: CAF DP test patterns → upstream 5.15 naming */
#ifndef _DP_COMPAT_H_
#define _DP_COMPAT_H_
#include <drm/drm_dp_helper.h>

/* CAF → upstream mapping */
#define DP_TEST_PHY_TEST_PATTERN_NONE                    DP_PHY_TEST_PATTERN_NONE
#define DP_TEST_PHY_TEST_PATTERN_D10_2                   DP_PHY_TEST_PATTERN_D10_2
#define DP_TEST_PHY_TEST_PATTERN_ERROR_COUNT             DP_PHY_TEST_PATTERN_ERROR_COUNT
#define DP_TEST_PHY_TEST_PATTERN_PRBS7                   DP_PHY_TEST_PATTERN_PRBS7
#define DP_TEST_PHY_TEST_PATTERN_80_BIT_CUSTOM           DP_PHY_TEST_PATTERN_80BIT_CUSTOM
#define DP_TEST_PHY_TEST_PATTERN_CP2520                  DP_PHY_TEST_PATTERN_CP2520

/* DPCD 0x248 register address (not defined in upstream 5.15) */
#define DP_TEST_PHY_PATTERN                              0x248

/* Underscore variants */
#define DP_TEST_PHY_PATTERN_NONE                         DP_PHY_TEST_PATTERN_NONE
#define DP_TEST_PHY_PATTERN_D10_2_NO_SCRAMBLING          0x5  /* CAF custom */
#define DP_PHY_TEST_PATTERN_D10_2_NO_SCRAMBLING          0x5  /* CAF custom */
#define DP_TEST_PHY_PATTERN_SYMBOL_ERR_MEASUREMENT_CNT   DP_PHY_TEST_PATTERN_ERROR_COUNT
#define DP_TEST_PHY_PATTERN_PRBS7                        DP_PHY_TEST_PATTERN_PRBS7
#define DP_TEST_PHY_PATTERN_80_BIT_CUSTOM_PATTERN        DP_PHY_TEST_PATTERN_80BIT_CUSTOM
#define DP_TEST_PHY_PATTERN_CP2520_PATTERN_1             0x15
#define DP_TEST_PHY_PATTERN_CP2520_PATTERN_2             0x16
#define DP_TEST_PHY_PATTERN_CP2520_PATTERN_3             0x17
#endif
