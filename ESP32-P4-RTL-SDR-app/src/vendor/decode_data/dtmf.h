// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>
#include <stddef.h>
typedef void(*dtmf_callback_t)(char digit,void *user);
typedef struct {
  float energy[4],tone[4][16],sine[512];uint16_t phase[8],increment[8];
  unsigned samples,blocks;int last;dtmf_callback_t callback;void *user;
} dtmf_ctx_t;
void dtmf_init(dtmf_ctx_t *s,dtmf_callback_t callback,void *user);
void dtmf_reset(dtmf_ctx_t *s);
void dtmf_process(dtmf_ctx_t *s,const int16_t *pcm,size_t count);
