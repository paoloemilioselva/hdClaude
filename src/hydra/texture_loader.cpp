#include "texture_loader.h"

#include "exr_image.h"
#include "png_image.h"

#include "dds_image.h"
#include "float_texels.h"
#include "trace.h"

#include "pxr/base/gf/half.h"
#include "pxr/base/work/loops.h"
#include "pxr/imaging/hio/image.h"
#include "pxr/imaging/hio/types.h"
#include "pxr/usd/ar/asset.h"
#include "pxr/usd/ar/resolvedPath.h"
#include "pxr/usd/ar/resolver.h"
#include "pxr/usd/ar/timestamp.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <iterator>
#include <system_error>

PXR_NAMESPACE_OPEN_SCOPE

namespace {

/// One decoded integer component as a fraction of its type's largest value.
float UnitComponent(const char* source, HioType type)
{
    const auto fromUnit = [](double unit) {
        return static_cast<float>(std::clamp(unit, 0.0, 1.0));
    };
    switch (type) {
        case HioTypeUnsignedByte:
        case HioTypeUnsignedByteSRGB:
            return static_cast<float>(
                       *reinterpret_cast<const unsigned char*>(source)) /
                   255.0f;
        case HioTypeSignedByte: {
            std::int8_t value = 0;
            std::memcpy(&value, source, sizeof(value));
            return fromUnit(static_cast<double>(value) / 127.0);
        }
        case HioTypeUnsignedShort: {
            std::uint16_t value = 0;
            std::memcpy(&value, source, sizeof(value));
            return fromUnit(static_cast<double>(value) / 65535.0);
        }
        case HioTypeSignedShort: {
            std::int16_t value = 0;
            std::memcpy(&value, source, sizeof(value));
            return fromUnit(static_cast<double>(value) / 32767.0);
        }
        case HioTypeUnsignedInt: {
            std::uint32_t value = 0;
            std::memcpy(&value, source, sizeof(value));
            return fromUnit(static_cast<double>(value) / 4294967295.0);
        }
        case HioTypeInt: {
            std::int32_t value = 0;
            std::memcpy(&value, source, sizeof(value));
            return fromUnit(static_cast<double>(value) / 2147483647.0);
        }
        default:
            return 0.0f;
    }
}

/// One decoded float or half component, unclamped: everything above 1.0 counts.
float FloatComponent(const char* source, HioType type)
{
    switch (type) {
        case HioTypeHalfFloat: {
            GfHalf value;
            std::memcpy(&value, source, sizeof(value));
            return static_cast<float>(value);
        }
        case HioTypeFloat: {
            float value = 0.0f;
            std::memcpy(&value, source, sizeof(value));
            return value;
        }
        default:
            return 0.0f;
    }
}

/// True when a decoded component carries values an integer format would clamp.
bool IsFloatType(HioType type)
{
    return type == HioTypeHalfFloat || type == HioTypeFloat;
}

void WriteHalf(std::uint8_t* destination, float value)
{
    const GfHalf half(value);
    std::memcpy(destination, &half, sizeof(half));
}

void WriteUnorm16(std::uint8_t* destination, float unit)
{
    const auto value = static_cast<std::uint16_t>(
        std::clamp(unit, 0.0f, 1.0f) * 65535.0f + 0.5f);
    std::memcpy(destination, &value, sizeof(value));
}

/// Read in the file's own format and packed here. Asking Hio to read straight
/// into the format wanted would be simpler, but a plugin is free to decline a
/// conversion, and a silently unconverted read is a buffer of the wrong stride
/// rather than an error.
bool Widen(const HioImageSharedPtr& image, hdclaude::TextureImage* out,
           std::string* error, HdClaudeTextureColorSpace colorSpace)
{
    const int width = image->GetWidth();
    const int height = image->GetHeight();
    if (width <= 0 || height <= 0) {
        if (error) *error = "the image has no extent";
        return false;
    }

    const HioFormat format = image->GetFormat();
    const size_t channels = HioGetComponentCount(format);
    const HioType type = HioGetHioType(format);
    if (channels == 0 || channels > 4) {
        if (error) *error = "unsupported channel count";
        return false;
    }

    // The component types a decoder actually produces. Sixteen-bit is not
    // exotic -- it is what a mask or a height map authored in a paint package
    // saves as, and three of the OpenPBR playground's TIFFs are exactly that --
    // and refusing it looked from the outside like a missing TIFF decoder.
    size_t bytesPerComponent = 0;
    switch (type) {
        case HioTypeUnsignedByte:
        case HioTypeUnsignedByteSRGB:
        case HioTypeSignedByte:   bytesPerComponent = 1; break;
        case HioTypeUnsignedShort:
        case HioTypeSignedShort:
        case HioTypeHalfFloat:    bytesPerComponent = 2; break;
        case HioTypeUnsignedInt:
        case HioTypeInt:
        case HioTypeFloat:        bytesPerComponent = 4; break;
        default:
            if (error) {
                *error = "unsupported component type";
            }
            return false;
    }

    std::vector<char> raw(static_cast<size_t>(width) * height * channels *
                          bytesPerComponent);

    HioImage::StorageSpec storage;
    storage.width = width;
    storage.height = height;
    storage.depth = 1;
    storage.format = format;
    // Read bottom-up. `flipped` asks Hio to reverse the file's row order, and
    // the file's order is top row first; the renderer's convention -- stated on
    // TextureImage and matched by the sampler, whose v = 0 is the first row of
    // the uploaded image -- is that row 0 is v = 0, the *bottom* of the image,
    // because that is where USD and MaterialX put it.
    //
    // Passing false here uploaded every texture upside down. It is not a
    // striking failure: a noise or a gradient map looks equally plausible
    // either way, and it took a backdrop with printed numbers on it to make the
    // flip visible at all.
    storage.flipped = true;
    storage.data = raw.data();

    if (!image->Read(storage)) {
        if (error) *error = "the image plugin could not read it";
        return false;
    }

    out->width = static_cast<std::uint32_t>(width);
    out->height = static_cast<std::uint32_t>(height);
    // What the file says it holds, overruled by what the material says it
    // means. Hio answers from the format alone -- an 8-bit three-channel image
    // is sRGB to it -- and that is right for a colour map and wrong for every
    // data map shipped in the same container. The chess set's normal, roughness
    // and metalness maps are all 8-bit JPEGs whose MaterialX nodes are
    // `vector3` and `float` with no colorspace: reading them as sRGB tilted
    // every surface and exaggerated every bump.
    // A float source keeps its range. An HDRI's whole contribution as a light
    // is the part of it above 1.0 -- the window, the lamp, the sun -- and the
    // eight-bit path clamps exactly that away, leaving a dome light that lights
    // nothing brightly and casts no shadow worth the name. Colour space does
    // not enter into it: a float image is linear by definition, so the sRGB
    // request only ever chooses between the two eight-bit forms.
    // One and two channels are kept as they are; three gain an opaque alpha,
    // because no three-channel format is guaranteed to be sampleable. The
    // image view turns a one-channel texture into grey -- a greyscale
    // roughness or mask map means grey, not red -- so storing one component
    // instead of four changes the memory and nothing the sampler returns.
    const size_t stored = channels <= 2 ? channels : 4;
    const size_t pixels = static_cast<size_t>(width) * height;
    if (IsFloatType(type)) {
        HdClaudeStoreFloatTexels(
            pixels, static_cast<std::uint32_t>(stored),
            [&](size_t i, std::uint32_t c) {
                // Alpha defaults to opaque.
                return c < channels
                           ? FloatComponent(raw.data() + (i * channels + c) *
                                                             bytesPerComponent,
                                            type)
                           : 1.0f;
            },
            out);
        return true;
    }

    switch (colorSpace) {
        case HdClaudeTextureColorSpace::Srgb:
            out->format = hdclaude::TexelFormat::Rgba8Srgb;
            break;
        case HdClaudeTextureColorSpace::Raw:
            out->format = hdclaude::TexelFormat::Rgba8Unorm;
            break;
        case HdClaudeTextureColorSpace::Auto:
            out->format = image->IsColorSpaceSRGB()
                              ? hdclaude::TexelFormat::Rgba8Srgb
                              : hdclaude::TexelFormat::Rgba8Unorm;
            break;
    }

    // More than eight bits are kept as sixteen, except in a colour the sampler
    // decodes: sRGB's own curve is what makes eight enough, and there is no
    // sixteen-bit form that is decoded.
    const bool deep = bytesPerComponent > 1 &&
                      out->format == hdclaude::TexelFormat::Rgba8Unorm;
    if (deep) {
        out->format = hdclaude::TexelFormat::Rgba16Unorm;
    }
    out->format = hdclaude::TexelWithChannels(out->format,
                                              static_cast<std::uint32_t>(stored));
    const size_t texel = hdclaude::TexelSize(out->format);
    out->texels.assign(static_cast<size_t>(width) * height * texel, 0);

    for (size_t i = 0; i < pixels; ++i) {
        for (size_t c = 0; c < stored; ++c) {
            // The component this channel reads, or none: alpha defaults to
            // opaque.
            const char* source = c < channels
                ? raw.data() + (i * channels + c) * bytesPerComponent
                : nullptr;

            const float unit = source ? UnitComponent(source, type) : 1.0f;
            if (deep) {
                WriteUnorm16(&out->texels[(i * stored + c) * 2], unit);
            } else {
                out->texels[i * stored + c] =
                    static_cast<std::uint8_t>(unit * 255.0f + 0.5f);
            }
        }
    }
    return true;
}

/// sRGB's transfer function and its inverse, as IEC 61966-2-1 defines them.
///
/// A texture stored as `Rgba8Srgb` is *encoded*, and the sampler decodes it on
/// every fetch. Averaging four encoded values is therefore not averaging the
/// four colours: sRGB is concave, so the encoded mean is brighter than the
/// mean's encoding, and a reduced texture drifts lighter everywhere it has
/// contrast. Each reduction step decodes, averages, and re-encodes.
float SrgbToLinear(float encoded)
{
    return encoded <= 0.04045f ? encoded / 12.92f
                               : std::pow((encoded + 0.055f) / 1.055f, 2.4f);
}

float LinearToSrgb(float linear)
{
    return linear <= 0.0031308f
               ? linear * 12.92f
               : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
}

/// Halve an image in both axes, averaging each two-by-two block.
///
/// A box filter, which is exactly the right filter for a power-of-two
/// reduction: every source texel lands in exactly one block, so the image's
/// mean is preserved to the precision of its storage. An odd dimension rounds
/// up and its last block is half empty, which weights that edge more heavily
/// than the rest -- the alternative is dropping the line entirely.
void Halve(hdclaude::TextureImage* image)
{
    // Rounded up, so an odd dimension keeps its last row or column as a block
    // of its own rather than dropping it. Truncating would lose a line at every
    // step and take the image's mean with it.
    const std::uint32_t width = std::max(1u, (image->width + 1u) / 2u);
    const std::uint32_t height = std::max(1u, (image->height + 1u) / 2u);
    const bool srgb = hdclaude::TexelIsSrgb(image->format);
    const bool half = hdclaude::TexelIsHalf(image->format);
    const bool wide = hdclaude::TexelIsFloat32(image->format);
    const bool deep = hdclaude::TexelIsUnorm16(image->format);
    const std::uint32_t component = wide ? 4u : (half || deep ? 2u : 1u);
    const std::uint32_t channels = hdclaude::TexelChannels(image->format);
    const std::size_t texel = hdclaude::TexelSize(image->format);

    std::vector<std::uint8_t> reduced(static_cast<std::size_t>(width) * height *
                                      texel);
    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            for (std::uint32_t c = 0; c < channels; ++c) {
                float sum = 0.0f;
                int taken = 0;
                for (std::uint32_t dy = 0; dy < 2; ++dy) {
                    for (std::uint32_t dx = 0; dx < 2; ++dx) {
                        const std::uint32_t sx = x * 2u + dx;
                        const std::uint32_t sy = y * 2u + dy;
                        if (sx >= image->width || sy >= image->height) {
                            continue;
                        }
                        const std::size_t at =
                            (static_cast<std::size_t>(sy) * image->width + sx) *
                                texel + c * component;
                        float value = 0.0f;
                        if (wide) {
                            std::memcpy(&value, &image->texels[at], sizeof(value));
                        } else if (half) {
                            GfHalf stored;
                            std::memcpy(&stored, &image->texels[at],
                                        sizeof(stored));
                            value = static_cast<float>(stored);
                        } else if (deep) {
                            std::uint16_t stored = 0;
                            std::memcpy(&stored, &image->texels[at],
                                        sizeof(stored));
                            value = static_cast<float>(stored) / 65535.0f;
                        } else {
                            value = static_cast<float>(image->texels[at]) / 255.0f;
                            // Alpha is not sRGB-encoded even in an sRGB image.
                            if (srgb && c < 3) {
                                value = SrgbToLinear(value);
                            }
                        }
                        sum += value;
                        ++taken;
                    }
                }
                float mean = taken > 0 ? sum / static_cast<float>(taken) : 0.0f;
                const std::size_t to =
                    (static_cast<std::size_t>(y) * width + x) * texel +
                    c * component;
                if (wide) {
                    std::memcpy(reduced.data() + to, &mean, sizeof(mean));
                } else if (half) {
                    WriteHalf(reduced.data() + to, mean);
                } else if (deep) {
                    WriteUnorm16(reduced.data() + to, mean);
                } else {
                    if (srgb && c < 3) {
                        mean = LinearToSrgb(mean);
                    }
                    reduced[to] = static_cast<std::uint8_t>(
                        std::clamp(mean, 0.0f, 1.0f) * 255.0f + 0.5f);
                }
            }
        }
    }

    image->width = width;
    image->height = height;
    image->texels = std::move(reduced);
}

/// Halve until the longest edge is within `maxEdge`. Reports how many times.
int Reduce(hdclaude::TextureImage* image, std::uint32_t maxEdge)
{
    int steps = 0;
    while (maxEdge > 0 && std::max(image->width, image->height) > maxEdge &&
           (image->width > 1 || image->height > 1)) {
        Halve(image);
        ++steps;
    }
    return steps;
}

/// Whether a path names a DDS file, by extension.
///
/// By extension because that is how Hio chooses a reader too, and the
/// resolver's GetExtension sees through a package path such as
/// `textures.usdz[albedo.dds]` to the file inside it.
bool IsDdsPath(const std::string& path)
{
    std::string extension = ArGetResolver().GetExtension(path);
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return extension == "dds";
}

}  // namespace

namespace {

/// A quality given as a number of pixels -- "2048", or "2k" for the same --
/// read into `edge`. False for anything else, including zero.
bool ParseTextureEdge(const std::string& name, std::uint32_t* edge)
{
    std::size_t digits = 0;
    while (digits < name.size() &&
           std::isdigit(static_cast<unsigned char>(name[digits]))) {
        ++digits;
    }
    if (digits == 0 || digits > 6) {
        return false;
    }
    const std::string suffix = name.substr(digits);
    if (!suffix.empty() && suffix != "k") {
        return false;
    }
    std::uint32_t value =
        static_cast<std::uint32_t>(std::stoul(name.substr(0, digits)));
    if (suffix == "k") {
        value *= 1024u;
    }
    if (value == 0) {
        return false;
    }
    *edge = value;
    return true;
}

std::string LowerTrimmed(const std::string& text)
{
    std::string name;
    for (const char c : text) {
        if (!std::isspace(static_cast<unsigned char>(c))) {
            name.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
    }
    return name;
}

}  // namespace

std::uint32_t HdClaudeTextureEdgeCap(const std::string& quality)
{
    const std::string name = LowerTrimmed(quality);
    if (name == "medium" || name == "med") {
        return 1024;
    }
    if (name == "low") {
        return 256;
    }
    std::uint32_t edge = 0;
    if (ParseTextureEdge(name, &edge)) {
        return edge;
    }
    return 0;
}

bool HdClaudeIsTextureQuality(const std::string& quality)
{
    const std::string name = LowerTrimmed(quality);
    std::uint32_t edge = 0;
    return name.empty() || name == "high" || name == "medium" || name == "med" ||
           name == "low" || ParseTextureEdge(name, &edge);
}

bool HdClaudeLoadTexture(const std::string& assetPath,
                         hdclaude::TextureImage* out, std::string* error,
                         HdClaudeTextureColorSpace colorSpace,
                         std::uint32_t maxEdge, bool keepBlocks)
{
    if (assetPath.empty() || out == nullptr) {
        if (error) *error = "no asset path";
        return false;
    }

    // An unexpanded UDIM token is a defect, not something to guess at.
    //
    // `<UDIM>` is a token USD leaves in the path for the renderer to expand
    // into one texture per tile, selected by which unit square of UV space a
    // sample lands in. That selection lives in the material compiler and the
    // generated shader now (docs/implementation-notes.md, 2026-09-08), which
    // resolve the set's tiles before generation and hand this loader one
    // concrete path per tile. So a token reaching here means the expansion did
    // not happen, and the honest answer is to say so.
    //
    // It used to collapse the set to its first existing tile and shade every
    // tile with it -- right for the many assets that ship one, and wrong for
    // every asset that does not. ALab's `electronics_turntable01` has nineteen
    // of its twenty-two meshes on a tile other than 1001, so better than half
    // its surface carried the wrong image, and nothing said a word.
    if (assetPath.find("<UDIM>") != std::string::npos) {
        if (error) {
            *error = "'" + assetPath +
                     "' still carries an unexpanded <UDIM> token; its tiles "
                     "should have been resolved before the image was loaded";
        }
        return false;
    }

    std::string path = assetPath;

    // Resolve through Ar so a path relative to a layer, or inside a package,
    // is found the same way every other USD consumer finds it.
    std::string resolved = path;
    if (ArResolvedPath resolvedPath = ArGetResolver().Resolve(path)) {
        resolved = resolvedPath.GetPathString();
    }

    out->debugName = assetPath;
    if (IsDdsPath(path)) {
        // No Hio plugin reads DDS (dds_image.h), so its bytes are read through
        // Ar -- which also finds one inside a .usdz -- and decoded here.
        std::shared_ptr<ArAsset> asset =
            ArGetResolver().OpenAsset(ArResolvedPath(resolved));
        std::shared_ptr<const char> bytes = asset ? asset->GetBuffer() : nullptr;
        if (!bytes) {
            if (error) *error = "could not read '" + resolved + "'";
            return false;
        }
        if (keepBlocks) {
            switch (HdClaudeReadDdsBlocks(bytes.get(), asset->GetSize(), colorSpace,
                                          maxEdge, out, error)) {
                case HdClaudeDdsBlocks::Kept:
                    HdClaudeTrace("texture %s: %ux%u, its blocks uploaded as authored",
                                  assetPath.c_str(), out->width, out->height);
                    return true;
                case HdClaudeDdsBlocks::Failed:
                    return false;
                case HdClaudeDdsBlocks::Decode:
                    break;
            }
        }
        if (!HdClaudeDecodeDds(bytes.get(), asset->GetSize(), colorSpace, out,
                               error)) {
            return false;
        }
    } else {
        HioImageSharedPtr image = HioImage::OpenForReading(resolved);
        const bool srgb =
            colorSpace == HdClaudeTextureColorSpace::Srgb ||
            (colorSpace == HdClaudeTextureColorSpace::Auto && image &&
             image->IsColorSpaceSRGB());
        if (image && !srgb && HdClaudeIsPng16(resolved)) {
            if (!HdClaudeDecodePng16(resolved, out, error)) {
                return false;
            }
        } else if (image) {
            if (!Widen(image, out, error, colorSpace)) {
                return false;
            }
        } else if (HdClaudeIsExrAsset(resolved)) {
            // Hio chooses a reader by extension, and none claims this one --
            // a RenderMan `.tex` is the usual case -- but the content is
            // OpenEXR, which is read here instead (exr_image.h). Linear, as
            // every float image is; the colour space the material declares
            // is applied in the generated code.
            if (!HdClaudeDecodeExr(resolved, out, error)) {
                return false;
            }
            HdClaudeTrace("texture %s: OpenEXR under an extension Hio does not "
                          "claim, read directly (%ux%u)",
                          assetPath.c_str(), out->width, out->height);
        } else {
            if (error) {
                const std::string extension = ArGetResolver().GetExtension(resolved);
                *error = "no image plugin opened '" + resolved + "'";
                if (!extension.empty()) {
                    *error += ": no plugin reads ." + extension +
                              " files, and this one is not OpenEXR";
                    if (extension == "tex") {
                        *error += " (RenderMan's native texture format, which "
                                  "only RenderMan reads)";
                    }
                }
            }
            return false;
        }
    }

    // Reduced after decoding rather than by asking the image plugin for a
    // smaller read. A plugin is free to decline a resize, and Hio reports that
    // by handing back a buffer of the size it felt like -- the same class of
    // silent mismatch this file already refuses to rely on for format
    // conversion. The cost is that one image is decoded at its authored size
    // before it is reduced, so the *peak* is one full image; what the cap
    // controls is what the scene holds, which is what runs a machine out of
    // memory.
    const std::uint32_t authoredWidth = out->width;
    const std::uint32_t authoredHeight = out->height;
    if (Reduce(out, maxEdge) > 0) {
        HdClaudeTrace("texture %s: %ux%u reduced to %ux%u (cap %u)",
                      assetPath.c_str(), authoredWidth, authoredHeight,
                      out->width, out->height, maxEdge);
    }
    return true;
}

namespace {

/// Decode one pool entry. Free of the pool's state, so many run at once.
bool DecodePoolImage(const std::string& assetPath,
                     HdClaudeTextureColorSpace colorSpace, std::uint32_t maxEdge,
                     hdclaude::TextureImage* image, std::string* error,
                     bool keepBlocks = false)
{
    if (assetPath.empty()) {
        // An image node with no file. A generated material says so in its
        // texture handle and never samples here, so this is reached only by
        // a request that names nothing; it gets one black texel rather than
        // the failure placeholder, because nothing was named that could fail.
        image->width = 1;
        image->height = 1;
        image->texels = {0, 0, 0, 255};
        image->format = hdclaude::TexelFormat::Rgba8Unorm;
        image->debugName = "image node with no file";
        return true;
    }
    try {
        if (HdClaudeLoadTexture(assetPath, image, error, colorSpace, maxEdge,
                                keepBlocks)) {
            return true;
        }
    } catch (const std::exception& failure) {
        // An image too large for the host's memory costs its own texture and
        // not the session: this runs on a worker thread.
        *error = std::string("could not be decoded: ") + failure.what();
    }
    // The slot still exists and holds an invalid image, so the renderer binds
    // its placeholder and the material's other indices are undisturbed. A
    // missing texture should be visible, not silent.
    *image = hdclaude::TextureImage();
    image->debugName = assetPath;
    return false;
}

void TracePoolImage(std::uint32_t slot, const std::string& assetPath, bool ok,
                    const hdclaude::TextureImage& image, const std::string& error)
{
    if (assetPath.empty()) {
        HdClaudeTrace("texture %u: unbound image node; reads its default", slot);
    } else if (ok) {
        const char* encoding = "linear";
        if (hdclaude::TexelIsSrgb(image.format)) {
            encoding = "sRGB";
        } else if (hdclaude::TexelIsHalf(image.format)) {
            encoding = "linear half";
        } else if (hdclaude::TexelIsUnorm16(image.format)) {
            encoding = "linear 16-bit";
        } else if (hdclaude::TexelIsFloat32(image.format)) {
            encoding = "linear 32-bit float, for values above a half's 65504";
        }
        HdClaudeTrace("texture %u: %s (%ux%u, %u channel(s), %s)", slot,
                      assetPath.c_str(), image.width, image.height,
                      hdclaude::TexelChannels(image.format), encoding);
    } else {
        HdClaudeTrace("texture %u: FAILED %s (%s)", slot, assetPath.c_str(),
                      error.c_str());
    }
}

}  // namespace

struct HdClaudeTexturePool::FailureLog {
    std::mutex mutex;
    std::vector<std::string> entries;

    /// Once each: a deferred image that fails is tried again whenever the
    /// renderer is handed it, and the report should not grow with that.
    void Add(std::string entry)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (std::find(entries.begin(), entries.end(), entry) == entries.end()) {
            entries.push_back(std::move(entry));
        }
    }
    std::vector<std::string> Copy()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return entries;
    }
    /// Forget what was said about one file, which is about to be read again.
    void Forget(const std::string& assetPath)
    {
        const std::string prefix = assetPath + ": ";
        std::lock_guard<std::mutex> lock(mutex);
        entries.erase(std::remove_if(entries.begin(), entries.end(),
                                     [&prefix](const std::string& entry) {
                                         return entry.compare(0, prefix.size(),
                                                              prefix) == 0;
                                     }),
                      entries.end());
    }
    void Clear()
    {
        std::lock_guard<std::mutex> lock(mutex);
        entries.clear();
    }
};

namespace {

/// Which writing of a file an image was read from.
///
/// A file on disk answers for itself, to the 100 ns NTFS keeps: the resolver's
/// own timestamp for one is in whole seconds on Windows, and a texture painted
/// and saved twice is well within that. Anything else -- a file inside a
/// package, an asset a studio's resolver serves -- is the resolver's to date,
/// and one it cannot date is unknown, as a missing file is.
struct FileVersion {
    bool known = false;
    std::int64_t written = 0;
    std::uintmax_t size = 0;
    double resolver = 0.0;

    bool operator==(const FileVersion& other) const
    {
        return known == other.known && written == other.written &&
               size == other.size && resolver == other.resolver;
    }
};

FileVersion VersionOf(const std::string& assetPath)
{
    FileVersion version;
    std::error_code code;
    std::filesystem::path path;
    try {
        path = std::filesystem::path(
            std::u8string(assetPath.begin(), assetPath.end()));
    } catch (const std::exception&) {
        // Not UTF-8, so not a name this can ask the file system about; an
        // empty path has no date, and the resolver is asked instead.
        path.clear();
    }
    const auto written = std::filesystem::last_write_time(path, code);
    if (!code) {
        version.size = std::filesystem::file_size(path, code);
        if (!code) {
            version.known = true;
            version.written = static_cast<std::int64_t>(
                written.time_since_epoch().count());
            return version;
        }
        version.size = 0;
    }
    const ArTimestamp stamp = ArGetResolver().GetModificationTimestamp(
        assetPath, ArResolvedPath(assetPath));
    if (stamp.IsValid()) {
        version.known = true;
        version.resolver = stamp.GetTime();
    }
    return version;
}

}  // namespace

/// What a slot's image was read from, written by whichever thread read it.
struct HdClaudeTexturePool::ReadRecord {
    std::mutex mutex;
    bool read = false;
    FileVersion version;

    /// Before the file is opened, so one written while it is read counts as
    /// changed.
    void Note(const std::string& assetPath)
    {
        const FileVersion now = VersionOf(assetPath);
        std::lock_guard<std::mutex> lock(mutex);
        version = now;
        read = true;
    }
    /// Whether the file is no longer the one that was read. Not for an image
    /// nobody has read yet: it will be read as it is then.
    bool Stale(const std::string& assetPath)
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!read) {
                return false;
            }
        }
        const FileVersion now = VersionOf(assetPath);
        std::lock_guard<std::mutex> lock(mutex);
        return !(now == version);
    }
};

namespace {

/// A slot's image described rather than decoded: its name, and a decoder that
/// carries everything the decode needs by value, so it runs on any thread and
/// outlives the pool if a snapshot does.
std::shared_ptr<const hdclaude::TextureImage> DeferredImage(
    std::uint32_t slot, const std::string& assetPath,
    HdClaudeTextureColorSpace colorSpace, std::uint32_t maxEdge, bool alphaRead,
    bool displaces, const std::shared_ptr<HdClaudeTexturePool::FailureLog>& failures,
    const std::shared_ptr<HdClaudeTexturePool::ReadRecord>& record)
{
    auto image = std::make_shared<hdclaude::TextureImage>();
    image->debugName = assetPath;
    image->alphaRead = alphaRead;
    image->displaces = displaces;
    image->decode = [slot, assetPath, colorSpace, maxEdge, alphaRead, displaces,
                     failures, record](hdclaude::TextureImage* decoded, std::string* error) {
        record->Note(assetPath);
        std::string message;
        // Only uploaded, so a DDS file's blocks can go up as they are.
        const bool ok = DecodePoolImage(assetPath, colorSpace, maxEdge, decoded,
                                        &message, /*keepBlocks=*/true);
        decoded->alphaRead = alphaRead;
        decoded->displaces = displaces;
        TracePoolImage(slot, assetPath, ok, *decoded, message);
        if (!ok) {
            failures->Add(assetPath + ": " + message);
        }
        if (error) {
            *error = message;
        }
        return ok;
    };
    return image;
}

}  // namespace

HdClaudeTexturePool::HdClaudeTexturePool()
    : _failures(std::make_shared<FailureLog>())
{
}

HdClaudeTexturePool::~HdClaudeTexturePool() = default;

std::vector<std::string> HdClaudeTexturePool::Failures() const
{
    return _failures->Copy();
}

std::uint32_t HdClaudeTexturePool::Acquire(const std::string& assetPath,
                                           HdClaudeTextureColorSpace colorSpace)
{
    return AcquireAll({{assetPath, colorSpace}}, nullptr,
                      HdClaudeTextureResidency::Decoded)
        .front();
}

std::vector<std::uint32_t> HdClaudeTexturePool::AcquireAll(
    const std::vector<Request>& requests, AcquireReport* report,
    HdClaudeTextureResidency residency, HdClaudeTextureFreshness freshness)
{
    struct Decode {
        std::uint32_t slot;
        Key key;
        std::shared_ptr<ReadRecord> record;
        hdclaude::TextureImage image;
        std::string error;
        bool ok = false;
    };
    const bool decodeNow = residency == HdClaudeTextureResidency::Decoded;

    // --- Reserve, under the lock ----------------------------------------------
    // A key asked for twice in one batch is reserved once and decoded once,
    // as it would be across two batches. A deferred image costs nothing here
    // but its description; the renderer decodes it when it uploads it.
    std::vector<std::uint32_t> slots;
    slots.reserve(requests.size());
    std::vector<Decode> decodes;
    std::uint32_t maxEdge = 0;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        maxEdge = _maxEdge;
        const auto decoding = [&decodes](std::uint32_t slot) {
            return std::any_of(decodes.begin(), decodes.end(),
                               [slot](const Decode& d) { return d.slot == slot; });
        };
        // Each file is asked about once a batch, however many materials in it
        // name the same one.
        std::vector<bool> asked(_images.size(), false);
        for (const Request& request : requests) {
            Key key = std::make_pair(request.assetPath, request.colorSpace);
            const auto found = _slots.find(key);
            if (found != _slots.end()) {
                const std::uint32_t slot = found->second;
                slots.push_back(slot);
                // Read for its alpha now, where it was not before: a deferred
                // image is described again, so the renderer -- which may have
                // dropped the alpha -- uploads it again.
                // The same for a displacement, whose image is not compressed.
                const bool alpha = request.readsAlpha && !_alphaRead[slot];
                const bool displaces = request.displaces && !_displaces[slot];
                if (alpha || displaces) {
                    _alphaRead[slot] = _alphaRead[slot] || alpha;
                    _displaces[slot] = _displaces[slot] || displaces;
                    if (!_decoded[slot]) {
                        _images[slot] = DeferredImage(
                            slot, key.first, key.second, maxEdge,
                            _alphaRead[slot], _displaces[slot], _failures,
                            _records[slot]);
                    } else if (displaces && !decoding(slot)) {
                        auto again = std::make_shared<hdclaude::TextureImage>(
                            *_images[slot]);
                        again->displaces = true;
                        _images[slot] = std::move(again);
                    }
                }
                // A file written since it was read, or one that was missing
                // and is not now, is read again into the slot it has.
                if (freshness == HdClaudeTextureFreshness::Check &&
                    slot < asked.size() && !asked[slot]) {
                    asked[slot] = true;
                    if (!key.first.empty() && _records[slot]->Stale(key.first)) {
                        HdClaudeTrace("texture %u: %s has changed; read again",
                                      slot, key.first.c_str());
                        _failures->Forget(key.first);
                        _records[slot] = std::make_shared<ReadRecord>();
                        if (_decoded[slot]) {
                            if (!decoding(slot)) {
                                decodes.push_back(
                                    {slot, key, _records[slot], {}, {}, false});
                            }
                        } else {
                            _images[slot] = DeferredImage(
                                slot, key.first, key.second, maxEdge,
                                _alphaRead[slot], _displaces[slot], _failures,
                                _records[slot]);
                        }
                    }
                }
                // Deferred until now, and now wanted on the host: decoded into
                // the same slot. Its deferred image stands until this returns.
                if (decodeNow && !_decoded[slot] && !decoding(slot)) {
                    _decoded[slot] = true;
                    decodes.push_back(
                        {slot, std::move(key), _records[slot], {}, {}, false});
                }
                continue;
            }
            const auto slot = static_cast<std::uint32_t>(_images.size());
            _slots[key] = slot;
            _sources.push_back(key);
            _alphaRead.push_back(request.readsAlpha);
            _displaces.push_back(request.displaces);
            _records.push_back(std::make_shared<ReadRecord>());
            slots.push_back(slot);
            // An image node with no file has nothing to defer: its one texel
            // is made at once.
            if (decodeNow || key.first.empty()) {
                _images.push_back(std::make_shared<const hdclaude::TextureImage>());
                _decoded.push_back(true);
                decodes.push_back(
                    {slot, std::move(key), _records[slot], {}, {}, false});
            } else {
                _images.push_back(DeferredImage(slot, key.first, key.second,
                                                maxEdge, request.readsAlpha,
                                                request.displaces, _failures, _records[slot]));
                _decoded.push_back(false);
                HdClaudeTrace("texture %u: %s, deferred to its upload", slot,
                              key.first.c_str());
            }
        }
    }

    // --- Decode, in parallel and unlocked ------------------------------------
    // Every image is an independent file, and Hio's readers are what Storm
    // decodes its own textures with from many threads at once. The cap read
    // above stays right throughout: it changes only through a render setting,
    // which Hydra applies between frames, never while a frame is compiling
    // its materials.
    WorkParallelForN(decodes.size(), [&](std::size_t begin, std::size_t end) {
        for (std::size_t i = begin; i < end; ++i) {
            Decode& decode = decodes[i];
            decode.record->Note(decode.key.first);
            decode.ok = DecodePoolImage(decode.key.first, decode.key.second,
                                        maxEdge, &decode.image, &decode.error);
        }
    });

    // --- Publish, under the lock ----------------------------------------------
    std::lock_guard<std::mutex> lock(_mutex);
    for (Decode& decode : decodes) {
        TracePoolImage(decode.slot, decode.key.first, decode.ok, decode.image,
                       decode.error);
        if (!decode.ok) {
            _failures->Add(decode.key.first + ": " + decode.error);
        }
        if (report) {
            ++report->decoded;
            report->bytes += decode.image.texels.size();
        }
        decode.image.displaces = _displaces[decode.slot];
        _images[decode.slot] =
            std::make_shared<const hdclaude::TextureImage>(std::move(decode.image));
    }
    return slots;
}

void HdClaudeTexturePool::Clear()
{
    std::lock_guard<std::mutex> lock(_mutex);
    _slots.clear();
    _sources.clear();
    _images.clear();
    _decoded.clear();
    _alphaRead.clear();
    _displaces.clear();
    _records.clear();
    _failures->Clear();
}

std::uint32_t HdClaudeTexturePool::MaxEdge() const
{
    std::lock_guard<std::mutex> lock(_mutex);
    return _maxEdge;
}

bool HdClaudeTexturePool::SetMaxEdge(std::uint32_t maxEdge)
{
    std::lock_guard<std::mutex> lock(_mutex);
    if (maxEdge == _maxEdge) {
        return false;
    }
    _maxEdge = maxEdge;

    // Every image already held is replaced in the slot it already occupies:
    // a deferred one by a new description under the new cap, which costs
    // nothing until it is uploaded, and a decoded one by decoding it again
    // from its source. Re-decoding rather than halving what is in hand,
    // because halving a reduced image again is not the same as reducing the
    // original that far -- and because raising the cap has to get the detail
    // back, which nothing in the pool still holds.
    //
    // In parallel, and each slot replaced the moment its image is ready, so a
    // second full set is never held. Slots are distinct elements of a vector
    // that is not resized here, and the lock keeps AcquireAll from growing it
    // meanwhile.
    _failures->Clear();
    WorkParallelForN(_images.size(), [&](std::size_t begin, std::size_t end) {
        for (std::size_t slot = begin; slot < end; ++slot) {
            if (!_sources[slot].first.empty()) {
                ReadAgain(slot);
            }
        }
    });
    HdClaudeTrace("texture quality changed: %zu images replaced with a cap of "
                  "%u", _images.size(), _maxEdge);
    return true;
}

std::size_t HdClaudeTexturePool::ReloadChanged()
{
    std::lock_guard<std::mutex> lock(_mutex);
    std::atomic<std::size_t> changed{0};
    WorkParallelForN(_images.size(), [&](std::size_t begin, std::size_t end) {
        for (std::size_t slot = begin; slot < end; ++slot) {
            const std::string& path = _sources[slot].first;
            if (path.empty() || !_records[slot]->Stale(path)) {
                continue;
            }
            _failures->Forget(path);
            ReadAgain(slot);
            changed.fetch_add(1, std::memory_order_relaxed);
        }
    });
    HdClaudeTrace("textures asked for again: %zu of %zu had changed",
                  changed.load(), _images.size());
    return changed.load();
}

void HdClaudeTexturePool::ReadAgain(std::size_t slot)
{
    const std::string& path = _sources[slot].first;
    const auto index = static_cast<std::uint32_t>(slot);
    _records[slot] = std::make_shared<ReadRecord>();
    if (!_decoded[slot]) {
        _images[slot] =
            DeferredImage(index, path, _sources[slot].second, _maxEdge,
                          _alphaRead[slot], _displaces[slot], _failures,
                          _records[slot]);
        return;
    }
    _records[slot]->Note(path);
    hdclaude::TextureImage image;
    std::string error;
    const bool ok = DecodePoolImage(path, _sources[slot].second, _maxEdge,
                                    &image, &error);
    TracePoolImage(index, path, ok, image, error);
    if (!ok) {
        _failures->Add(path + ": " + error);
    }
    image.displaces = _displaces[slot];
    _images[slot] =
        std::make_shared<const hdclaude::TextureImage>(std::move(image));
}

PXR_NAMESPACE_CLOSE_SCOPE
