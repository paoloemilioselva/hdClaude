// Hydra adapter classes that can be exercised without a render index, a stage,
// or a GPU: built from the adapter's own sources against OpenUSD, so a defect
// in what a host reads back is found here rather than as a black viewport.

#include "test_support.h"

#include "dds_image.h"
#include "hdclaude/core/texture_compression.h"
#include "bcdec.h"
#include "instancer.h"
#include "render_buffer.h"

#include "pxr/base/gf/half.h"
#include "pxr/base/gf/matrix4d.h"
#include "pxr/base/gf/matrix4f.h"
#include "pxr/base/gf/quath.h"
#include "pxr/base/gf/rotation.h"
#include "pxr/base/gf/vec3f.h"
#include "pxr/base/gf/vec3i.h"
#include "pxr/imaging/hd/changeTracker.h"
#include "pxr/imaging/hd/sceneDelegate.h"
#include "pxr/imaging/hd/tokens.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string>
#include <map>
#include <vector>

PXR_NAMESPACE_USING_DIRECTIVE

namespace {

constexpr int kWidth = 3;
constexpr int kHeight = 2;
constexpr int kPixels = kWidth * kHeight;

/// A frame whose every pixel differs, with fractional values and values above
/// one, which a buffer that quantised or clamped would lose.
std::vector<float> TestFrame()
{
    std::vector<float> frame(kPixels * 4);
    for (int i = 0; i < kPixels; ++i) {
        frame[i * 4 + 0] = 0.25f + 0.5f * static_cast<float>(i);
        frame[i * 4 + 1] = 3.5f;
        frame[i * 4 + 2] = 0.125f;
        frame[i * 4 + 3] = 0.5f;
    }
    return frame;
}

/// Allocated in place: a render buffer is neither copyable nor movable.
void Allocate(HdClaudeRenderBuffer& buffer, HdFormat format)
{
    CHECK(buffer.Allocate(GfVec3i(kWidth, kHeight, 1), format, false));
}

float HalfAt(HdClaudeRenderBuffer& buffer, int index)
{
    GfHalf half;
    std::memcpy(&half, static_cast<const char*>(buffer.Map()) +
                           index * sizeof(GfHalf),
                sizeof(GfHalf));
    buffer.Unmap();
    return static_cast<float>(half);
}

bool AllZero(HdClaudeRenderBuffer& buffer)
{
    const auto* bytes = static_cast<const unsigned char*>(buffer.Map());
    const size_t size = kPixels * HdDataSizeOfFormat(buffer.GetFormat());
    bool zero = true;
    for (size_t i = 0; i < size; ++i) {
        zero = zero && bytes[i] == 0;
    }
    buffer.Unmap();
    return zero;
}

void TestColorWritesFloat32()
{
    HdClaudeRenderBuffer buffer(SdfPath("/aov"));
    Allocate(buffer, HdFormatFloat32Vec4);
    CHECK(buffer.HoldsNoFrame());
    const std::vector<float> frame = TestFrame();
    CHECK(buffer.Write(frame));
    CHECK(!buffer.HoldsNoFrame());
    const auto* values = static_cast<const float*>(buffer.Map());
    for (int i = 0; i < kPixels * 4; ++i) {
        CHECK_EQ(values[i], frame[i]);
    }
    buffer.Unmap();
}

void TestColorWritesFloat16()
{
    // The colour a host asking for half-float receives: the frame, linear and
    // unclamped, not the zeros of its allocation.
    HdClaudeRenderBuffer buffer(SdfPath("/aov"));
    Allocate(buffer, HdFormatFloat16Vec4);
    const std::vector<float> frame = TestFrame();
    CHECK(buffer.Write(frame));
    CHECK(!buffer.HoldsNoFrame());
    for (int i = 0; i < kPixels * 4; ++i) {
        // Half precision has eleven significant bits.
        CHECK_NEAR(HalfAt(buffer, i), frame[i], frame[i] * 1e-3);
    }
}

void TestColorUNorm8EncodesColourNotAlpha()
{
    HdClaudeRenderBuffer buffer(SdfPath("/aov"));
    Allocate(buffer, HdFormatUNorm8Vec4);
    std::vector<float> frame(kPixels * 4, 0.5f);
    CHECK(buffer.Write(frame));
    const auto* bytes = static_cast<const unsigned char*>(buffer.Map());
    // sRGB(0.5) = 0.7354, so 188 for colour; alpha is stored as it is.
    CHECK_EQ(static_cast<int>(bytes[0]), 188);
    CHECK_EQ(static_cast<int>(bytes[1]), 188);
    CHECK_EQ(static_cast<int>(bytes[2]), 188);
    CHECK_EQ(static_cast<int>(bytes[3]), 128);
    buffer.Unmap();
}

void TestColorRefusesAFormatItCannotFill()
{
    HdClaudeRenderBuffer buffer(SdfPath("/aov"));
    Allocate(buffer, HdFormatSNorm8Vec4);
    CHECK(!buffer.Write(TestFrame()));
    // Not written, and not reported as written: a later frame, or a later
    // binding, still sees a buffer that needs one.
    CHECK(buffer.HoldsNoFrame());
    CHECK(AllZero(buffer));
}

void TestClearFillsFloat16()
{
    HdClaudeRenderBuffer buffer(SdfPath("/aov"));
    Allocate(buffer, HdFormatFloat16Vec4);
    const float value[4] = {0.25f, 2.0f, 0.0f, 1.0f};
    buffer.Clear(value);
    CHECK(!buffer.HoldsNoFrame());
    for (int i = 0; i < kPixels; ++i) {
        for (int c = 0; c < 4; ++c) {
            CHECK_EQ(HalfAt(buffer, i * 4 + c), value[c]);
        }
    }
}

void TestClearOfAFormatItCannotFillHoldsNoFrame()
{
    HdClaudeRenderBuffer buffer(SdfPath("/aov"));
    Allocate(buffer, HdFormatSNorm8Vec4);
    const float value[4] = {0.5f, 0.5f, 0.5f, 1.0f};
    buffer.Clear(value);
    CHECK(buffer.HoldsNoFrame());
    CHECK(AllZero(buffer));
}

void TestReallocationDiscardsTheFrame()
{
    HdClaudeRenderBuffer buffer(SdfPath("/aov"));
    Allocate(buffer, HdFormatFloat32Vec4);
    CHECK(buffer.Write(TestFrame()));
    CHECK(buffer.Allocate(GfVec3i(kWidth, kHeight, 1), HdFormatFloat16Vec4,
                          false));
    CHECK(buffer.HoldsNoFrame());
    CHECK(AllZero(buffer));
    CHECK(buffer.Write(TestFrame()));
    CHECK_NEAR(HalfAt(buffer, 1), 3.5f, 1e-3);
}


// ---------------------------------------------------------------------------
// Instancer
// ---------------------------------------------------------------------------

/// A scene delegate holding one instancer's primvars and nothing else. No
/// render index: a primvar sync of an instancer with no parent never asks
/// for one.
class InstancerDelegate final : public HdSceneDelegate {
  public:
    InstancerDelegate() : HdSceneDelegate(nullptr, SdfPath("/delegate")) {}

    /// The authored primvars. An entry holding an empty value is a blocked
    /// primvar: still described, resolving to nothing.
    std::map<TfToken, VtValue> primvars;

    HdPrimvarDescriptorVector GetPrimvarDescriptors(
        const SdfPath& /*id*/, HdInterpolation interpolation) override
    {
        HdPrimvarDescriptorVector descriptors;
        if (interpolation == HdInterpolationInstance) {
            for (const auto& [name, value] : primvars) {
                descriptors.emplace_back(name, interpolation);
            }
        }
        return descriptors;
    }
    VtValue Get(const SdfPath& /*id*/, const TfToken& key) override
    {
        const auto found = primvars.find(key);
        return found == primvars.end() ? VtValue() : found->second;
    }
    GfMatrix4d GetInstancerTransform(const SdfPath& /*id*/) override
    {
        return GfMatrix4d(1.0);
    }
    VtIntArray GetInstanceIndices(const SdfPath& /*instancerId*/,
                                  const SdfPath& /*prototypeId*/) override
    {
        return VtIntArray{0, 1};
    }
};

const SdfPath kInstancer("/instancer");
const SdfPath kPrototype("/instancer/prototype");

VtMatrix4dArray SyncedTransforms(HdClaudeInstancer& instancer,
                                 InstancerDelegate& delegate)
{
    HdDirtyBits bits = HdChangeTracker::DirtyPrimvar;
    instancer.Sync(&delegate, nullptr, &bits);
    return instancer.ComputeInstanceTransforms(kPrototype);
}

/// What an instancer created fresh with `delegate`'s primvars computes: the
/// transforms an edit that reaches the same state must agree with.
VtMatrix4dArray FreshTransforms(InstancerDelegate& delegate)
{
    HdClaudeInstancer fresh(&delegate, kInstancer);
    return SyncedTransforms(fresh, delegate);
}

bool SameTransforms(const VtMatrix4dArray& a, const VtMatrix4dArray& b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) {
                if (std::fabs(a[i][r][c] - b[i][r][c]) > 1e-9) {
                    return false;
                }
            }
        }
    }
    return true;
}

void Author(InstancerDelegate& delegate)
{
    delegate.primvars[HdInstancerTokens->instanceTranslations] =
        VtValue(VtVec3fArray{GfVec3f(1, 2, 3), GfVec3f(-4, 0, 1)});
    delegate.primvars[HdInstancerTokens->instanceRotations] =
        VtValue(VtQuathArray{
            GfQuath(1, 0, 0, 0),
            GfQuath(GfRotation(GfVec3d(0, 1, 0), 60).GetQuat())});
    delegate.primvars[HdInstancerTokens->instanceScales] =
        VtValue(VtVec3fArray{GfVec3f(2, 2, 2), GfVec3f(0.5f, 1, 3)});
    GfMatrix4d sheared(1.0);
    sheared[1][0] = 0.25;
    delegate.primvars[HdInstancerTokens->instanceTransforms] =
        VtValue(VtMatrix4dArray{GfMatrix4d(1.0), sheared});
}

/// Each instance primvar removed, and separately blocked, after a frame was
/// computed with it: the edited instancer must agree with a new one built
/// from the final state, and must differ from what it computed before, or
/// the comparison saw nothing.
void TestInstancerForgetsRemovedPrimvars()
{
    for (const TfToken& name : {HdInstancerTokens->instanceScales,
                                HdInstancerTokens->instanceRotations,
                                HdInstancerTokens->instanceTransforms}) {
        for (const bool block : {false, true}) {
            InstancerDelegate delegate;
            Author(delegate);
            HdClaudeInstancer instancer(&delegate, kInstancer);
            const VtMatrix4dArray before = SyncedTransforms(instancer, delegate);

            if (block) {
                delegate.primvars[name] = VtValue();
            } else {
                delegate.primvars.erase(name);
            }
            const VtMatrix4dArray after = SyncedTransforms(instancer, delegate);
            const VtMatrix4dArray expected = FreshTransforms(delegate);
            hdclaude_test::Report(SameTransforms(after, expected),
                                  "edited instancer == fresh instancer",
                                  __FILE__, __LINE__,
                                  name.GetString() +
                                      (block ? " blocked" : " removed"));
            CHECK(!SameTransforms(before, expected));
        }
    }
}

/// Reauthored after removal, and left alone by a sync that dirtied nothing
/// of its primvars: the unchanged entries survive.
void TestInstancerKeepsWhatIsStillAuthored()
{
    InstancerDelegate delegate;
    Author(delegate);
    HdClaudeInstancer instancer(&delegate, kInstancer);
    const VtMatrix4dArray authored = SyncedTransforms(instancer, delegate);

    const VtValue scales = delegate.primvars[HdInstancerTokens->instanceScales];
    delegate.primvars.erase(HdInstancerTokens->instanceScales);
    SyncedTransforms(instancer, delegate);
    delegate.primvars[HdInstancerTokens->instanceScales] = scales;
    CHECK(SameTransforms(SyncedTransforms(instancer, delegate), authored));

    HdDirtyBits clean = HdChangeTracker::Clean;
    instancer.Sync(&delegate, nullptr, &clean);
    CHECK(SameTransforms(instancer.ComputeInstanceTransforms(kPrototype),
                         authored));
}

/// The same placements in the types a scene index or a host may hand over: the
/// same transforms. The values are exact in every one of them.
void TestInstancerReadsEveryPrecision()
{
    InstancerDelegate delegate;
    Author(delegate);
    const VtMatrix4dArray expected = FreshTransforms(delegate);

    delegate.primvars[HdInstancerTokens->instanceTranslations] =
        VtValue(VtVec3dArray{GfVec3d(1, 2, 3), GfVec3d(-4, 0, 1)});
    delegate.primvars[HdInstancerTokens->instanceScales] =
        VtValue(VtVec3hArray{GfVec3h(2, 2, 2), GfVec3h(0.5f, 1, 3)});
    GfMatrix4f sheared(1.0f);
    sheared[1][0] = 0.25f;
    delegate.primvars[HdInstancerTokens->instanceTransforms] =
        VtValue(VtMatrix4fArray{GfMatrix4f(1.0f), sheared});
    CHECK(SameTransforms(FreshTransforms(delegate), expected));

    // A position that a float cannot hold keeps its last digit.
    delegate.primvars.clear();
    delegate.primvars[HdInstancerTokens->instanceTranslations] =
        VtValue(VtVec3dArray{GfVec3d(16777217.0, 0, 0), GfVec3d(0)});
    const VtMatrix4dArray distant = FreshTransforms(delegate);
    CHECK(distant.size() == 2 && distant[0][3][0] == 16777217.0);

    // A type that is no placement is ignored, as if it were not there, and
    // what it replaced does not stay.
    HdClaudeInstancer instancer(&delegate, kInstancer);
    SyncedTransforms(instancer, delegate);
    delegate.primvars[HdInstancerTokens->instanceTranslations] =
        VtValue(VtIntArray{1, 2});
    const VtMatrix4dArray ignored = SyncedTransforms(instancer, delegate);
    CHECK(ignored.size() == 2 && ignored[0][3][0] == 0.0);
}

// --- DDS ------------------------------------------------------------------
//
// Files built byte by byte, so each test states exactly which header field and
// which block it is about, and no image asset has to travel with the tests.

void PutU32(std::vector<std::uint8_t>& bytes, std::size_t at, std::uint32_t value)
{
    for (std::size_t i = 0; i < 4; ++i) {
        bytes[at + i] = static_cast<std::uint8_t>(value >> (8 * i));
    }
}

void AppendU16(std::vector<std::uint8_t>& bytes, std::uint16_t value)
{
    bytes.push_back(static_cast<std::uint8_t>(value & 0xff));
    bytes.push_back(static_cast<std::uint8_t>(value >> 8));
}

constexpr std::uint32_t kDdsFourCCFlag = 0x4;
constexpr std::uint32_t kDdsRgbFlag = 0x40;
constexpr std::uint32_t kDdsAlphaPixelsFlag = 0x1;
constexpr std::uint32_t kDdsLuminanceFlag = 0x20000;

constexpr std::uint32_t DdsFourCC(const char (&name)[5])
{
    return static_cast<std::uint32_t>(name[0]) |
           static_cast<std::uint32_t>(name[1]) << 8 |
           static_cast<std::uint32_t>(name[2]) << 16 |
           static_cast<std::uint32_t>(name[3]) << 24;
}

/// The magic number and a legacy header; the pixel data is appended after.
std::vector<std::uint8_t> LegacyDds(std::uint32_t width, std::uint32_t height,
                                    std::uint32_t pixelFlags,
                                    std::uint32_t fourCC = 0,
                                    std::uint32_t bits = 0,
                                    std::initializer_list<std::uint32_t> masks = {})
{
    std::vector<std::uint8_t> bytes(128, 0);
    PutU32(bytes, 0, DdsFourCC("DDS "));
    PutU32(bytes, 4, 124);
    PutU32(bytes, 8, 0x1007);   // CAPS | HEIGHT | WIDTH | PIXELFORMAT
    PutU32(bytes, 12, height);
    PutU32(bytes, 16, width);
    PutU32(bytes, 4 + 72, 32);
    PutU32(bytes, 4 + 76, pixelFlags);
    PutU32(bytes, 4 + 80, fourCC);
    PutU32(bytes, 4 + 84, bits);
    std::size_t at = 4 + 88;
    for (const std::uint32_t mask : masks) {
        PutU32(bytes, at, mask);
        at += 4;
    }
    PutU32(bytes, 4 + 104, 0x1000);   // DDSCAPS_TEXTURE
    return bytes;
}

/// A legacy header followed by a DX10 header naming `dxgiFormat`.
std::vector<std::uint8_t> Dx10Dds(std::uint32_t width, std::uint32_t height,
                                  std::uint32_t dxgiFormat,
                                  std::uint32_t miscFlags = 0,
                                  std::uint32_t arraySize = 1)
{
    std::vector<std::uint8_t> bytes =
        LegacyDds(width, height, kDdsFourCCFlag, DdsFourCC("DX10"));
    bytes.resize(148, 0);
    PutU32(bytes, 128, dxgiFormat);
    PutU32(bytes, 132, 3);   // D3D10_RESOURCE_DIMENSION_TEXTURE2D
    PutU32(bytes, 136, miscFlags);
    PutU32(bytes, 140, arraySize);
    return bytes;
}

/// A BC1 block of one flat colour: both endpoints `rgb565`, every index 0.
void AppendFlatBc1(std::vector<std::uint8_t>& bytes, std::uint16_t rgb565)
{
    AppendU16(bytes, rgb565);
    AppendU16(bytes, rgb565);
    for (int i = 0; i < 4; ++i) {
        bytes.push_back(0);
    }
}

bool DecodeDds(const std::vector<std::uint8_t>& bytes, hdclaude::TextureImage* image,
               HdClaudeTextureColorSpace colorSpace = HdClaudeTextureColorSpace::Auto,
               std::string* error = nullptr)
{
    std::string ignored;
    return HdClaudeDecodeDds(bytes.data(), bytes.size(), colorSpace, image,
                             error ? error : &ignored);
}

/// RGBA8 at (x, y), y counted from the bottom row as TextureImage stores it.
const std::uint8_t* Texel8(const hdclaude::TextureImage& image, std::uint32_t x,
                           std::uint32_t y)
{
    return &image.texels[(static_cast<std::size_t>(y) * image.width + x) * 4];
}

float TexelHalf(const hdclaude::TextureImage& image, std::uint32_t x,
                std::uint32_t y, std::uint32_t c)
{
    GfHalf half;
    std::memcpy(&half,
                &image.texels[((static_cast<std::size_t>(y) * image.width + x) * 4 + c) * 2],
                sizeof(half));
    return static_cast<float>(half);
}

/// Legacy A8R8G8B8: the masks, not a fixed order, decide which byte is red,
/// and the file's top row ends up as the image's last.
void TestDdsReadsMaskedPixelsBottomUp()
{
    std::vector<std::uint8_t> bytes =
        LegacyDds(2, 2, kDdsRgbFlag | kDdsAlphaPixelsFlag, 0, 32,
                  {0x00ff0000, 0x0000ff00, 0x000000ff, 0xff000000});
    // Stored B, G, R, A in memory. Top row: red, green. Bottom row: blue, grey.
    for (const std::uint8_t byte : {0, 0, 255, 255,   0, 255, 0, 128,
                                    255, 0, 0, 255,   64, 64, 64, 0}) {
        bytes.push_back(byte);
    }

    hdclaude::TextureImage image;
    CHECK(HdClaudeIsDds(bytes.data(), bytes.size()));
    CHECK(DecodeDds(bytes, &image));
    CHECK(image.Valid());
    CHECK_EQ(image.width, 2u);
    CHECK_EQ(image.height, 2u);
    // Row 0 is the bottom of the image: blue then grey.
    CHECK_EQ(Texel8(image, 0, 0)[2], 255);
    CHECK_EQ(Texel8(image, 0, 0)[0], 0);
    CHECK_EQ(Texel8(image, 1, 0)[0], 64);
    CHECK_EQ(Texel8(image, 1, 0)[3], 0);
    // Row 1 is the top: red then half-transparent green.
    CHECK_EQ(Texel8(image, 0, 1)[0], 255);
    CHECK_EQ(Texel8(image, 0, 1)[1], 0);
    CHECK_EQ(Texel8(image, 1, 1)[1], 255);
    CHECK_EQ(Texel8(image, 1, 1)[3], 128);
    // Legacy eight-bit colour carries no encoding of its own and reads as
    // sRGB, as the same pixels from a PNG would; a material can overrule it.
    CHECK(image.format == hdclaude::TexelFormat::Rgba8Srgb);
    CHECK(DecodeDds(bytes, &image, HdClaudeTextureColorSpace::Raw));
    CHECK(image.format == hdclaude::TexelFormat::Rgba8Unorm);
}

/// One channel is grey, and an alpha mask without the flag that says alpha is
/// present is a leftover and ignored.
void TestDdsReadsLuminanceAsGrey()
{
    std::vector<std::uint8_t> bytes =
        LegacyDds(1, 1, kDdsLuminanceFlag, 0, 8, {0xff, 0, 0, 0xff});
    bytes.push_back(200);

    hdclaude::TextureImage image;
    CHECK(DecodeDds(bytes, &image));
    CHECK_EQ(Texel8(image, 0, 0)[0], 200);
    CHECK_EQ(Texel8(image, 0, 0)[1], 200);
    CHECK_EQ(Texel8(image, 0, 0)[2], 200);
    CHECK_EQ(Texel8(image, 0, 0)[3], 255);
    CHECK(image.format == hdclaude::TexelFormat::Rgba8Unorm);
}

/// Under Auto a DX10 header's UNORM is not taken as "linear": tools write
/// colour maps as BC7_UNORM by default, so eight-bit colour is sRGB whether the
/// suffix is _SRGB or not, exactly as for a PNG, and the material decides.
void TestDdsEightBitColourIsSrgbUnlessDeclared()
{
    for (const std::uint32_t format : {28u, 29u, 87u}) {   // RGBA8, _SRGB, BGRA8
        std::vector<std::uint8_t> bytes = Dx10Dds(1, 1, format);
        for (const std::uint8_t byte : {10, 20, 30, 40}) {
            bytes.push_back(byte);
        }
        hdclaude::TextureImage image;
        CHECK(DecodeDds(bytes, &image));
        CHECK_EQ(Texel8(image, 0, 0)[0], format == 87 ? 30 : 10);
        CHECK_EQ(Texel8(image, 0, 0)[3], 40);
        CHECK(image.format == hdclaude::TexelFormat::Rgba8Srgb);
        CHECK(DecodeDds(bytes, &image, HdClaudeTextureColorSpace::Raw));
        CHECK(image.format == hdclaude::TexelFormat::Rgba8Unorm);
    }
}

/// BC1 blocks in a size that is not a multiple of four: the file holds whole
/// blocks, the image only the pixels inside its edge, and the top block row
/// becomes the top of the image.
void TestDdsDecodesBc1Blocks()
{
    // Six by six: two blocks across, two down. Top blocks red, bottom blue.
    std::vector<std::uint8_t> bytes =
        LegacyDds(6, 6, kDdsFourCCFlag, DdsFourCC("DXT1"));
    AppendFlatBc1(bytes, 0xf800);
    AppendFlatBc1(bytes, 0xf800);
    AppendFlatBc1(bytes, 0x001f);
    AppendFlatBc1(bytes, 0x001f);

    hdclaude::TextureImage image;
    CHECK(DecodeDds(bytes, &image));
    CHECK(image.Valid());
    CHECK_EQ(image.width, 6u);
    CHECK_EQ(image.height, 6u);
    // The bottom block row spans file rows 4-5, which are image rows 0-1.
    for (std::uint32_t y = 0; y < 6; ++y) {
        const bool top = y >= 2;
        for (std::uint32_t x = 0; x < 6; ++x) {
            const std::uint8_t* texel = Texel8(image, x, y);
            CHECK_EQ(texel[0], top ? 255 : 0);
            CHECK_EQ(texel[2], top ? 0 : 255);
            CHECK_EQ(texel[3], 255);
        }
    }
    CHECK(image.format == hdclaude::TexelFormat::Rgba8Srgb);
}

/// BC4 is one channel of data: grey, and linear even under Auto.
void TestDdsRefusesAnImageItsBytesWrapRoundTo()
{
    // 2^31 squared texels of sixteen bytes is 2^66, which is zero in 64 bits:
    // any file is long enough for that.
    for (const std::uint32_t format : {2u, 28u, 98u}) {   // RGBA32F, RGBA8, BC7
        for (const std::uint32_t edge : {0x80000000u, 0xfffffffcu}) {
            const std::vector<std::uint8_t> bytes = Dx10Dds(edge, edge, format);
            hdclaude::TextureImage image;
            std::string error;
            CHECK(!DecodeDds(bytes, &image, HdClaudeTextureColorSpace::Auto, &error));
            CHECK(error.find("shorter") != std::string::npos);
        }
    }
}

void TestDdsDecodesBc4AsLinearGrey()
{
    std::vector<std::uint8_t> bytes =
        LegacyDds(4, 4, kDdsFourCCFlag, DdsFourCC("ATI1"));
    bytes.push_back(200);   // red0
    bytes.push_back(0);     // red1
    for (int i = 0; i < 6; ++i) {
        bytes.push_back(0); // every index selects red0
    }

    hdclaude::TextureImage image;
    CHECK(DecodeDds(bytes, &image));
    CHECK_EQ(Texel8(image, 3, 3)[0], 200);
    CHECK_EQ(Texel8(image, 3, 3)[1], 200);
    CHECK_EQ(Texel8(image, 3, 3)[2], 200);
    CHECK(image.format == hdclaude::TexelFormat::Rgba8Unorm);
}

HdClaudeDdsBlocks ReadDdsBlocks(
    const std::vector<std::uint8_t>& bytes, hdclaude::TextureImage* image,
    HdClaudeTextureColorSpace colorSpace = HdClaudeTextureColorSpace::Auto,
    std::uint32_t maxEdge = 0)
{
    std::string ignored;
    return HdClaudeReadDdsBlocks(bytes.data(), bytes.size(), colorSpace, maxEdge,
                                 image, &ignored);
}

/// A block-compressed file is kept as its blocks: exactly the file's bytes,
/// top row first and saying so, in the encoding decoding would have given it.
/// Anything else, or an encoding no block format holds, is decoded instead.
void TestDdsBlocksAreKeptAsAuthored()
{
    using hdclaude::TexelFormat;

    // BC7 (DXGI 98), 8x4: two blocks, each with distinct bytes so the order is
    // checked as well as the content.
    std::vector<std::uint8_t> bc7 = Dx10Dds(8, 4, 98);
    const std::size_t header = bc7.size();
    for (int i = 0; i < 32; ++i) {
        bc7.push_back(static_cast<std::uint8_t>(i * 7 + 1));
    }
    hdclaude::TextureImage image;
    CHECK(ReadDdsBlocks(bc7, &image) == HdClaudeDdsBlocks::Kept);
    CHECK(image.format == TexelFormat::Bc7Srgb);   // eight-bit colour, Auto
    CHECK(image.topDown);
    CHECK_EQ(image.width, 8u);
    CHECK_EQ(image.height, 4u);
    CHECK(image.Valid());
    CHECK(std::equal(image.texels.begin(), image.texels.end(),
                     bc7.begin() + static_cast<std::ptrdiff_t>(header)));
    image = {};
    CHECK(ReadDdsBlocks(bc7, &image, HdClaudeTextureColorSpace::Raw) ==
          HdClaudeDdsBlocks::Kept);
    CHECK(image.format == TexelFormat::Bc7Unorm);

    // BC1 from a legacy FourCC, eight bytes a block.
    std::vector<std::uint8_t> bc1 = LegacyDds(4, 4, kDdsFourCCFlag, DdsFourCC("DXT1"));
    AppendFlatBc1(bc1, 0xf800);
    image = {};
    CHECK(ReadDdsBlocks(bc1, &image) == HdClaudeDdsBlocks::Kept);
    CHECK(image.format == TexelFormat::Bc1Srgb);
    CHECK_EQ(image.texels.size(), 8u);

    // BC6H is float: colour space does not apply, as it does not decoded.
    std::vector<std::uint8_t> bc6 = Dx10Dds(4, 4, 95);
    bc6.resize(bc6.size() + 16, 0);
    image = {};
    CHECK(ReadDdsBlocks(bc6, &image, HdClaudeTextureColorSpace::Srgb) ==
          HdClaudeDdsBlocks::Kept);
    CHECK(image.format == TexelFormat::Bc6hUfloat);

    // BC4 is data by default; asked for as sRGB it has no block form.
    std::vector<std::uint8_t> bc4 = LegacyDds(4, 4, kDdsFourCCFlag, DdsFourCC("ATI1"));
    bc4.resize(bc4.size() + 8, 0);
    image = {};
    CHECK(ReadDdsBlocks(bc4, &image) == HdClaudeDdsBlocks::Kept);
    CHECK(image.format == TexelFormat::Bc4Unorm);
    image = {};
    CHECK(ReadDdsBlocks(bc4, &image, HdClaudeTextureColorSpace::Srgb) ==
          HdClaudeDdsBlocks::Decode);

    // Not blocks at all.
    std::vector<std::uint8_t> half = Dx10Dds(1, 1, 10);
    half.resize(half.size() + 8, 0);
    image = {};
    CHECK(ReadDdsBlocks(half, &image) == HdClaudeDdsBlocks::Decode);

    // A short file is an error, not a decode.
    std::vector<std::uint8_t> shortFile = Dx10Dds(8, 8, 98);
    shortFile.resize(shortFile.size() + 16, 0);
    image = {};
    CHECK(ReadDdsBlocks(shortFile, &image) == HdClaudeDdsBlocks::Failed);
}

/// A signed BC5 block of one normal: X and Y as signed bytes, every index 0.
void AppendFlatBc5Signed(std::vector<std::uint8_t>& bytes, std::int8_t x,
                         std::int8_t y)
{
    for (const std::int8_t value : {x, y}) {
        bytes.push_back(static_cast<std::uint8_t>(value));
        bytes.push_back(static_cast<std::uint8_t>(value));
        for (int i = 0; i < 6; ++i) {
            bytes.push_back(0);
        }
    }
}

/// BC5S is a normal map's X and Y. Kept, its blocks are flagged so the image
/// function reconstructs Z; decoded, the reconstruction is done here, into the
/// 0-to-1 encoding a normal map has. Either way it is data, whatever the
/// material declared, and both the legacy FourCC and DXGI 84 name it.
void TestDdsSignedBc5IsANormalMap()
{
    using hdclaude::TexelFormat;
    std::vector<std::uint8_t> legacy =
        LegacyDds(4, 4, kDdsFourCCFlag, DdsFourCC("BC5S"));
    AppendFlatBc5Signed(legacy, 76, 0);   // x = 0.598, y = 0, so z = 0.801
    std::vector<std::uint8_t> dx10 = Dx10Dds(4, 4, 84);
    AppendFlatBc5Signed(dx10, 76, 0);

    for (const auto* bytes : {&legacy, &dx10}) {
        hdclaude::TextureImage kept;
        CHECK(ReadDdsBlocks(*bytes, &kept, HdClaudeTextureColorSpace::Srgb) ==
              HdClaudeDdsBlocks::Kept);
        CHECK(kept.format == TexelFormat::Bc5Snorm);
        CHECK(kept.signedNormal);
        CHECK(kept.topDown);
        CHECK_EQ(kept.texels.size(), 16u);

        hdclaude::TextureImage decoded;
        CHECK(DecodeDds(*bytes, &decoded, HdClaudeTextureColorSpace::Srgb));
        CHECK(decoded.format == TexelFormat::Rgba8Unorm);
        CHECK(!decoded.signedNormal);
        const std::uint8_t* texel = Texel8(decoded, 1, 2);
        CHECK_NEAR(texel[0], 204, 1);   // (0.598 + 1) / 2
        CHECK_NEAR(texel[1], 128, 1);   // (0 + 1) / 2
        CHECK_NEAR(texel[2], 229, 1);   // (0.801 + 1) / 2
        CHECK_EQ(texel[3], 255);
    }
}

/// Under a cap, the file's own mip level the halving would reach, found past
/// the levels above it; without that level, the file is decoded and halved.
void TestDdsBlocksTakeTheirOwnMipUnderACap()
{
    // 8x8 BC4 with three levels: 8x8 (4 blocks), 4x4 (1), 2x2 (1).
    std::vector<std::uint8_t> bytes = LegacyDds(8, 8, kDdsFourCCFlag, DdsFourCC("ATI1"));
    PutU32(bytes, 8, 0x1007 | 0x20000);   // and MIPMAPCOUNT
    PutU32(bytes, 4 + 24, 3);
    for (int level = 0; level < 3; ++level) {
        const int blocks = level == 0 ? 4 : 1;
        for (int b = 0; b < blocks; ++b) {
            for (int i = 0; i < 8; ++i) {
                bytes.push_back(static_cast<std::uint8_t>(level * 50 + b));
            }
        }
    }
    hdclaude::TextureImage image;
    CHECK(ReadDdsBlocks(bytes, &image, HdClaudeTextureColorSpace::Auto, 4) ==
          HdClaudeDdsBlocks::Kept);
    CHECK_EQ(image.width, 4u);
    CHECK_EQ(image.height, 4u);
    CHECK_EQ(image.texels.size(), 8u);
    CHECK_EQ(image.texels[0], 50);   // level 1, not level 0's first block

    image = {};
    CHECK(ReadDdsBlocks(bytes, &image, HdClaudeTextureColorSpace::Auto, 2) ==
          HdClaudeDdsBlocks::Kept);
    CHECK_EQ(image.width, 2u);
    CHECK_EQ(image.texels[0], 100);

    // One level below what the file holds.
    image = {};
    CHECK(ReadDdsBlocks(bytes, &image, HdClaudeTextureColorSpace::Auto, 1) ==
          HdClaudeDdsBlocks::Decode);
}

/// Float formats keep what is above one: half RGBA from a DX10 header, and a
/// one-channel float from a legacy D3DFMT code.
void TestDdsKeepsFloatRange()
{
    std::vector<std::uint8_t> half = Dx10Dds(1, 1, 10);   // R16G16B16A16_FLOAT
    for (const float value : {4.0f, 0.5f, 0.0f, 1.0f}) {
        AppendU16(half, GfHalf(value).bits());
    }
    hdclaude::TextureImage image;
    CHECK(DecodeDds(half, &image, HdClaudeTextureColorSpace::Srgb));
    CHECK(image.format == hdclaude::TexelFormat::Rgba16Sfloat);
    CHECK_NEAR(TexelHalf(image, 0, 0, 0), 4.0, 1e-3);
    CHECK_NEAR(TexelHalf(image, 0, 0, 1), 0.5, 1e-3);

    std::vector<std::uint8_t> single = LegacyDds(1, 1, kDdsFourCCFlag, 114);
    const float value = 12.5f;
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    single.resize(single.size() + 4);
    PutU32(single, single.size() - 4, bits);
    CHECK(DecodeDds(single, &image));
    CHECK(image.format == hdclaude::TexelFormat::Rgba16Sfloat);
    CHECK_NEAR(TexelHalf(image, 0, 0, 0), 12.5, 1e-2);
    CHECK_NEAR(TexelHalf(image, 0, 0, 2), 12.5, 1e-2);
    CHECK_NEAR(TexelHalf(image, 0, 0, 3), 1.0, 1e-3);

    // Above 65504, which a half turns to infinity: kept, as 32-bit floats.
    const float sun = 124161.0f;
    std::memcpy(&bits, &sun, sizeof(bits));
    PutU32(single, single.size() - 4, bits);
    image = {};
    CHECK(DecodeDds(single, &image));
    CHECK(image.format == hdclaude::TexelFormat::Rgba32Sfloat);
    CHECK_EQ(image.texels.size(), 16u);
    float stored[4] = {};
    std::memcpy(stored, image.texels.data(), sizeof(stored));
    CHECK_EQ(stored[0], sun);
    CHECK_EQ(stored[2], sun);
    CHECK_EQ(stored[3], 1.0f);
}

/// What is refused is refused with a reason, never decoded as something else.
void TestDdsRefusesWhatItCannotRead()
{
    const auto refused = [](const std::vector<std::uint8_t>& bytes,
                            const char* expect) {
        hdclaude::TextureImage image;
        std::string error;
        const bool ok = DecodeDds(bytes, &image, HdClaudeTextureColorSpace::Auto,
                                  &error);
        hdclaude_test::Report(!ok && error.find(expect) != std::string::npos,
                              "refused with a reason", __FILE__, __LINE__,
                              std::string("expected '") + expect + "', got '" +
                                  error + "'");
    };

    std::vector<std::uint8_t> cube =
        LegacyDds(4, 4, kDdsFourCCFlag, DdsFourCC("DXT1"));
    PutU32(cube, 4 + 108, 0x200 | 0xfc00);   // CUBEMAP and all six faces
    cube.resize(cube.size() + 8 * 6, 0);
    refused(cube, "cube");

    refused(Dx10Dds(4, 4, 71, 0x4), "cube");
    refused(Dx10Dds(4, 4, 71, 0, 3), "array");
    refused(LegacyDds(4, 4, kDdsFourCCFlag, DdsFourCC("DXT2")), "premultiplied");
    // Signed BC4 has no settled meaning; signed BC5 is a normal map and is read.
    refused(Dx10Dds(4, 4, 81), "signed");
    refused(LegacyDds(4, 4, kDdsFourCCFlag, DdsFourCC("BC4S")), "signed");

    // A header promising more than the file holds.
    std::vector<std::uint8_t> truncated =
        LegacyDds(8, 8, kDdsFourCCFlag, DdsFourCC("DXT1"));
    AppendFlatBc1(truncated, 0xffff);
    refused(truncated, "shorter");

    const std::vector<std::uint8_t> notDds(200, 0);
    CHECK(!HdClaudeIsDds(notDds.data(), notDds.size()));
    refused(notDds, "not a DDS");
}


// ---------------------------------------------------------------------------
// Block compression: hdClaude's encoders, read back by bcdec
// ---------------------------------------------------------------------------
//
// Decoded by an independent decoder, so a block the encoder packs in the wrong
// bit order, or with the wrong mode, reads back as something else -- not as a
// number the encoder agrees with itself about. Error bounds are the formats'
// own: BC4 has eight levels across a block's range, BC7 mode 6 and BC6H mode 11
// sixteen.

/// A deterministic spread of values: a gradient with a ripple, so blocks are
/// neither constant nor noise.
std::uint8_t Pattern8(std::uint32_t x, std::uint32_t y, int channel)
{
    const double v = 0.5 + 0.35 * std::sin(0.21 * x + 0.13 * y + channel * 1.7) +
                     0.1 * std::cos(0.05 * (x + 2 * y));
    return static_cast<std::uint8_t>(std::clamp(v, 0.0, 1.0) * 255.0 + 0.5);
}

void TestBc4ReadsBackWithinItsLevels()
{
    // A constant block, a mask edge, and a gradient.
    std::uint8_t constant[16];
    std::uint8_t mask[16];
    std::uint8_t ramp[16];
    for (int i = 0; i < 16; ++i) {
        constant[i] = 137;
        mask[i] = i < 6 ? 0 : (i < 10 ? 128 : 255);
        ramp[i] = static_cast<std::uint8_t>(40 + i * 11);
    }
    for (const std::uint8_t* values : {constant, mask, ramp}) {
        std::uint8_t block[8];
        hdclaude::EncodeBc4Block(values, block);
        std::uint8_t decoded[16];
        bcdec_bc4(block, decoded, 4);
        int worst = 0;
        for (int i = 0; i < 16; ++i) {
            worst = std::max(worst, std::abs(int(decoded[i]) - int(values[i])));
        }
        // Eight levels over the ramp's 165: half a step is under 12.
        CHECK(worst <= (values == ramp ? 12 : 0));
    }
}

void TestBc5ReadsBackBothChannels()
{
    std::uint8_t values[32];
    for (int i = 0; i < 16; ++i) {
        values[i * 2] = Pattern8(i % 4, i / 4, 0);
        values[i * 2 + 1] = static_cast<std::uint8_t>(255 - i * 9);
    }
    std::uint8_t block[16];
    hdclaude::EncodeBc5Block(values, block);
    std::uint8_t decoded[32];
    bcdec_bc5(block, decoded, 8);
    int worst = 0;
    for (int i = 0; i < 32; ++i) {
        worst = std::max(worst, std::abs(int(decoded[i]) - int(values[i])));
    }
    CHECK(worst <= 10);
}

void TestBc7ReadsBackAndKeepsAlpha()
{
    // A 64-square smooth RGBA image, opaque, then with a varying alpha.
    constexpr std::uint32_t kEdge = 64;
    for (const bool opaque : {true, false}) {
        std::vector<std::uint8_t> texels(kEdge * kEdge * 4);
        for (std::uint32_t y = 0; y < kEdge; ++y) {
            for (std::uint32_t x = 0; x < kEdge; ++x) {
                for (int c = 0; c < 4; ++c) {
                    texels[(y * kEdge + x) * 4 + c] =
                        c == 3 && opaque ? 255 : Pattern8(x, y, c);
                }
            }
        }
        const std::vector<std::uint8_t> blocks = hdclaude::EncodeBlocks(
            hdclaude::BlockEncoding::Bc7, texels.data(), kEdge, kEdge);
        CHECK_EQ(blocks.size(), std::size_t(kEdge * kEdge));
        double squared = 0.0;
        int alphaOff = 0;
        for (std::uint32_t by = 0; by < kEdge / 4; ++by) {
            for (std::uint32_t bx = 0; bx < kEdge / 4; ++bx) {
                std::uint8_t decoded[64];
                bcdec_bc7(blocks.data() + (by * (kEdge / 4) + bx) * 16, decoded, 16);
                for (int row = 0; row < 4; ++row) {
                    for (int column = 0; column < 4; ++column) {
                        const std::size_t at =
                            ((by * 4 + row) * kEdge + bx * 4 + column) * 4;
                        for (int c = 0; c < 4; ++c) {
                            const double d = double(decoded[(row * 4 + column) * 4 + c]) -
                                             double(texels[at + c]);
                            squared += d * d;
                        }
                        if (opaque && decoded[(row * 4 + column) * 4 + 3] != 255) {
                            ++alphaOff;
                        }
                    }
                }
            }
        }
        const double rmse = std::sqrt(squared / double(kEdge * kEdge * 4));
        const double psnr = 20.0 * std::log10(255.0 / std::max(rmse, 1e-9));
        std::printf("  BC7, %s image of four unrelated channels: PSNR %.1f dB\n",
                    opaque ? "opaque" : "translucent", psnr);
        // The hard case for a one-region encoder: every channel its own
        // sinusoid, so no block lies on a line. 38 dB is what modes 5 and 6
        // reach on it; a block holding two unrelated colours needs the
        // partitioned modes, which are not written.
        CHECK(psnr > 38.0);
        // Opaque stays exactly opaque.
        CHECK_EQ(alphaOff, 0);
    }
}

/// The cases a texture is made of: a tinted gradient, which lies on one line
/// through colour space, and the same gradient carrying an alpha mask that has
/// nothing to do with it -- which mode 5's separate alpha line exists for.
void TestBc7ReadsBackGradientsAndMasks()
{
    constexpr std::uint32_t kEdge = 32;
    for (const bool masked : {false, true}) {
        std::vector<std::uint8_t> texels(kEdge * kEdge * 4);
        for (std::uint32_t y = 0; y < kEdge; ++y) {
            for (std::uint32_t x = 0; x < kEdge; ++x) {
                const double s = (x + 0.5 * y) / (1.5 * kEdge);
                std::uint8_t* texel = &texels[(y * kEdge + x) * 4];
                texel[0] = static_cast<std::uint8_t>(30 + 200 * s);
                texel[1] = static_cast<std::uint8_t>(60 + 150 * s);
                texel[2] = static_cast<std::uint8_t>(20 + 90 * s);
                texel[3] = masked ? (((x / 3 + y / 2) % 2) ? 255 : 0) : 255;
            }
        }
        const std::vector<std::uint8_t> blocks = hdclaude::EncodeBlocks(
            hdclaude::BlockEncoding::Bc7, texels.data(), kEdge, kEdge);
        double squared = 0.0;
        int worstAlpha = 0;
        for (std::uint32_t by = 0; by < kEdge / 4; ++by) {
            for (std::uint32_t bx = 0; bx < kEdge / 4; ++bx) {
                std::uint8_t decoded[64];
                bcdec_bc7(blocks.data() + (by * (kEdge / 4) + bx) * 16, decoded, 16);
                for (int i = 0; i < 16; ++i) {
                    const std::size_t at =
                        ((by * 4 + i / 4) * kEdge + bx * 4 + i % 4) * 4;
                    for (int c = 0; c < 3; ++c) {
                        const double d = double(decoded[i * 4 + c]) - texels[at + c];
                        squared += d * d;
                    }
                    worstAlpha = std::max(
                        worstAlpha, std::abs(int(decoded[i * 4 + 3]) - int(texels[at + 3])));
                }
            }
        }
        const double rmse = std::sqrt(squared / double(kEdge * kEdge * 3));
        const double psnr = 20.0 * std::log10(255.0 / std::max(rmse, 1e-9));
        std::printf("  BC7, tinted gradient%s: colour PSNR %.1f dB, worst alpha %d\n",
                    masked ? " under an unrelated mask" : "", psnr, worstAlpha);
        CHECK(psnr > (masked ? 40.0 : 45.0));
        // A mask of 0 and 255 is two of mode 5's alpha levels, so it is exact.
        CHECK_EQ(worstAlpha, 0);
    }
}

void TestBc6hReadsBackHdrValues()
{
    // A constant, and a ramp over a decade: the error is relative, as the
    // format's precision is.
    for (const bool constant : {true, false}) {
        std::uint16_t rgb[48];
        float source[48];
        for (int i = 0; i < 16; ++i) {
            for (int c = 0; c < 3; ++c) {
                const float value =
                    constant ? 1.0f
                             : 0.1f * std::pow(10.0f, float(i) / 15.0f) * (1.0f + 0.1f * c);
                source[i * 3 + c] = value;
                rgb[i * 3 + c] = GfHalf(value).bits();
            }
        }
        std::uint8_t block[16];
        hdclaude::EncodeBc6hBlock(rgb, block);
        std::uint16_t decoded[48];
        bcdec_bc6h_half(block, decoded, 12, 0);
        double worst = 0.0;
        for (int i = 0; i < 48; ++i) {
            GfHalf half;
            half.setBits(decoded[i]);
            const double relative =
                std::abs(double(float(half)) - source[i]) / double(source[i]);
            worst = std::max(worst, relative);
        }
        std::printf("  BC6H mode 11, %s: worst relative error %.4f\n",
                    constant ? "constant 1.0" : "0.1..1.2 ramp", worst);
        // A constant reads back to the half's own precision. Sixteen levels
        // spaced in the half's log-like encoding hold a decade within a
        // tenth; four decades in one block -- far past anything a texture
        // holds in 4x4 texels -- would come back a third out, which is what
        // one region and no partitions cost.
        CHECK(worst < (constant ? 2e-3 : 0.1));
    }
}

/// Signed BC6H for an image that goes below zero -- a displacement, or the
/// filtering ringing of an IOR map -- in the same error bound, and a block of
/// exact zeros decoding to zero.
void TestBc6hSignedReadsBackNegativeValues()
{
    std::uint16_t rgb[48];
    float source[48];
    for (int i = 0; i < 16; ++i) {
        for (int c = 0; c < 3; ++c) {
            const float value =
                -0.1f * std::pow(10.0f, float(i) / 15.0f) * (1.0f + 0.1f * c);
            source[i * 3 + c] = value;
            rgb[i * 3 + c] = GfHalf(value).bits();
        }
    }
    std::uint8_t block[16];
    hdclaude::EncodeBc6hBlock(rgb, block, true);
    std::uint16_t decoded[48];
    bcdec_bc6h_half(block, decoded, 12, 1);
    double worst = 0.0;
    int signs = 0;
    for (int i = 0; i < 48; ++i) {
        GfHalf half;
        half.setBits(decoded[i]);
        const double value = double(float(half));
        worst = std::max(worst, std::abs(value - source[i]) / std::abs(double(source[i])));
        signs += (value < 0.0) == (source[i] < 0.0f) ? 0 : 1;
    }
    std::printf("  BC6H mode 11 signed, -0.1..-1.2: worst relative error %.4f\n", worst);
    // A decade below zero, within the bound the unsigned form keeps above it
    // -- with one bit less magnitude to spend. Values of both signs in one
    // block share one line through the half's log-like encoding, so a block
    // straddling zero widely is the signed form's weak case, and not asserted.
    CHECK(worst < 0.1);
    CHECK_EQ(signs, 0);

    std::uint16_t zeros[48] = {};
    hdclaude::EncodeBc6hBlock(zeros, block, true);
    bcdec_bc6h_half(block, decoded, 12, 1);
    int nonZero = 0;
    for (const std::uint16_t value : decoded) {
        nonZero += (value & 0x7FFF) != 0 ? 1 : 0;
    }
    CHECK_EQ(nonZero, 0);
}

void TestBlocksCoverAnEdgeThatIsNotAMultipleOfFour()
{
    // Six by five: two blocks across, two down, the last of each half used.
    constexpr std::uint32_t kWidth = 6, kHeight = 5;
    std::vector<std::uint8_t> texels(kWidth * kHeight);
    for (std::uint32_t i = 0; i < kWidth * kHeight; ++i) {
        texels[i] = static_cast<std::uint8_t>(i * 8);
    }
    const std::vector<std::uint8_t> blocks = hdclaude::EncodeBlocks(
        hdclaude::BlockEncoding::Bc4, texels.data(), kWidth, kHeight);
    CHECK_EQ(blocks.size(), std::size_t(2 * 2 * 8));
    int worst = 0;
    for (std::uint32_t by = 0; by < 2; ++by) {
        for (std::uint32_t bx = 0; bx < 2; ++bx) {
            std::uint8_t decoded[16];
            bcdec_bc4(blocks.data() + (by * 2 + bx) * 8, decoded, 4);
            for (std::uint32_t row = 0; row < 4; ++row) {
                for (std::uint32_t column = 0; column < 4; ++column) {
                    const std::uint32_t x = bx * 4 + column, y = by * 4 + row;
                    if (x < kWidth && y < kHeight) {
                        worst = std::max(worst, std::abs(int(decoded[row * 4 + column]) -
                                                         int(texels[y * kWidth + x])));
                    }
                }
            }
        }
    }
    CHECK(worst <= 12);
}

}  // namespace

int main()
{
    TestColorWritesFloat32();
    TestColorWritesFloat16();
    TestColorUNorm8EncodesColourNotAlpha();
    TestColorRefusesAFormatItCannotFill();
    TestClearFillsFloat16();
    TestClearOfAFormatItCannotFillHoldsNoFrame();
    TestReallocationDiscardsTheFrame();
    TestInstancerForgetsRemovedPrimvars();
    TestInstancerKeepsWhatIsStillAuthored();
    TestInstancerReadsEveryPrecision();
    TestDdsReadsMaskedPixelsBottomUp();
    TestDdsReadsLuminanceAsGrey();
    TestDdsEightBitColourIsSrgbUnlessDeclared();
    TestDdsDecodesBc1Blocks();
    TestDdsRefusesAnImageItsBytesWrapRoundTo();
    TestDdsDecodesBc4AsLinearGrey();
    TestDdsKeepsFloatRange();
    TestDdsBlocksAreKeptAsAuthored();
    TestDdsBlocksTakeTheirOwnMipUnderACap();
    TestDdsSignedBc5IsANormalMap();
    TestDdsRefusesWhatItCannotRead();
    TestBc4ReadsBackWithinItsLevels();
    TestBc5ReadsBackBothChannels();
    TestBc7ReadsBackAndKeepsAlpha();
    TestBc7ReadsBackGradientsAndMasks();
    TestBc6hReadsBackHdrValues();
    TestBlocksCoverAnEdgeThatIsNotAMultipleOfFour();
    TestBc6hSignedReadsBackNegativeValues();
    return hdclaude_test::Summarize("hydra");
}
