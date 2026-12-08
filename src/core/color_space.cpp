#include "hdclaude/core/color_space.h"

#include <cmath>

namespace hdclaude {

namespace {

/// Everything is derived in double and rounded once, so a matrix and its
/// inverse agree to float precision.
using Matrix = std::array<std::array<double, 3>, 3>;

Matrix Multiply(const Matrix& a, const Matrix& b)
{
    Matrix out{};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            for (int k = 0; k < 3; ++k) {
                out[i][j] += a[i][k] * b[k][j];
            }
        }
    }
    return out;
}

std::array<double, 3> Apply(const Matrix& a, const std::array<double, 3>& v)
{
    return {a[0][0] * v[0] + a[0][1] * v[1] + a[0][2] * v[2],
            a[1][0] * v[0] + a[1][1] * v[1] + a[1][2] * v[2],
            a[2][0] * v[0] + a[2][1] * v[1] + a[2][2] * v[2]};
}

Matrix Inverse(const Matrix& a)
{
    const double c00 = a[1][1] * a[2][2] - a[1][2] * a[2][1];
    const double c01 = a[1][2] * a[2][0] - a[1][0] * a[2][2];
    const double c02 = a[1][0] * a[2][1] - a[1][1] * a[2][0];
    const double determinant = a[0][0] * c00 + a[0][1] * c01 + a[0][2] * c02;
    const double s = 1.0 / determinant;
    return {{{c00 * s, (a[0][2] * a[2][1] - a[0][1] * a[2][2]) * s,
              (a[0][1] * a[1][2] - a[0][2] * a[1][1]) * s},
             {c01 * s, (a[0][0] * a[2][2] - a[0][2] * a[2][0]) * s,
              (a[0][2] * a[1][0] - a[0][0] * a[1][2]) * s},
             {c02 * s, (a[0][1] * a[2][0] - a[0][0] * a[2][1]) * s,
              (a[0][0] * a[1][1] - a[0][1] * a[1][0]) * s}}};
}

Mat3 ToFloat(const Matrix& a)
{
    Mat3 out;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            out.m[i * 3 + j] = static_cast<float>(a[i][j]);
        }
    }
    return out;
}

Matrix ToDouble(const Mat3& a)
{
    Matrix out{};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            out[i][j] = static_cast<double>(a(i, j));
        }
    }
    return out;
}

std::array<double, 3> XyzOfChromaticity(double x, double y)
{
    return {x / y, 1.0, (1.0 - x - y) / y};
}

/// The pipeline's D65: the white the Rec.709 matrices below sum to, which the
/// reflectance fit's white adaptation is pinned to. Not CIE's rounded xy, so a
/// neutral in any working space lands on exactly the white the fit produces.
std::array<double, 3> PipelineWhite()
{
    const Vec3 white = LinearSrgbToXyz(Vec3{1.0f, 1.0f, 1.0f});
    return {static_cast<double>(white.x), static_cast<double>(white.y),
            static_cast<double>(white.z)};
}

/// RGB to XYZ from the primaries' and white's chromaticities: the columns are
/// the primaries' XYZ, scaled so that RGB (1, 1, 1) is the white.
Matrix PrimariesToXyz(const double primaries[3][2], const std::array<double, 3>& white)
{
    Matrix columns{};
    for (int c = 0; c < 3; ++c) {
        const std::array<double, 3> xyz =
            XyzOfChromaticity(primaries[c][0], primaries[c][1]);
        for (int r = 0; r < 3; ++r) {
            columns[r][c] = xyz[r];
        }
    }
    const std::array<double, 3> scale = Apply(Inverse(columns), white);
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            columns[r][c] *= scale[c];
        }
    }
    return columns;
}

/// Bradford chromatic adaptation from one white to another.
Matrix Bradford(const std::array<double, 3>& from, const std::array<double, 3>& to)
{
    const Matrix cone = {{{0.8951, 0.2664, -0.1614},
                          {-0.7502, 1.7135, 0.0367},
                          {0.0389, -0.0685, 1.0296}}};
    const std::array<double, 3> source = Apply(cone, from);
    const std::array<double, 3> target = Apply(cone, to);
    const Matrix scale = {{{target[0] / source[0], 0.0, 0.0},
                           {0.0, target[1] / source[1], 0.0},
                           {0.0, 0.0, target[2] / source[2]}}};
    return Multiply(Inverse(cone), Multiply(scale, cone));
}

WorkingColorSpace Complete(std::string name, const Matrix& toXyz,
                           const Matrix& fromXyz)
{
    WorkingColorSpace space;
    space.name = std::move(name);
    space.toXyz = ToFloat(toXyz);
    space.fromXyz = ToFloat(fromXyz);
    space.luminance = {space.toXyz(1, 0), space.toXyz(1, 1), space.toXyz(1, 2)};
    return space;
}

WorkingColorSpace MakeLinearRec709()
{
    // The existing constants, exactly, so the default working space renders
    // what hdClaude rendered before there was a choice.
    Mat3 toXyz;
    Mat3 fromXyz;
    const Vec3 x = LinearSrgbToXyz({1.0f, 0.0f, 0.0f});
    const Vec3 y = LinearSrgbToXyz({0.0f, 1.0f, 0.0f});
    const Vec3 z = LinearSrgbToXyz({0.0f, 0.0f, 1.0f});
    toXyz.m = {x.x, y.x, z.x, x.y, y.y, z.y, x.z, y.z, z.z};
    const Vec3 r = XyzToLinearSrgb({1.0f, 0.0f, 0.0f});
    const Vec3 g = XyzToLinearSrgb({0.0f, 1.0f, 0.0f});
    const Vec3 b = XyzToLinearSrgb({0.0f, 0.0f, 1.0f});
    fromXyz.m = {r.x, g.x, b.x, r.y, g.y, b.y, r.z, g.z, b.z};

    WorkingColorSpace space = Complete("lin_rec709", ToDouble(toXyz), ToDouble(fromXyz));
    space.toXyz = toXyz;
    space.fromXyz = fromXyz;
    // Identity by definition, not by a product that rounds near it.
    space.fromLinearRec709 = Mat3{};
    space.toLinearRec709 = Mat3{};
    return space;
}

WorkingColorSpace MakeAcesCg(const WorkingColorSpace& rec709)
{
    // ACES AP1 primaries and the ACES white, from SMPTE ST 2065-1 and
    // Academy S-2014-004.
    const double primaries[3][2] = {{0.713, 0.293}, {0.165, 0.830}, {0.128, 0.044}};
    const std::array<double, 3> acesWhite = XyzOfChromaticity(0.32168, 0.33767);
    const Matrix native = PrimariesToXyz(primaries, acesWhite);
    const Matrix toXyz = Multiply(Bradford(acesWhite, PipelineWhite()), native);
    const Matrix fromXyz = Inverse(toXyz);

    WorkingColorSpace space = Complete("acescg", toXyz, fromXyz);
    space.fromLinearRec709 = ToFloat(Multiply(fromXyz, ToDouble(rec709.toXyz)));
    space.toLinearRec709 = ToFloat(Multiply(ToDouble(rec709.fromXyz), toXyz));
    return space;
}

}  // namespace

bool Mat3::IsIdentity() const
{
    return m == Mat3{}.m;
}

const WorkingColorSpace& LinearRec709WorkingSpace()
{
    static const WorkingColorSpace space = MakeLinearRec709();
    return space;
}

const WorkingColorSpace* FindWorkingColorSpace(const std::string& name)
{
    static const WorkingColorSpace acescg = MakeAcesCg(LinearRec709WorkingSpace());
    // MaterialX's names, and OpenUSD's (GfColorSpace, UsdColorSpaceAPI), which
    // are the Color Interop Forum's.
    if (name == "lin_rec709" || name == "lin_rec709_scene") {
        return &LinearRec709WorkingSpace();
    }
    if (name == "acescg" || name == "lin_ap1" || name == "lin_ap1_scene") {
        return &acescg;
    }
    return nullptr;
}

const std::vector<std::string>& WorkingColorSpaceNames()
{
    static const std::vector<std::string> names = {"lin_rec709", "acescg"};
    return names;
}

}  // namespace hdclaude
