#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

// A frame traced at a fraction of its size, and shown at the whole of it.
//
// The first samples after a camera move are thrown away at the next one, so
// they are worth having soon rather than sharp: a pixel in sixteen is traced in
// about a sixteenth of the time (docs/architecture.md 5).

namespace hdclaude {

/// The extent to trace for `extent` pixels at one in `factor`. Rounded up, so
/// that no size is ever reduced to none.
inline std::uint32_t DownsampledExtent(std::uint32_t extent, std::uint32_t factor)
{
    return factor <= 1 ? extent : extent / factor + (extent % factor != 0 ? 1u : 0u);
}

/// The traced pixel that holds the centre of pixel `index`, along one axis.
///
/// By position rather than by dividing by the factor: both grids span the same
/// picture, so where the size does not divide evenly a traced pixel is not a
/// whole number of shown ones, and blocks of `factor` would shift the picture.
inline std::uint32_t DownsampledIndex(std::uint32_t index, std::uint32_t extent,
                                      std::uint32_t tracedExtent)
{
    const std::uint64_t traced =
        (2ull * index + 1ull) * tracedExtent / (2ull * extent);
    return static_cast<std::uint32_t>(
        std::min<std::uint64_t>(traced, tracedExtent - 1ull));
}

/// `values`, of `components` a pixel at the traced extent, at the shown one.
///
/// Each pixel takes the value of the traced pixel under it, and nothing is
/// blended: an id or a depth between two surfaces is of neither. Empty where
/// `values` is not that size, which is how a guide nobody asked for arrives.
template <typename T>
std::vector<T> UpsampleNearest(const std::vector<T>& values, std::size_t components,
                               std::uint32_t tracedWidth, std::uint32_t tracedHeight,
                               std::uint32_t width, std::uint32_t height)
{
    std::vector<T> out;
    if (width == 0 || height == 0 || components == 0 || values.empty() ||
        values.size() != components * tracedWidth * tracedHeight) {
        return out;
    }
    const std::size_t row = components * width;
    std::vector<std::size_t> from(width);
    for (std::uint32_t x = 0; x < width; ++x) {
        from[x] = components * DownsampledIndex(x, width, tracedWidth);
    }
    out.reserve(row * height);
    std::uint32_t last = 0;
    for (std::uint32_t y = 0; y < height; ++y) {
        const std::uint32_t source = DownsampledIndex(y, height, tracedHeight);
        if (y > 0 && source == last) {
            // The same traced row as the one above, which is most of them.
            out.resize(out.size() + row);
            std::copy_n(out.end() - 2 * static_cast<std::ptrdiff_t>(row), row,
                        out.end() - static_cast<std::ptrdiff_t>(row));
            continue;
        }
        last = source;
        const T* line = values.data() + components * tracedWidth * source;
        for (std::uint32_t x = 0; x < width; ++x) {
            out.insert(out.end(), line + from[x], line + from[x] + components);
        }
    }
    return out;
}

}  // namespace hdclaude
