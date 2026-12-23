#include "texture_loader.h"

#include "exr_image.h"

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

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iterator>

PXR_NAMESPACE_OPEN_SCOPE

namespace {

/// Widen whatever Hio decoded into the tightly packed RGBA8 the GPU expects.
///
/// Asking Hio to read straight into HioFormatUNorm8Vec4 would be simpler, but
/// a plugin is free to decline a conversion, and a silently unconverted read
/// is a buffer of the wrong stride rather than an error. Reading in the file's
/// own format and widening here is the version that cannot be quietly wrong.
/// One decoded component, as the eight-bit value the GPU texture holds.
///
/// The renderer's textures are RGBA8, so everything wider is quantised here
/// rather than at upload; a 16-bit source is a finer *source*, not a finer
/// texture, until the pool carries more than one format.
std::uint8_t Quantise(const char* source, HioType type)
{
    const auto fromUnit = [](float unit) {
        return static_cast<std::uint8_t>(std::clamp(unit, 0.0f, 1.0f) * 255.0f + 0.5f);
    };
    switch (type) {
        case HioTypeUnsignedByte:
        case HioTypeUnsignedByteSRGB:
            return static_cast<std::uint8_t>(
                *reinterpret_cast<const unsigned char*>(source));
        case HioTypeSignedByte: {
            std::int8_t value = 0;
            std::memcpy(&value, source, sizeof(value));
            return fromUnit(static_cast<float>(value) / 127.0f);
        }
        case HioTypeUnsignedShort: {
            std::uint16_t value = 0;
            std::memcpy(&value, source, sizeof(value));
            return fromUnit(static_cast<float>(value) / 65535.0f);
        }
        case HioTypeSignedShort: {
            std::int16_t value = 0;
            std::memcpy(&value, source, sizeof(value));
            return fromUnit(static_cast<float>(value) / 32767.0f);
        }
        case HioTypeUnsignedInt: {
            std::uint32_t value = 0;
            std::memcpy(&value, source, sizeof(value));
            return fromUnit(static_cast<float>(value) / 4294967295.0f);
        }
        case HioTypeInt: {
            std::int32_t value = 0;
            std::memcpy(&value, source, sizeof(value));
            return fromUnit(static_cast<float>(value) / 2147483647.0f);
        }
        case HioTypeHalfFloat: {
            GfHalf value;
            std::memcpy(&value, source, sizeof(value));
            return fromUnit(static_cast<float>(value));
        }
        case HioTypeFloat: {
            float value = 0.0f;
            std::memcpy(&value, source, sizeof(value));
            return fromUnit(value);
        }
        default:
            return 0;
    }
}

/// One decoded component, unclamped.
///
/// Only the float and half sources need this: an integer source has a defined
/// maximum and quantising it costs precision, while a float source has no
/// maximum and quantising it costs everything above 1.0.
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

/// True when a decoded component carries values the eight-bit path would clamp.
bool IsFloatType(HioType type)
{
    return type == HioTypeHalfFloat || type == HioTypeFloat;
}

void WriteHalf(std::uint8_t* destination, float value)
{
    const GfHalf half(value);
    std::memcpy(destination, &half, sizeof(half));
}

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

            out->texels[i * stored + c] =
                source ? Quantise(source, type) : static_cast<std::uint8_t>(255);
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
    const std::uint32_t component = wide ? 4u : (half ? 2u : 1u);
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
        if (image) {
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
    if (HdClaudeLoadTexture(assetPath, image, error, colorSpace, maxEdge,
                            keepBlocks)) {
        return true;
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
    void Clear()
    {
        std::lock_guard<std::mutex> lock(mutex);
        entries.clear();
    }
};

namespace {

/// A slot's image described rather than decoded: its name, and a decoder that
/// carries everything the decode needs by value, so it runs on any thread and
/// outlives the pool if a snapshot does.
std::shared_ptr<const hdclaude::TextureImage> DeferredImage(
    std::uint32_t slot, const std::string& assetPath,
    HdClaudeTextureColorSpace colorSpace, std::uint32_t maxEdge, bool alphaRead,
    const std::shared_ptr<HdClaudeTexturePool::FailureLog>& failures)
{
    auto image = std::make_shared<hdclaude::TextureImage>();
    image->debugName = assetPath;
    image->alphaRead = alphaRead;
    image->decode = [slot, assetPath, colorSpace, maxEdge, alphaRead, failures](
                        hdclaude::TextureImage* decoded, std::string* error) {
        std::string message;
        // Only uploaded, so a DDS file's blocks can go up as they are.
        const bool ok = DecodePoolImage(assetPath, colorSpace, maxEdge, decoded,
                                        &message, /*keepBlocks=*/true);
        decoded->alphaRead = alphaRead;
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
    HdClaudeTextureResidency residency)
{
    struct Decode {
        std::uint32_t slot;
        Key key;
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
        for (const Request& request : requests) {
            Key key = std::make_pair(request.assetPath, request.colorSpace);
            const auto found = _slots.find(key);
            if (found != _slots.end()) {
                const std::uint32_t slot = found->second;
                slots.push_back(slot);
                // Read for its alpha now, where it was not before: a deferred
                // image is described again, so the renderer -- which may have
                // dropped the alpha -- uploads it again.
                if (request.readsAlpha && !_alphaRead[slot]) {
                    _alphaRead[slot] = true;
                    if (!_decoded[slot]) {
                        _images[slot] = DeferredImage(slot, key.first, key.second,
                                                      maxEdge, true, _failures);
                    }
                }
                // Deferred until now, and now wanted on the host: decoded into
                // the same slot. Its deferred image stands until this returns.
                if (decodeNow && !_decoded[slot] &&
                    std::none_of(decodes.begin(), decodes.end(),
                                 [slot](const Decode& d) { return d.slot == slot; })) {
                    _decoded[slot] = true;
                    decodes.push_back({slot, std::move(key), {}, {}, false});
                }
                continue;
            }
            const auto slot = static_cast<std::uint32_t>(_images.size());
            _slots[key] = slot;
            _sources.push_back(key);
            _alphaRead.push_back(request.readsAlpha);
            slots.push_back(slot);
            // An image node with no file has nothing to defer: its one texel
            // is made at once.
            if (decodeNow || key.first.empty()) {
                _images.push_back(std::make_shared<const hdclaude::TextureImage>());
                _decoded.push_back(true);
                decodes.push_back({slot, std::move(key), {}, {}, false});
            } else {
                _images.push_back(DeferredImage(slot, key.first, key.second,
                                                maxEdge, request.readsAlpha,
                                                _failures));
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
            const std::string& path = _sources[slot].first;
            if (path.empty()) {
                continue;   // an image node with no file; its one texel stands
            }
            const auto index = static_cast<std::uint32_t>(slot);
            if (!_decoded[slot]) {
                _images[slot] = DeferredImage(index, path, _sources[slot].second,
                                              _maxEdge, _alphaRead[slot], _failures);
                continue;
            }
            hdclaude::TextureImage image;
            std::string error;
            const bool ok = DecodePoolImage(path, _sources[slot].second, _maxEdge,
                                            &image, &error);
            TracePoolImage(index, path, ok, image, error);
            if (!ok) {
                _failures->Add(path + ": " + error);
            }
            _images[slot] =
                std::make_shared<const hdclaude::TextureImage>(std::move(image));
        }
    });
    HdClaudeTrace("texture quality changed: %zu images replaced with a cap of "
                  "%u", _images.size(), _maxEdge);
    return true;
}


PXR_NAMESPACE_CLOSE_SCOPE
