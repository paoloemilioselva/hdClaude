#include "png_image.h"

#include "pxr/usd/ar/asset.h"
#include "pxr/usd/ar/resolvedPath.h"
#include "pxr/usd/ar/resolver.h"

#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>

extern "C" {
unsigned short* hdClaudeStbLoadPng16(const unsigned char* bytes, int size,
                                     int* width, int* height, int* channels,
                                     const char** reason);
void hdClaudeStbFree(unsigned short* texels);
}

PXR_NAMESPACE_OPEN_SCOPE

bool HdClaudeIsPng16(const std::string& resolvedPath)
{
    const std::shared_ptr<ArAsset> asset =
        ArGetResolver().OpenAsset(ArResolvedPath(resolvedPath));
    // The signature, then the header chunk, which is always first: its length,
    // its name, the width and height, and the bits a channel.
    unsigned char head[25] = {};
    static constexpr unsigned char kSignature[8] = {0x89, 'P',  'N',  'G',
                                                    '\r', '\n', 0x1A, '\n'};
    return asset && asset->Read(head, sizeof(head), 0) == sizeof(head) &&
           std::memcmp(head, kSignature, sizeof(kSignature)) == 0 &&
           std::memcmp(head + 12, "IHDR", 4) == 0 && head[24] == 16;
}

bool HdClaudeDecodePng16(const std::string& resolvedPath,
                         hdclaude::TextureImage* out, std::string* error)
{
    const std::shared_ptr<ArAsset> asset =
        ArGetResolver().OpenAsset(ArResolvedPath(resolvedPath));
    const std::shared_ptr<const char> bytes = asset ? asset->GetBuffer() : nullptr;
    if (!bytes || asset->GetSize() >
                      static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        if (error) *error = "could not read '" + resolvedPath + "'";
        return false;
    }
    int width = 0;
    int height = 0;
    int channels = 0;
    const char* reason = nullptr;
    const std::unique_ptr<unsigned short, void (*)(unsigned short*)> texels(
        hdClaudeStbLoadPng16(reinterpret_cast<const unsigned char*>(bytes.get()),
                             static_cast<int>(asset->GetSize()), &width, &height,
                             &channels, &reason),
        &hdClaudeStbFree);
    if (!texels) {
        if (error) {
            *error = std::string("not a readable PNG file (") +
                     (reason ? reason : "unknown") + ")";
        }
        return false;
    }

    out->width = static_cast<std::uint32_t>(width);
    out->height = static_cast<std::uint32_t>(height);
    // Three channels gain an opaque alpha, as every image's do.
    const std::size_t stored = channels == 3 ? 4 : static_cast<std::size_t>(channels);
    out->format = hdclaude::TexelWithChannels(hdclaude::TexelFormat::Rgba16Unorm,
                                              static_cast<std::uint32_t>(stored));
    const std::size_t columns = out->width;
    out->texels.assign(columns * out->height * stored * 2, 0xFF);
    for (std::size_t y = 0; y < out->height; ++y) {
        const unsigned short* row =
            texels.get() + (out->height - 1 - y) * columns * channels;
        for (std::size_t x = 0; x < columns; ++x) {
            std::memcpy(&out->texels[(y * columns + x) * stored * 2],
                        row + x * channels, static_cast<std::size_t>(channels) * 2);
        }
    }
    return true;
}

PXR_NAMESPACE_CLOSE_SCOPE
