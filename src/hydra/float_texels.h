#ifndef HDCLAUDE_HYDRA_FLOAT_TEXELS_H
#define HDCLAUDE_HYDRA_FLOAT_TEXELS_H

/// \file float_texels.h
/// Storing a float image's texels without losing its range.
///
/// Every float source -- through Hio, a RenderMan `.tex`, a DDS -- is stored
/// here, so what happens to a value a half cannot hold is decided once.

#include "hdclaude/gpu/scene.h"

#include "pxr/base/gf/half.h"

#include <cmath>
#include <cstdint>
#include <cstring>

PXR_NAMESPACE_OPEN_SCOPE

/// Store `texels` texels of `channels` (1, 2 or 4) components into `out`,
/// setting its format and texels and nothing else. `read(texel, channel)`
/// returns a component of the source.
///
/// As half floats, which hold an HDRI's range at half the memory -- unless a
/// finite component is above 65504, the largest half. Converting that one
/// gives infinity, and an infinite texel is not merely too bright: filtered
/// against its neighbours and taken to a spectrum it is a NaN, which costs the
/// whole pixel, and the dome's distribution gives it no density, so the
/// brightest thing in the map is never sampled. A sun is exactly such a texel:
/// a clear sky's reads 124161 in one of Poly Haven's. That image is stored as
/// 32-bit floats. Clamping instead would lose the sun's energy, silently.
///
/// An infinity or a NaN the file itself holds is stored as it is.
template <typename Read>
void HdClaudeStoreFloatTexels(std::size_t texels, std::uint32_t channels,
                              const Read& read, hdclaude::TextureImage* out)
{
    bool wide = false;
    for (std::size_t i = 0; i < texels && !wide; ++i) {
        for (std::uint32_t c = 0; c < channels && !wide; ++c) {
            const float value = std::fabs(read(i, c));
            wide = std::isfinite(value) && value > hdclaude::kLargestHalf;
        }
    }

    if (!wide) {
        out->format = hdclaude::TexelWithChannels(
            hdclaude::TexelFormat::Rgba16Sfloat, channels);
        out->texels.resize(texels * channels * sizeof(GfHalf));
        for (std::size_t i = 0; i < texels; ++i) {
            for (std::uint32_t c = 0; c < channels; ++c) {
                const GfHalf half(read(i, c));
                std::memcpy(out->texels.data() + (i * channels + c) * sizeof(half),
                            &half, sizeof(half));
            }
        }
        return;
    }

    // Four channels always: such an image is rare enough not to earn a one-
    // and a two-channel format, so it is widened to what the sampler returns
    // for those, (r, r, r, 1) and (r, g, 0, 1).
    out->format = hdclaude::TexelFormat::Rgba32Sfloat;
    out->texels.resize(texels * 4u * sizeof(float));
    for (std::size_t i = 0; i < texels; ++i) {
        const float r = read(i, 0u);
        float rgba[4] = {r, r, r, 1.0f};
        if (channels == 2u) {
            rgba[1] = read(i, 1u);
            rgba[2] = 0.0f;
        } else if (channels == 4u) {
            rgba[1] = read(i, 1u);
            rgba[2] = read(i, 2u);
            rgba[3] = read(i, 3u);
        }
        std::memcpy(out->texels.data() + i * sizeof(rgba), rgba, sizeof(rgba));
    }
}

PXR_NAMESPACE_CLOSE_SCOPE

#endif  // HDCLAUDE_HYDRA_FLOAT_TEXELS_H
