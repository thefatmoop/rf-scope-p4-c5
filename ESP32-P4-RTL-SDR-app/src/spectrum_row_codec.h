#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace SpectrumRowCodec {

// Each block holds up to 32 consecutive FFT bins. Width 8 is a literal
// block. Widths 0..7 carry a minimum byte and LSB-first packed offsets
// from that minimum. Block boundaries restart the bit stream.
constexpr size_t BlockBins = 32;

// Input and output must be disjoint. Zero means send the original row;
// partial output in that case is scratch. No heap, history or input writes.
inline size_t encode(const uint8_t *src, size_t bins, uint8_t *dst, size_t capacity) {
    if (!src || !dst || bins < 16 || bins > 4096) return 0;
    // Decline marginal savings; in particular, never expand a noise row.
    const size_t budget = bins - bins / 16;
    if (capacity > budget) capacity = budget;
    size_t written = 0;
    for (size_t first = 0; first < bins; first += BlockBins) {
        const size_t count = bins - first < BlockBins ? bins - first : BlockBins;
        const uint8_t *block = src + first;
        uint8_t minimum = block[0], maximum = block[0];
        for (size_t i = 1; i < count; ++i) {
            if (block[i] < minimum) minimum = block[i];
            if (block[i] > maximum) maximum = block[i];
        }
        const unsigned range = maximum - minimum;
        const unsigned width = range ? 32u - __builtin_clz(range) : 0u;
        const size_t packedBytes = 2 + (count * width + 7) / 8;
        if (packedBytes >= 1 + count) {
            if (capacity - written < 1 + count) return 0;
            dst[written++] = 8;
            memcpy(dst + written, block, count);
            written += count;
            continue;
        }
        if (capacity - written < packedBytes) return 0;
        dst[written++] = uint8_t(width);
        dst[written++] = minimum;
        if (!width) continue;
        uint32_t bits = 0;
        unsigned pending = 0;
        for (size_t i = 0; i < count; ++i) {
            bits |= uint32_t(block[i] - minimum) << pending;
            pending += width;
            if (pending >= 8) {
                dst[written++] = uint8_t(bits);
                bits >>= 8;
                pending -= 8;
            }
        }
        if (pending) dst[written++] = uint8_t(bits);
    }
    return written;
}

}  // namespace SpectrumRowCodec
