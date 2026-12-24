#include "exr_image.h"

#include "float_texels.h"

#include "pxr/base/gf/half.h"
#include "pxr/usd/ar/asset.h"
#include "pxr/usd/ar/resolvedPath.h"
#include "pxr/usd/ar/resolver.h"

#include <cstring>
#include <memory>
#include <vector>

#if defined(HDCLAUDE_HAS_OPENEXR)
#include <openexr.h>
#endif

PXR_NAMESPACE_OPEN_SCOPE

namespace {

std::shared_ptr<ArAsset> OpenAsset(const std::string& resolvedPath)
{
    return ArGetResolver().OpenAsset(ArResolvedPath(resolvedPath));
}

}  // namespace

bool HdClaudeIsExrAsset(const std::string& resolvedPath)
{
    const std::shared_ptr<ArAsset> asset = OpenAsset(resolvedPath);
    unsigned char magic[4] = {};
    return asset && asset->Read(magic, sizeof(magic), 0) == sizeof(magic) &&
           magic[0] == 0x76 && magic[1] == 0x2f && magic[2] == 0x31 && magic[3] == 0x01;
}

#if defined(HDCLAUDE_HAS_OPENEXR)

namespace {

/// The asset OpenEXR reads from, a piece at a time.
struct Stream {
    std::shared_ptr<ArAsset> asset;
};

int64_t ReadAsset(exr_const_context_t, void* user, void* buffer, uint64_t size,
                  uint64_t offset, exr_stream_error_func_ptr_t)
{
    const auto* stream = static_cast<const Stream*>(user);
    return static_cast<int64_t>(
        stream->asset->Read(buffer, static_cast<size_t>(size), static_cast<size_t>(offset)));
}

int64_t AssetSize(exr_const_context_t, void* user)
{
    return static_cast<int64_t>(static_cast<const Stream*>(user)->asset->GetSize());
}

void Quiet(exr_const_context_t, exr_result_t, const char*) {}

/// A read context over an asset, finished when it goes out of scope.
class Reader {
  public:
    explicit Reader(const std::string& resolvedPath)
    {
        _stream.asset = OpenAsset(resolvedPath);
        if (!_stream.asset) {
            _error = "could not open '" + resolvedPath + "'";
            return;
        }
        exr_context_initializer_t init = EXR_DEFAULT_CONTEXT_INITIALIZER;
        init.user_data = &_stream;
        init.read_fn = &ReadAsset;
        init.size_fn = &AssetSize;
        init.error_handler_fn = &Quiet;
        const exr_result_t result =
            exr_start_read(&_context, resolvedPath.c_str(), &init);
        if (result != EXR_ERR_SUCCESS) {
            _error = std::string("not a readable OpenEXR file (") +
                     exr_get_default_error_message(result) + ")";
            _context = nullptr;
        }
    }
    ~Reader()
    {
        if (_context) {
            exr_finish(&_context);
        }
    }
    Reader(const Reader&) = delete;
    Reader& operator=(const Reader&) = delete;

    exr_context_t context() const { return _context; }
    const std::string& error() const { return _error; }

  private:
    Stream _stream;
    exr_context_t _context = nullptr;
    std::string _error;
};

std::string Describe(exr_result_t result)
{
    return exr_get_default_error_message(result);
}

}  // namespace

bool HdClaudeCanReadExr()
{
    return true;
}

std::string HdClaudeExrColorInteropId(const std::string& resolvedPath)
{
    if (!HdClaudeIsExrAsset(resolvedPath)) {
        return std::string();
    }
    Reader reader(resolvedPath);
    if (!reader.context()) {
        return std::string();
    }
    const exr_attribute_t* attribute = nullptr;
    if (exr_get_attribute_by_name(reader.context(), 0, "colorInteropID", &attribute) !=
            EXR_ERR_SUCCESS ||
        attribute == nullptr || attribute->type != EXR_ATTR_STRING ||
        attribute->string == nullptr || attribute->string->str == nullptr) {
        return std::string();
    }
    return std::string(attribute->string->str,
                       static_cast<size_t>(attribute->string->length));
}

bool HdClaudeDecodeExr(const std::string& resolvedPath, hdclaude::TextureImage* out,
                       std::string* error)
{
    Reader reader(resolvedPath);
    exr_const_context_t context = reader.context();
    if (!context) {
        if (error) *error = reader.error();
        return false;
    }
    const auto fail = [&](const std::string& what, exr_result_t result) {
        if (error) *error = what + " (" + Describe(result) + ")";
        return false;
    };

    exr_storage_t storage = EXR_STORAGE_LAST_TYPE;
    exr_result_t result = exr_get_storage(context, 0, &storage);
    if (result != EXR_ERR_SUCCESS) return fail("could not read the storage kind", result);
    if (storage != EXR_STORAGE_SCANLINE && storage != EXR_STORAGE_TILED) {
        if (error) *error = "deep OpenEXR images are not textures";
        return false;
    }
    exr_attr_box2i_t window{};
    result = exr_get_data_window(context, 0, &window);
    if (result != EXR_ERR_SUCCESS) return fail("could not read the data window", result);
    const std::int64_t across64 = std::int64_t(window.max.x) - window.min.x + 1;
    const std::int64_t down64 = std::int64_t(window.max.y) - window.min.y + 1;
    if (across64 <= 0 || down64 <= 0) {
        if (error) *error = "an empty data window";
        return false;
    }
    // Twice what any device samples, and small enough that nothing below, which
    // multiplies the two by the bytes of a texel, can pass what it is held in.
    constexpr std::int64_t kLargestEdge = 65536;
    if (across64 > kLargestEdge || down64 > kLargestEdge) {
        if (error) {
            *error = "a data window of " + std::to_string(across64) + " by " +
                     std::to_string(down64) + " pixels, larger than any texture";
        }
        return false;
    }
    const int width = static_cast<int>(across64);
    const int height = static_cast<int>(down64);

    // Which of the file's channels go where: R, G, B, A, or Y for grey.
    const exr_attr_chlist_t* channels = nullptr;
    result = exr_get_channels(context, 0, &channels);
    if (result != EXR_ERR_SUCCESS || channels == nullptr) {
        return fail("could not read the channel list", result);
    }
    int slotOf[4] = {-1, -1, -1, -1};  // R G B A -> index in the file's list
    int grey = -1;
    std::string names;
    for (int i = 0; i < channels->num_channels; ++i) {
        const std::string name(channels->entries[i].name.str,
                               static_cast<size_t>(channels->entries[i].name.length));
        names += (names.empty() ? "" : ", ") + name;
        if (channels->entries[i].x_sampling != 1 || channels->entries[i].y_sampling != 1) {
            continue;
        }
        if (name == "R") slotOf[0] = i;
        else if (name == "G") slotOf[1] = i;
        else if (name == "B") slotOf[2] = i;
        else if (name == "A") slotOf[3] = i;
        else if (name == "Y") grey = i;
    }
    const bool colour = slotOf[0] >= 0 || slotOf[1] >= 0 || slotOf[2] >= 0;
    if (!colour && grey < 0) {
        if (error) *error = "no R, G, B or Y channel among " + names;
        return false;
    }
    const int stored = colour ? 4 : 1;

    out->width = static_cast<std::uint32_t>(width);
    out->height = static_cast<std::uint32_t>(height);
    out->format = hdclaude::TexelWithChannels(hdclaude::TexelFormat::Rgba16Sfloat,
                                              static_cast<std::uint32_t>(stored));
    out->topDown = true;
    // A file of halves is decoded straight into the texels. One with a wider
    // channel is decoded as floats first, because converting on the way in
    // turns what a half cannot hold into infinity (float_texels.h).
    bool wide = false;
    for (const int index : {slotOf[0], slotOf[1], slotOf[2], slotOf[3], colour ? -1 : grey}) {
        wide = wide || (index >= 0 &&
                        channels->entries[index].pixel_type != EXR_PIXEL_HALF);
    }
    const size_t component = wide ? sizeof(float) : sizeof(GfHalf);
    const size_t texel = component * static_cast<size_t>(stored);
    std::vector<std::uint8_t> floats;
    std::vector<std::uint8_t>& decoded = wide ? floats : out->texels;
    decoded.assign(static_cast<size_t>(width) * height * texel, 0);
    if (colour) {
        // A missing alpha is opaque, as it is for every other loader.
        const GfHalf half(1.0f);
        const float full = 1.0f;
        const void* one = wide ? static_cast<const void*>(&full) : &half;
        for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i) {
            std::memcpy(decoded.data() + i * texel + 3 * component, one, component);
        }
    }

    // One chunk -- a tile or a block of scanlines -- decoded straight into
    // the texels at (x0, y0) from the data window's corner, each wanted
    // channel converted to the component stored in its own slot. The origin is
    // the caller's: a tiled chunk's `start_x` and `start_y` are the tile's
    // *index*, not its position in pixels, and reading them as pixels stacked
    // every tile into the top-left corner.
    const auto decode = [&](const exr_chunk_info_t& chunk, int x0, int y0) -> bool {
        exr_decode_pipeline_t pipeline = EXR_DECODE_PIPELINE_INITIALIZER;
        exr_result_t r = exr_decoding_initialize(context, 0, &chunk, &pipeline);
        if (r != EXR_ERR_SUCCESS) return fail("could not set up a decode", r);
        for (int c = 0; c < pipeline.channel_count; ++c) {
            exr_coding_channel_info_t& channel = pipeline.channels[c];
            int slot = -1;
            for (int s = 0; s < 4; ++s) {
                if (slotOf[s] >= 0 &&
                    std::strcmp(channels->entries[slotOf[s]].name.str, channel.channel_name) == 0) {
                    slot = s;
                }
            }
            if (!colour && grey >= 0 &&
                std::strcmp(channels->entries[grey].name.str, channel.channel_name) == 0) {
                slot = 0;
            }
            if (slot < 0) {
                channel.decode_to_ptr = nullptr;
                continue;
            }
            channel.user_data_type = wide ? EXR_PIXEL_FLOAT : EXR_PIXEL_HALF;
            channel.user_bytes_per_element = static_cast<int16_t>(component);
            channel.user_pixel_stride = static_cast<int32_t>(texel);
            channel.user_line_stride = static_cast<int32_t>(texel * width);
            channel.decode_to_ptr = decoded.data() +
                                    (static_cast<size_t>(y0) * width + x0) * texel +
                                    static_cast<size_t>(slot) * component;
        }
        r = exr_decoding_choose_default_routines(context, 0, &pipeline);
        if (r == EXR_ERR_SUCCESS) {
            r = exr_decoding_run(context, 0, &pipeline);
        }
        exr_decoding_destroy(context, &pipeline);
        return r == EXR_ERR_SUCCESS || fail("could not decode a chunk", r);
    };

    if (storage == EXR_STORAGE_TILED) {
        int32_t tileWidth = 0;
        int32_t tileHeight = 0;
        result = exr_get_tile_sizes(context, 0, 0, 0, &tileWidth, &tileHeight);
        if (result != EXR_ERR_SUCCESS || tileWidth <= 0 || tileHeight <= 0) {
            return fail("could not read the tile size", result);
        }
        const int across = (width + tileWidth - 1) / tileWidth;
        const int down = (height + tileHeight - 1) / tileHeight;
        for (int ty = 0; ty < down; ++ty) {
            for (int tx = 0; tx < across; ++tx) {
                exr_chunk_info_t chunk{};
                result = exr_read_tile_chunk_info(context, 0, tx, ty, 0, 0, &chunk);
                if (result != EXR_ERR_SUCCESS) return fail("could not find a tile", result);
                if (!decode(chunk, tx * tileWidth, ty * tileHeight)) return false;
            }
        }
    } else {
        int32_t lines = 1;
        result = exr_get_scanlines_per_chunk(context, 0, &lines);
        if (result != EXR_ERR_SUCCESS || lines <= 0) {
            return fail("could not read the scanline block size", result);
        }
        for (int y = window.min.y; y <= window.max.y; y += lines) {
            exr_chunk_info_t chunk{};
            result = exr_read_scanline_chunk_info(context, 0, y, &chunk);
            if (result != EXR_ERR_SUCCESS) return fail("could not find a scanline block", result);
            if (!decode(chunk, 0, y - window.min.y)) return false;
        }
    }
    if (wide) {
        const auto count = static_cast<std::uint32_t>(stored);
        HdClaudeStoreFloatTexels(
            static_cast<size_t>(width) * height, count,
            [&](size_t i, std::uint32_t c) {
                float value = 0.0f;
                std::memcpy(&value, floats.data() + (i * count + c) * sizeof(value),
                            sizeof(value));
                return value;
            },
            out);
    }
    return true;
}

#else  // !HDCLAUDE_HAS_OPENEXR

bool HdClaudeCanReadExr()
{
    return false;
}

std::string HdClaudeExrColorInteropId(const std::string&)
{
    return std::string();
}

bool HdClaudeDecodeExr(const std::string&, hdclaude::TextureImage*, std::string* error)
{
    if (error) *error = "this build of hdClaude was configured without OpenEXR";
    return false;
}

#endif  // HDCLAUDE_HAS_OPENEXR

PXR_NAMESPACE_CLOSE_SCOPE
