// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// Signed/widened frame budget, clamped before converting back to the SDK type.
uint32_t rf_h264_rc_target_bits(uint32_t budget, uint32_t recent_average);
uint32_t rf_h264_rc_fix_count(void);

#ifdef __cplusplus
}
#endif
