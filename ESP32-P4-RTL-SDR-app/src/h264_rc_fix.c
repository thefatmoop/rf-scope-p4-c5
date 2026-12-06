/*
 * SPDX-FileCopyrightText: 2024-2026 Espressif Systems (Shanghai) CO LTD
 * SPDX-FileCopyrightText: 2026 RF Scope contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Narrow compatibility fix for the prebuilt esp_h264 1.3.8 rate controller.
 * Algorithm/prefix reference: Espressif esp-h264-component h264_rc.c at
 * 49c01c0 (hw/src/h264_rc.c, Apache-2.0). The exact linked 1.3.8 P4 archive
 * was inspected: esp_h264_rc_start uses 32-bit MUL/SUB followed by DIVU;
 * budget is offset12, recent average32, target8, MAD52/56 and MB count60.
 * Its unsigned subtraction wraps after a sufficiently large IDR/bitrate cut.
 *
 * Normal inputs and other SDK versions retain the SDK implementation. Only
 * cases whose original 32-bit budget expression overflows are repaired here.
 * The private ABI prefix is intentionally gated on the verified version.
 * Enable with -Wl,--wrap=esp_h264_rc_start; no SDK archive mutation is needed.
 */
#include "h264_rc_fix.h"
#include <stdbool.h>
#include <stddef.h>
#include <limits.h>
#include <stdatomic.h>
#include <string.h>

typedef struct {
    uint8_t qp_max, qp_min;
    int8_t qpm, eqp;
    uint8_t qp_average_frame;
    uint32_t target_frame_bits, bits_per_frame;
    uint32_t frame_bits_last[4], frame_bits_last4_average;
    float mad[4], mad_last4_average, mad_frame_pred;
    uint16_t mb_cnt;
} rc_prefix_138;

_Static_assert(sizeof(float) == 4, "Verified H.264 ABI requires 32-bit float");
_Static_assert(offsetof(rc_prefix_138, target_frame_bits) == 8, "H.264 target ABI");
_Static_assert(offsetof(rc_prefix_138, bits_per_frame) == 12, "H.264 budget ABI");
_Static_assert(offsetof(rc_prefix_138, frame_bits_last4_average) == 32, "H.264 average ABI");
_Static_assert(offsetof(rc_prefix_138, mad_last4_average) == 52, "H.264 MAD ABI");
_Static_assert(offsetof(rc_prefix_138, mad_frame_pred) == 56, "H.264 predicted MAD ABI");
_Static_assert(offsetof(rc_prefix_138, mb_cnt) == 60, "H.264 MB ABI");

static _Atomic uint32_t corrections;
extern const char *esp_h264_get_version(void);
extern void __real_esp_h264_rc_start(void *, bool, uint32_t *, uint32_t *, uint8_t *);

uint32_t rf_h264_rc_target_bits(uint32_t budget, uint32_t recent_average)
{
    int64_t target = ((int64_t)budget * 10 - (int64_t)recent_average * 4) / 6;
    if (target < 1) return 1;
    if (target > UINT32_MAX) return UINT32_MAX;
    return (uint32_t)target;
}

uint32_t rf_h264_rc_fix_count(void)
{
    return atomic_load_explicit(&corrections, memory_order_relaxed);
}

void __wrap_esp_h264_rc_start(void *handle, bool iframe, uint32_t *rate,
                             uint32_t *pred_mad, uint8_t *qp)
{
    const char *version = esp_h264_get_version();
    if (!handle || !rate || !pred_mad || !qp || !version || strcmp(version, "1.3.8")) {
        __real_esp_h264_rc_start(handle, iframe, rate, pred_mad, qp);
        return;
    }
    // Representation access avoids aliasing the SDK's private struct tag.
    rc_prefix_138 snapshot;
    memcpy(&snapshot, handle, sizeof(snapshot));
    rc_prefix_138 *rc = &snapshot;
    const uint64_t budget10 = (uint64_t)rc->bits_per_frame * 10;
    const uint64_t average4 = (uint64_t)rc->frame_bits_last4_average * 4;
    if (budget10 >= average4 && budget10 <= UINT32_MAX && average4 <= UINT32_MAX) {
        __real_esp_h264_rc_start(handle, iframe, rate, pred_mad, qp);
        return;
    }

    // Preserve the rest of esp_h264_rc_start's state/output contract, using
    // the corrected target rather than mutating history or resetting RC.
    rc->target_frame_bits = rf_h264_rc_target_bits(rc->bits_per_frame, rc->frame_bits_last4_average);
    float predicted = rc->mad_last4_average;
    if (rc->frame_bits_last4_average)
        predicted = predicted * rc->target_frame_bits / rc->frame_bits_last4_average;
    if (!(predicted >= 1.0f)) predicted = 1.0f;
    rc->mad_frame_pred = predicted;
    rc->qpm = (int8_t)((int)rc->qp_average_frame + (int)rc->eqp);
    *qp = rc->qpm > rc->qp_max ? rc->qp_max : rc->qpm < rc->qp_min ? rc->qp_min : (uint8_t)rc->qpm;
    *pred_mad = (uint32_t)predicted;
    *rate = 1;
    if (!iframe && rc->mb_cnt) {
        const uint32_t target_mb = rc->target_frame_bits / rc->mb_cnt;
        const uint32_t calculated = (uint32_t)(256.0f * target_mb / predicted / 15);
        if (calculated > 1) *rate = calculated;
    }
    memcpy((uint8_t *)handle + offsetof(rc_prefix_138, target_frame_bits), &rc->target_frame_bits, sizeof(rc->target_frame_bits));
    memcpy((uint8_t *)handle + offsetof(rc_prefix_138, mad_frame_pred), &rc->mad_frame_pred, sizeof(rc->mad_frame_pred));
    memcpy((uint8_t *)handle + offsetof(rc_prefix_138, qpm), &rc->qpm, sizeof(rc->qpm));
    atomic_fetch_add_explicit(&corrections, 1, memory_order_relaxed);
}
