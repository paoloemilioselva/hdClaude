// How large a frame a device can trace, asked before anything is allocated.

#ifndef HDCLAUDE_GPU_FRAME_LIMITS_H
#define HDCLAUDE_GPU_FRAME_LIMITS_H

#include <cstdint>
#include <string>

namespace hdclaude {

/// The largest thing kept for each path in one buffer: a queued shadow ray.
constexpr std::uint64_t kLargestPathBytes = 64;

/// Paths one workgroup of a per-path kernel takes.
constexpr std::uint64_t kPathsPerGroup = 64;

/// Why a frame of `width` by `height` cannot be traced, or nothing when it can.
///
/// A path's state is a set of buffers with one element a pixel, each bound whole
/// and each run over in one dispatch. A buffer longer than `maxStorageBufferRange`
/// or a dispatch wider than `maxGroups` is undefined, and what a driver makes of
/// it is a lost device rather than an error. In 64 bits throughout: 8192 squared
/// times 64 bytes is zero in 32.
inline std::string FrameTooLarge(std::uint64_t width, std::uint64_t height,
                                 std::uint64_t maxStorageBufferRange,
                                 std::uint64_t maxGroups)
{
    const std::uint64_t byRange = maxStorageBufferRange / kLargestPathBytes;
    const std::uint64_t byGroups = maxGroups * kPathsPerGroup;
    std::uint64_t most = byRange < byGroups ? byRange : byGroups;
    // The kernels count paths in 32 bits.
    most = most < 0xffffffffull ? most : 0xffffffffull;
    if (width == 0 || height <= most / width) {
        return {};
    }
    return "a frame of " + std::to_string(width) + " by " + std::to_string(height) +
           " pixels is more than this device can trace at once, which is " +
           std::to_string(most) + " pixels";
}

}  // namespace hdclaude

#endif  // HDCLAUDE_GPU_FRAME_LIMITS_H
