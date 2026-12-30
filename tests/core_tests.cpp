#include "test_support.h"

#include "hdclaude/core/color_space.h"
#include "hdclaude/core/hash.h"
#include "hdclaude/core/shader_cache.h"
#include "hdclaude/core/curve_sweep.h"
#include "hdclaude/core/primvar.h"
#include "hdclaude/core/gaussian_splats.h"
#include "hdclaude/core/environment.h"
#include "hdclaude/core/display.h"
#include "hdclaude/core/downsample.h"
#include "hdclaude/core/image_metrics.h"
#include "hdclaude/core/photometry.h"
#include "hdclaude/core/quad_tessellation.h"
#include "hdclaude/core/ray_visibility.h"
#include "hdclaude/core/shared_vector.h"
#include "hdclaude/core/sphere_mesh.h"
#include "hdclaude/core/spectrum.h"
#include "hdclaude/core/tessellation.h"
#include "hdclaude/gpu/frame_limits.h"

#include <chrono>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <vector>

using namespace hdclaude;

namespace {

// ---------------------------------------------------------------------------
// Hashing
// ---------------------------------------------------------------------------

void TestSha256KnownVectors()
{
    // FIPS 180-4 examples. A hand-written SHA-256 that is subtly wrong would
    // still produce stable-looking cache keys, so it is checked against
    // published vectors rather than against itself.
    CHECK_EQ(ToHex(Sha256("")),
             std::string("e3b0c44298fc1c149afbf4c8996fb924"
                         "27ae41e4649b934ca495991b7852b855"));
    CHECK_EQ(ToHex(Sha256("abc")),
             std::string("ba7816bf8f01cfea414140de5dae2223"
                         "b00361a396177a9cb410ff61f20015ad"));
    CHECK_EQ(ToHex(Sha256("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")),
             std::string("248d6a61d20638b8e5c026930c3e6039"
                         "a33ce45964ff2167f6ecedd419db06c1"));

    // A message spanning several blocks, exercising the incremental path.
    const std::string million(1000, 'a');
    Sha256Builder builder;
    for (int i = 0; i < 1000; ++i) {
        builder.Update(million);
    }
    CHECK_EQ(ToHex(builder.Finish()),
             std::string("cdc76e5c9914fb9281a1c7e284d73e67"
                         "f1809a48a497200e046d39ccc7112cd0"));
}

void TestSha256FieldsAreUnambiguous()
{
    // Length-prefixed fields must distinguish different splits of the same
    // concatenation. Without this, two different cache keys collide and the
    // wrong SPIR-V is served -- silently.
    Sha256Builder a;
    a.Field("ab").Field("c");
    Sha256Builder b;
    b.Field("a").Field("bc");
    CHECK(ToHex(a.Finish()) != ToHex(b.Finish()));
}

// ---------------------------------------------------------------------------
// Shader cache
// ---------------------------------------------------------------------------

ShaderCacheKey MakeKey()
{
    ShaderCacheKey key;
    key.source = "void main() {}";
    key.entryPoint = "main";
    key.stage = "compute";
    key.generatorTarget = "genglsl_pt";
    key.generatorVersion = "1.39.3";
    key.compilerVersion = "glslang-1.4.357.0";
    key.spirvVersion = 0x00010600u;
    key.vulkanVersion = 0x00403000u;
    key.abiVersion = 1;
    key.optimize = false;
    return key;
}

std::vector<std::uint32_t> MakeSpirv()
{
    // Magic number plus a plausible header. Find() validates the magic.
    return {0x07230203u, 0x00010600u, 0x00000000u, 0x00000010u, 0x00000000u};
}

void TestShaderCacheRoundTrip()
{
    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() / "hdclaude-cache-test";
    std::error_code error;
    std::filesystem::remove_all(directory, error);

    ShaderCache cache(directory);
    const ShaderCacheKey key = MakeKey();

    CHECK(!cache.Find(key).has_value());
    CHECK_EQ(cache.MissCount(), std::uint64_t(1));

    CHECK(cache.Store(key, MakeSpirv()));

    const auto found = cache.Find(key);
    CHECK(found.has_value());
    if (found) {
        CHECK(*found == MakeSpirv());
    }
    CHECK_EQ(cache.HitCount(), std::uint64_t(1));

    std::filesystem::remove_all(directory, error);
}

void TestShaderCacheMissesOnDamagedEntries()
{
    // A damaged entry is a miss and then a recompile, never a failure -- and
    // never an allocation sized by whatever the damage left in the header.
    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() / "hdclaude-cache-damage-test";
    std::error_code error;
    std::filesystem::remove_all(directory, error);

    ShaderCache cache(directory);
    const ShaderCacheKey key = MakeKey();
    CHECK(cache.Store(key, MakeSpirv()));
    // The one entry the directory holds.
    std::filesystem::path path;
    for (const auto& file :
         std::filesystem::recursive_directory_iterator(directory)) {
        if (file.is_regular_file() && file.path().extension() == ".spv") {
            path = file.path();
        }
    }
    CHECK(!path.empty());

    std::vector<char> entry;
    {
        std::ifstream in(path, std::ios::binary);
        entry.assign(std::istreambuf_iterator<char>(in),
                     std::istreambuf_iterator<char>());
    }
    // magic[8], formatVersion, wordCount.
    constexpr std::size_t kWordCountOffset = 12;
    CHECK(entry.size() > kWordCountOffset + sizeof(std::uint32_t));

    const auto write = [&](const std::vector<char>& bytes) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    };

    // The largest count a header can hold, over a payload of one word. Read
    // as it stands, that is a 16 GB vector before the read can fail.
    std::vector<char> huge(entry.begin(),
                           entry.begin() + kWordCountOffset + 8);
    const std::uint32_t largest = 0xFFFFFFFFu;
    std::memcpy(huge.data() + kWordCountOffset, &largest, sizeof(largest));
    write(huge);
    bool threw = false;
    try {
        CHECK(!cache.Find(key).has_value());
    } catch (...) {
        threw = true;
    }
    CHECK(!threw);

    // Truncated by one word, and lengthened by one: neither is an entry.
    write(std::vector<char>(entry.begin(), entry.end() - 4));
    CHECK(!cache.Find(key).has_value());
    std::vector<char> longer = entry;
    longer.insert(longer.end(), 4, '\0');
    write(longer);
    CHECK(!cache.Find(key).has_value());
    CHECK_EQ(cache.HitCount(), std::uint64_t(0));

    // And a store over the damage recovers it.
    CHECK(cache.Store(key, MakeSpirv()));
    const auto found = cache.Find(key);
    CHECK(found.has_value() && *found == MakeSpirv());

    std::filesystem::remove_all(directory, error);
}

void TestShaderCacheMissesOnEveryKeyComponent()
{
    // The exit gate in docs/roadmap.md phase 1: the cache must miss on a change
    // to *every* component of its key. A component that does not participate is
    // how a stale shader survives a toolchain or ABI change.
    const ShaderCacheKey base = MakeKey();
    const std::string baseDigest = base.Digest();

    auto differs = [&](ShaderCacheKey modified) {
        return modified.Digest() != baseDigest;
    };

    {   auto k = base; k.source += " ";                 CHECK(differs(k)); }
    {   auto k = base; k.entryPoint = "other";          CHECK(differs(k)); }
    {   auto k = base; k.stage = "vertex";              CHECK(differs(k)); }
    {   auto k = base; k.generatorTarget = "genglsl";   CHECK(differs(k)); }
    {   auto k = base; k.generatorVersion = "1.39.6";   CHECK(differs(k)); }
    {   auto k = base; k.compilerVersion = "other";     CHECK(differs(k)); }
    {   auto k = base; k.spirvVersion += 1;             CHECK(differs(k)); }
    {   auto k = base; k.vulkanVersion += 1;            CHECK(differs(k)); }
    {   auto k = base; k.abiVersion += 1;               CHECK(differs(k)); }
    {   auto k = base; k.optimize = !k.optimize;        CHECK(differs(k)); }
}

// ---------------------------------------------------------------------------
// Spectral
// ---------------------------------------------------------------------------

void TestWavelengthSamplingIsConsistent()
{
    // The single most important spectral invariant: the density must be the
    // derivative of the sampler's inverse CDF. If these disagree, every pixel
    // is biased, and no image inspection will reveal it.
    constexpr int kSamples = 512;
    for (int i = 1; i < kSamples; ++i) {
        const float u = static_cast<float>(i) / static_cast<float>(kSamples);
        const float h = 1.0e-4f;
        const float lambda = SampleVisibleWavelength(u);
        const float dLambdaDu =
            (SampleVisibleWavelength(u + h) - SampleVisibleWavelength(u - h)) /
            (2.0f * h);
        // p(lambda) = du/dlambda = 1 / (dlambda/du)
        const float numericPdf = 1.0f / dLambdaDu;
        CHECK_NEAR(VisibleWavelengthPdf(lambda), numericPdf, 2.0e-5);
    }
}

void TestWavelengthDensityIntegratesToOne()
{
    // Integrated well outside the visible range on purpose: the density must be
    // exactly zero where the sampler cannot land, so the tails of the analytic
    // form contribute nothing and the total is one.
    double total = 0.0;
    constexpr double kStep = 0.05;
    for (double lambda = 200.0; lambda <= 1000.0; lambda += kStep) {
        total += VisibleWavelengthPdf(static_cast<float>(lambda)) * kStep;
    }
    CHECK_NEAR(total, 1.0, 1.0e-3);
}

void TestWavelengthSupportMatchesVisibleRange()
{
    // The sampler's support and the range the hero packet wraps within must be
    // the same interval. If they differ, a rotated lane can land where the
    // density is zero and the estimator divides by zero.
    CHECK_NEAR(SampleVisibleWavelength(0.0f), kLambdaMin, 1.0e-3);
    CHECK_NEAR(SampleVisibleWavelength(1.0f), kLambdaMax, 1.0e-3);
    CHECK_EQ(VisibleWavelengthPdf(kLambdaMin - 0.5f), 0.0f);
    CHECK_EQ(VisibleWavelengthPdf(kLambdaMax + 0.5f), 0.0f);
}

void TestHeroPacketStratifies()
{
    for (int i = 1; i < 32; ++i) {
        const float u = static_cast<float>(i) / 32.0f;
        const WavelengthSample sample = SampleHeroWavelengths(u);
        for (int lane = 0; lane < kSpectralLanes; ++lane) {
            const float lambda = sample.lambda[static_cast<std::size_t>(lane)];
            CHECK(lambda >= kLambdaMin - 1.0f);
            CHECK(lambda <= kLambdaMax + 1.0f);
            CHECK(sample.pdf[static_cast<std::size_t>(lane)] > 0.0f);
        }
        // Lanes must be distinct, or the packet carries redundant information
        // and the estimator's variance reduction does not happen.
        for (int a = 0; a < kSpectralLanes; ++a) {
            for (int b = a + 1; b < kSpectralLanes; ++b) {
                CHECK(std::fabs(sample.lambda[static_cast<std::size_t>(a)] -
                                sample.lambda[static_cast<std::size_t>(b)]) > 1.0f);
            }
        }
    }
}

void TestColorSpaceRoundTrip()
{
    const Vec3 colors[] = {{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f},
                           {0.0f, 0.0f, 1.0f}, {1.0f, 1.0f, 1.0f},
                           {0.18f, 0.42f, 0.73f}};
    for (const Vec3& rgb : colors) {
        const Vec3 back = XyzToLinearSrgb(LinearSrgbToXyz(rgb));
        CHECK_NEAR(back.x, rgb.x, 1.0e-4);
        CHECK_NEAR(back.y, rgb.y, 1.0e-4);
        CHECK_NEAR(back.z, rgb.z, 1.0e-4);
    }
}

void TestSrgbTransferRoundTrip()
{
    for (int i = 0; i <= 100; ++i) {
        const float encoded = static_cast<float>(i) / 100.0f;
        CHECK_NEAR(LinearToSrgb(SrgbToLinear(encoded)), encoded, 1.0e-5);
    }
}

void TestWhiteSpectrumIsNeutral()
{
    // A flat unit spectrum integrated against the colour matching functions
    // must produce an achromatic result under illuminant E. This catches an
    // error in the CMF fit or in the normalisation that a round trip through
    // the colour matrices alone would not.
    Vec3 xyz{};
    for (float lambda = kLambdaMin; lambda <= kLambdaMax; lambda += 1.0f) {
        xyz += CieXyzBar(lambda);
    }
    const float scale = 1.0f / CieYIntegral();
    xyz = xyz * scale;

    CHECK_NEAR(xyz.y, 1.0, 1.0e-5);
    // Illuminant E's chromaticity is x = y = 1/3, so X and Z both equal Y.
    CHECK_NEAR(xyz.x, 1.0, 0.02);
    CHECK_NEAR(xyz.z, 1.0, 0.02);
}

/// The phase 1 exit gate: upsampling followed by CIE integration returns the
/// colour it started from.
///
/// This is the claim the whole spectral pipeline rests on. Every RGB an asset
/// authors becomes a spectrum, is transported as one, and is integrated back
/// through the colour matching functions; if that round trip does not return
/// the original, then a renderer that transports spectrally renders every
/// material a slightly different colour than an RGB renderer would, for no
/// reason a user could act on.
///
/// Measured in CIEDE2000 because "within a thousandth" only means something in
/// a space where a unit is perceptual. The set spans the primaries and
/// secondaries -- which sit on the gamut boundary and are where a bounded
/// model has the least freedom -- a grey ramp, and a spread of muted
/// reflectances of the kind a real asset is painted in.
void TestReflectanceUpsamplingRoundTrips()
{
    struct Sample {
        const char* name;
        Vec3 rgb;
    };
    const Sample samples[] = {
        {"red", {1.0f, 0.0f, 0.0f}},
        {"green", {0.0f, 1.0f, 0.0f}},
        {"blue", {0.0f, 0.0f, 1.0f}},
        {"cyan", {0.0f, 1.0f, 1.0f}},
        {"magenta", {1.0f, 0.0f, 1.0f}},
        {"yellow", {1.0f, 1.0f, 0.0f}},
        {"white", {1.0f, 1.0f, 1.0f}},
        {"grey 0.5", {0.5f, 0.5f, 0.5f}},
        {"grey 0.18", {0.18f, 0.18f, 0.18f}},
        {"skin", {0.55f, 0.38f, 0.31f}},
        {"foliage", {0.16f, 0.29f, 0.12f}},
        {"sky", {0.22f, 0.35f, 0.62f}},
        {"clay", {0.48f, 0.24f, 0.14f}},
        {"olive", {0.34f, 0.32f, 0.10f}},
        {"plum", {0.29f, 0.14f, 0.30f}},
        {"teal", {0.10f, 0.36f, 0.34f}},
    };

    double worst = 0.0;
    const char* worstName = "";
    for (const Sample& sample : samples) {
        const SpectrumFit fit = FitSpectrum(sample.rgb);
        const Vec3 back = IntegrateSpectrum(fit);

        const Vec3 before = XyzToLab(LinearSrgbToXyz(sample.rgb));
        const Vec3 after = XyzToLab(LinearSrgbToXyz(back));
        const double difference = DeltaE2000(before, after);
        if (difference > worst) {
            worst = difference;
            worstName = sample.name;
        }

        // A reflectance model that can create energy is not one: whatever the
        // fit converged to, the spectrum it describes must stay inside [0, 1]
        // at every wavelength, which the sigmoid guarantees structurally and
        // this checks has not been undone.
        for (float lambda = kLambdaMin; lambda <= kLambdaMax; lambda += 5.0f) {
            const float value = EvaluateSpectrum(fit, lambda);
            CHECK(value >= 0.0f && value <= 1.0f);
        }
    }

    std::printf("  reflectance round trip: worst dE2000 %.2e (%s)\n", worst,
                worstName);
    CHECK(worst < 1.0e-3);
}

/// The Munsell half of phase 1's round-trip gate.
///
/// The gate names "a set of Munsell reflectances", and the set above is chosen
/// by eye. The 24 ColorChecker patches are the standard Munsell-specified set:
/// each is defined by a Munsell notation (dark skin is 3 YR 3.7/3.2, cyan is
/// 5 B 5/8, the neutrals run N 9.5/ to N 2/), and X-Rite publishes the sRGB
/// values of those notations under D65, which is the colour space this fit
/// works in. The values are the manufacturer's 8-bit sRGB, decoded through the
/// sRGB transfer function, and they include the most saturated reflectances in
/// the chart -- orange, yellow and cyan sit near the edge of sRGB -- which is
/// where a bounded spectral model is tested hardest.
void TestMunsellColorCheckerRoundTrips()
{
    struct Patch {
        const char* name;
        const char* munsell;
        int r, g, b;
    };
    const Patch patches[] = {
        {"dark skin", "3 YR 3.7/3.2", 0x73, 0x52, 0x44},
        {"light skin", "2.2 YR 6.47/4.1", 0xc2, 0x96, 0x82},
        {"blue sky", "4.3 PB 4.95/5.5", 0x62, 0x7a, 0x9d},
        {"foliage", "6.7 GY 4.2/4.1", 0x57, 0x6c, 0x43},
        {"blue flower", "9.7 PB 5.47/6.7", 0x85, 0x80, 0xb1},
        {"bluish green", "2.5 BG 7/6", 0x67, 0xbd, 0xaa},
        {"orange", "5 YR 6/11", 0xd6, 0x7e, 0x2c},
        {"purplish blue", "7.5 PB 4/10.7", 0x50, 0x5b, 0xa6},
        {"moderate red", "2.5 R 5/10", 0xc1, 0x5a, 0x63},
        {"purple", "5 P 3/7", 0x5e, 0x3c, 0x6c},
        {"yellow green", "5 GY 7.1/9.1", 0x9d, 0xbc, 0x40},
        {"orange yellow", "10 YR 7/10.5", 0xe0, 0xa3, 0x2e},
        {"blue", "7.5 PB 2.9/12.7", 0x38, 0x3d, 0x96},
        {"green", "0.25 G 5.4/9.6", 0x46, 0x94, 0x49},
        {"red", "5 R 4/12", 0xaf, 0x36, 0x3c},
        {"yellow", "5 Y 8/11.1", 0xe7, 0xc7, 0x1f},
        {"magenta", "2.5 RP 5/12", 0xbb, 0x56, 0x95},
        {"cyan", "5 B 5/8", 0x08, 0x85, 0xa1},
        {"white", "N 9.5/", 0xf3, 0xf3, 0xf3},
        {"neutral 8", "N 8/", 0xc8, 0xc8, 0xc8},
        {"neutral 6.5", "N 6.5/", 0xa0, 0xa0, 0xa0},
        {"neutral 5", "N 5/", 0x7a, 0x7a, 0x7a},
        {"neutral 3.5", "N 3.5/", 0x55, 0x55, 0x55},
        {"black", "N 2/", 0x34, 0x34, 0x34},
    };

    double worst = 0.0;
    const Patch* worstPatch = &patches[0];
    for (const Patch& patch : patches) {
        const Vec3 rgb{SrgbToLinear(float(patch.r) / 255.0f),
                       SrgbToLinear(float(patch.g) / 255.0f),
                       SrgbToLinear(float(patch.b) / 255.0f)};
        const SpectrumFit fit = FitSpectrum(rgb);
        const Vec3 back = IntegrateSpectrum(fit);

        const double difference =
            DeltaE2000(XyzToLab(LinearSrgbToXyz(rgb)),
                       XyzToLab(LinearSrgbToXyz(back)));
        if (difference > worst) {
            worst = difference;
            worstPatch = &patch;
        }

        for (float lambda = kLambdaMin; lambda <= kLambdaMax; lambda += 5.0f) {
            const float value = EvaluateSpectrum(fit, lambda);
            CHECK(value >= 0.0f && value <= 1.0f);
        }
    }

    std::printf("  Munsell ColorChecker round trip: worst dE2000 %.2e (%s, %s)\n",
                worst, worstPatch->name, worstPatch->munsell);
    CHECK(worst < 1.0e-3);
}

/// Emission is unbounded and must stay exact in both chromaticity and
/// magnitude.
///
/// A light of RGB (5, 5, 5) integrates to five times white; nothing in [0, 1]
/// says that, which is why emission carries its magnitude beside a bounded
/// spectrum rather than being fitted as one.
void TestEmissionUpsamplingPreservesColourAndMagnitude()
{
    const Vec3 colours[] = {{5.0f, 5.0f, 5.0f},
                            {1.0f, 0.6f, 0.2f},
                            {12.0f, 3.0f, 0.5f},
                            {0.0f, 0.0f, 0.0f}};

    for (const Vec3& colour : colours) {
        const SpectrumFit emission = FitSpectrum(colour);

        for (float lambda = kLambdaMin; lambda <= kLambdaMax; lambda += 5.0f) {
            CHECK(EvaluateSpectrum(emission, lambda) >= 0.0f);
        }

        const Vec3 back = IntegrateSpectrum(emission);
        CHECK_NEAR(back.x, colour.x, 1.0e-3 + 1.0e-3 * colour.x);
        CHECK_NEAR(back.y, colour.y, 1.0e-3 + 1.0e-3 * colour.y);
        CHECK_NEAR(back.z, colour.z, 1.0e-3 + 1.0e-3 * colour.z);
    }
}

/// The metric itself, against the published CIEDE2000 test data.
///
/// A round trip judged by a wrong difference formula is a round trip that
/// passes for the wrong reason, so the formula is checked against Sharma,
/// Wu and Dalal's worked pairs -- including the ones chosen to exercise the
/// hue-rotation term that a naive implementation drops.
void TestDeltaE2000MatchesPublishedPairs()
{
    struct Pair {
        Vec3 a;
        Vec3 b;
        double expected;
    };
    const Pair pairs[] = {
        {{50.0000f, 2.6772f, -79.7751f}, {50.0000f, 0.0000f, -82.7485f}, 2.0425},
        {{50.0000f, 3.1571f, -77.2803f}, {50.0000f, 0.0000f, -82.7485f}, 2.8615},
        {{50.0000f, 2.8361f, -74.0200f}, {50.0000f, 0.0000f, -82.7485f}, 3.4412},
        {{50.0000f, -1.3802f, -84.2814f}, {50.0000f, 0.0000f, -82.7485f}, 1.0000},
        {{50.0000f, 0.0000f, 0.0000f}, {50.0000f, -1.0000f, 2.0000f}, 2.3669},
        {{50.0000f, -1.0000f, 2.0000f}, {50.0000f, 0.0000f, 0.0000f}, 2.3669},
        {{50.0000f, 2.5000f, 0.0000f}, {50.0000f, 0.0000f, -2.5000f}, 4.3065},
        {{60.2574f, -34.0099f, 36.2677f}, {60.4626f, -34.1751f, 39.4387f}, 1.2644},
        {{22.7233f, 20.0904f, -46.6940f}, {23.0331f, 14.9730f, -42.5619f}, 2.0373},
        {{2.0776f, 0.0795f, -1.1350f}, {0.9033f, -0.0636f, -0.5514f}, 0.9082},
    };

    for (const Pair& pair : pairs) {
        CHECK_NEAR(DeltaE2000(pair.a, pair.b), pair.expected, 1.0e-3);
    }
}

/// The tabulated fit must agree with the fit it stands in for.
///
/// A shading point's colour is not known until it is shaded, so the GPU reads
/// coefficients from a table rather than fitting. A table that disagrees with
/// the fitter is a renderer whose materials are a slightly different colour
/// than its own unit tests say they are -- and nothing downstream would show
/// it, because both answers are smooth, bounded and plausible.
///
/// Bilinear interpolation between two fits is not itself a fit, so the bar here
/// is a tenth of a dE2000 rather than the fitter's own 1e-3: still forty times
/// under a just-noticeable difference, and it is the interpolation being
/// measured, not the model.
void TestChromaTableMatchesTheFit()
{
    const ChromaTable table = BuildChromaTable();
    CHECK(table.Valid());
    if (!table.Valid()) {
        return;
    }

    const Vec3 samples[] = {
        {1.0f, 0.0f, 0.0f},   {0.0f, 1.0f, 0.0f},   {0.0f, 0.0f, 1.0f},
        {1.0f, 1.0f, 1.0f},   {0.5f, 0.5f, 0.5f},   {0.55f, 0.38f, 0.31f},
        {0.16f, 0.29f, 0.12f}, {0.22f, 0.35f, 0.62f}, {0.48f, 0.24f, 0.14f},
        {0.9f, 0.87f, 0.4f},  {0.05f, 0.42f, 0.37f}, {0.73f, 0.19f, 0.66f},
    };

    double worst = 0.0;
    for (const Vec3& rgb : samples) {
        SpectrumFit tabulated;
        tabulated.chroma = LookUpChroma(table, rgb);
        tabulated.scale = std::max({rgb.x, rgb.y, rgb.z});

        const Vec3 back = IntegrateSpectrum(tabulated);
        const double difference =
            DeltaE2000(XyzToLab(LinearSrgbToXyz(rgb)),
                       XyzToLab(LinearSrgbToXyz(back)));
        worst = std::max(worst, difference);
    }

    std::printf("  chroma table: worst dE2000 %.2e\n", worst);
    CHECK(worst < 0.1);
}

/// The working colour spaces are the ones MaterialX and OCIO mean.
///
/// `lin_rec709` must be exactly what hdClaude rendered in before there was a
/// choice -- its matrices *are* `LinearSrgbToXyz` and `XyzToLinearSrgb`, and
/// its conversion from Rec.709 is the identity, not a product that rounds near
/// it. `acescg` must convert to Rec.709 as MaterialX's own colour library does
/// (cmlib's `NG_acescg_to_lin_rec709_color3`, the Bradford-adapted matrix
/// OCIO's ACES configs use); the bar is 2e-3 because the pipeline's D65 is
/// the one its Rec.709 matrices sum to rather than CIE's rounded xy. And a
/// neutral must stay neutral: (1, 1, 1) in ACEScg is the pipeline's white.
void TestWorkingColorSpaces()
{
    const WorkingColorSpace& rec709 = LinearRec709WorkingSpace();
    CHECK(rec709.fromLinearRec709.IsIdentity());
    CHECK(rec709.toLinearRec709.IsIdentity());
    for (const Vec3& rgb : {Vec3{1.0f, 0.0f, 0.0f}, Vec3{0.2f, 0.7f, 0.1f}}) {
        const Vec3 a = rec709.toXyz * rgb;
        const Vec3 b = LinearSrgbToXyz(rgb);
        CHECK(a.x == b.x && a.y == b.y && a.z == b.z);
    }
    CHECK(FindWorkingColorSpace("lin_rec709") == &rec709);
    CHECK(FindWorkingColorSpace("lin_rec709_scene") == &rec709);
    CHECK(FindWorkingColorSpace("Linear Rec.709") == nullptr);

    const WorkingColorSpace* acescg = FindWorkingColorSpace("acescg");
    CHECK(acescg != nullptr);
    CHECK(FindWorkingColorSpace("lin_ap1") == acescg);
    CHECK(FindWorkingColorSpace("lin_ap1_scene") == acescg);
    if (!acescg) {
        return;
    }
    // MaterialX cmlib's matrix, rows.
    const float materialx[9] = {1.705050992658f,  -0.621792120657f, -0.083258872001f,
                                -0.130256417507f, 1.140804736575f,  -0.010548319068f,
                                -0.024003356805f, -0.128968976065f, 1.15297233287f};
    float worst = 0.0f;
    for (int i = 0; i < 9; ++i) {
        worst = std::max(worst, std::fabs(acescg->toLinearRec709.m[static_cast<std::size_t>(i)] -
                                          materialx[i]));
    }
    std::printf("  acescg to lin_rec709: worst element off MaterialX's by %.2e\n", worst);
    CHECK(worst < 2.0e-3f);

    const Vec3 white = acescg->toXyz * Vec3{1.0f, 1.0f, 1.0f};
    const Vec3 pipeline = D65WhitePoint();
    CHECK(std::fabs(white.x - pipeline.x) < 1.0e-5f);
    CHECK(std::fabs(white.y - pipeline.y) < 1.0e-5f);
    CHECK(std::fabs(white.z - pipeline.z) < 1.0e-5f);
    const Vec3 round = acescg->toLinearRec709 * (acescg->fromLinearRec709 *
                                                 Vec3{0.3f, 0.6f, 0.2f});
    CHECK(std::fabs(round.x - 0.3f) < 1.0e-5f && std::fabs(round.y - 0.6f) < 1.0e-5f &&
          std::fabs(round.z - 0.2f) < 1.0e-5f);
    // ACEScg's luminance weights are the Y row of its matrix.
    CHECK(std::fabs(acescg->luminance.x + acescg->luminance.y + acescg->luminance.z -
                    1.0f) < 1.0e-4f);
}

/// A wide working space upsamples what Rec.709 would have clipped.
///
/// A colour authored in ACEScg outside Rec.709 reaches the spectral boundary
/// with a negative Rec.709 component. Through the Rec.709 table it is clamped
/// first and comes back as a different, duller colour; through the ACEScg
/// table, which is what the renderer uses for exactly these colours
/// (hdclaude_upsample), it must come back far closer. The colours are ones a
/// reflector can produce: outside Rec.709, inside what a reflectance bounded
/// by one reaches.
///
/// What the ACEScg table is *not* for is colours inside Rec.709. A
/// chromaticity table pins the largest channel to one, and many of a wide
/// space's full-brightness chromaticities have no reflectance to fit, so the
/// cells near them are compromised; the renderer keeps those colours on the
/// Rec.709 table, which is what `TestChromaTableMatchesTheFit` covers. The
/// table's cells must still all be finite.
void TestWideWorkingSpaceKeepsSaturatedColour()
{
    const WorkingColorSpace* acescg = FindWorkingColorSpace("acescg");
    CHECK(acescg != nullptr);
    if (!acescg) {
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    const ChromaTable wide = BuildChromaTable(*acescg);
    std::printf("  acescg table built in %.0f ms\n",
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - start)
                    .count());
    const ChromaTable narrow = BuildChromaTable();
    CHECK(wide.Valid());
    if (!wide.Valid()) {
        return;
    }
    bool finite = true;
    for (float coefficient : wide.coefficients) {
        finite = finite && std::isfinite(coefficient);
    }
    CHECK(finite);

    // The XYZ a tabulated reflectance integrates to, from a colour in the
    // table's space. IntegrateSpectrum answers in Rec.709, which is linear, so
    // converting its answer loses nothing.
    const auto roundTrip = [](const ChromaTable& table, const Vec3& rgb) {
        SpectrumFit fit;
        fit.chroma = LookUpChroma(table, rgb);
        fit.scale = std::max({rgb.x, rgb.y, rgb.z, 0.0f});
        return LinearSrgbToXyz(IntegrateSpectrum(fit));
    };
    for (const Vec3& colour : {Vec3{0.12f, 0.45f, 0.10f}, Vec3{0.10f, 0.30f, 0.35f}}) {
        const Vec3 xyz = acescg->toXyz * colour;
        const Vec3 asRec709 = acescg->toLinearRec709 * colour;
        CHECK(std::min({asRec709.x, asRec709.y, asRec709.z}) < 0.0f);
        const double viaWide = DeltaE2000(XyzToLab(xyz), XyzToLab(roundTrip(wide, colour)));
        const double viaNarrow =
            DeltaE2000(XyzToLab(xyz), XyzToLab(roundTrip(narrow, asRec709)));
        std::printf("  ACEScg (%.2f, %.2f, %.2f): dE2000 %.2f through acescg, %.2f "
                    "clipped to lin_rec709\n",
                    colour.x, colour.y, colour.z, viaWide, viaNarrow);
        CHECK(viaWide < 1.5);
        CHECK(viaNarrow > 2.5 * viaWide);
    }
}

/// The packet must estimate a spectral integral without bias.
///
/// This is the estimator the film runs, written out: draw a packet, divide each
/// lane by its density, average. Integrating the CIE ybar this way has to
/// return its own integral, which is the normalisation constant the sensor is
/// built on.
///
/// It exists because the alternative -- dividing each lane by the base
/// density evaluated at that lane's own wavelength -- is wrong and produces an
/// image that converges perfectly well to the wrong spectrum. A rotated lane is
/// not an independent draw, and no amount of rendering would show which of the
/// two divisors was used.
void TestHeroPacketIntegratesUnbiased()
{
    constexpr int kSamples = 20000;
    double total = 0.0;
    for (int i = 0; i < kSamples; ++i) {
        // Stratified over the unit interval, offset off the ends where the
        // inverse CDF is at its steepest.
        const float u = (static_cast<float>(i) + 0.5f) /
                        static_cast<float>(kSamples);
        const WavelengthSample packet = SampleHeroWavelengths(u);

        double estimate = 0.0;
        for (int lane = 0; lane < kSpectralLanes; ++lane) {
            const auto index = static_cast<std::size_t>(lane);
            estimate += static_cast<double>(CieXyzBar(packet.lambda[index]).y) /
                        static_cast<double>(packet.pdf[index]);
        }
        total += estimate / static_cast<double>(kSpectralLanes);
    }
    const double estimated = total / static_cast<double>(kSamples);
    const double reference = static_cast<double>(CieYIntegral());

    std::printf("  hero packet integrates ybar to %.5f (reference %.5f)\n",
                estimated, reference);
    CHECK_NEAR(estimated, reference, reference * 2.0e-3);
}

/// The spectral blackbody has to land on the Planckian locus.
///
/// `enableColorTemperature` is the single most visible difference between a
/// spectral renderer and an RGB one, and it is only a difference if the
/// spectrum is right. Integrating Planck's law through the colour matching
/// functions and comparing the chromaticity against the published locus checks
/// the two together: a wrong constant in Planck and a wrong colour matching
/// integration would each move the answer, and neither is likely to move it
/// back onto the locus at five temperatures at once.
void TestBlackbodyLandsOnThePlanckianLocus()
{
    struct Point {
        float kelvin;
        float x;
        float y;
    };
    const Point locus[] = {
        {2000.0f, 0.5267f, 0.4133f},
        {3000.0f, 0.4369f, 0.4041f},
        {4000.0f, 0.3805f, 0.3768f},
        {6500.0f, 0.3135f, 0.3237f},
        {10000.0f, 0.2807f, 0.2884f},
    };

    for (const Point& point : locus) {
        const Vec3 chromaticity = XyzToChromaticity(BlackbodyXyz(point.kelvin));
        std::printf("  %.0f K -> x %.4f y %.4f (published %.4f %.4f)\n",
                    point.kelvin, chromaticity.x, chromaticity.y, point.x,
                    point.y);
        // Five thousandths, which is a few times the Wyman fit's own error and
        // a great deal less than the distance between these five points.
        CHECK_NEAR(chromaticity.x, point.x, 5.0e-3);
        CHECK_NEAR(chromaticity.y, point.y, 5.0e-3);
    }
}

/// A colour temperature tints; it must not brighten.
///
/// The scale equates the blackbody's luminous integral with D65's, so enabling
/// the control changes a light's hue and leaves its luminance where the author
/// put it. Matching *peaks* instead would make a warm light a dim one, because
/// a 2700 K blackbody peaks well outside the visible range.
void TestBlackbodyScaleKeepsLuminanceConstant()
{
    const float temperatures[] = {2000.0f, 2700.0f, 4000.0f, 6504.0f, 12000.0f};

    double reference = 0.0;
    for (float lambda = kLambdaMin; lambda <= kLambdaMax; lambda += 5.0f) {
        reference += static_cast<double>(IlluminantD65(lambda)) *
                     static_cast<double>(CieXyzBar(lambda).y);
    }

    for (const float kelvin : temperatures) {
        const float scale = BlackbodyLuminousScale(kelvin);
        double luminous = 0.0;
        for (float lambda = kLambdaMin; lambda <= kLambdaMax; lambda += 5.0f) {
            luminous += static_cast<double>(NormalizedBlackbody(lambda, kelvin)) *
                        static_cast<double>(scale) *
                        static_cast<double>(CieXyzBar(lambda).y);
        }
        CHECK_NEAR(luminous / reference, 1.0, 1.0e-4);
    }
}

/// A tabulated spectrum is what its samples say and nothing more: linear
/// between them, exact at them, and zero outside them -- including a hair
/// outside, where an off-by-one in the search would extrapolate the end value.
void TestTabulatedSpectrumIsPiecewiseLinear()
{
    const TabulatedSpectrum spectrum{{400.0f, 500.0f, 600.0f, 700.0f},
                                     {0.0f, 8.0f, 15.6f, 18.4f}};
    CHECK_NEAR(EvaluateTabulated(spectrum, 400.0f), 0.0, 1e-6);
    CHECK_NEAR(EvaluateTabulated(spectrum, 500.0f), 8.0, 1e-6);
    CHECK_NEAR(EvaluateTabulated(spectrum, 700.0f), 18.4, 1e-6);
    CHECK_NEAR(EvaluateTabulated(spectrum, 450.0f), 4.0, 1e-5);
    CHECK_NEAR(EvaluateTabulated(spectrum, 625.0f), 15.6 + 0.25 * 2.8, 1e-5);
    CHECK_NEAR(EvaluateTabulated(spectrum, 399.99f), 0.0, 0.0);
    CHECK_NEAR(EvaluateTabulated(spectrum, 700.01f), 0.0, 0.0);
    CHECK_NEAR(EvaluateTabulated(spectrum, 360.0f), 0.0, 0.0);
    CHECK_NEAR(EvaluateTabulated(spectrum, 830.0f), 0.0, 0.0);
    // A malformed table evaluates to nothing rather than reading past an end.
    CHECK_NEAR(EvaluateTabulated(TabulatedSpectrum{{500.0f}, {1.0f}}, 500.0f), 0.0, 0.0);
    CHECK_NEAR(EvaluateTabulated(TabulatedSpectrum{{400.0f, 500.0f}, {1.0f}}, 450.0f),
               0.0, 0.0);
}

/// Every way a table can be unusable is named, and a usable one passes. A
/// reflectance above one is refused only when the table is a reflectance: an
/// emission of 18.4 is a perfectly good emission.
void TestTabulatedSpectrumValidation()
{
    const TabulatedSpectrum good{{400.0f, 500.0f}, {0.2f, 0.8f}};
    CHECK(ValidateTabulatedSpectrum(good, true).empty());
    CHECK(ValidateTabulatedSpectrum(good, false).empty());

    CHECK(!ValidateTabulatedSpectrum({{400.0f, 500.0f}, {0.2f}}, false).empty());
    CHECK(!ValidateTabulatedSpectrum({{400.0f}, {0.2f}}, false).empty());
    CHECK(!ValidateTabulatedSpectrum({{500.0f, 400.0f}, {0.2f, 0.3f}}, false).empty());
    CHECK(!ValidateTabulatedSpectrum({{400.0f, 400.0f}, {0.2f, 0.3f}}, false).empty());
    CHECK(!ValidateTabulatedSpectrum({{400.0f, 500.0f}, {-0.1f, 0.3f}}, false).empty());
    CHECK(!ValidateTabulatedSpectrum({{400.0f, 500.0f}, {0.2f, 1.5f}}, true).empty());
    CHECK(ValidateTabulatedSpectrum({{400.0f, 500.0f}, {0.2f, 1.5f}}, false).empty());
    CHECK(!ValidateTabulatedSpectrum(
        {{400.0f, 500.0f}, {0.2f, std::numeric_limits<float>::quiet_NaN()}}, false)
               .empty());
}

/// The colour a tabulated reflectance stands for under D65 is the colour an
/// upsampled one would be fitted to, by the same integral.
///
/// Two identities pin it. A flat reflectance across the whole range is a grey
/// of that value exactly, which says the white adaptation is applied. And an
/// upsampled spectrum, written out as a table at 1 nm and projected, comes back
/// as the colour it was fitted to -- the table route and the sigmoid route are
/// one integral, not two that happen to agree.
void TestTabulatedReflectanceProjectsUnderD65()
{
    const TabulatedSpectrum flat{{kLambdaMin, kLambdaMax}, {0.5f, 0.5f}};
    const Vec3 grey = TabulatedReflectanceToLinearSrgb(flat);
    CHECK_NEAR(grey.x, 0.5, 1e-4);
    CHECK_NEAR(grey.y, 0.5, 1e-4);
    CHECK_NEAR(grey.z, 0.5, 1e-4);

    const Vec3 colours[] = {{0.6f, 0.2f, 0.1f}, {0.1f, 0.45f, 0.15f}, {0.2f, 0.3f, 0.7f}};
    for (const Vec3& colour : colours) {
        const SpectrumFit fit = FitSpectrum(colour);
        TabulatedSpectrum table;
        for (float lambda = kLambdaMin; lambda <= kLambdaMax; lambda += 1.0f) {
            table.wavelengths.push_back(lambda);
            table.values.push_back(EvaluateSpectrum(fit, lambda));
        }
        const Vec3 projected = TabulatedReflectanceToLinearSrgb(table);
        const Vec3 integrated = IntegrateSpectrum(fit);
        CHECK_NEAR(projected.x, integrated.x, 1e-4);
        CHECK_NEAR(projected.y, integrated.y, 1e-4);
        CHECK_NEAR(projected.z, integrated.z, 1e-4);
    }
}

/// A tabulated emission is scaled to D65's luminous power, so its units --
/// which a published measurement often does not state -- cancel: the same
/// shape at ten times the magnitude gets a tenth of the scale. A spectrum with
/// no luminous power gets none rather than a division by zero.
void TestTabulatedLuminousScaleMatchesD65()
{
    const TabulatedSpectrum light{{400.0f, 500.0f, 600.0f, 700.0f},
                                  {0.0f, 8.0f, 15.6f, 18.4f}};
    double reference = 0.0;
    double luminous = 0.0;
    const float scale = TabulatedLuminousScale(light);
    for (float lambda = kLambdaMin; lambda <= kLambdaMax; lambda += 5.0f) {
        const double ybar = static_cast<double>(CieXyzBar(lambda).y);
        reference += static_cast<double>(IlluminantD65(lambda)) * ybar;
        luminous += static_cast<double>(EvaluateTabulated(light, lambda)) * scale * ybar;
    }
    CHECK_NEAR(luminous / reference, 1.0, 1e-5);

    TabulatedSpectrum brighter = light;
    for (float& value : brighter.values) value *= 10.0f;
    CHECK_NEAR(TabulatedLuminousScale(brighter) * 10.0, scale, scale * 1e-5);

    CHECK_NEAR(TabulatedLuminousScale({{900.0f, 950.0f}, {1.0f, 1.0f}}), 0.0, 0.0);
}

/// The CIE daylight method reproduces the CIE's own D65 table at 6504 K: to
/// 0.04% at every 5 nm sample from 380 to 780, measured, so 0.1% is the bound,
/// and to 5e-5 in chromaticity through the film's colour matching functions.
/// Outside 4000-25000 K the method is undefined and returns nothing.
void TestIlluminantDReproducesD65()
{
    for (float lambda = kIlluminantFirst; lambda <= kIlluminantLast; lambda += 5.0f) {
        CHECK_NEAR(IlluminantD(lambda, 6504.0f) / IlluminantD65(lambda), 1.0, 1e-3);
    }
    const auto chromaticity = [](auto&& spectrum) {
        Vec3 xyz;
        for (float lambda = kIlluminantFirst; lambda <= kIlluminantLast; lambda += 5.0f) {
            xyz += CieXyzBar(lambda) * spectrum(lambda);
        }
        return XyzToChromaticity(xyz);
    };
    const Vec3 computed = chromaticity([](float l) { return IlluminantD(l, 6504.0f); });
    const Vec3 table = chromaticity([](float l) { return IlluminantD65(l); });
    CHECK_NEAR(computed.x, table.x, 5e-5);
    CHECK_NEAR(computed.y, table.y, 5e-5);

    CHECK(!IlluminantDDefined(3999.0f));
    CHECK(!IlluminantDDefined(25001.0f));
    CHECK(DaylightIlluminant(3000.0f).wavelengths.empty());
    const TabulatedSpectrum d50 = DaylightIlluminant(5003.0f);
    CHECK(d50.wavelengths.size() == 81u);
    CHECK_NEAR(d50.wavelengths.front(), 380.0, 0.0);
    CHECK_NEAR(d50.wavelengths.back(), 780.0, 0.0);

    const TabulatedSpectrum white = WhiteIlluminant();
    CHECK(white.wavelengths.size() == 81u);
    CHECK_NEAR(EvaluateTabulated(white, 560.0f), 100.0, 1e-4);
    CHECK(BlackbodyIlluminant(0.0f).wavelengths.empty());
    CHECK_NEAR(EvaluateTabulated(BlackbodyIlluminant(2700.0f), 600.0f),
               NormalizedBlackbody(600.0f, 2700.0f), 1e-6);
}

/// Resampling to 5 nm keeps what a table says and interpolates the rest by the
/// ASTM E308 / E2022 rule: cubic Lagrange inside, quadratic at the two ends.
/// A cubic is therefore reproduced exactly in interior intervals and a
/// quadratic everywhere, even from unevenly spaced samples; a table already at
/// 5 nm comes back unchanged; the authored bounds survive when they are not
/// multiples of 5; and a dip below zero is clamped and counted.
void TestResampleTo5nmFollowsAstmE308()
{
    const std::vector<float> uneven = {402.0f, 430.0f, 470.0f, 500.0f, 545.0f,
                                       580.0f, 640.0f, 698.0f};
    const auto cubic = [](float l) {
        const double t = (l - 550.0) / 100.0;
        return static_cast<float>(2.0 + 0.5 * t - 0.3 * t * t + 0.2 * t * t * t);
    };
    const auto quadratic = [](float l) {
        const double t = (l - 550.0) / 100.0;
        return static_cast<float>(2.0 + 0.5 * t - 0.3 * t * t);
    };
    TabulatedSpectrum c{uneven, {}};
    TabulatedSpectrum q{uneven, {}};
    for (float l : uneven) {
        c.values.push_back(cubic(l));
        q.values.push_back(quadratic(l));
    }
    const TabulatedSpectrum cr = ResampleTo5nm(c);
    const TabulatedSpectrum qr = ResampleTo5nm(q);
    CHECK_NEAR(cr.wavelengths.front(), 402.0, 0.0);
    CHECK_NEAR(cr.wavelengths[1], 405.0, 0.0);
    CHECK_NEAR(cr.wavelengths.back(), 698.0, 0.0);
    CHECK_NEAR(cr.wavelengths[cr.wavelengths.size() - 2], 695.0, 0.0);
    for (std::size_t i = 0; i < qr.wavelengths.size(); ++i) {
        CHECK_NEAR(qr.values[i], quadratic(qr.wavelengths[i]), 1e-5);
    }
    for (std::size_t i = 0; i < cr.wavelengths.size(); ++i) {
        const float l = cr.wavelengths[i];
        if (l >= uneven[1] && l <= uneven[uneven.size() - 2]) {
            CHECK_NEAR(cr.values[i], cubic(l), 1e-5);
        }
    }

    TabulatedSpectrum grid;
    for (float l = 400.0f; l <= 700.0f; l += 5.0f) {
        grid.wavelengths.push_back(l);
        grid.values.push_back(0.5f + 0.001f * (l - 400.0f));
    }
    const TabulatedSpectrum same = ResampleTo5nm(grid);
    CHECK(same.wavelengths == grid.wavelengths);
    CHECK(same.values == grid.values);

    const TabulatedSpectrum line = ResampleTo5nm({{400.0f, 500.0f}, {0.0f, 10.0f}});
    CHECK_NEAR(EvaluateTabulated(line, 450.0f), 5.0, 1e-5);

    // A step: zero, then a jump. The cubic through it rings below zero.
    int negatives = 0;
    const TabulatedSpectrum step = ResampleTo5nm(
        {{400.0f, 450.0f, 500.0f, 550.0f, 600.0f}, {0.0f, 0.0f, 0.0f, 1.0f, 1.0f}},
        &negatives);
    CHECK(negatives > 0);
    for (float value : step.values) {
        CHECK(value >= 0.0f);
    }
}

/// The shaping twin is UsdLuxShapingAPI as its documentation writes it:
/// unshaped is one everywhere; the cone is hard at softness 0 and, softer,
/// falls off as `1 - smoothstep` in the off-axis *angle* from
/// `cutoff * (1 - softness)` to the cutoff; the focus is the cosine to the
/// surface's normal, in absolute value, to the power.
void TestShapingAttenuationFollowsUsdLux()
{
    const double pi = 3.14159265358979323846;
    EmitterShaping none;
    CHECK_NEAR(ShapingAttenuation(none, -0.5f, 0.1f), 1.0, 0.0);

    EmitterShaping cone;
    cone.coneCosAngle = 0.5f;   // 60 degrees
    CHECK_NEAR(ShapingAttenuation(cone, 0.4f, 1.0f), 0.0, 0.0);
    CHECK_NEAR(ShapingAttenuation(cone, 0.6f, 1.0f), 1.0, 0.0);
    CHECK_NEAR(ShapingAttenuation(cone, 0.51f, 1.0f), 1.0, 0.0);

    cone.coneSoftness = 1.0f;   // smooth from the axis to 60 degrees
    const double cutoff = std::acos(0.5);
    const double t = std::acos(0.75) / cutoff;
    CHECK_NEAR(ShapingAttenuation(cone, 0.75f, 1.0f), 1.0 - t * t * (3.0 - 2.0 * t), 1e-6);
    cone.coneSoftness = 0.5f;   // flat to 30 degrees, then smooth to 60
    CHECK_NEAR(ShapingAttenuation(cone, static_cast<float>(std::cos(25.0 * pi / 180.0)), 1.0f),
               1.0, 1e-6);
    const double u = (45.0 - 30.0) / 30.0;
    CHECK_NEAR(ShapingAttenuation(cone, static_cast<float>(std::cos(45.0 * pi / 180.0)), 1.0f),
               1.0 - u * u * (3.0 - 2.0 * u), 1e-5);

    // A cone wider than a hemisphere lights directions behind the axis.
    EmitterShaping wide;
    wide.coneCosAngle = static_cast<float>(std::cos(120.0 * pi / 180.0));
    CHECK_NEAR(ShapingAttenuation(wide, -0.3f, 1.0f), 1.0, 0.0);

    EmitterShaping focus;
    focus.focus = 2.0f;
    CHECK_NEAR(ShapingAttenuation(focus, 0.9f, 0.5f), 0.25, 1e-6);
    CHECK_NEAR(ShapingAttenuation(focus, -0.9f, -0.5f), 0.25, 1e-6);
}

/// Power per unit luminance against closed forms: pi times the area unshaped;
/// for a shaped face the cosine-weighted integral of its cone and focus; and
/// for a sphere or cylinder, whose focus is about each point's normal, the
/// integral of that normal's cosine over the surface.
void TestEmittedPowerMatchesClosedForms()
{
    const double pi = 3.14159265358979323846;
    AreaEmitter rect;
    rect.uAxis[0] = 1.0;
    rect.vAxis[1] = 1.5;   // 2 x 3
    CHECK_NEAR(EmitterArea(rect), 6.0, 1e-12);
    CHECK_NEAR(EmittedPowerPerLuminance(rect), pi * 6.0, 1e-9);

    // A hard cone: the projected solid angle of the cap, pi sin^2.
    const double cf = static_cast<float>(std::cos(40.0 * pi / 180.0));
    rect.shaping.coneCosAngle = static_cast<float>(cf);
    CHECK_NEAR(EmittedPowerPerLuminance(rect) / (6.0 * pi * (1.0 - cf * cf)), 1.0, 1e-6);

    // Fully soft: 2 pi * integral of (1 - smoothstep(0, cutoff, theta)) cos sin,
    // by a midpoint sum in the angle, independent of the Simpson the
    // implementation uses.
    rect.shaping.coneSoftness = 1.0f;
    const double cutoff = std::acos(cf);
    double soft = 0.0;
    constexpr int kSteps = 200000;
    for (int i = 0; i < kSteps; ++i) {
        const double theta = (i + 0.5) * cutoff / kSteps;
        const double x = theta / cutoff;
        soft += (1.0 - x * x * (3.0 - 2.0 * x)) * std::cos(theta) * std::sin(theta);
    }
    soft *= 2.0 * pi * cutoff / kSteps;
    CHECK_NEAR(EmittedPowerPerLuminance(rect) / (6.0 * soft), 1.0, 1e-6);

    AreaEmitter focused = AreaEmitter{};
    focused.shaping.focus = 3.0f;
    CHECK_NEAR(EmittedPowerPerLuminance(focused) / (EmitterArea(focused) * 2.0 * pi / 5.0),
               1.0, 1e-6);

    // A sphere with focus f: r^2 * 2 pi / (f + 2) over every direction, 4 pi.
    AreaEmitter sphere;
    sphere.shape = EmitterShape::Sphere;
    sphere.radius = 0.25;
    CHECK_NEAR(EmittedPowerPerLuminance(sphere), pi * 4.0 * pi * 0.0625, 1e-9);
    sphere.shaping.focus = 2.0f;
    CHECK_NEAR(EmittedPowerPerLuminance(sphere) / (0.0625 * 2.0 * pi / 4.0 * 4.0 * pi), 1.0,
               1e-6);
    // And cut to the hemisphere about its axis by a 90-degree cone: half.
    sphere.shaping.coneCosAngle = 0.0f;
    CHECK_NEAR(EmittedPowerPerLuminance(sphere) / (0.0625 * 2.0 * pi / 4.0 * 2.0 * pi), 1.0,
               1e-6);

    // A cylinder along X emitting along -Z, cut to the half-space in front of
    // its axis by a 90-degree cone: by symmetry, half the unshaped power.
    AreaEmitter cylinder;
    cylinder.shape = EmitterShape::Cylinder;
    cylinder.radius = 0.1;
    cylinder.uAxis[0] = 0.75;
    const double full = EmittedPowerPerLuminance(cylinder);
    CHECK_NEAR(full, pi * 2.0 * pi * 0.1 * 1.5, 1e-9);
    cylinder.shaping.coneCosAngle = 0.0f;
    CHECK_NEAR(EmittedPowerPerLuminance(cylinder) / (0.5 * full), 1.0, 1e-4);
    // Focus 1 about each point's normal: r l (pi / 2) * 2 pi * (4 / 3).
    cylinder.shaping = EmitterShaping{};
    cylinder.shaping.focus = 1.0f;
    CHECK_NEAR(EmittedPowerPerLuminance(cylinder) /
                   (0.1 * 1.5 * (pi / 2.0) * 2.0 * pi * (4.0 / 3.0)),
               1.0, 1e-4);
}

/// Illuminance on the axis: closed forms where they exist, and the quadrature
/// that a shaped light uses agreeing with them when the cone is too wide to
/// cut anything the receiver sees.
void TestOnAxisIlluminanceMatchesClosedForms()
{
    const double pi = 3.14159265358979323846;
    EmitterShaping wide;
    wide.coneCosAngle = static_cast<float>(std::cos(89.0 * pi / 180.0));

    AreaEmitter disk;
    disk.shape = EmitterShape::Disk;
    disk.radius = 0.5;
    const double diskExact = pi * 0.25 / (4.0 + 0.25);
    CHECK_NEAR(OnAxisIlluminancePerLuminance(disk, 2.0), diskExact, 1e-12);
    disk.shaping = wide;
    CHECK_NEAR(OnAxisIlluminancePerLuminance(disk, 2.0) / diskExact, 1.0, 1e-4);

    AreaEmitter rect;
    rect.uAxis[0] = 0.5;
    rect.vAxis[1] = 0.25;
    const double rectExact = OnAxisIlluminancePerLuminance(rect, 1.0);
    // Far away it is a point: area over distance squared.
    CHECK_NEAR(OnAxisIlluminancePerLuminance(rect, 100.0) / (0.5 / 1e4), 1.0, 1e-4);
    // Close up it is a plane: pi.
    CHECK_NEAR(OnAxisIlluminancePerLuminance(rect, 1e-4), pi, 1e-3);
    rect.shaping = wide;
    CHECK_NEAR(OnAxisIlluminancePerLuminance(rect, 1.0) / rectExact, 1.0, 1e-4);

    AreaEmitter sphere;
    sphere.shape = EmitterShape::Sphere;
    sphere.radius = 0.5;
    const double sphereExact = pi * (0.5 / 3.0) * (0.5 / 3.0);
    CHECK_NEAR(OnAxisIlluminancePerLuminance(sphere, 3.0), sphereExact, 1e-12);
    CHECK_NEAR(OnAxisIlluminancePerLuminance(sphere, 0.4), 0.0, 0.0);
    sphere.shaping = wide;
    CHECK_NEAR(OnAxisIlluminancePerLuminance(sphere, 3.0) / sphereExact, 1.0, 1e-3);

    // A cylinder far away is its silhouette, 2 r l, over distance squared.
    AreaEmitter cylinder;
    cylinder.shape = EmitterShape::Cylinder;
    cylinder.radius = 0.1;
    cylinder.uAxis[0] = 0.5;
    CHECK_NEAR(OnAxisIlluminancePerLuminance(cylinder, 100.0) / (0.2 / 1e4), 1.0, 1e-3);
    CHECK_NEAR(OnAxisIlluminancePerLuminance(cylinder, 0.05), 0.0, 0.0);

    CHECK_NEAR(DistantIlluminancePerLuminance(0.01), pi * std::sin(0.01) * std::sin(0.01),
               1e-15);
    CHECK_NEAR(DistantIlluminancePerLuminance(2.0), pi, 1e-12);
}

/// Radiance per nit: an equal-energy spectrum over 380-780 nm against the CIE
/// ybar integral over that range, 106.857 (CIE 015), and a narrow band at
/// 555 nm against the maximum luminous efficacy itself. Within 1%, the film's
/// fit of the colour matching functions.
void TestRadiantPerLuminousMatchesCie()
{
    TabulatedSpectrum flat;
    for (float l = 380.0f; l <= 780.0f; l += 5.0f) {
        flat.wavelengths.push_back(l);
        flat.values.push_back(1.0f);
    }
    const double expected = 400.0 / (683.0 * 106.857);
    CHECK_NEAR(TabulatedRadiantPerLuminous(flat) / expected, 1.0, 0.01);
    TabulatedSpectrum doubled = flat;
    for (float& v : doubled.values) {
        v *= 2.0f;
    }
    CHECK_NEAR(TabulatedRadiantPerLuminous(doubled) / TabulatedRadiantPerLuminous(flat),
               1.0, 1e-9);
    const TabulatedSpectrum band{{554.0f, 555.0f, 556.0f}, {0.0f, 1.0f, 0.0f}};
    CHECK_NEAR(TabulatedRadiantPerLuminous(band) * 683.0, 1.0, 0.01);
    CHECK_NEAR(TabulatedRadiantPerLuminous({{900.0f, 950.0f}, {1.0f, 1.0f}}), 0.0, 0.0);
}

/// The dispersion curve has to reproduce the two numbers that defined it.
///
/// An Abbe number is not a free parameter of a fit; it *is* a measurement, and
/// the two-term Cauchy through it is fully determined. So the curve must pass
/// through the quoted index at the yellow d-line, and the spread it produces
/// between the blue F-line and the red C-line must come back as
/// `(nd - 1) / V` exactly. Both are identities rather than approximations, which
/// is what makes this checkable to a part in ten thousand rather than to a
/// tolerance somebody chose.
///
/// The third case is the one that matters for a renderer: a *smaller* Abbe
/// number spreads light more. That reads backwards, it is the commonest way to
/// get dispersion inverted, and it is a sign error no image would obviously
/// betray -- a prism that fans red the wrong side of blue still looks like a
/// prism.
void TestDispersionReproducesItsAbbeNumber()
{
    struct Glass { float ior; float abbe; const char* name; };
    const Glass glasses[] = {
        {1.5168f, 64.17f, "BK7 crown"},
        {1.7847f, 25.72f, "SF11 dense flint"},
        {2.4168f, 55.30f, "diamond"},
    };

    for (const Glass& glass : glasses) {
        const float atD = DispersedIor(glass.ior, glass.abbe, kFraunhoferD);
        const float atF = DispersedIor(glass.ior, glass.abbe, kFraunhoferF);
        const float atC = DispersedIor(glass.ior, glass.abbe, kFraunhoferC);
        const double spread = double(atF) - double(atC);
        const double wanted = (double(glass.ior) - 1.0) / double(glass.abbe);

        std::printf("  %-18s n_d %.5f (quoted %.5f), n_F - n_C %.6f "
                    "(V implies %.6f)\n",
                    glass.name, atD, glass.ior, spread, wanted);

        CHECK_NEAR(atD, glass.ior, 1.0e-4);
        CHECK_NEAR(spread, wanted, 1.0e-4);
        // Blue is bent more than red by every ordinary transparent material.
        CHECK(atF > atC);
    }

    // A smaller Abbe number is a more dispersive glass, which is the direction
    // the name works against.
    const double flint =
        DispersedIor(1.6f, 25.0f, kFraunhoferF) - DispersedIor(1.6f, 25.0f, kFraunhoferC);
    const double crown =
        DispersedIor(1.6f, 64.0f, kFraunhoferF) - DispersedIor(1.6f, 64.0f, kFraunhoferC);
    CHECK(flint > crown * 2.0);

    // And zero means no dispersion at all, not a division by zero.
    CHECK_NEAR(DispersedIor(1.5f, 0.0f, 400.0f), 1.5, 1.0e-6);
    CHECK_NEAR(DispersedIor(1.5f, 0.0f, 700.0f), 1.5, 1.0e-6);
}

/// The subsurface albedo inversion returns the colour it was given.
///
/// A random walk is parameterised by how much of each *collision* survives, and
/// a subsurface material is authored by how much of the *light* comes back out.
/// Those are different numbers and they are far apart: van de Hulst's relation
/// says a medium whose collisions each survive with probability 0.6 returns
/// about a fifth of what enters it. OpenPBR states both directions in closed
/// form, so the inversion can be checked against the forward relation rather
/// than against remembered values -- an identity, to the accuracy of the fit
/// OpenPBR quotes, and not a tolerance anyone chose.
///
/// The ends are what a fit gets wrong, and both matter here. A perfectly white
/// subsurface material must be lossless or a furnace cannot gate it, and a
/// perfectly black one must not scatter at all.
void TestSubsurfaceAlbedoInversionRoundTrips()
{
    for (const float g : {-0.5f, 0.0f, 0.5f, 0.9f}) {
        double worst = 0.0;
        for (int i = 0; i <= 100; ++i) {
            const auto reflectance = static_cast<float>(i) / 100.0f;
            const float albedo = SubsurfaceSingleScatteringAlbedo(reflectance, g);
            const float back = VanDeHulstDiffuseAlbedo(albedo, g);
            worst = std::max(worst, std::abs(double(back) - double(reflectance)));
        }
        std::printf("  subsurface inversion, g = %+.1f: worst round trip %.2e\n",
                    g, worst);
        CHECK(worst < 2.0e-3);
    }

    // White is lossless and black does not scatter, at every anisotropy.
    for (const float g : {-0.5f, 0.0f, 0.5f, 0.9f}) {
        CHECK_NEAR(SubsurfaceSingleScatteringAlbedo(1.0f, g), 1.0, 1.0e-3);
        CHECK_NEAR(SubsurfaceSingleScatteringAlbedo(0.0f, g), 0.0, 1.0e-3);
    }

    // The inversion is the *opposite* of the identity, and by a wide margin:
    // this is the whole reason it exists. A material authored at 0.6 needs
    // collisions that survive 95 per cent of the time, and a walk given 0.6
    // directly would return about 0.19.
    const float albedo = SubsurfaceSingleScatteringAlbedo(0.6f, 0.0f);
    std::printf("  subsurface: colour 0.6 needs albedo %.4f; albedo 0.6 "
                "returns %.4f\n",
                albedo, VanDeHulstDiffuseAlbedo(0.6f, 0.0f));
    CHECK(albedo > 0.94f);
    CHECK(VanDeHulstDiffuseAlbedo(0.6f, 0.0f) < 0.22f);

    // Monotonic, which a fit evaluated outside its range need not be.
    float previous = -1.0f;
    for (int i = 0; i <= 50; ++i) {
        const float value =
            SubsurfaceSingleScatteringAlbedo(static_cast<float>(i) / 50.0f, 0.0f);
        CHECK(value >= previous);
        previous = value;
    }
}

void TestBlackbodyPeakMatchesWien()
{
    // Wien's displacement law is an independent check on Planck's law: the
    // peak of the sampled spectrum must land where the law says it does.
    for (const float kelvin : {2000.0f, 3200.0f, 5600.0f, 6500.0f}) {
        const float expectedPeak = 2.8977721e-3f / kelvin * 1e9f;

        float bestLambda = 0.0f;
        float bestValue = 0.0f;
        for (float lambda = 100.0f; lambda <= 3000.0f; lambda += 0.5f) {
            const float value = BlackbodyRadiance(lambda, kelvin);
            if (value > bestValue) {
                bestValue = value;
                bestLambda = lambda;
            }
        }
        CHECK_NEAR(bestLambda, expectedPeak, 1.0);
        CHECK_NEAR(NormalizedBlackbody(expectedPeak, kelvin), 1.0, 1.0e-5);
    }
}

void TestDisplayTransformLeavesTheDiffuseRangeAlone()
{
    // The gallery is a comparison instrument, so the transform must not be a
    // look: below the compression threshold it is the sRGB transfer function
    // of the published offset and nothing else. A curve that quietly shaped
    // the diffuse range would make every baseline comparison a comparison of
    // curves.
    for (float linear = 0.1f; linear < 0.7f; linear += 0.05f) {
        const Vec3 display = SceneLinearToDisplaySrgb({linear, linear, linear});
        CHECK_NEAR(display.x, LinearToSrgb(linear - 0.04f), 1.0e-5);
        CHECK_NEAR(display.y, display.x, 1.0e-6);
        CHECK_NEAR(display.z, display.x, 1.0e-6);
    }
}

void TestDisplayTransformCompressesRatherThanClips()
{
    // Over-range values must stay ordered and stay inside the display range.
    // Clipping would collapse them to one value, which is what makes a blown
    // highlight unreadable in a baseline: two very different radiances would
    // encode identically and the diff would report no change.
    float previous = -1.0f;
    for (float linear = 1.0f; linear < 200.0f; linear *= 1.5f) {
        const Vec3 display = SceneLinearToDisplaySrgb({linear, linear, linear});
        CHECK(display.x > previous);
        CHECK(display.x <= 1.0f);
        previous = display.x;
    }
    CHECK(previous > 0.9f);
}

void TestDisplayTransformSanitisesAndExposes()
{
    // A NaN encodes as black rather than as a random byte, and exposure is a
    // scene-referred control: +1 stop is the same image at twice the radiance,
    // not a shifted curve.
    const Vec3 nan = SceneLinearToDisplaySrgb(
        {std::numeric_limits<float>::quiet_NaN(), -1.0f,
         std::numeric_limits<float>::infinity()});
    CHECK_EQ(nan.x, 0.0f);
    CHECK_EQ(nan.y, 0.0f);
    CHECK_EQ(nan.z, 0.0f);

    const Vec3 exposed = SceneLinearToDisplaySrgb({0.1f, 0.1f, 0.1f}, 1.0f);
    const Vec3 doubled = SceneLinearToDisplaySrgb({0.2f, 0.2f, 0.2f}, 0.0f);
    CHECK_NEAR(exposed.x, doubled.x, 1.0e-6);
}

// --- Curve sweep -----------------------------------------------------------

/// A straight two-point curve swept into a tube of a known radius.
///
/// The claim is geometric and checkable without a renderer: every vertex of the
/// tube lies exactly one radius from the curve's axis, and the normals point
/// straight out from it. That is what a swept circle *is*, so it is what the
/// tessellation must satisfy however many sides it has.
void TestCurveSweepIsARadiusFromItsAxis()
{
    const std::vector<int> counts{2};
    // Along +z, from the origin.
    const std::vector<float> points{0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 4.0f};
    const std::vector<float> widths{0.5f};

    std::string reason;
    const hdclaude::CurveMesh mesh = hdclaude::SweepCurves(
        counts, points, widths, 1.0f, 8, false, &reason);
    CHECK(mesh.Valid());
    CHECK(reason.empty());

    const std::size_t vertices = mesh.positions.size() / 3;
    // Two rings of nine vertices: eight sides plus the seam's second copy.
    CHECK_EQ(vertices, std::size_t(18));
    CHECK_EQ(mesh.normals.size(), mesh.positions.size());
    CHECK_EQ(mesh.uvs.size(), vertices * 2);

    double worstRadius = 0.0;
    double worstNormal = 0.0;
    for (std::size_t i = 0; i < vertices; ++i) {
        const double x = mesh.positions[i * 3 + 0];
        const double y = mesh.positions[i * 3 + 1];
        const double z = mesh.positions[i * 3 + 2];
        // The axis is the z line, so the distance to it is the xy radius.
        const double radius = std::sqrt(x * x + y * y);
        worstRadius = std::max(worstRadius, std::abs(radius - 0.25));
        // A ring sits on one of the two control points and nowhere between.
        CHECK(std::abs(z) < 1e-5 || std::abs(z - 4.0) < 1e-5);

        // The outward normal of a tube about the z axis is the radial
        // direction, and has no component along the axis.
        const double nx = mesh.normals[i * 3 + 0];
        const double ny = mesh.normals[i * 3 + 1];
        const double nz = mesh.normals[i * 3 + 2];
        worstNormal = std::max(worstNormal,
                               std::abs(nx * x + ny * y - radius));
        worstNormal = std::max(worstNormal, std::abs(nz));
    }
    CHECK(worstRadius < 1e-5);
    CHECK(worstNormal < 1e-5);
    std::printf("  curve sweep: %zu vertices, radius error %.2e, normal error %.2e\n",
                vertices, worstRadius, worstNormal);
}

/// Every triangle indexes a vertex that exists, and every vertex is used.
///
/// An index past the end is the failure that produces a device loss rather than
/// a wrong picture, so it is worth asserting rather than discovering.
void TestCurveSweepIndicesAreInRange()
{
    const std::vector<int> counts{4, 3};
    std::vector<float> points;
    for (int i = 0; i < 4; ++i) {
        points.insert(points.end(), {static_cast<float>(i), 0.0f, 0.0f});
    }
    for (int i = 0; i < 3; ++i) {
        points.insert(points.end(), {0.0f, static_cast<float>(i), 2.0f});
    }
    std::string reason;
    const hdclaude::CurveMesh mesh =
        hdclaude::SweepCurves(counts, points, {}, 0.1f, 5, false, &reason);
    CHECK(mesh.Valid());

    const auto vertices = static_cast<std::uint32_t>(mesh.positions.size() / 3);
    std::vector<bool> used(vertices, false);
    std::uint32_t highest = 0;
    for (const std::uint32_t index : mesh.indices) {
        CHECK(index < vertices);
        if (index < vertices) {
            used[index] = true;
            highest = std::max(highest, index);
        }
    }
    CHECK_EQ(mesh.indices.size() % 3, std::size_t(0));
    // Two strands of 4 and 3 rings: (4-1 + 3-1) segments, 5 sides, two
    // triangles a side.
    CHECK_EQ(mesh.indices.size(), std::size_t((3 + 2) * 5 * 2 * 3));
    CHECK_EQ(highest, vertices - 1);
    std::printf("  curve sweep: %zu triangles over %u vertices\n",
                mesh.indices.size() / 3, vertices);
}

/// Input the sweep cannot honour is refused by name rather than half drawn.
void TestCurveSweepRefusesWhatItCannotSweep()
{
    std::string reason;
    // Counts that do not add up to the points given.
    const hdclaude::CurveMesh mismatched = hdclaude::SweepCurves(
        {5}, {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f}, {}, 1.0f, 6, false, &reason);
    CHECK(!mismatched.Valid());
    CHECK(!reason.empty());

    reason.clear();
    // A single-vertex curve has no segment to sweep along.
    const hdclaude::CurveMesh degenerate = hdclaude::SweepCurves(
        {1, 1}, {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f}, {}, 1.0f, 6, false,
        &reason);
    CHECK(!degenerate.Valid());
    CHECK(!reason.empty());

    reason.clear();
    // Widths that match neither the curves nor the points.
    const hdclaude::CurveMesh widths = hdclaude::SweepCurves(
        {2}, {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f}, {1.0f, 2.0f, 3.0f}, 1.0f, 6,
        false, &reason);
    CHECK(!widths.Valid());
    CHECK(!reason.empty());
    std::printf("  curve sweep refuses bad input by name\n");
}

/// A ribbon lies across its curve and faces its normal (UsdGeomBasisCurves,
/// Tubes and Ribbons): a straight curve along x with normal +z and width 2
/// is the strip y in [-1, 1] in the plane z = 0, every vertex carries +z as
/// its shading normal, and every triangle's own normal is +z too -- so the
/// geometric and shading normals agree and neither shading side is guessed.
/// The normal is authored tilted towards the curve, which the ribbon must
/// take perpendicular to it rather than lean along it.
void TestCurveRibbonsFaceTheirNormals()
{
    const std::vector<int> counts = {3};
    const std::vector<float> points = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                                       2.0f, 0.0f, 0.0f};
    const std::vector<float> normals = {0.5f, 0.0f, 1.0f, 0.5f, 0.0f, 1.0f,
                                        0.5f, 0.0f, 1.0f};
    std::size_t unoriented = 99;
    std::string reason;
    const hdclaude::CurveMesh ribbon = hdclaude::RibbonCurves(
        counts, points, {2.0f}, normals, 1.0f, false, &unoriented, &reason);
    CHECK(ribbon.Valid());
    CHECK_EQ(unoriented, std::size_t(0));
    CHECK_EQ(ribbon.positions.size(), std::size_t(3 * 2 * 3));
    CHECK_EQ(ribbon.indices.size(), std::size_t(2 * 2 * 3));

    for (std::size_t vertex = 0; vertex < ribbon.positions.size() / 3; ++vertex) {
        const float x = ribbon.positions[vertex * 3 + 0];
        const float y = ribbon.positions[vertex * 3 + 1];
        const float z = ribbon.positions[vertex * 3 + 2];
        CHECK_NEAR(x, float(vertex / 2), 1.0e-6);
        CHECK_NEAR(std::abs(y), 1.0f, 1.0e-6);
        CHECK_NEAR(z, 0.0f, 1.0e-6);
        CHECK_NEAR(ribbon.normals[vertex * 3 + 0], 0.0f, 1.0e-6);
        CHECK_NEAR(ribbon.normals[vertex * 3 + 1], 0.0f, 1.0e-6);
        CHECK_NEAR(ribbon.normals[vertex * 3 + 2], 1.0f, 1.0e-6);
        // u across the ribbon, v along the curve.
        CHECK_NEAR(ribbon.uvs[vertex * 2 + 0], float(vertex % 2), 1.0e-6);
        CHECK_NEAR(ribbon.uvs[vertex * 2 + 1], float(vertex / 2) * 0.5f, 1.0e-6);
    }
    for (std::size_t triangle = 0; triangle < ribbon.indices.size() / 3;
         ++triangle) {
        float p[3][3];
        for (int corner = 0; corner < 3; ++corner) {
            const std::uint32_t index = ribbon.indices[triangle * 3 + corner];
            for (int axis = 0; axis < 3; ++axis) {
                p[corner][axis] = ribbon.positions[index * 3 + axis];
            }
        }
        const float e1[3] = {p[1][0] - p[0][0], p[1][1] - p[0][1], p[1][2] - p[0][2]};
        const float e2[3] = {p[2][0] - p[0][0], p[2][1] - p[0][1], p[2][2] - p[0][2]};
        const float nz = e1[0] * e2[1] - e1[1] * e2[0];
        const float nx = e1[1] * e2[2] - e1[2] * e2[1];
        const float ny = e1[2] * e2[0] - e1[0] * e2[2];
        CHECK(nz > 0.0f);
        CHECK_NEAR(nx, 0.0f, 1.0e-6);
        CHECK_NEAR(ny, 0.0f, 1.0e-6);
    }
    std::printf("  curve ribbon: %zu triangles across y in [-1, 1], facing +z\n",
                ribbon.indices.size() / 3);
}

/// What a ribbon cannot be built from is reported, not repaired. A normal
/// along the curve gives no orientation, so the ribbon has no width there
/// and the point is counted for the caller to report; a normals array of the
/// wrong length for the points is refused.
void TestCurveRibbonsReportWhatTheyCannotOrient()
{
    const std::vector<int> counts = {3};
    const std::vector<float> points = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                                       2.0f, 0.0f, 0.0f};
    // The middle normal is along x, which is the curve's own direction.
    const std::vector<float> normals = {0.0f, 0.0f, 1.0f, 3.0f, 0.0f, 0.0f,
                                        0.0f, 0.0f, 1.0f};
    std::size_t unoriented = 0;
    std::string reason;
    const hdclaude::CurveMesh ribbon = hdclaude::RibbonCurves(
        counts, points, {2.0f}, normals, 1.0f, false, &unoriented, &reason);
    CHECK(ribbon.Valid());
    CHECK_EQ(unoriented, std::size_t(1));
    // The middle pair of vertices coincide on the curve.
    CHECK_NEAR(ribbon.positions[2 * 3 + 1], 0.0f, 1.0e-6);
    CHECK_NEAR(ribbon.positions[3 * 3 + 1], 0.0f, 1.0e-6);
    // Its neighbours keep their width.
    CHECK_NEAR(std::abs(ribbon.positions[0 * 3 + 1]), 1.0f, 1.0e-6);

    reason.clear();
    const hdclaude::CurveMesh shortNormals = hdclaude::RibbonCurves(
        counts, points, {2.0f}, {0.0f, 0.0f, 1.0f}, 1.0f, false, nullptr,
        &reason);
    CHECK(!shortNormals.Valid());
    CHECK(!reason.empty());
    std::printf("  curve ribbon: %zu unoriented point narrowed, short normals "
                "refused: %s\n",
                unoriented, reason.c_str());
}

/// Normals follow their interpolation through a cubic evaluation as
/// UsdGeomBasisCurves defines it ("Primvar Interpolation"). Vertex normals go
/// through the basis like the positions: a uniform B-spline starts at
/// (N0 + 4 N1 + N2) / 6. Varying ones are one per segment end -- a
/// nonperiodic curve's segments plus one, the "+ 1" the schema warns is easy
/// to remove by mistake -- and linear across each segment. Constant and
/// uniform ones are repeated. A count matching none of these is refused.
void TestCurveNormalsFollowTheirInterpolation()
{
    // Six collinear vertices: three B-spline segments.
    std::vector<float> points;
    for (int i = 0; i < 6; ++i) {
        points.insert(points.end(), {float(i), 0.0f, 0.0f});
    }
    const std::vector<int> counts = {6};

    // Vertex: each vertex's normal is (0, i, 1).
    {
        std::vector<float> normals;
        for (int i = 0; i < 6; ++i) {
            normals.insert(normals.end(), {0.0f, float(i), 1.0f});
        }
        std::string reason;
        const hdclaude::CurvePolylines spline = hdclaude::EvaluateCurves(
            counts, points, {}, normals, hdclaude::CurveInterpolation::Vertex,
            hdclaude::CurveBasis::BSpline, false, 1, &reason);
        CHECK(spline.Valid());
        CHECK_EQ(spline.normals.size(), spline.points.size());
        // (0 + 4 * 1 + 2) / 6 = 1 at the start, and each evaluated point one
        // further on, as the positions are.
        for (std::size_t point = 0; point < spline.normals.size() / 3; ++point) {
            CHECK_NEAR(spline.normals[point * 3 + 1], 1.0f + float(point), 1.0e-5);
            CHECK_NEAR(spline.normals[point * 3 + 2], 1.0f, 1.0e-5);
        }
    }

    // Varying: four values for three segments, sampled twice a segment, so
    // the midpoints are the averages of each segment's two ends.
    {
        const std::vector<float> normals = {0.0f, 0.0f, 1.0f, 0.0f, 2.0f, 1.0f,
                                            0.0f, 2.0f, 1.0f, 0.0f, 6.0f, 1.0f};
        std::string reason;
        const hdclaude::CurvePolylines spline = hdclaude::EvaluateCurves(
            counts, points, {}, normals, hdclaude::CurveInterpolation::Varying,
            hdclaude::CurveBasis::BSpline, false, 2, &reason);
        CHECK(spline.Valid());
        const float expected[] = {0.0f, 1.0f, 2.0f, 2.0f, 2.0f, 4.0f, 6.0f};
        CHECK_EQ(spline.normals.size(), std::size_t(7 * 3));
        for (std::size_t point = 0; point < 7 && point * 3 < spline.normals.size();
             ++point) {
            CHECK_NEAR(spline.normals[point * 3 + 1], expected[point], 1.0e-5);
        }

        // Three, as though varying were per segment, is refused by name.
        std::string countReason;
        const hdclaude::CurvePolylines refused = hdclaude::EvaluateCurves(
            counts, points, {},
            std::vector<float>(normals.begin(), normals.begin() + 9),
            hdclaude::CurveInterpolation::Varying, hdclaude::CurveBasis::BSpline,
            false, 1, &countReason);
        CHECK(!refused.Valid());
        CHECK(!countReason.empty());
        std::printf("  curve normals: varying count refused: %s\n",
                    countReason.c_str());
    }

    // Uniform, over two curves, and constant: repeated onto every point.
    {
        const std::vector<int> two = {4, 4};
        std::vector<float> eight;
        for (int i = 0; i < 8; ++i) {
            eight.insert(eight.end(), {float(i % 4), float(i / 4), 0.0f});
        }
        std::string reason;
        const hdclaude::CurvePolylines uniform = hdclaude::EvaluateCurves(
            two, eight, {}, {0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f},
            hdclaude::CurveInterpolation::Uniform, hdclaude::CurveBasis::Bezier,
            false, 2, &reason);
        CHECK(uniform.Valid());
        CHECK_EQ(uniform.normals.size(), uniform.points.size());
        const std::size_t perCurve = uniform.normals.size() / 6;
        CHECK_NEAR(uniform.normals[2], 1.0f, 1.0e-6);
        CHECK_NEAR(uniform.normals[perCurve * 3 + 1], 1.0f, 1.0e-6);

        const hdclaude::CurvePolylines linear = hdclaude::EvaluateCurves(
            two, eight, {}, {1.0f, 0.0f, 0.0f},
            hdclaude::CurveInterpolation::Constant, hdclaude::CurveBasis::Linear,
            false, 1, &reason);
        CHECK(linear.Valid());
        CHECK_EQ(linear.normals.size(), eight.size());
        CHECK_NEAR(linear.normals[eight.size() - 3], 1.0f, 1.0e-6);
    }
    std::printf("  curve normals follow vertex, varying, uniform and constant\n");
}

/// Any primvar goes along a curve as the positions or the normals do, at any
/// width, closed curves included; and one whose count is wrong is refused by
/// the name it was given.
void TestCurvePrimvarsAreEvaluatedAtAnyWidth()
{
    // A closed B-spline of four vertices: four segments, one point each. A
    // scalar carried as the x coordinate is comes out as the x coordinate does.
    const std::vector<int> closed = {4};
    const std::vector<float> square = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                                       1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    std::string reason;
    const hdclaude::CurvePolylines ring = hdclaude::EvaluateCurves(
        closed, square, {}, {}, hdclaude::CurveInterpolation::Vertex,
        hdclaude::CurveBasis::BSpline, true, 3, &reason);
    const std::vector<float> x = hdclaude::EvaluateCurvePrimvar(
        closed, {0.0f, 1.0f, 1.0f, 0.0f}, 1, hdclaude::CurveInterpolation::Vertex,
        hdclaude::CurveBasis::BSpline, true, 3, "values", &reason);
    CHECK(ring.Valid());
    CHECK_EQ(x.size(), ring.points.size() / 3);
    for (std::size_t i = 0; i < x.size() && i * 3 < ring.points.size(); ++i) {
        CHECK_NEAR(x[i], ring.points[i * 3], 1.0e-6);
    }

    // Four components, varying over two open curves of one segment each: the
    // second curve's values start where the first one's end.
    std::vector<float> varying;
    for (const float end : {0.0f, 2.0f, 10.0f, 20.0f}) {
        varying.insert(varying.end(), {end, end + 1.0f, end + 2.0f, end + 3.0f});
    }
    const std::vector<float> four = hdclaude::EvaluateCurvePrimvar(
        {4, 4}, varying, 4, hdclaude::CurveInterpolation::Varying,
        hdclaude::CurveBasis::Bezier, false, 2, "values", &reason);
    const float first[] = {0.0f, 1.0f, 2.0f, 10.0f, 15.0f, 20.0f};
    CHECK_EQ(four.size(), std::size_t(6 * 4));
    for (std::size_t i = 0; i < 6 && i * 4 + 3 < four.size(); ++i) {
        CHECK_NEAR(four[i * 4], first[i], 1.0e-6);
        CHECK_NEAR(four[i * 4 + 3], first[i] + 3.0f, 1.0e-6);
    }

    reason.clear();
    CHECK(hdclaude::EvaluateCurvePrimvar(
              closed, {1.0f, 2.0f}, 1, hdclaude::CurveInterpolation::Vertex,
              hdclaude::CurveBasis::BSpline, true, 1, "ages", &reason)
              .empty());
    CHECK(reason.find("ages") != std::string::npos);

    // FNV-1a's published values, since a name is known to the kernels by this.
    CHECK_EQ(hdclaude::PrimvarNameHash(""), 0x811c9dc5u);
    CHECK_EQ(hdclaude::PrimvarNameHash("a"), 0xe40c292cu);
    CHECK_EQ(hdclaude::PrimvarNameHash("foobar"), 0xbf9cf968u);
    std::printf("  curve primvars: any width, open and closed\n");
}

/// A frame traced at a part of its size is shown over all of it, whatever the
/// size: every traced pixel somewhere, in order, and none of them shifted.
void TestDownsampledFramesCoverThePicture()
{
    using namespace hdclaude;
    CHECK(DownsampledExtent(1920, 4) == 480u);
    CHECK(DownsampledExtent(1921, 4) == 481u);
    CHECK(DownsampledExtent(3, 16) == 1u);
    CHECK(DownsampledExtent(7, 1) == 7u);
    CHECK(DownsampledExtent(7, 0) == 7u);

    for (std::uint32_t extent = 1; extent <= 130; ++extent) {
        for (std::uint32_t factor = 1; factor <= 16; ++factor) {
            const std::uint32_t traced = DownsampledExtent(extent, factor);
            std::uint32_t last = 0;
            bool ordered = DownsampledIndex(0, extent, traced) == 0;
            for (std::uint32_t x = 0; x < extent; ++x) {
                const std::uint32_t at = DownsampledIndex(x, extent, traced);
                ordered = ordered && at < traced && (at == last || at == last + 1);
                // The centre of the pixel lies in the traced one, both of them
                // as fractions of the picture.
                const double centre = (x + 0.5) / extent;
                ordered = ordered && centre >= double(at) / traced - 1e-12 &&
                          centre <= double(at + 1) / traced + 1e-12;
                last = at;
            }
            if (!ordered || last != traced - 1) {
                std::printf("  %u pixels at one in %u\n", extent, factor);
                CHECK(false);
            }
        }
    }

    // Two components, five by three from three by two.
    const std::vector<int> small = {1, -1, 2, -2, 3, -3, 4, -4, 5, -5, 6, -6};
    const std::vector<int> large = UpsampleNearest(small, 2, 3, 2, 5, 3);
    const std::vector<int> expected = {
        1, -1, 1, -1, 2, -2, 3, -3, 3, -3,
        4, -4, 4, -4, 5, -5, 6, -6, 6, -6,
        4, -4, 4, -4, 5, -5, 6, -6, 6, -6};
    CHECK(large == expected);
    // A guide nobody asked for stays one.
    CHECK(UpsampleNearest(std::vector<int>{}, 2, 3, 2, 5, 3).empty());
    CHECK(UpsampleNearest(small, 1, 3, 2, 5, 3).empty());
}

/// SSIM against the cases where its value is known without measuring it.
///
/// A metric that is only ever run on renders can be wrong in a direction that
/// makes every render look fine, and nothing would say so. These are the
/// positions the definition pins down: an image against itself, an image
/// against a scaled copy of itself, an image against noise, and an image
/// against a blurred version of itself -- which is the one that matters, since
/// it is the failure a reconstructor actually has.
void TestSsimMatchesItsDefinition()
{
    constexpr std::uint32_t kSize = 64;
    constexpr std::size_t kPixels = std::size_t(kSize) * kSize;

    // A structured image: a diagonal ramp with a bright square in it and a fine
    // checker over the whole of it, so there is a gradient, an edge and
    // high-frequency detail. A flat field would make every term of the metric
    // degenerate at once, and a smooth one would leave a blur nothing to
    // destroy.
    std::vector<float> image(kPixels * 4, 0.0f);
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            const std::size_t index = (std::size_t(y) * kSize + x) * 4;
            const float ramp = float(x + y) / float(2 * kSize);
            const bool square = x > 20 && x < 44 && y > 20 && y < 44;
            const bool checker = ((x / 2) + (y / 2)) % 2 == 0;
            const float value =
                (square ? 0.9f : ramp) + (checker ? 0.05f : -0.05f);
            image[index + 0] = value;
            image[index + 1] = value;
            image[index + 2] = value;
            image[index + 3] = 1.0f;
        }
    }

    // Identical images are exactly one: every term of the product is its own
    // maximum, and no floating-point slack is involved because the numerator
    // and the denominator are literally the same expression.
    const double same =
        hdclaude::Ssim(image.data(), image.data(), kSize, kSize);
    CHECK(std::abs(same - 1.0) < 1e-12);

    // A small constant added everywhere leaves the structure exactly as it was
    // and moves the luminance term alone, so the result is below one and very
    // close to it.
    std::vector<float> brighter = image;
    for (std::size_t i = 0; i < kPixels; ++i) {
        for (int c = 0; c < 3; ++c) {
            brighter[i * 4 + std::size_t(c)] += 0.02f;
        }
    }
    const double offset =
        hdclaude::Ssim(image.data(), brighter.data(), kSize, kSize);
    CHECK(offset < 1.0);
    CHECK(offset > 0.9);

    // A blur keeps the luminance and destroys the detail, so it must score
    // below a shift that kept the detail and moved the luminance a little.
    // This is the ordering a reconstruction metric lives or dies on: if a
    // blurred image scored higher than a slightly shifted one, the metric would
    // reward exactly the failure it exists to catch. How much of each is
    // arbitrary; that blur is punished harder than a shift of comparable
    // magnitude is not.
    std::vector<float> blurred = image;
    for (std::uint32_t y = 1; y + 1 < kSize; ++y) {
        for (std::uint32_t x = 1; x + 1 < kSize; ++x) {
            for (int c = 0; c < 3; ++c) {
                float sum = 0.0f;
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        const std::size_t index =
                            ((std::size_t(y) + std::size_t(dy)) * kSize +
                             std::size_t(x) + std::size_t(dx)) *
                            4;
                        sum += image[index + std::size_t(c)];
                    }
                }
                blurred[(std::size_t(y) * kSize + x) * 4 + std::size_t(c)] =
                    sum / 9.0f;
            }
        }
    }
    const double blur =
        hdclaude::Ssim(image.data(), blurred.data(), kSize, kSize);
    CHECK(blur < offset);
    CHECK(blur > 0.0);

    // Uncorrelated noise of the same mean scores near nothing. Deterministic
    // noise, because a test that fails one run in fifty is not a test.
    std::vector<float> noise(kPixels * 4, 1.0f);
    std::uint32_t state = 0x12345678u;
    for (std::size_t i = 0; i < kPixels; ++i) {
        state = state * 1664525u + 1013904223u;
        const float value = float(state >> 8) / float(1u << 24);
        for (int c = 0; c < 3; ++c) {
            noise[i * 4 + std::size_t(c)] = value;
        }
    }
    const double random =
        hdclaude::Ssim(image.data(), noise.data(), kSize, kSize);
    CHECK(random < blur);
    CHECK(random < 0.3);

    std::printf("  ssim: identical %.6f, offset %.4f, blurred %.4f, noise %.4f\n",
                same, offset, blur, random);

    // An image too small for the window has no position where the window fits,
    // and says so rather than inventing edge pixels.
    CHECK_EQ(hdclaude::Ssim(image.data(), image.data(), 4, 4), 0.0);
}

/// Temporal instability against sequences whose flicker is known by
/// construction.
void TestTemporalInstabilityMeasuresFlicker()
{
    constexpr std::uint32_t kSize = 8;
    constexpr std::size_t kPixels = std::size_t(kSize) * kSize;

    const auto flat = [](float value) {
        std::vector<float> frame(kPixels * 4, 1.0f);
        for (std::size_t i = 0; i < kPixels; ++i) {
            for (int c = 0; c < 3; ++c) {
                frame[i * 4 + std::size_t(c)] = value;
            }
        }
        return frame;
    };

    // A sequence that does not change does not flicker.
    const std::vector<std::vector<float>> still = {flat(0.5f), flat(0.5f),
                                                   flat(0.5f)};
    CHECK_EQ(hdclaude::TemporalInstability(still, kSize, kSize), 0.0);

    // One that alternates between two values flickers by exactly the ratio of
    // the swing to the mean: 0.4 and 0.6 change by 0.2 about a mean of 0.5,
    // which is 0.4. A closed form, so an implementation that averaged the wrong
    // way or normalised by the wrong thing cannot pass it.
    const std::vector<std::vector<float>> alternating = {flat(0.4f), flat(0.6f),
                                                         flat(0.4f), flat(0.6f)};
    const double flicker =
        hdclaude::TemporalInstability(alternating, kSize, kSize);
    CHECK_NEAR(flicker, 0.4, 1e-6);

    // And a sequence of the same swing at twice the brightness flickers the
    // same amount, because the measure is relative: a reconstructor is not more
    // stable for having been given a darker image.
    const std::vector<std::vector<float>> brighter = {flat(0.8f), flat(1.2f),
                                                      flat(0.8f), flat(1.2f)};
    CHECK_NEAR(hdclaude::TemporalInstability(brighter, kSize, kSize), 0.4, 1e-6);

    // A black sequence does not flicker, rather than dividing by zero.
    const std::vector<std::vector<float>> black = {flat(0.0f), flat(0.0f)};
    CHECK_EQ(hdclaude::TemporalInstability(black, kSize, kSize), 0.0);

    std::printf("  temporal: still 0, alternating %.4f (expected 0.4)\n", flicker);
}

/// The displacement estimator against shifts that are known exactly.
///
/// The image is a product of two sinusoids of different, coprime-ish periods,
/// which makes this a closed form rather than a resampling: the shifted image
/// is *evaluated* at the shifted coordinates instead of being interpolated from
/// the unshifted one, so nothing the estimator is asked to recover has been
/// smeared by the way the test built its input. The periods are long enough
/// that a shift of a whole pixel is unambiguous -- a fine checker would let a
/// one-pixel shift be mistaken for no shift at all, which is a property of the
/// picture and not of the estimator.
void TestShiftEstimatorRecoversAKnownDisplacement()
{
    constexpr std::uint32_t kSize = 96;

    const auto field = [](double x, double y) {
        return 0.5 + 0.35 * std::sin(2.0 * 3.14159265358979323846 * x / 23.0) *
                         std::cos(2.0 * 3.14159265358979323846 * y / 17.0);
    };

    const auto build = [&](double dx, double dy) {
        std::vector<float> image(std::size_t(kSize) * kSize * 4, 1.0f);
        for (std::uint32_t y = 0; y < kSize; ++y) {
            for (std::uint32_t x = 0; x < kSize; ++x) {
                const auto value = float(field(x + dx, y + dy));
                const std::size_t index = (std::size_t(y) * kSize + x) * 4;
                image[index + 0] = value;
                image[index + 1] = value;
                image[index + 2] = value;
            }
        }
        return image;
    };

    const std::vector<float> reference = build(0.0, 0.0);

    // An image against itself has not moved, and the estimator says so exactly
    // rather than to within something.
    const hdclaude::ImageShift still = hdclaude::EstimateShift(
        reference.data(), reference.data(), kSize, kSize);
    CHECK(still.valid);
    CHECK(still.Magnitude() < 1e-9);

    // The tolerance is not tuned: a twentieth of a pixel is an order of
    // magnitude below the half-pixel that would matter to anything asking this
    // question, and what is left at that scale is the bilinear resampling the
    // estimator does internally, not an error in the answer.
    constexpr double kTolerance = 0.05;

    struct Case {
        double dx;
        double dy;
    };
    const Case cases[] = {{0.37, -0.62}, {1.0, 0.0}, {0.0, -1.0}, {-0.5, 0.5}};
    for (const Case& one : cases) {
        const std::vector<float> moved = build(one.dx, one.dy);
        const hdclaude::ImageShift found = hdclaude::EstimateShift(
            reference.data(), moved.data(), kSize, kSize);
        CHECK(found.valid);
        CHECK_NEAR(found.dx, one.dx, kTolerance);
        CHECK_NEAR(found.dy, one.dy, kTolerance);
        std::printf("  shift (%+.2f %+.2f) recovered as (%+.4f %+.4f)\n",
                    one.dx, one.dy, found.dx, found.dy);
    }

    // A flat field has moved by an amount nothing can recover, and the
    // estimator abstains rather than reporting the zero that happens to fall
    // out of the arithmetic.
    const std::vector<float> flat(std::size_t(kSize) * kSize * 4, 0.5f);
    CHECK(!hdclaude::EstimateShift(flat.data(), flat.data(), kSize, kSize).valid);
}

/// The cubic bases against what each one is defined to do.
///
/// A basis matrix is four polynomials, and a transposed or misordered one still
/// produces a smooth curve near the control points -- which is exactly why this
/// cannot be checked by looking at a render. Each basis has a property that
/// pins it: where the curve starts, whether it touches its control points, and
/// that adjacent segments meet. Those are what is asserted.
void TestCubicCurveBasesMatchTheirDefinitions()
{
    // Six control points in a line, evenly spaced along x, so every closed form
    // below is a number rather than a shape.
    std::vector<float> points;
    for (int i = 0; i < 6; ++i) {
        points.push_back(float(i));
        points.push_back(0.0f);
        points.push_back(0.0f);
    }
    const std::vector<int> counts = {6};
    const std::vector<float> widths;

    // --- Segment counts, which are UsdGeomBasisCurves' rules ----------------
    //
    // Six vertices is three B-spline segments ((6-4)/1+1) and refuses to be a
    // whole number of Bezier ones ((6-4) % 3 != 0). Getting this wrong is how a
    // curve set loses its tail without saying so.
    {
        std::string reason;
        const hdclaude::CurvePolylines spline = hdclaude::EvaluateCurves(
            counts, points, widths, hdclaude::CurveBasis::BSpline, false, 1,
            &reason);
        CHECK(spline.Valid());
        CHECK_EQ(spline.vertexCounts.size(), std::size_t(1));
        // Three segments at one sample each, plus the final endpoint.
        CHECK_EQ(spline.vertexCounts[0], 4);

        std::string bezierReason;
        const hdclaude::CurvePolylines bezier = hdclaude::EvaluateCurves(
            counts, points, widths, hdclaude::CurveBasis::Bezier, false, 1,
            &bezierReason);
        CHECK(!bezier.Valid());
        CHECK(!bezierReason.empty());
        std::printf("  curve basis refuses 6 vertices of bezier: %s\n",
                    bezierReason.c_str());
    }

    // --- B-spline: interpolates nothing, and its start is a closed form -----
    //
    // A uniform cubic B-spline begins at (P0 + 4 P1 + P2) / 6, which for
    // collinear unit-spaced points is x = (0 + 4 + 2) / 6 = 1. If the weights
    // were reversed it would begin at (P1 + 4 P2 + P3) / 6 = 2, so this single
    // number separates the two orderings that a smooth-looking curve cannot.
    {
        std::string reason;
        const hdclaude::CurvePolylines spline = hdclaude::EvaluateCurves(
            counts, points, widths, hdclaude::CurveBasis::BSpline, false, 4,
            &reason);
        CHECK(spline.Valid());
        CHECK_NEAR(spline.points[0], 1.0, 1e-5);
        // And it ends at (P3 + 4 P4 + P5) / 6 = (3 + 16 + 5) / 6 = 4.
        const std::size_t last = spline.points.size() / 3 - 1;
        CHECK_NEAR(spline.points[last * 3 + 0], 4.0, 1e-5);
        // Collinear control points give a straight curve: nothing leaves the
        // axis, whatever the weights do along it.
        for (std::size_t i = 0; i < spline.points.size() / 3; ++i) {
            CHECK_NEAR(spline.points[i * 3 + 1], 0.0, 1e-6);
            CHECK_NEAR(spline.points[i * 3 + 2], 0.0, 1e-6);
        }
        std::printf("  bspline over 6 collinear points: starts %.4f, ends "
                    "%.4f (closed form 1 and 4)\n",
                    spline.points[0], spline.points[last * 3 + 0]);
    }

    // --- Catmull-Rom: passes through its interior control points ------------
    //
    // The property that distinguishes it from the B-spline, and the one an
    // artist relies on. It starts at P1 and ends at P4 for six vertices.
    {
        std::string reason;
        const hdclaude::CurvePolylines rom = hdclaude::EvaluateCurves(
            counts, points, widths, hdclaude::CurveBasis::CatmullRom, false, 3,
            &reason);
        CHECK(rom.Valid());
        CHECK_NEAR(rom.points[0], 1.0, 1e-5);
        const std::size_t last = rom.points.size() / 3 - 1;
        CHECK_NEAR(rom.points[last * 3 + 0], 4.0, 1e-5);
        // Every segment boundary lands on a control point: with three samples a
        // segment, index 3 is the joint between the first and second segments
        // and must be exactly P2.
        CHECK_NEAR(rom.points[3 * 3 + 0], 2.0, 1e-5);
    }

    // --- Bezier: interpolates its ends -------------------------------------
    {
        const std::vector<int> seven = {7};
        std::vector<float> control;
        for (int i = 0; i < 7; ++i) {
            control.push_back(float(i));
            control.push_back(0.0f);
            control.push_back(0.0f);
        }
        std::string reason;
        const hdclaude::CurvePolylines bezier = hdclaude::EvaluateCurves(
            seven, control, widths, hdclaude::CurveBasis::Bezier, false, 2,
            &reason);
        CHECK(bezier.Valid());
        // Seven vertices, vstep 3: two segments, so four spans and five points.
        CHECK_EQ(bezier.vertexCounts[0], 5);
        CHECK_NEAR(bezier.points[0], 0.0, 1e-5);
        const std::size_t last = bezier.points.size() / 3 - 1;
        CHECK_NEAR(bezier.points[last * 3 + 0], 6.0, 1e-5);
        // The joint between the two segments is the shared control point P3.
        CHECK_NEAR(bezier.points[2 * 3 + 0], 3.0, 1e-5);
    }

    // --- Adjacent segments meet ---------------------------------------------
    //
    // The check that would catch a stride error. A B-spline segment ends where
    // the next begins, so a polyline sampled from several segments has no jump
    // in it; a wrong vstep would step past a control point and leave one.
    {
        // Points on a circle, so the curve genuinely bends and a discontinuity
        // would show up as a length rather than cancelling along an axis.
        std::vector<float> ring;
        for (int i = 0; i < 8; ++i) {
            const double angle = 2.0 * 3.14159265358979323846 * i / 8.0;
            ring.push_back(float(std::cos(angle)));
            ring.push_back(float(std::sin(angle)));
            ring.push_back(0.0f);
        }
        std::string reason;
        const hdclaude::CurvePolylines spline = hdclaude::EvaluateCurves(
            {8}, ring, widths, hdclaude::CurveBasis::BSpline, false, 2,
            &reason);
        CHECK(spline.Valid());
        double longest = 0.0;
        const std::size_t n = spline.points.size() / 3;
        for (std::size_t i = 1; i < n; ++i) {
            const double dx = spline.points[i * 3 + 0] - spline.points[(i - 1) * 3 + 0];
            const double dy = spline.points[i * 3 + 1] - spline.points[(i - 1) * 3 + 1];
            const double dz = spline.points[i * 3 + 2] - spline.points[(i - 1) * 3 + 2];
            longest = std::max(longest, std::sqrt(dx * dx + dy * dy + dz * dz));
        }
        // The bound comes from the two answers, not from the measurement. Eight
        // control points on a unit circle are 2 sin(pi/8) = 0.765 apart, so a
        // missed joint leaves a span of about that. The curve itself lies
        // inside the control polygon at radius about 0.9 and each segment
        // sampled twice covers 22.5 degrees of it, a chord of about 0.35. A
        // half separates the two with room on both sides and sits at neither.
        std::printf("  bspline joints: longest span %.4f over a unit ring "
                    "(0.35 correct, 0.77 if a joint were missed)\n",
                    longest);
        CHECK(longest < 0.5);
    }

    // --- Widths ride the same basis -----------------------------------------
    //
    // They are `vertex` interpolation in every ALab curve set, so they are
    // evaluated with the positions rather than carried across. A constant or
    // per-curve width means the same before and after and is passed through.
    {
        std::vector<float> perPoint(6, 0.5f);
        std::string reason;
        const hdclaude::CurvePolylines spline = hdclaude::EvaluateCurves(
            counts, points, perPoint, hdclaude::CurveBasis::BSpline, false, 2,
            &reason);
        CHECK(spline.Valid());
        CHECK_EQ(spline.widths.size(), spline.points.size() / 3);
        // A constant width stays constant through any affine basis, because the
        // weights sum to one.
        for (const float width : spline.widths) {
            CHECK_NEAR(width, 0.5, 1e-6);
        }

        const std::vector<float> one = {0.25f};
        const hdclaude::CurvePolylines carried = hdclaude::EvaluateCurves(
            counts, points, one, hdclaude::CurveBasis::BSpline, false, 2,
            &reason);
        CHECK(carried.Valid());
        CHECK_EQ(carried.widths.size(), std::size_t(1));
        CHECK_EQ(carried.widths[0], 0.25f);
    }

    // --- Linear passes through untouched ------------------------------------
    {
        std::string reason;
        const hdclaude::CurvePolylines linear = hdclaude::EvaluateCurves(
            counts, points, widths, hdclaude::CurveBasis::Linear, false, 4,
            &reason);
        CHECK(linear.Valid());
        CHECK_EQ(linear.points.size(), points.size());
        CHECK_EQ(linear.vertexCounts[0], 6);
    }

    // --- A mismatch is reported, not absorbed -------------------------------
    {
        std::string reason;
        const hdclaude::CurvePolylines wrong = hdclaude::EvaluateCurves(
            {5}, points, widths, hdclaude::CurveBasis::BSpline, false, 1,
            &reason);
        CHECK(!wrong.Valid());
        CHECK(!reason.empty());
    }
}

/// Every layer reads a flag the same way, and a stray space does not silence
/// one of them.
///
/// hdClaude read `HDCLAUDE_TRACE` three ways at once: `TfGetenvBool` in the
/// Hydra layer, the first character in the Vulkan context, and "is it set at
/// all" in the acceleration structure -- so `HDCLAUDE_TRACE=0` switched two of
/// the three on, and `"1 "` switched one of them off. That is not hypothetical
/// whitespace: `set HDCLAUDE_TRACE=1 && program` in cmd assigns everything up
/// to the `&&`, the space included, which produced a render that traced its
/// Vulkan stages and none of its lights.
void TestEnvironmentFlagReadsOneWay()
{
    const auto set = [](const char* value) {
#if defined(_MSC_VER)
        _putenv_s("HDCLAUDE_TEST_FLAG", value);
#else
        setenv("HDCLAUDE_TEST_FLAG", value, 1);
#endif
    };

    for (const char* yes : {"1", "true", "TRUE", "yes", "on", " 1", "1 ",
                            "\t1\n", "  true  "}) {
        set(yes);
        CHECK(hdclaude::EnvironmentFlag("HDCLAUDE_TEST_FLAG"));
    }
    for (const char* no : {"0", "false", "FALSE", "no", "off", " 0 ", "0\t"}) {
        set(no);
        CHECK(!hdclaude::EnvironmentFlag("HDCLAUDE_TEST_FLAG"));
    }

    // Unset and unrecognised both take the caller's default rather than a
    // guess. Guessing is how "0" came to mean "trace".
    set("");
    CHECK(!hdclaude::EnvironmentFlag("HDCLAUDE_TEST_FLAG"));
    CHECK(hdclaude::EnvironmentFlag("HDCLAUDE_TEST_FLAG", true));
    set("banana");
    CHECK(!hdclaude::EnvironmentFlag("HDCLAUDE_TEST_FLAG"));
    CHECK(hdclaude::EnvironmentFlag("HDCLAUDE_TEST_FLAG", true));
    CHECK(!hdclaude::EnvironmentFlag("HDCLAUDE_TEST_UNSET_FLAG"));
    CHECK(hdclaude::EnvironmentFlag("HDCLAUDE_TEST_UNSET_FLAG", true));

    // And the value comes back trimmed, since a path or a device name typed
    // beside an `&&` carries the same space.
    set("  RTX 5060 Ti  ");
    CHECK_EQ(hdclaude::EnvironmentValue("HDCLAUDE_TEST_FLAG"),
             std::string("RTX 5060 Ti"));
    set("");
}

/// A copy shares the array, a write gives the writer its own, and the other
/// copy never sees it: the guarantee a snapshot sharing the store's geometry
/// rests on.
void TestSharedVectorCopiesOnWrite()
{
    SharedVector<float> store(std::vector<float>{1.0f, 2.0f, 3.0f});
    SharedVector<float> snapshot = store;
    CHECK(snapshot.SharesWith(store));
    CHECK(snapshot.size() == 3 && snapshot[1] == 2.0f);

    // Reading through a const view does not unshare.
    const SharedVector<float>& view = snapshot;
    float sum = 0.0f;
    for (const float value : view) {
        sum += value;
    }
    CHECK(sum == 6.0f);
    CHECK(snapshot.SharesWith(store));

    snapshot.Mutable()[1] = 5.0f;
    CHECK(!snapshot.SharesWith(store));
    CHECK(store[1] == 2.0f);
    CHECK(snapshot[1] == 5.0f);

    // A const std::vector& is what every reader of a mesh array takes.
    const std::vector<float>& asVector = store;
    CHECK(asVector.size() == 3 && asVector[2] == 3.0f);

    SharedVector<std::uint32_t> empty;
    CHECK(empty.empty() && empty.data() == nullptr && empty.begin() == empty.end());
    empty.push_back(7u);
    CHECK(empty.size() == 1 && empty[0] == 7u);
}

/// The cached content hash follows the content: equal arrays hash alike
/// whether or not they share, and any write forgets it.
void TestSharedVectorHashFollowsContent()
{
    SharedVector<float> a(std::vector<float>{1.0f, 2.0f});
    SharedVector<float> b(std::vector<float>{1.0f, 2.0f});
    const std::uint64_t first = a.ContentHash();
    CHECK(first == b.ContentHash());
    CHECK(first == a.ContentHash());

    SharedVector<float> shared = a;
    shared.push_back(3.0f);
    CHECK(shared.ContentHash() != first);
    CHECK(a.ContentHash() == first);

    a.Mutable()[0] = 9.0f;   // unshared: written in place, and the hash forgotten
    CHECK(a.ContentHash() != first);
    a.Mutable()[0] = 1.0f;
    CHECK(a.ContentHash() == first);
    CHECK(SharedVector<float>().ContentHash() == SharedVector<float>(std::vector<float>{}).ContentHash());
}

/// A large array is hashed in parts, on many threads: always to the same value,
/// and to another one for a change in any of the parts, the short last one
/// included, for two parts exchanged, and for another length.
void TestALargeArrayIsHashedWhole()
{
    constexpr std::size_t kPart = std::size_t{1} << 20;
    std::vector<unsigned char> bytes(3 * kPart + 5);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = static_cast<unsigned char>((i * 2654435761u) >> 13);
    }
    const std::uint64_t whole = HashArray(bytes.data(), bytes.size());
    for (int again = 0; again < 20; ++again) {
        CHECK(HashArray(bytes.data(), bytes.size()) == whole);
    }
    for (const std::size_t at : {std::size_t{0}, kPart - 1, kPart, 2 * kPart + 7,
                                 3 * kPart, bytes.size() - 1}) {
        bytes[at] ^= 1;
        CHECK(HashArray(bytes.data(), bytes.size()) != whole);
        bytes[at] ^= 1;
    }
    CHECK(HashArray(bytes.data(), bytes.size() - 1) != whole);
    std::swap_ranges(bytes.begin(), bytes.begin() + kPart, bytes.begin() + kPart);
    CHECK(HashArray(bytes.data(), bytes.size()) != whole);
    CHECK(HashArray(bytes.data(), 100) == Fnv1a64(bytes.data(), 100));
}

}  // namespace

/// The signed area of a tessellation, and whether any of it is degenerate.
///
/// The area is the instrument. A domain covered exactly once has area one; a
/// gap makes it less, an overlap makes it more, and a triangle wound the other
/// way subtracts where it should add. One number catches all three, which no
/// amount of counting triangles does.
double TessellationArea(const hdclaude::QuadTessellation& mesh, bool* degenerate)
{
    double total = 0.0;
    *degenerate = false;
    for (std::size_t t = 0; t < mesh.TriangleCount(); ++t) {
        const std::uint32_t ia = mesh.indices[t * 3 + 0];
        const std::uint32_t ib = mesh.indices[t * 3 + 1];
        const std::uint32_t ic = mesh.indices[t * 3 + 2];
        const double ax = mesh.uv[ia * 2 + 0], ay = mesh.uv[ia * 2 + 1];
        const double bx = mesh.uv[ib * 2 + 0], by = mesh.uv[ib * 2 + 1];
        const double cx = mesh.uv[ic * 2 + 0], cy = mesh.uv[ic * 2 + 1];
        const double area =
            0.5 * ((bx - ax) * (cy - ay) - (cx - ax) * (by - ay));
        if (std::fabs(area) < 1e-12) {
            *degenerate = true;
        }
        total += area;
    }
    return total;
}

/// An edge's rate is a power of two chosen from how many pixels it covers.
void TestEdgeRateIsAPowerOfTwo()
{
    // Shorter than the target is one segment, not none: a face has to have a
    // boundary.
    CHECK_EQ(hdclaude::EdgeTessellationRate(0.0f, 4.0f), 1);
    CHECK_EQ(hdclaude::EdgeTessellationRate(4.0f, 4.0f), 1);
    // Exactly eight times the target is eight segments, not sixteen: the
    // rounding is the same one a refinement level gets.
    CHECK_EQ(hdclaude::EdgeTessellationRate(32.0f, 4.0f), 8);
    // And anything above a power of two goes to the next one.
    CHECK_EQ(hdclaude::EdgeTessellationRate(33.0f, 4.0f), 16);
    CHECK_EQ(hdclaude::EdgeTessellationRate(5.0f, 4.0f), 2);
    // Bounded, so one face cannot ask for more than anything has a chance to
    // refuse.
    CHECK_EQ(hdclaude::EdgeTessellationRate(1.0e9f, 1.0f), hdclaude::kMaxEdgeRate);

    // A level and a rate are one statement in two units, and the conversion is
    // named because mixing them up is quiet. An off-screen floor given as a
    // level and used as a rate held geometry one level coarser than asked,
    // which is indistinguishable from geometry that is far away.
    CHECK_EQ(hdclaude::EdgeRateForLevel(0), 1);
    CHECK_EQ(hdclaude::EdgeRateForLevel(1), 2);
    CHECK_EQ(hdclaude::EdgeRateForLevel(3), 8);
    CHECK_EQ(hdclaude::EdgeRateForLevel(6), 64);
    CHECK_EQ(hdclaude::EdgeRateForLevel(30), hdclaude::kMaxEdgeRate);
    CHECK_EQ(hdclaude::EdgeRateForLevel(-1), 1);

    // And the two agree about what a level means: an edge covering 2^L times
    // the target is exactly level L's worth of halvings.
    for (int level = 0; level <= 6; ++level) {
        const float length = 4.0f * static_cast<float>(1 << level);
        CHECK_EQ(hdclaude::EdgeTessellationRate(length, 4.0f),
                 hdclaude::EdgeRateForLevel(level));
    }
}

/// A quad tessellated at four independent rates covers its domain exactly
/// once, and its boundary is cut exactly where the rates say.
///
/// Those two properties are the whole contract. The first is what makes the
/// face itself sound; the second is what makes it agree with its neighbours,
/// because a neighbour computes the same rate for the shared edge from the
/// same two endpoints and so samples it at the same parameters.
void TestQuadTessellationCoversItsDomain()
{
    using hdclaude::QuadTessellation;
    using hdclaude::TessellateQuad;

    // The degenerate case first: every side one segment is two triangles over
    // four corners and nothing else.
    {
        const int rates[4] = {1, 1, 1, 1};
        const QuadTessellation mesh = TessellateQuad(rates);
        CHECK(mesh.Valid());
        CHECK_EQ(mesh.SampleCount(), std::size_t(4));
        CHECK_EQ(mesh.TriangleCount(), std::size_t(2));
        bool degenerate = false;
        CHECK_NEAR(TessellationArea(mesh, &degenerate), 1.0, 1e-6);
        CHECK(!degenerate);
    }

    // A long thin face is cut along its length and not as finely across.
    {
        const int rates[4] = {2, 128, 2, 128};
        CHECK_EQ(TessellateQuad(rates).TriangleCount(), std::size_t(512));
        CHECK_EQ(hdclaude::QuadTriangleCount(rates), std::size_t(512));
    }

    // Every combination of rates up to eight, which is 4096 quads and covers
    // every ordering of finer and coarser sides there is.
    const int choices[] = {1, 2, 4, 8, 3, 5};
    std::size_t checked = 0;
    double worstArea = 0.0;
    bool anyDegenerate = false;
    bool anyOutOfRange = false;
    bool anyBadIndex = false;
    for (const int a : choices) {
        for (const int b : choices) {
            for (const int c : choices) {
                for (const int d : choices) {
                    const int rates[4] = {a, b, c, d};
                    const QuadTessellation mesh = TessellateQuad(rates);
                    if (!mesh.Valid()) {
                        anyBadIndex = true;
                        continue;
                    }
                    if (mesh.TriangleCount() !=
                        hdclaude::QuadTriangleCount(rates)) {
                        anyBadIndex = true;
                    }
                    bool degenerate = false;
                    worstArea = std::max(
                        worstArea,
                        std::fabs(TessellationArea(mesh, &degenerate) - 1.0));
                    anyDegenerate = anyDegenerate || degenerate;

                    for (const float value : mesh.uv) {
                        if (!(value >= 0.0f && value <= 1.0f)) {
                            anyOutOfRange = true;
                        }
                    }
                    for (const std::uint32_t index : mesh.indices) {
                        if (index >= mesh.SampleCount()) {
                            anyBadIndex = true;
                        }
                    }

                    // The boundary, sample by sample, is where the rates put
                    // it. This is the half of the contract a neighbour relies
                    // on, so it is asserted against the arithmetic rather than
                    // against a count.
                    const float corners[4][2] = {
                        {0, 0}, {1, 0}, {1, 1}, {0, 1}};
                    std::size_t at = 0;
                    for (int side = 0; side < 4; ++side) {
                        for (int step = 0; step < rates[side]; ++step, ++at) {
                            const float t = static_cast<float>(step) /
                                            static_cast<float>(rates[side]);
                            const float* from = corners[side];
                            const float* to = corners[(side + 1) % 4];
                            const float u = from[0] + (to[0] - from[0]) * t;
                            const float v = from[1] + (to[1] - from[1]) * t;
                            if (std::fabs(mesh.uv[at * 2 + 0] - u) > 1e-6f ||
                                std::fabs(mesh.uv[at * 2 + 1] - v) > 1e-6f) {
                                anyOutOfRange = true;
                            }
                        }
                    }
                    if (at != mesh.BoundarySampleCount()) {
                        anyBadIndex = true;
                    }
                    ++checked;
                }
            }
        }
    }
    std::printf("  quad tessellation: %zu rate combinations, worst area error "
                "%.3e\n",
                checked, worstArea);
    CHECK_EQ(checked, std::size_t(1296));
    // Exactly once: not 0.999 and not 1.001, because a gap and an overlap are
    // both defects and neither has a tolerance worth granting.
    CHECK(worstArea < 1e-6);
    CHECK(!anyDegenerate);
    CHECK(!anyOutOfRange);
    CHECK(!anyBadIndex);
}

/// Two faces sharing an edge cut it identically, which is what closes the
/// seam between them.
///
/// Asserted the way it actually happens: one quad has the shared edge as its
/// side 1 and the other has it as its side 3 reversed, and the parameters they
/// sample have to be the same set. A tessellator that derived its boundary
/// from anything but the edge's own rate would fail this whatever else it got
/// right.
void TestQuadTessellationAgreesWithItsNeighbour()
{
    // The shared edge's rate is 8; everything else about the two faces
    // differs, which is the point.
    const int left[4] = {2, 8, 4, 1};
    const int right[4] = {16, 2, 1, 8};

    const hdclaude::QuadTessellation a = hdclaude::TessellateQuad(left);
    const hdclaude::QuadTessellation b = hdclaude::TessellateQuad(right);
    CHECK(a.Valid() && b.Valid());
    if (!a.Valid() || !b.Valid()) {
        return;
    }

    // Side 1 of the left quad: u = 1, v climbing.
    std::vector<float> mine;
    std::size_t at = static_cast<std::size_t>(left[0]);
    for (int step = 0; step < left[1]; ++step, ++at) {
        CHECK(std::fabs(a.uv[at * 2 + 0] - 1.0f) < 1e-6f);
        mine.push_back(a.uv[at * 2 + 1]);
    }
    mine.push_back(1.0f);  // the corner the next side owns

    // Side 3 of the right quad: u = 0, v falling.
    std::vector<float> theirs;
    at = static_cast<std::size_t>(right[0] + right[1] + right[2]);
    for (int step = 0; step < right[3]; ++step, ++at) {
        CHECK(std::fabs(b.uv[at * 2 + 0]) < 1e-6f);
        theirs.push_back(b.uv[at * 2 + 1]);
    }
    theirs.push_back(0.0f);
    std::sort(theirs.begin(), theirs.end());

    CHECK_EQ(mine.size(), theirs.size());
    float worst = 0.0f;
    for (std::size_t i = 0; i < mine.size() && i < theirs.size(); ++i) {
        worst = std::max(worst, std::fabs(mine[i] - theirs[i]));
    }
    std::printf("  quad seam: %zu samples each, worst disagreement %.3e\n",
                mine.size(), worst);
    CHECK(worst < 1e-6f);
}

/// The sphere cage is a sphere, and it is laid out the way OpenUSD lays one
/// out.
///
/// The layout is asserted rather than merely produced because it is a
/// compatibility claim: at the default density this has to be the cage
/// hdClaude has always traced, so that adding texture coordinates changes the
/// coordinates and nothing else.
void TestSphereMeshIsASphere()
{
    using hdclaude::GenerateSphereMesh;
    using hdclaude::SphereMesh;

    // OpenUSD's `_SphereToMesh` is ten by ten: nine rings of ten points plus
    // two poles, and ten quads in each of eight strips plus a ten-triangle fan
    // at each pole.
    CHECK_EQ(hdclaude::SphereMeshPointCount(10, 10), std::size_t(92));
    CHECK_EQ(hdclaude::SphereMeshFaceCount(10, 10), std::size_t(100));

    const float radius = 2.5f;
    const SphereMesh mesh = GenerateSphereMesh(10, 10, radius);
    CHECK(mesh.Valid());
    CHECK_EQ(mesh.PointCount(), std::size_t(92));
    CHECK_EQ(mesh.FaceCount(), std::size_t(100));

    // Every point is on the sphere. This is the one assertion that cannot be
    // satisfied by a plausible-looking blob.
    float worst = 0.0f;
    for (std::size_t i = 0; i < mesh.PointCount(); ++i) {
        const float x = mesh.points[i * 3 + 0];
        const float y = mesh.points[i * 3 + 1];
        const float z = mesh.points[i * 3 + 2];
        worst = std::max(worst,
                         std::fabs(std::sqrt(x * x + y * y + z * z) - radius));
    }
    std::printf("  sphere cage: 92 points, worst radius error %.3e\n", worst);
    CHECK(worst < 1.0e-5f);

    // The poles are first and last, on Z, which is where UsdGeomSphere puts
    // them and what the face indices below assume.
    CHECK(std::fabs(mesh.points[0]) < 1e-6f);
    CHECK(std::fabs(mesh.points[1]) < 1e-6f);
    CHECK(std::fabs(mesh.points[2] + radius) < 1e-5f);
    const std::size_t top = mesh.PointCount() - 1;
    CHECK(std::fabs(mesh.points[top * 3 + 0]) < 1e-6f);
    CHECK(std::fabs(mesh.points[top * 3 + 1]) < 1e-6f);
    CHECK(std::fabs(mesh.points[top * 3 + 2] - radius) < 1e-5f);

    // Twenty triangles at the poles and eighty quads between them, and every
    // index names a point that exists.
    std::size_t triangles = 0;
    std::size_t quads = 0;
    std::size_t corners = 0;
    for (const int count : mesh.faceVertexCounts) {
        if (count == 3) ++triangles;
        if (count == 4) ++quads;
        corners += static_cast<std::size_t>(count);
    }
    CHECK_EQ(triangles, std::size_t(20));
    CHECK_EQ(quads, std::size_t(80));
    CHECK_EQ(mesh.faceVertexIndices.size(), corners);
    CHECK_EQ(mesh.faceVaryingUvs.size(), corners * 2);
    bool inRange = true;
    for (const int index : mesh.faceVertexIndices) {
        inRange = inRange && index >= 0 &&
                  static_cast<std::size_t>(index) < mesh.PointCount();
    }
    CHECK(inRange);

    // A sphere with the fewest divisions it can have is two fans back to back
    // and no quads at all, which is the case an off-by-one in the strip loop
    // turns into a crash or an empty mesh.
    const SphereMesh smallest = GenerateSphereMesh(3, 2, 1.0);
    CHECK(smallest.Valid());
    CHECK_EQ(smallest.FaceCount(), std::size_t(6));
    CHECK_EQ(smallest.PointCount(), std::size_t(5));

    // Below the minimum it refuses rather than producing something degenerate.
    CHECK(!GenerateSphereMesh(2, 2, 1.0).Valid());
    CHECK(!GenerateSphereMesh(3, 1, 1.0).Valid());
}

/// The seam closes, which is the whole reason the coordinates are per corner.
///
/// A sphere's longitude wraps, so the vertex carrying u = 0 is the same vertex
/// that ought to carry u = 1. A vertex-interpolated coordinate can only say
/// one of those, and the last column of faces would then run the texture
/// backwards across the entire map.
void TestSphereMeshCoordinatesCloseTheSeam()
{
    const hdclaude::SphereMesh mesh = hdclaude::GenerateSphereMesh(10, 10, 1.0);
    CHECK(mesh.Valid());
    if (!mesh.Valid()) {
        return;
    }

    float lowU = 2.0f;
    float highU = -1.0f;
    float lowV = 2.0f;
    float highV = -1.0f;
    for (std::size_t i = 0; i * 2 + 1 < mesh.faceVaryingUvs.size(); ++i) {
        lowU = std::min(lowU, mesh.faceVaryingUvs[i * 2 + 0]);
        highU = std::max(highU, mesh.faceVaryingUvs[i * 2 + 0]);
        lowV = std::min(lowV, mesh.faceVaryingUvs[i * 2 + 1]);
        highV = std::max(highV, mesh.faceVaryingUvs[i * 2 + 1]);
    }
    std::printf("  sphere uvs: u %.3f..%.3f, v %.3f..%.3f\n", lowU, highU, lowV,
                highV);
    // The map is covered once, corner to corner: the poles reach v = 0 and
    // v = 1, and the seam reaches u = 1.
    CHECK(std::fabs(lowU) < 1e-6f);
    CHECK(std::fabs(highU - 1.0f) < 1e-6f);
    CHECK(std::fabs(lowV) < 1e-6f);
    CHECK(std::fabs(highV - 1.0f) < 1e-6f);

    // And the seam is closed rather than merely reaching one: some corner
    // refers to a *first-column* vertex while carrying u = 1. That pair --
    // one vertex, two coordinates -- is the thing vertex interpolation cannot
    // express, so finding it is finding the seam.
    bool wrapped = false;
    std::size_t corner = 0;
    for (const int count : mesh.faceVertexCounts) {
        for (int i = 0; i < count; ++i, ++corner) {
            const int index = mesh.faceVertexIndices[corner];
            const float u = mesh.faceVaryingUvs[corner * 2 + 0];
            // The first column of every ring: point 1 starts ring one, and the
            // columns repeat every ten points from there.
            const bool firstColumn = index > 0 &&
                                     index < static_cast<int>(
                                                 mesh.PointCount() - 1) &&
                                     ((index - 1) % 10) == 0;
            if (firstColumn && std::fabs(u - 1.0f) < 1e-6f) {
                wrapped = true;
            }
        }
    }
    CHECK(wrapped);
}

/// A camera move is not a reason to refine again.
///
/// The rule Paolo asked for, and the one thing about this feature that is a
/// policy rather than a projection: published geometry is what acceleration
/// structures are built over and what the accumulated film depends on, so a
/// level that followed the camera would rebuild both on every viewport nudge.
/// The view is sampled when there is none, when a refinement setting changes
/// -- a retessellate being one of those settings -- and otherwise only when
/// following was asked for.
void TestTessellationViewIsSampledNotFollowed()
{
    // Nothing at all happens when the level is not adaptive, however much the
    // camera moves and whatever the settings do.
    CHECK(!hdclaude::ShouldSampleView(/*adaptive=*/false, /*haveView=*/false,
                                      /*settingsChanged=*/true,
                                      /*followCamera=*/true));

    // The first frame: there is nothing to derive from yet.
    CHECK(hdclaude::ShouldSampleView(true, false, false, false));

    // A refinement setting changed -- the level, the target, the off-screen
    // floor, or a retessellate, which is a setting like the others.
    CHECK(hdclaude::ShouldSampleView(true, true, true, false));

    // And the case the whole design turns on: a view already exists, nothing
    // was asked for, and following is off. The camera may have moved anywhere;
    // the answer is no.
    CHECK(!hdclaude::ShouldSampleView(true, true, false, false));

    // Unless following was turned on, which is a setting of its own.
    CHECK(hdclaude::ShouldSampleView(true, true, false, true));
}

/// A perspective world-to-clip for a camera at the origin looking down -Z,
/// column-major as GLSL reads it. The OpenGL form, which is what a USD host
/// hands over.
void MakeWorldToClip(float near, float far, float f, float aspect, float m[16])
{
    for (int i = 0; i < 16; ++i) {
        m[i] = 0.0f;
    }
    m[0] = f / aspect;                       // column 0
    m[5] = f;                                // column 1
    m[10] = (far + near) / (near - far);     // column 2
    m[11] = -1.0f;
    m[14] = 2.0f * far * near / (near - far);  // column 3
}

hdclaude::TessellationView ViewAt(float eyeZ, std::uint32_t pixelHeight,
                                  float tanHalfFov)
{
    hdclaude::TessellationView view;
    view.cameraToWorld[12] = 0.0f;
    view.cameraToWorld[13] = 0.0f;
    view.cameraToWorld[14] = eyeZ;
    view.tanHalfFov = tanHalfFov;
    view.pixelHeight = pixelHeight;
    view.valid = true;
    return view;
}

/// The projection a tessellation level is chosen from is a pinhole, and can be
/// read off by hand.
void TestTessellationProjectionIsThePinhole()
{
    const hdclaude::TessellationView view = ViewAt(0.0f, 1000, 0.5f);

    // The frame spans 2 * d * tanHalfFov world units vertically, so at ten
    // units it is ten units tall and a thousand pixels: a hundred pixels to
    // the unit.
    CHECK_NEAR(hdclaude::PixelsPerWorldUnit(view, 10.0f), 100.0, 1e-4);
    CHECK_NEAR(hdclaude::PixelsPerWorldUnit(view, 100.0f), 10.0, 1e-4);
    // No distance, no projection -- and no crash.
    CHECK_EQ(hdclaude::PixelsPerWorldUnit(view, 0.0f), 0.0f);

    // An orthographic view five units tall at a thousand pixels is two
    // hundred pixels to the unit, near or far.
    hdclaude::TessellationView ortho = ViewAt(0.0f, 1000, 0.0f);
    ortho.orthographicHalfHeight = 2.5f;
    CHECK_NEAR(hdclaude::PixelsPerWorldUnit(ortho, 1.0f), 200.0, 1e-4);
    CHECK_NEAR(hdclaude::PixelsPerWorldUnit(ortho, 100.0f), 200.0, 1e-4);
    CHECK_NEAR(hdclaude::PixelsPerWorldUnit(ortho, 0.0f), 200.0, 1e-4);

    const float low[3] = {-1.0f, -1.0f, -1.0f};
    const float high[3] = {1.0f, 1.0f, 1.0f};
    // Eye at +11 on Z, the box reaching +1: ten units between them.
    CHECK_NEAR(hdclaude::DistanceToBounds(ViewAt(11.0f, 1000, 0.5f), low, high),
               10.0, 1e-5);
    // An eye inside the box is as close as an eye can be, which is zero and
    // not the distance to a corner.
    CHECK_EQ(hdclaude::DistanceToBounds(ViewAt(0.0f, 1000, 0.5f), low, high),
             0.0f);
}

/// The level is the one that brings a refined edge to the target pixel length,
/// and ten times the distance is three levels coarser.
void TestTessellationLevelFollowsProjectedSize()
{
    hdclaude::TessellationLimits limits;
    limits.maxLevel = 10;
    limits.minLevel = 0;
    limits.targetEdgePixels = 4.0f;
    limits.maxRefinedFaces = 1u << 30;

    hdclaude::TessellationRequest request;
    request.boundsMin[0] = request.boundsMin[1] = request.boundsMin[2] = -1.0f;
    request.boundsMax[0] = request.boundsMax[1] = request.boundsMax[2] = 1.0f;
    request.coarseEdgeLength = 1.0f;
    request.coarseFaceCount = 1;
    request.facesPerLevel = 4;

    // Ten units away at a hundred pixels to the unit: a one-unit edge covers a
    // hundred pixels, and reaching four needs a factor of 25, which is between
    // sixteen and thirty-two -- five halvings.
    const hdclaude::TessellationChoice near =
        hdclaude::ChooseTessellation(ViewAt(11.0f, 1000, 0.5f), request, limits);
    std::printf("  tessellation: 10 units -> level %d\n", near.level);
    CHECK_EQ(near.level, 5);
    CHECK(!near.offScreen);
    CHECK(!near.budgetClamped);

    // Ten times further is a tenth the pixels, so the ratio falls from 25 to
    // 2.5: two halvings instead of five.
    const hdclaude::TessellationChoice far =
        hdclaude::ChooseTessellation(ViewAt(101.0f, 1000, 0.5f), request, limits);
    std::printf("  tessellation: 100 units -> level %d\n", far.level);
    CHECK_EQ(far.level, 2);

    // Far enough that a whole coarse edge is already inside the target, and
    // the answer is the control cage.
    const hdclaude::TessellationChoice tiny =
        hdclaude::ChooseTessellation(ViewAt(1001.0f, 1000, 0.5f), request, limits);
    CHECK_EQ(tiny.level, 0);

    // A ratio that is exactly a power of two answers exactly that power, not
    // one more: at 32 units an edge covers 31.25 px... so ask for it directly
    // by moving the target instead, which is the same arithmetic without a
    // distance that has to come out round.
    hdclaude::TessellationLimits exact = limits;
    exact.targetEdgePixels = 100.0f / 8.0f;  // ratio exactly 8 at ten units
    const hdclaude::TessellationChoice power =
        hdclaude::ChooseTessellation(ViewAt(11.0f, 1000, 0.5f), request, exact);
    CHECK_EQ(power.level, 3);

    // The floor holds a mesh in the frustum above the control cage when the
    // caller asks it to, and the ceiling is reported rather than silently
    // becoming the answer.
    hdclaude::TessellationLimits floored = limits;
    floored.minLevel = 2;
    CHECK_EQ(hdclaude::ChooseTessellation(ViewAt(1001.0f, 1000, 0.5f), request,
                                          floored)
                 .level,
             2);

    hdclaude::TessellationLimits capped = limits;
    capped.maxLevel = 3;
    const hdclaude::TessellationChoice clamped =
        hdclaude::ChooseTessellation(ViewAt(11.0f, 1000, 0.5f), request, capped);
    CHECK_EQ(clamped.level, 3);
    CHECK_EQ(clamped.requested, 5);
    CHECK(clamped.ceilingClamped);
}

/// Geometry outside the frustum is held at a floor, never dropped to its cage.
///
/// A path tracer sees what the camera does not -- in a mirror, through glass,
/// as a shadow, in every indirect bounce -- so the saving off-screen is a
/// reduction and not a cull.
void TestTessellationHoldsOffScreenGeometryAtAFloor()
{
    hdclaude::TessellationView view = ViewAt(0.0f, 1000, 0.5f);
    MakeWorldToClip(0.1f, 1000.0f, 2.0f, 1.0f, view.worldToClip);
    view.hasClip = true;

    hdclaude::TessellationLimits limits;
    limits.maxLevel = 10;
    limits.offScreenLevel = 1;
    limits.targetEdgePixels = 4.0f;
    limits.maxRefinedFaces = 1u << 30;

    hdclaude::TessellationRequest request;
    request.coarseEdgeLength = 1.0f;
    request.coarseFaceCount = 1;
    request.facesPerLevel = 4;

    // In front of the camera, which looks down -Z.
    const float inFrontMin[3] = {-1.0f, -1.0f, -11.0f};
    const float inFrontMax[3] = {1.0f, 1.0f, -9.0f};
    std::copy(inFrontMin, inFrontMin + 3, request.boundsMin);
    std::copy(inFrontMax, inFrontMax + 3, request.boundsMax);
    CHECK(!hdclaude::BoundsAreOffScreen(view, request.boundsMin,
                                        request.boundsMax));
    const hdclaude::TessellationChoice visible =
        hdclaude::ChooseTessellation(view, request, limits);
    CHECK(!visible.offScreen);
    CHECK(visible.level > limits.offScreenLevel);

    // Behind the camera: outside the near plane, and every bit as able to
    // appear in a reflection.
    const float behindMin[3] = {-1.0f, -1.0f, 9.0f};
    const float behindMax[3] = {1.0f, 1.0f, 11.0f};
    std::copy(behindMin, behindMin + 3, request.boundsMin);
    std::copy(behindMax, behindMax + 3, request.boundsMax);
    CHECK(hdclaude::BoundsAreOffScreen(view, request.boundsMin,
                                       request.boundsMax));
    const hdclaude::TessellationChoice behind =
        hdclaude::ChooseTessellation(view, request, limits);
    CHECK(behind.offScreen);
    CHECK_EQ(behind.level, 1);

    // Off to the side, past the right plane.
    const float asideMin[3] = {999.0f, -1.0f, -11.0f};
    const float asideMax[3] = {1001.0f, 1.0f, -9.0f};
    std::copy(asideMin, asideMin + 3, request.boundsMin);
    std::copy(asideMax, asideMax + 3, request.boundsMax);
    CHECK(hdclaude::BoundsAreOffScreen(view, request.boundsMin,
                                       request.boundsMax));

    // A view with no projection cannot show anything to be outside it, and
    // says so rather than guessing.
    hdclaude::TessellationView unprojected = ViewAt(0.0f, 1000, 0.5f);
    CHECK(!hdclaude::BoundsAreOffScreen(unprojected, request.boundsMin,
                                        request.boundsMax));
}

/// The face budget is what "there is a limit" honestly looks like.
void TestTessellationBudgetOverridesTheCeiling()
{
    CHECK_EQ(hdclaude::RefinedFaceCount(1000, 4, 0), std::size_t(1000));
    CHECK_EQ(hdclaude::RefinedFaceCount(1000, 4, 3), std::size_t(64000));
    // Saturating rather than wrapping: a count that wrapped would fit any
    // budget, which is the one answer that must never come back.
    CHECK_EQ(hdclaude::RefinedFaceCount(std::size_t(1) << 60, 4, 8),
             std::numeric_limits<std::size_t>::max());

    hdclaude::TessellationLimits limits;
    limits.maxLevel = 10;
    limits.targetEdgePixels = 4.0f;
    limits.maxRefinedFaces = 100000;

    hdclaude::TessellationRequest request;
    request.boundsMin[0] = request.boundsMin[1] = request.boundsMin[2] = -1.0f;
    request.boundsMax[0] = request.boundsMax[1] = request.boundsMax[2] = 1.0f;
    request.coarseEdgeLength = 1.0f;
    request.coarseFaceCount = 1000;
    request.facesPerLevel = 4;

    // The projection asks for five, which would be 1,024,000 faces. Three fits
    // in the budget at 64,000 and four does not at 256,000.
    const hdclaude::TessellationChoice choice =
        hdclaude::ChooseTessellation(ViewAt(11.0f, 1000, 0.5f), request, limits);
    std::printf("  tessellation: wanted level %d, budget gave %d\n",
                choice.requested, choice.level);
    CHECK_EQ(choice.requested, 5);
    CHECK_EQ(choice.level, 3);
    CHECK(choice.budgetClamped);
}

/// A view that says nothing gives back the uniform answer, not the cage.
void TestTessellationWithoutAViewIsUniform()
{
    hdclaude::TessellationLimits limits;
    limits.maxLevel = 4;

    hdclaude::TessellationRequest request;
    request.coarseEdgeLength = 1.0f;
    request.coarseFaceCount = 1;

    hdclaude::TessellationView none;  // valid defaults to false
    const hdclaude::TessellationChoice choice =
        hdclaude::ChooseTessellation(none, request, limits);
    CHECK_EQ(choice.level, 4);
    CHECK_EQ(choice.requested, 4);

    // A mesh that cannot say how long its edges are is in the same position:
    // the level it would have had, rather than a downgrade nobody asked for.
    hdclaude::TessellationRequest sizeless;
    sizeless.coarseFaceCount = 1;
    CHECK_EQ(hdclaude::ChooseTessellation(ViewAt(11.0f, 1000, 0.5f), sizeless,
                                          limits)
                 .level,
             4);
}

// ---------------------------------------------------------------------------
// Gaussian splats
// ---------------------------------------------------------------------------

/// Rotate a vector by a quaternion the long way, as q v q*.
///
/// Written out rather than taken from a matrix on purpose: the implementation
/// under test builds a matrix from the same quaternion, and a test that used
/// that matrix would assert only that the code agrees with itself.
void RotateByQuaternion(const float q[4], const double v[3], double out[3])
{
    const double w = q[0], x = q[1], y = q[2], z = q[3];
    // t = q * (0, v)
    const double tw = -(x * v[0] + y * v[1] + z * v[2]);
    const double tx = w * v[0] + y * v[2] - z * v[1];
    const double ty = w * v[1] + z * v[0] - x * v[2];
    const double tz = w * v[2] + x * v[1] - y * v[0];
    // out = t * conjugate(q), imaginary part only, over the squared norm --
    // which is what rotation by a quaternion means when the quaternion has not
    // been normalised, and the splat builder normalises its own.
    const double squaredNorm = w * w + x * x + y * y + z * z;
    const double inverse = squaredNorm > 0.0 ? 1.0 / squaredNorm : 1.0;
    out[0] = (tw * -x + tx * w + ty * -z - tz * -y) * inverse;
    out[1] = (tw * -y + ty * w + tz * -x - tx * -z) * inverse;
    out[2] = (tw * -z + tz * w + tx * -y - ty * -x) * inverse;
}

Splat OneSplat(const float center[3], const float quaternion[4],
               const float scale[3], float opacity,
               SplatKernel kernel = SplatKernel::GaussianEllipsoid)
{
    SplatCloudSource source;
    source.kernel = kernel;
    source.positions = {center[0], center[1], center[2]};
    source.orientations = {quaternion[0], quaternion[1], quaternion[2],
                           quaternion[3]};
    source.scales = {scale[0], scale[1], scale[2]};
    source.opacities = {opacity};
    source.sphericalHarmonicsDegree = 0;
    source.sphericalHarmonics = {1.0f, 1.0f, 1.0f};
    const SplatCloud cloud = BuildSplatCloud(source);
    return cloud.Valid() ? cloud.splats[0] : Splat{};
}

/// One basis function, by asking for a radiance whose only coefficient is it.
double Harmonic(int index, int degree, const double direction[3])
{
    std::vector<float> coefficients(
        SphericalHarmonicsCoefficientCount(degree) * 3, 0.0f);
    coefficients[static_cast<std::size_t>(index) * 3] = 1.0f;
    const float unit[3] = {static_cast<float>(direction[0]),
                           static_cast<float>(direction[1]),
                           static_cast<float>(direction[2])};
    float rgb[3];
    EvaluateSphericalHarmonics(coefficients.data(), degree, unit, rgb);
    return rgb[0];
}

void TestSphericalHarmonicsAreOrthonormal()
{
    // The instrument the rest of the radiance work rests on. A basis that is
    // merely close to orthonormal produces a radiance that is merely close to
    // the one the asset authored, in a way no picture reveals: the error is a
    // smooth tint that varies with view direction.
    //
    // Integrated on a product rule in (cos theta, phi), which is the measure
    // the sphere's area element already is, so no Jacobian is involved.
    const int degree = 3;
    const int functions =
        static_cast<int>(SphericalHarmonicsCoefficientCount(degree));
    const int zSteps = 300;
    const int phiSteps = 600;
    const double dz = 2.0 / zSteps;
    const double dphi = 2.0 * 3.14159265358979323846 / phiSteps;

    std::vector<double> integral(
        static_cast<std::size_t>(functions) * functions, 0.0);
    std::vector<double> value(static_cast<std::size_t>(functions), 0.0);

    for (int iz = 0; iz < zSteps; ++iz) {
        const double z = -1.0 + (iz + 0.5) * dz;
        const double sinTheta = std::sqrt(std::max(0.0, 1.0 - z * z));
        for (int ip = 0; ip < phiSteps; ++ip) {
            const double phi = (ip + 0.5) * dphi;
            const double direction[3] = {sinTheta * std::cos(phi),
                                         sinTheta * std::sin(phi), z};
            for (int i = 0; i < functions; ++i) {
                value[static_cast<std::size_t>(i)] =
                    Harmonic(i, degree, direction);
            }
            for (int i = 0; i < functions; ++i) {
                for (int j = 0; j < functions; ++j) {
                    integral[static_cast<std::size_t>(i) * functions + j] +=
                        value[static_cast<std::size_t>(i)] *
                        value[static_cast<std::size_t>(j)] * dz * dphi;
                }
            }
        }
    }

    for (int i = 0; i < functions; ++i) {
        for (int j = 0; j < functions; ++j) {
            const double expected = i == j ? 1.0 : 0.0;
            CHECK_NEAR(integral[static_cast<std::size_t>(i) * functions + j],
                       expected, 3.0e-3);
        }
    }
}

void TestSphericalHarmonicsMatchTheirClosedForms()
{
    // The published real spherical harmonics, Condon-Shortley phase included,
    // as every 3D Gaussian splatting implementation writes them. Checked
    // against the closed forms rather than against a golden output, so a change
    // of convention here is a failure rather than a new baseline.
    const double c0 = 0.28209479177387814;
    const double c1 = 0.4886025119029199;
    const double c2[5] = {1.0925484305920792, -1.0925484305920792,
                          0.31539156525252005, -1.0925484305920792,
                          0.5462742152960396};
    const double c3[7] = {-0.5900435899266435, 2.890611442640554,
                          -0.4570457994644658, 0.3731763325901154,
                          -0.4570457994644658, 1.445305721320277,
                          -0.5900435899266435};

    const double directions[4][3] = {
        {0.0, 0.0, 1.0},
        {0.6, 0.0, 0.8},
        {-0.36, 0.48, 0.8},
        {0.4242640687, -0.5656854249, -0.7071067812}};

    // The tolerance is float precision, because that is what the API returns:
    // the basis is evaluated in double and the radiance handed back in float.
    for (const auto& d : directions) {
        const double x = d[0], y = d[1], z = d[2];
        const double xx = x * x, yy = y * y, zz = z * z;
        const double xy = x * y, yz = y * z, xz = x * z;

        CHECK_NEAR(Harmonic(0, 3, d), c0, 2.0e-6);

        CHECK_NEAR(Harmonic(1, 3, d), -c1 * y, 2.0e-6);
        CHECK_NEAR(Harmonic(2, 3, d), c1 * z, 2.0e-6);
        CHECK_NEAR(Harmonic(3, 3, d), -c1 * x, 2.0e-6);

        CHECK_NEAR(Harmonic(4, 3, d), c2[0] * xy, 2.0e-6);
        CHECK_NEAR(Harmonic(5, 3, d), c2[1] * yz, 2.0e-6);
        CHECK_NEAR(Harmonic(6, 3, d), c2[2] * (2.0 * zz - xx - yy), 2.0e-6);
        CHECK_NEAR(Harmonic(7, 3, d), c2[3] * xz, 2.0e-6);
        CHECK_NEAR(Harmonic(8, 3, d), c2[4] * (xx - yy), 2.0e-6);

        CHECK_NEAR(Harmonic(9, 3, d), c3[0] * y * (3.0 * xx - yy), 2.0e-6);
        CHECK_NEAR(Harmonic(10, 3, d), c3[1] * xy * z, 2.0e-6);
        CHECK_NEAR(Harmonic(11, 3, d), c3[2] * y * (4.0 * zz - xx - yy), 2.0e-6);
        CHECK_NEAR(Harmonic(12, 3, d),
                   c3[3] * z * (2.0 * zz - 3.0 * xx - 3.0 * yy), 2.0e-6);
        CHECK_NEAR(Harmonic(13, 3, d), c3[4] * x * (4.0 * zz - xx - yy), 2.0e-6);
        CHECK_NEAR(Harmonic(14, 3, d), c3[5] * z * (xx - yy), 2.0e-6);
        CHECK_NEAR(Harmonic(15, 3, d), c3[6] * x * (xx - 3.0 * yy), 2.0e-6);
    }
}

void TestSphericalHarmonicsFallbackIsTheSchemasDcSignal()
{
    // UsdVolParticleFieldSphericalHarmonicsAttributeAPI says a discarded or
    // absent coefficient array should behave as "a SH coefficient corresponding
    // to a DC signal of (0.5, 0.5, 0.5), with degree 0". That pins the basis
    // normalisation, so it is asserted rather than assumed.
    const float dc = SphericalHarmonicsFallbackCoefficient();
    CHECK_NEAR(dc, std::sqrt(3.14159265358979323846), 1.0e-6);

    const float coefficients[3] = {dc, dc, dc};
    const float directions[5][3] = {{0.0f, 0.0f, 1.0f},
                                    {0.0f, 0.0f, -1.0f},
                                    {1.0f, 0.0f, 0.0f},
                                    {0.0f, -1.0f, 0.0f},
                                    {0.577f, 0.577f, 0.577f}};
    for (const auto& direction : directions) {
        float rgb[3];
        EvaluateSphericalHarmonics(coefficients, 0, direction, rgb);
        CHECK_NEAR(rgb[0], 0.5, 1.0e-6);
        CHECK_NEAR(rgb[1], 0.5, 1.0e-6);
        CHECK_NEAR(rgb[2], 0.5, 1.0e-6);
    }
}

void TestSplatKernelIsUnitSigmaOnItsOwnAxes()
{
    // The specification's kernel: standard deviation 1 in the kernel's own
    // space, so one scale along a principal axis is one sigma whatever the
    // scale's magnitude, and the 3-sigma point is where the support ends.
    const float center[3] = {2.0f, -1.0f, 0.5f};
    // 40 degrees about a slanted axis, so no principal axis is a world axis.
    const double angle = 40.0 * 3.14159265358979323846 / 180.0;
    const double axis[3] = {0.4082482905, 0.8164965809, 0.4082482905};
    const float quaternion[4] = {
        static_cast<float>(std::cos(angle * 0.5)),
        static_cast<float>(axis[0] * std::sin(angle * 0.5)),
        static_cast<float>(axis[1] * std::sin(angle * 0.5)),
        static_cast<float>(axis[2] * std::sin(angle * 0.5))};
    const float scale[3] = {0.4f, 0.05f, 1.7f};
    const Splat splat = OneSplat(center, quaternion, scale, 1.0f);

    CHECK_NEAR(
        SplatKernelResponse(splat, SplatKernel::GaussianEllipsoid, center), 1.0,
        1.0e-6);

    for (int principal = 0; principal < 3; ++principal) {
        double unit[3] = {0.0, 0.0, 0.0};
        unit[principal] = 1.0;
        double rotated[3];
        RotateByQuaternion(quaternion, unit, rotated);

        for (const double sigmas : {1.0, -1.0, 2.0, 3.0}) {
            const float point[3] = {
                static_cast<float>(center[0] +
                                   sigmas * scale[principal] * rotated[0]),
                static_cast<float>(center[1] +
                                   sigmas * scale[principal] * rotated[1]),
                static_cast<float>(center[2] +
                                   sigmas * scale[principal] * rotated[2])};
            CHECK_NEAR(SplatKernelResponse(
                           splat, SplatKernel::GaussianEllipsoid, point),
                       std::exp(-0.5 * sigmas * sigmas), 1.0e-5);
        }

        // Just past the support the field is exactly zero, at the radius the
        // specification names rather than at one chosen here.
        const double beyond =
            SplatSupportRadius(SplatKernel::GaussianEllipsoid) + 1.0e-3;
        const float outside[3] = {
            static_cast<float>(center[0] +
                               beyond * scale[principal] * rotated[0]),
            static_cast<float>(center[1] +
                               beyond * scale[principal] * rotated[1]),
            static_cast<float>(center[2] +
                               beyond * scale[principal] * rotated[2])};
        CHECK_EQ(
            SplatKernelResponse(splat, SplatKernel::GaussianEllipsoid, outside),
            0.0f);
    }
}

void TestSplatKernelWithEqualScalesIsIsotropic()
{
    // A structural check that needs no formula: whatever the rotation, three
    // equal scales must make the response a function of distance alone. A
    // transposed rotation or a row-for-column slip fails this and passes the
    // axis test.
    const float center[3] = {0.0f, 0.0f, 0.0f};
    const float quaternion[4] = {0.5f, 0.5f, -0.5f, 0.5f};
    const float scale[3] = {0.3f, 0.3f, 0.3f};
    const Splat splat = OneSplat(center, quaternion, scale, 1.0f);

    const double directions[4][3] = {
        {1.0, 0.0, 0.0},
        {0.0, 1.0, 0.0},
        {0.0, 0.0, 1.0},
        {0.5773502692, 0.5773502692, 0.5773502692}};
    for (const auto& direction : directions) {
        for (const double distance : {0.15, 0.3, 0.6}) {
            const float point[3] = {
                static_cast<float>(distance * direction[0]),
                static_cast<float>(distance * direction[1]),
                static_cast<float>(distance * direction[2])};
            const double sigmas = distance / 0.3;
            CHECK_NEAR(SplatKernelResponse(
                           splat, SplatKernel::GaussianEllipsoid, point),
                       std::exp(-0.5 * sigmas * sigmas), 1.0e-5);
        }
    }
}

void TestSplatRayPeakMatchesASearchAlongTheRay()
{
    // The closed form the traversal kernel mirrors, against a dense search. An
    // analytic peak that is subtly the wrong root produces an image that is
    // merely a little dim, which is why this is asserted rather than looked at.
    std::uint32_t state = 0x9e3779b9u;
    const auto next = [&state]() {
        state = state * 1664525u + 1013904223u;
        return static_cast<double>(state >> 8) / static_cast<double>(1u << 24);
    };

    int tested = 0;
    for (int trial = 0; trial < 24; ++trial) {
        const float center[3] = {static_cast<float>(next() * 4.0 - 2.0),
                                 static_cast<float>(next() * 4.0 - 2.0),
                                 static_cast<float>(next() * 4.0 - 2.0)};
        double raw[4] = {next() * 2.0 - 1.0, next() * 2.0 - 1.0,
                         next() * 2.0 - 1.0, next() * 2.0 - 1.0};
        const double norm = std::sqrt(raw[0] * raw[0] + raw[1] * raw[1] +
                                      raw[2] * raw[2] + raw[3] * raw[3]);
        if (!(norm > 0.0)) {
            continue;
        }
        const float quaternion[4] = {static_cast<float>(raw[0] / norm),
                                     static_cast<float>(raw[1] / norm),
                                     static_cast<float>(raw[2] / norm),
                                     static_cast<float>(raw[3] / norm)};
        const float scale[3] = {static_cast<float>(0.05 + next() * 0.9),
                                static_cast<float>(0.05 + next() * 0.9),
                                static_cast<float>(0.05 + next() * 0.9)};
        const Splat splat = OneSplat(center, quaternion, scale, 1.0f);

        const float origin[3] = {static_cast<float>(next() * 12.0 - 6.0),
                                 static_cast<float>(next() * 12.0 - 6.0),
                                 static_cast<float>(next() * 12.0 - 6.0)};
        double toward[3] = {center[0] - origin[0] + (next() * 2.0 - 1.0) * 0.4,
                            center[1] - origin[1] + (next() * 2.0 - 1.0) * 0.4,
                            center[2] - origin[2] + (next() * 2.0 - 1.0) * 0.4};
        const double length = std::sqrt(toward[0] * toward[0] +
                                        toward[1] * toward[1] +
                                        toward[2] * toward[2]);
        if (!(length > 0.0)) {
            continue;
        }
        const float direction[3] = {static_cast<float>(toward[0] / length),
                                    static_cast<float>(toward[1] / length),
                                    static_cast<float>(toward[2] / length)};

        const float tMin = 0.0f;
        const float tMax = 40.0f;
        const int steps = 200000;
        double bestT = 0.0;
        double bestResponse = 0.0;
        for (int step = 0; step <= steps; ++step) {
            const double t =
                tMin + (tMax - tMin) * (static_cast<double>(step) / steps);
            const float point[3] = {
                static_cast<float>(origin[0] + t * direction[0]),
                static_cast<float>(origin[1] + t * direction[1]),
                static_cast<float>(origin[2] + t * direction[2])};
            const double response = SplatKernelResponse(
                splat, SplatKernel::GaussianEllipsoid, point);
            if (response > bestResponse) {
                bestResponse = response;
                bestT = t;
            }
        }

        float peakT = 0.0f;
        float peakResponse = 0.0f;
        const bool hit =
            SplatRayPeak(splat, SplatKernel::GaussianEllipsoid, origin,
                         direction, tMin, tMax, &peakT, &peakResponse);
        if (bestResponse <= 0.0) {
            // The search found nothing inside the support. The closed form may
            // still report a peak just inside its boundary, so all that is
            // asserted is that it does not claim a response the search missed.
            CHECK(!hit || peakResponse < 1.0e-3f);
            continue;
        }
        CHECK(hit);
        if (!hit) {
            continue;
        }
        ++tested;
        CHECK_NEAR(peakResponse, bestResponse, 1.0e-4);
        CHECK_NEAR(peakT, bestT, 2.0 * (tMax - tMin) / steps + 1.0e-3);
    }
    // The trial set has to actually exercise the thing.
    CHECK(tested >= 12);
}

void TestSplatBoundsHoldTheSupportAndAreTight()
{
    // The boxes the acceleration structure is partitioned over. Too small clips
    // the falloff; too large costs traversal on every ray that misses.
    const float center[3] = {-0.75f, 1.25f, 3.0f};
    const float quaternion[4] = {0.8f, 0.2f, -0.4f, 0.39799497f};
    const float scale[3] = {0.5f, 0.12f, 0.9f};
    const Splat splat = OneSplat(center, quaternion, scale, 1.0f);

    float minimum[3];
    float maximum[3];
    SplatBounds(splat, SplatKernel::GaussianEllipsoid, minimum, maximum);

    const double radius = SplatSupportRadius(SplatKernel::GaussianEllipsoid);
    double reached[3] = {0.0, 0.0, 0.0};
    const int samples = 40000;
    const double golden = 3.14159265358979323846 * (3.0 - std::sqrt(5.0));
    for (int i = 0; i < samples; ++i) {
        // A Fibonacci sphere, so the support is covered evenly rather than
        // sampled thickly at the poles.
        const double z = 1.0 - 2.0 * (i + 0.5) / samples;
        const double r = std::sqrt(std::max(0.0, 1.0 - z * z));
        const double phi = golden * i;
        const double unit[3] = {r * std::cos(phi), r * std::sin(phi), z};

        // A point on the surface of the support: out to the support radius in
        // the kernel's own space, scaled, then rotated.
        const double scaled[3] = {unit[0] * radius * scale[0],
                                  unit[1] * radius * scale[1],
                                  unit[2] * radius * scale[2]};
        double rotated[3];
        RotateByQuaternion(quaternion, scaled, rotated);
        for (int axis = 0; axis < 3; ++axis) {
            const double coordinate = center[axis] + rotated[axis];
            CHECK(coordinate >= minimum[axis] - 1.0e-4);
            CHECK(coordinate <= maximum[axis] + 1.0e-4);
            reached[axis] = std::max(reached[axis], std::fabs(rotated[axis]));
        }
    }

    // Tightness is asserted at the exact extreme rather than at the best of a
    // finite sample set. The support is the image of a ball of radius r under
    // the forward transform M, so the largest coordinate along an axis is
    // r |row(M)| and it is reached at x = r row(M)/|row(M)|. Sampling gets
    // within a covering radius of that and no closer, which is a property of
    // the sample set and not of the bounds.
    double forward[3][3];
    for (int column = 0; column < 3; ++column) {
        double unit[3] = {0.0, 0.0, 0.0};
        unit[column] = scale[column];
        double rotated[3];
        RotateByQuaternion(quaternion, unit, rotated);
        for (int row = 0; row < 3; ++row) {
            forward[row][column] = rotated[row];
        }
    }
    for (int axis = 0; axis < 3; ++axis) {
        const double half = 0.5 * (maximum[axis] - minimum[axis]);
        const double* row = forward[axis];
        const double length =
            std::sqrt(row[0] * row[0] + row[1] * row[1] + row[2] * row[2]);
        CHECK_NEAR(radius * length, half, 1.0e-5 * half + 1.0e-6);
        CHECK_NEAR(0.5 * (maximum[axis] + minimum[axis]), center[axis], 1.0e-5);

        // And the sampled maximum must have got close to it, which is what
        // says the two calculations are describing the same body.
        CHECK(reached[axis] > 0.99 * half);
    }
}

void TestSplatBuildAppliesTheSchemasLengthRules()
{
    // ParticleFieldPositionBaseAPI: positions define the count, a longer array
    // is truncated, and a shorter one is discarded entirely for the attribute's
    // default. Padding a short array would be the silent repair the project does
    // not do, so both outcomes are asserted along with the report.
    SplatCloudSource source;
    source.positions = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 2.0f, 0.0f, 0.0f};
    // One scale too many: truncated.
    source.scales = {0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f,
                     0.5f, 0.5f, 0.5f, 9.0f, 9.0f, 9.0f};
    // One opacity short: discarded, so every particle is fully opaque.
    source.opacities = {0.25f, 0.25f};
    source.sphericalHarmonicsDegree = 0;
    source.sphericalHarmonics = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f,
                                 1.0f, 1.0f, 1.0f, 1.0f};

    const SplatCloud cloud = BuildSplatCloud(source);
    CHECK_EQ(cloud.Count(), std::size_t(3));
    for (const Splat& splat : cloud.splats) {
        CHECK_EQ(splat.opacity, 1.0f);
        // A scale of 0.5 puts one sigma at 0.5, so the inverse is 2.
        CHECK_NEAR(splat.inverseTransform[0], 2.0, 1.0e-6);
    }
    bool saidTruncated = false;
    bool saidDiscarded = false;
    for (const std::string& report : cloud.reports) {
        if (report.find("scales") != std::string::npos &&
            report.find("truncated") != std::string::npos) {
            saidTruncated = true;
        }
        if (report.find("opacities") != std::string::npos &&
            report.find("discards") != std::string::npos) {
            saidDiscarded = true;
        }
    }
    CHECK(saidTruncated);
    CHECK(saidDiscarded);
}

void TestSplatBuildFallsBackToTheSchemasRadiance()
{
    // No coefficients at all: degree 0, and the DC signal the schema names.
    SplatCloudSource source;
    source.positions = {0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f};
    source.sphericalHarmonicsDegree = 3;

    const SplatCloud cloud = BuildSplatCloud(source);
    CHECK_EQ(cloud.Count(), std::size_t(2));
    CHECK_EQ(cloud.sphericalHarmonicsDegree, 0);
    CHECK_EQ(cloud.CoefficientsPerParticle(), std::size_t(1));
    CHECK_EQ(cloud.sphericalHarmonics.size(), std::size_t(6));
    const float direction[3] = {0.0f, 1.0f, 0.0f};
    for (std::size_t particle = 0; particle < cloud.Count(); ++particle) {
        float rgb[3];
        EvaluateSphericalHarmonics(
            cloud.sphericalHarmonics.data() + particle * 3, 0, direction, rgb);
        CHECK_NEAR(rgb[0], 0.5, 1.0e-6);
        CHECK_NEAR(rgb[2], 0.5, 1.0e-6);
    }
}

void TestSplatBuildKeepsHarmonicsWithTheirParticles()
{
    // A dropped particle must take its coefficients with it, or every particle
    // after it wears the radiance of its neighbour -- which looks like noise in
    // the asset rather than like a bug here.
    SplatCloudSource source;
    source.positions = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 2.0f, 0.0f, 0.0f};
    source.scales = {0.5f, 0.5f, 0.5f, 0.0f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f};
    source.sphericalHarmonicsDegree = 0;
    source.sphericalHarmonics = {1.0f, 0.0f, 0.0f,   // particle 0: red
                                 0.0f, 1.0f, 0.0f,   // particle 1: dropped
                                 0.0f, 0.0f, 1.0f};  // particle 2: blue
    const SplatCloud cloud = BuildSplatCloud(source);
    CHECK_EQ(cloud.Count(), std::size_t(2));
    CHECK_EQ(cloud.sphericalHarmonics.size(), std::size_t(6));
    CHECK_EQ(cloud.sphericalHarmonics[0], 1.0f);
    CHECK_EQ(cloud.sphericalHarmonics[1], 0.0f);
    CHECK_EQ(cloud.sphericalHarmonics[5], 1.0f);
    CHECK_EQ(cloud.splats[1].center[0], 2.0f);

    bool saidDropped = false;
    for (const std::string& report : cloud.reports) {
        if (report.find("dropped") != std::string::npos) {
            saidDropped = true;
        }
    }
    CHECK(saidDropped);
}

void TestSplatBuildReportsNegativeDcRadiance()
{
    // A real downloaded asset raised this. Its DC coefficients were the
    // reference 3DGS implementation's `f_dc`, written into USD unchanged, so
    // 83% of its radiance channels read negative under USD's own convention
    // (colour = Y(0,0) c) and the same data reads 96.9% inside [0, 1] under the
    // 3DGS one (colour = 0.5 + Y(0,0) f_dc). The DC term is the mean radiance
    // over the sphere, so a negative one is not the ringing a truncated series
    // legitimately shows at some directions -- it is impossible, and it is worth
    // a report of its own naming the offset.
    const float dc = SphericalHarmonicsFallbackCoefficient();

    SplatCloudSource authored;
    authored.positions = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
    authored.sphericalHarmonicsDegree = 0;
    // What the asset had: f_dc, needing the 0.5 folded in. Two particles, one
    // negative channel in the first and three in the second.
    authored.sphericalHarmonics = {0.5f, 0.5f, -dc, -dc, -dc, -dc};

    const SplatCloud raw = BuildSplatCloud(authored);
    CHECK_EQ(raw.Count(), std::size_t(2));
    bool reported = false;
    for (const std::string& report : raw.reports) {
        if (report.find("DC radiance channels are negative") != std::string::npos &&
            report.find("sqrt(pi)") != std::string::npos) {
            reported = true;
            // The count, not a vague complaint: four of six channels.
            CHECK(report.find("4 of 6") != std::string::npos);
        }
    }
    CHECK(reported);

    // The same data with the offset folded in, which is what the fix in the
    // scene looks like, reports nothing.
    SplatCloudSource fixed = authored;
    for (float& coefficient : fixed.sphericalHarmonics) {
        coefficient += dc;
    }
    const SplatCloud corrected = BuildSplatCloud(fixed);
    for (const std::string& report : corrected.reports) {
        CHECK(report.find("DC radiance") == std::string::npos);
    }

    // And the radiance really is non-negative afterwards, so the report is
    // about the thing it says it is rather than about a coefficient's sign.
    const float direction[3] = {0.0f, 0.0f, 1.0f};
    for (std::size_t particle = 0; particle < corrected.Count(); ++particle) {
        float rgb[3];
        EvaluateSphericalHarmonics(
            corrected.sphericalHarmonics.data() + particle * 3, 0, direction,
            rgb);
        for (int channel = 0; channel < 3; ++channel) {
            CHECK(rgb[channel] >= 0.0f);
        }
    }
}

void TestSurfletSupportIsADisk()
{
    // The two surflet kernels are flat: opacity on the local XY plane and
    // exactly zero off it. A ray meets the plane, which is the one place the
    // flatness changes the intersector rather than the bounds.
    const float center[3] = {0.0f, 0.0f, 0.0f};
    const float identity[4] = {1.0f, 0.0f, 0.0f, 0.0f};
    const float scale[3] = {1.0f, 1.0f, 1.0f};

    const Splat gaussian =
        OneSplat(center, identity, scale, 1.0f, SplatKernel::GaussianSurflet);
    const float onPlane[3] = {1.0f, 0.0f, 0.0f};
    const float offPlane[3] = {1.0f, 0.0f, 0.25f};
    CHECK_NEAR(
        SplatKernelResponse(gaussian, SplatKernel::GaussianSurflet, onPlane),
        std::exp(-0.5), 1.0e-6);
    CHECK_EQ(
        SplatKernelResponse(gaussian, SplatKernel::GaussianSurflet, offPlane),
        0.0f);

    // A ray down -Z crosses the plane at the disk, whatever its own start.
    const float origin[3] = {0.5f, 0.0f, 4.0f};
    const float direction[3] = {0.0f, 0.0f, -1.0f};
    float t = 0.0f;
    float response = 0.0f;
    CHECK(SplatRayPeak(gaussian, SplatKernel::GaussianSurflet, origin, direction,
                       0.0f, 100.0f, &t, &response));
    CHECK_NEAR(t, 4.0, 1.0e-5);
    CHECK_NEAR(response, std::exp(-0.5 * 0.25), 1.0e-6);

    // A ray in the plane never meets it.
    const float grazing[3] = {1.0f, 0.0f, 0.0f};
    CHECK(!SplatRayPeak(gaussian, SplatKernel::GaussianSurflet, origin, grazing,
                        0.0f, 100.0f, &t, &response));

    // The constant surflet is a hard disk of radius one, and its bounds are
    // flat along the axis it has no thickness in.
    const Splat constant =
        OneSplat(center, identity, scale, 1.0f, SplatKernel::ConstantSurflet);
    const float inside[3] = {0.9f, 0.0f, 0.0f};
    const float outside[3] = {1.1f, 0.0f, 0.0f};
    CHECK_EQ(SplatKernelResponse(constant, SplatKernel::ConstantSurflet, inside),
             1.0f);
    CHECK_EQ(
        SplatKernelResponse(constant, SplatKernel::ConstantSurflet, outside),
        0.0f);
    float minimum[3];
    float maximum[3];
    SplatBounds(constant, SplatKernel::ConstantSurflet, minimum, maximum);
    CHECK_NEAR(maximum[0] - minimum[0], 2.0, 1.0e-5);
    CHECK_NEAR(maximum[2] - minimum[2], 0.0, 1.0e-5);
}

/// A cloud of pseudo-random particles, for the volumetric tests.
SplatCloud RandomCloud(int count, std::uint32_t seed, bool isotropic = false)
{
    std::uint32_t state = seed;
    const auto next = [&state]() {
        state = state * 1664525u + 1013904223u;
        return static_cast<double>(state >> 8) / static_cast<double>(1u << 24);
    };

    SplatCloudSource source;
    source.sphericalHarmonicsDegree = 0;
    for (int i = 0; i < count; ++i) {
        source.positions.push_back(static_cast<float>(next() * 4.0 - 2.0));
        source.positions.push_back(static_cast<float>(next() * 4.0 - 2.0));
        source.positions.push_back(static_cast<float>(next() * 4.0 - 2.0));

        double raw[4] = {next() * 2.0 - 1.0, next() * 2.0 - 1.0,
                         next() * 2.0 - 1.0, next() * 2.0 - 1.0};
        double norm = std::sqrt(raw[0] * raw[0] + raw[1] * raw[1] +
                                raw[2] * raw[2] + raw[3] * raw[3]);
        if (!(norm > 0.0)) {
            norm = 1.0;
            raw[0] = 1.0;
        }
        for (int k = 0; k < 4; ++k) {
            source.orientations.push_back(static_cast<float>(raw[k] / norm));
        }

        const double base = 0.08 + next() * 0.35;
        source.scales.push_back(static_cast<float>(base));
        source.scales.push_back(
            static_cast<float>(isotropic ? base : 0.05 + next() * 0.45));
        source.scales.push_back(
            static_cast<float>(isotropic ? base : 0.05 + next() * 0.45));

        source.opacities.push_back(static_cast<float>(0.05 + next() * 0.9));
        source.sphericalHarmonics.push_back(1.0f);
        source.sphericalHarmonics.push_back(1.0f);
        source.sphericalHarmonics.push_back(1.0f);
    }
    return BuildSplatCloud(source);
}

void TestSplatExtinctionReproducesAnIsotropicAlpha()
{
    // The one property the density conversion is chosen to have, asserted as
    // the definition rather than described in a comment: a ray through the
    // centre of an isotropic particle accumulates -ln(1 - o) of optical depth,
    // so the transmittance is exactly 1 - o and the volumetric reading agrees
    // with the coverage one for that particle from every direction.
    //
    // The integral is taken numerically along the ray, which is what makes this
    // a test of the field rather than of the algebra that produced it.
    for (const float opacity : {0.1f, 0.35f, 0.6f, 0.9f, 0.99f}) {
        for (const float scale : {0.05f, 0.3f, 1.7f}) {
            const float center[3] = {0.0f, 0.0f, 0.0f};
            const float quaternion[4] = {0.3826834f, 0.0f, 0.9238795f, 0.0f};
            const float scales[3] = {scale, scale, scale};
            const Splat splat = OneSplat(center, quaternion, scales, opacity);
            const float sigma = SplatExtinction(splat);

            // Three directions, one of them off-axis, because an isotropic
            // particle must give the same answer to all of them.
            const double directions[3][3] = {
                {1.0, 0.0, 0.0},
                {0.0, 0.0, 1.0},
                {0.5773502692, 0.5773502692, 0.5773502692}};
            for (const auto& direction : directions) {
                const double span = SplatSupportRadius(
                                        SplatKernel::GaussianEllipsoid) *
                                    scale;
                const int steps = 20000;
                const double step = 2.0 * span / steps;
                double depth = 0.0;
                for (int i = 0; i < steps; ++i) {
                    const double t = -span + (i + 0.5) * step;
                    const float point[3] = {
                        static_cast<float>(t * direction[0]),
                        static_cast<float>(t * direction[1]),
                        static_cast<float>(t * direction[2])};
                    depth += sigma *
                             SplatKernelResponse(
                                 splat, SplatKernel::GaussianEllipsoid, point) *
                             step;
                }
                const double alpha = 1.0 - std::exp(-depth);
                // The support is truncated at three sigma, which is the
                // specification's own bound and removes 0.27% of the integral.
                CHECK_NEAR(alpha, opacity, 0.004 + 0.01 * opacity);
            }
        }
    }
}

void TestSplatMajorantBoundsTheDensityEverywhere()
{
    // The assertion delta tracking is unbiased *because of*. A majorant that is
    // too small anywhere makes the estimator quietly wrong -- it loses the
    // collisions it should have rejected -- and no image shows it, which is why
    // this is sampled densely rather than reasoned about.
    for (const bool isotropic : {false, true}) {
        const SplatCloud cloud = RandomCloud(400, isotropic ? 0x51ed2701u
                                                            : 0xa5a5f00du,
                                             isotropic);
        CHECK(cloud.Valid());
        const SplatMajorantGrid grid = BuildSplatMajorantGrid(cloud, 4096);
        CHECK(grid.CellCount() > 1);

        std::uint32_t state = 0x1234567u;
        const auto next = [&state]() {
            state = state * 1664525u + 1013904223u;
            return static_cast<double>(state >> 8) / static_cast<double>(1u << 24);
        };

        int inside = 0;
        double worstRatio = 0.0;
        for (int i = 0; i < 120000; ++i) {
            float point[3];
            for (int axis = 0; axis < 3; ++axis) {
                point[axis] = static_cast<float>(
                    cloud.boundsMin[axis] +
                    next() * (double(cloud.boundsMax[axis]) -
                              double(cloud.boundsMin[axis])));
            }
            const float density = EvaluateSplatDensity(cloud, grid, point);
            const float bound = grid.MajorantAt(point);
            // Strictly: the bound must not be exceeded. A tolerance here would
            // be a tolerance on bias.
            CHECK(density <= bound + 1.0e-4f);
            if (density > 0.0f) {
                ++inside;
                worstRatio = std::max(worstRatio, double(density) / bound);
            }
        }
        // The sampling has to actually land in the cloud, or the check above
        // is asserting that zero is below zero.
        CHECK(inside > 5000);
        // And the bound has to be worth having: one that is orders of
        // magnitude loose is correct and useless, because delta tracking then
        // rejects almost every collision it samples.
        CHECK(worstRatio > 0.02);
    }
}

void TestSplatDensityGridAgreesWithEveryParticle()
{
    // The grid holds a particle in every cell its support reaches, so a lookup
    // through it must equal the sum over the whole cloud. If it does not, the
    // grid is dropping particles at cell boundaries -- which reads as faint
    // seams on a lattice and is very hard to see in a noisy volume.
    const SplatCloud cloud = RandomCloud(250, 0x77aa33ccu);
    const SplatMajorantGrid grid = BuildSplatMajorantGrid(cloud, 2048);

    std::uint32_t state = 0xfeedbeefu;
    const auto next = [&state]() {
        state = state * 1664525u + 1013904223u;
        return static_cast<double>(state >> 8) / static_cast<double>(1u << 24);
    };

    int compared = 0;
    for (int i = 0; i < 20000; ++i) {
        float point[3];
        for (int axis = 0; axis < 3; ++axis) {
            point[axis] = static_cast<float>(
                cloud.boundsMin[axis] +
                next() * (double(cloud.boundsMax[axis]) -
                          double(cloud.boundsMin[axis])));
        }
        double brute = 0.0;
        for (const Splat& splat : cloud.splats) {
            const double response =
                SplatKernelResponse(splat, cloud.kernel, point);
            if (response > 0.0) {
                brute += double(SplatExtinction(splat)) * response;
            }
        }
        const double viaGrid = EvaluateSplatDensity(cloud, grid, point);
        CHECK_NEAR(viaGrid, brute, 1.0e-4 * std::max(1.0, brute));
        if (brute > 0.0) {
            ++compared;
        }
    }
    CHECK(compared > 1000);
}

void TestSplatMajorantGridSurvivesDegenerateClouds()
{
    // A single particle, and a cloud that is flat on one axis. Both give a
    // bounding box with no width somewhere, and a grid that divided by it
    // would produce cells of infinite size or none at all.
    SplatCloudSource single;
    single.positions = {1.0f, 2.0f, 3.0f};
    single.scales = {0.25f, 0.25f, 0.25f};
    single.opacities = {0.5f};
    single.sphericalHarmonicsDegree = 0;
    single.sphericalHarmonics = {1.0f, 1.0f, 1.0f};
    const SplatCloud one = BuildSplatCloud(single);
    const SplatMajorantGrid grid = BuildSplatMajorantGrid(one, 512);
    CHECK(grid.CellCount() >= 1);
    const float centre[3] = {1.0f, 2.0f, 3.0f};
    CHECK(EvaluateSplatDensity(one, grid, centre) > 0.0f);
    CHECK(EvaluateSplatDensity(one, grid, centre) <= grid.MajorantAt(centre) + 1.0e-4f);

    // A plane of particles: zero extent on z before the kernel expands it.
    SplatCloudSource flat;
    for (int i = 0; i < 9; ++i) {
        flat.positions.push_back(static_cast<float>(i % 3));
        flat.positions.push_back(static_cast<float>(i / 3));
        flat.positions.push_back(0.0f);
        flat.scales.push_back(0.2f);
        flat.scales.push_back(0.2f);
        flat.scales.push_back(0.2f);
        flat.opacities.push_back(0.7f);
        flat.sphericalHarmonics.push_back(1.0f);
        flat.sphericalHarmonics.push_back(1.0f);
        flat.sphericalHarmonics.push_back(1.0f);
    }
    flat.sphericalHarmonicsDegree = 0;
    const SplatCloud plane = BuildSplatCloud(flat);
    const SplatMajorantGrid planeGrid = BuildSplatMajorantGrid(plane, 512);
    CHECK(planeGrid.CellCount() >= 1);
    const float onPlane[3] = {1.0f, 1.0f, 0.0f};
    CHECK(EvaluateSplatDensity(plane, planeGrid, onPlane) > 0.0f);
    CHECK(EvaluateSplatDensity(plane, planeGrid, onPlane) <=
          planeGrid.MajorantAt(onPlane) + 1.0e-4f);

    // And an empty cloud, which must produce a grid that answers rather than
    // one that indexes out of its own arrays.
    const SplatCloud empty;
    const SplatMajorantGrid emptyGrid = BuildSplatMajorantGrid(empty, 512);
    const float anywhere[3] = {0.0f, 0.0f, 0.0f};
    CHECK_EQ(emptyGrid.MajorantAt(anywhere), 0.0f);
    CHECK_EQ(EvaluateSplatDensity(empty, emptyGrid, anywhere), 0.0f);
}

// ---------------------------------------------------------------------------
// Per-ray-kind visibility
// ---------------------------------------------------------------------------

/// Karma's rendervisibility pattern, read as ray_visibility.h documents it.
///
/// Each case is the kinds the pattern leaves visible and whether anything in
/// it is reported. A pattern that is honoured as written must report nothing,
/// or a stage that is fine warns on every sync; one that is not must report,
/// or a scene renders differently from Karma without a word.
void TestKarmaRenderVisibilityPatterns()
{
    struct Case {
        const char* pattern;
        std::uint8_t visibility;
        bool reported;
    };
    const std::uint8_t camera = kRayCamera;
    const std::uint8_t indirect = kRayIndirect;
    const std::uint8_t shadow = kRayShadow;
    const Case cases[] = {
        {"*", kRayAll, false},
        {"primary", camera, false},
        {"shadow", shadow, false},
        {"+primary", camera, false},
        {"primary shadow", camera | shadow, false},
        {"primary,shadow", camera | shadow, false},
        {"  primary \t shadow  ", camera | shadow, false},
        {"diffuse reflect refract", indirect, false},
        {"* -primary", indirect | shadow, false},
        // A pattern that starts by taking a kind away starts from every kind:
        // salta writes `-shadow` for "everything but shadows".
        {"-shadow", camera | indirect, false},
        {"^primary", indirect | shadow, false},
        {"-primary -shadow", indirect, false},
        {"-diffuse -reflect -refract", camera | shadow, false},
        {"shadow -shadow", 0, false},
        {"primary -*", 0, false},
        // Indirect is one kind here: visible to it if any of the three is
        // named, and a pattern that separates them is reported.
        {"diffuse", indirect, true},
        {"-diffuse", kRayAll, true},
        {"primary reflect", camera | indirect, true},
        // Nothing named, or a name that is not a kind of ray.
        {"", kRayAll, true},
        {"   ", kRayAll, true},
        {"primary volume", camera, true},
        {"-", kRayAll, true},
    };
    for (const Case& c : cases) {
        const KarmaRenderVisibility result =
            ParseKarmaRenderVisibility(c.pattern);
        const bool ok = result.visibility == c.visibility &&
                        result.reports.empty() == !c.reported;
        if (!ok) {
            std::fprintf(stderr,
                         "  rendervisibility \"%s\": visibility %d (expected "
                         "%d), %zu report(s)\n",
                         c.pattern, result.visibility, c.visibility,
                         result.reports.size());
        }
        CHECK(ok);
    }

    // Reports name what they are about, and say each thing once.
    const KarmaRenderVisibility bogus =
        ParseKarmaRenderVisibility("bogus primary bogus");
    CHECK_EQ(bogus.reports.size(), std::size_t(1));
    CHECK(!bogus.reports.empty() &&
          bogus.reports[0].find("'bogus'") != std::string::npos);
}

void TestAFrameTooLargeIsSaidBeforeItIsMade()
{
    // What an NVIDIA device answers: four gigabytes less a byte, and dispatches
    // of any width.
    constexpr std::uint64_t kRange = 0xffffffffull;
    constexpr std::uint64_t kGroups = 0x7fffffffull;
    CHECK(FrameTooLarge(3840, 2160, kRange, kGroups).empty());
    CHECK(FrameTooLarge(7680, 4320, kRange, kGroups).empty());
    CHECK(FrameTooLarge(8191, 8192, kRange, kGroups).empty());
    // 64 bytes for each of these is 2^32, and none at all in 32 bits.
    CHECK(!FrameTooLarge(8192, 8192, kRange, kGroups).empty());
    CHECK(!FrameTooLarge(65536, 65536, kRange, kGroups).empty());
    CHECK(!FrameTooLarge(0xffffffffull, 0xffffffffull, kRange, kGroups).empty());

    // Vulkan's least: 65535 workgroups, of 64 paths each, whatever the range.
    CHECK(FrameTooLarge(1920, 1080, kRange, 65535).empty());
    CHECK(!FrameTooLarge(3840, 2160, kRange, 65535).empty());
    CHECK(FrameTooLarge(1920, 1080, 1ull << 27, 65535).empty());
    CHECK(!FrameTooLarge(1920, 1200, 1ull << 27, 65535).empty());
    CHECK(FrameTooLarge(0, 0, kRange, kGroups).empty());
}

int main()
{
    TestEnvironmentFlagReadsOneWay();
    TestAFrameTooLargeIsSaidBeforeItIsMade();
    TestKarmaRenderVisibilityPatterns();
    TestEdgeRateIsAPowerOfTwo();
    TestQuadTessellationCoversItsDomain();
    TestQuadTessellationAgreesWithItsNeighbour();
    TestSphereMeshIsASphere();
    TestSphereMeshCoordinatesCloseTheSeam();
    TestTessellationViewIsSampledNotFollowed();
    TestTessellationProjectionIsThePinhole();
    TestTessellationLevelFollowsProjectedSize();
    TestTessellationHoldsOffScreenGeometryAtAFloor();
    TestTessellationBudgetOverridesTheCeiling();
    TestTessellationWithoutAViewIsUniform();
    TestSha256KnownVectors();
    TestSha256FieldsAreUnambiguous();
    TestShaderCacheRoundTrip();
    TestShaderCacheMissesOnDamagedEntries();
    TestShaderCacheMissesOnEveryKeyComponent();
    TestSharedVectorCopiesOnWrite();
    TestSharedVectorHashFollowsContent();
    TestALargeArrayIsHashedWhole();
    TestWavelengthSamplingIsConsistent();
    TestWavelengthDensityIntegratesToOne();
    TestWavelengthSupportMatchesVisibleRange();
    TestHeroPacketStratifies();
    TestColorSpaceRoundTrip();
    TestSrgbTransferRoundTrip();
    TestWhiteSpectrumIsNeutral();
    TestBlackbodyPeakMatchesWien();
    TestDeltaE2000MatchesPublishedPairs();
    TestReflectanceUpsamplingRoundTrips();
    TestMunsellColorCheckerRoundTrips();
    TestEmissionUpsamplingPreservesColourAndMagnitude();
    TestChromaTableMatchesTheFit();
    TestWorkingColorSpaces();
    TestWideWorkingSpaceKeepsSaturatedColour();
    TestHeroPacketIntegratesUnbiased();
    TestBlackbodyLandsOnThePlanckianLocus();
    TestDispersionReproducesItsAbbeNumber();
    TestSubsurfaceAlbedoInversionRoundTrips();
    TestBlackbodyScaleKeepsLuminanceConstant();
    TestTabulatedSpectrumIsPiecewiseLinear();
    TestTabulatedSpectrumValidation();
    TestTabulatedReflectanceProjectsUnderD65();
    TestTabulatedLuminousScaleMatchesD65();
    TestIlluminantDReproducesD65();
    TestResampleTo5nmFollowsAstmE308();
    TestShapingAttenuationFollowsUsdLux();
    TestEmittedPowerMatchesClosedForms();
    TestOnAxisIlluminanceMatchesClosedForms();
    TestRadiantPerLuminousMatchesCie();
    TestDisplayTransformLeavesTheDiffuseRangeAlone();
    TestDisplayTransformCompressesRatherThanClips();
    TestDisplayTransformSanitisesAndExposes();
    TestCurveSweepIsARadiusFromItsAxis();
    TestCurveSweepIndicesAreInRange();
    TestCurveSweepRefusesWhatItCannotSweep();
    TestCurveRibbonsFaceTheirNormals();
    TestCurveRibbonsReportWhatTheyCannotOrient();
    TestCurveNormalsFollowTheirInterpolation();
    TestCurvePrimvarsAreEvaluatedAtAnyWidth();
    TestCubicCurveBasesMatchTheirDefinitions();
    TestSsimMatchesItsDefinition();
    TestDownsampledFramesCoverThePicture();
    TestTemporalInstabilityMeasuresFlicker();
    TestShiftEstimatorRecoversAKnownDisplacement();
    TestSphericalHarmonicsAreOrthonormal();
    TestSphericalHarmonicsMatchTheirClosedForms();
    TestSphericalHarmonicsFallbackIsTheSchemasDcSignal();
    TestSplatKernelIsUnitSigmaOnItsOwnAxes();
    TestSplatKernelWithEqualScalesIsIsotropic();
    TestSplatRayPeakMatchesASearchAlongTheRay();
    TestSplatBoundsHoldTheSupportAndAreTight();
    TestSplatBuildAppliesTheSchemasLengthRules();
    TestSplatBuildFallsBackToTheSchemasRadiance();
    TestSplatBuildKeepsHarmonicsWithTheirParticles();
    TestSplatBuildReportsNegativeDcRadiance();
    TestSurfletSupportIsADisk();
    TestSplatExtinctionReproducesAnIsotropicAlpha();
    TestSplatMajorantBoundsTheDensityEverywhere();
    TestSplatDensityGridAgreesWithEveryParticle();
    TestSplatMajorantGridSurvivesDegenerateClouds();
    return hdclaude_test::Summarize("hdClaudeCoreTests");
}
