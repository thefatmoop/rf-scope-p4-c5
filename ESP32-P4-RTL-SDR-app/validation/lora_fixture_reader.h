// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>

#if defined(ESP_PLATFORM)
#include "esp_heap_caps.h"
#include "miniz.h"

namespace DecodeLoRaSelfTest {
// A complete block contains eight of the decoder's 224-sample input buffers.
constexpr size_t FixtureBlockBytes = 224 * 2 * 8;
struct PackedIq { const uint8_t *data; size_t bytes; };
class FixtureReader {
    struct Scratch {
        tinfl_decompressor inflater;
        uint8_t iq[FixtureBlockBytes];
    };
    Scratch *scratch = static_cast<Scratch *>(heap_caps_malloc(sizeof(Scratch), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
public:
    FixtureReader() = default;
    FixtureReader(const FixtureReader &) = delete;
    FixtureReader &operator=(const FixtureReader &) = delete;
    ~FixtureReader() { heap_caps_free(scratch); }

    template<class Consume>
    bool visit(PackedIq wave, size_t samples, Consume consume) {
        if (!scratch || samples > SIZE_MAX / 2) return false;
        size_t at = 0;
        for (size_t left = samples * 2; left;) {
            const size_t output = std::min(left, FixtureBlockBytes);
            if (wave.bytes - at < 2) return false;
            const size_t stored = wave.data[at] | (size_t(wave.data[at + 1]) << 8);
            at += 2;
            if (!stored || stored > output || stored > wave.bytes - at) return false;
            const uint8_t *iq = wave.data + at;
            if (stored < output) {
                tinfl_init(&scratch->inflater);
                size_t consumed = stored, written = output;
                const auto status = tinfl_decompress(&scratch->inflater, iq, &consumed,
                    scratch->iq, scratch->iq, &written, TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
                if (status != TINFL_STATUS_DONE || consumed != stored || written != output) return false;
                iq = scratch->iq;
            }
            consume(reinterpret_cast<const int8_t *>(iq), output / 2);
            at += stored;
            left -= output;
        }
        return at == wave.bytes;
    }
};
}
#include "lora_test_assets.h"
#else
#include "check_decode_lora_native_data.h"
#include "check_decode_lora_native_random_data.h"
namespace DecodeLoRaSelfTest {
struct FixtureReader {
    template<class Consume>
    bool visit(const int8_t *iq, size_t samples, Consume consume) {
        consume(iq, samples);
        return true;
    }
};
}
#endif
