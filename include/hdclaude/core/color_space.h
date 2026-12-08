// The RGB working colour space: the space every authored colour is converted
// into before it becomes a spectrum, and the space the film resolves to.
//
// The spectral transport is colour-space agnostic; RGB exists only where an
// asset authors one and where the film hands an image back (docs/architecture.md
// 1.2). Those two boundaries used to be linear Rec.709 by construction. A wider
// working space matters to a spectral renderer specifically: a saturated
// ACEScg colour has a negative Rec.709 component, and a reflectance is
// upsampled from non-negative RGB, so converting to Rec.709 first clips away
// exactly the colours a spectrum can represent and an RGB renderer cannot.
//
// Every space here is related to CIE XYZ through the pipeline's own D65 white
// -- the white `LinearSrgbToXyz(1, 1, 1)` defines, which the reflectance fit
// is pinned to -- with a Bradford adaptation from the space's native white
// where it differs, as ACEScg's does. That is how OCIO's ACES configs relate
// ACEScg to Rec.709, and it keeps a neutral neutral: (1, 1, 1) in any working
// space is the same white light and the same perfect reflector.
//
// No GPU and no OpenUSD dependency, like the rest of the core.

#ifndef HDCLAUDE_CORE_COLOR_SPACE_H
#define HDCLAUDE_CORE_COLOR_SPACE_H

#include "hdclaude/core/spectrum.h"

#include <array>
#include <string>
#include <vector>

namespace hdclaude {

/// A 3x3 matrix, row-major, acting on column vectors.
struct Mat3 {
    std::array<float, 9> m{1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};

    float operator()(int row, int column) const { return m[row * 3 + column]; }
    Vec3 operator*(const Vec3& v) const
    {
        return {m[0] * v.x + m[1] * v.y + m[2] * v.z,
                m[3] * v.x + m[4] * v.y + m[5] * v.z,
                m[6] * v.x + m[7] * v.y + m[8] * v.z};
    }
    bool IsIdentity() const;
};

/// A linear RGB working space, named as MaterialX names it.
struct WorkingColorSpace {
    /// The MaterialX colour space name: `lin_rec709`, `acescg`.
    std::string name;
    /// Linear RGB in this space to CIE XYZ, adapted to the pipeline's D65.
    Mat3 toXyz;
    /// And back.
    Mat3 fromXyz;
    /// Linear Rec.709 to this space: what every colour a material, a light or
    /// a texture hands the spectral boundary is converted by, since MaterialX
    /// resolves every authored colour space to linear Rec.709 in the generated
    /// code. Exactly the identity for `lin_rec709`.
    Mat3 fromLinearRec709;
    /// This space to linear Rec.709, for display.
    Mat3 toLinearRec709;
    /// This space's luminance weights: the Y row of `toXyz`.
    Vec3 luminance;
};

/// Linear Rec.709 with the D65 white: the default, and what hdClaude used
/// before the working space could change. Its matrices are exactly
/// `LinearSrgbToXyz` and `XyzToLinearSrgb`.
const WorkingColorSpace& LinearRec709WorkingSpace();

/// The working space of that name, or nullptr when there is none.
///
/// Accepted: `lin_rec709` and `acescg` (also as `lin_ap1`, MaterialX 1.39's
/// other name for it), and OpenUSD's names for the same two, from
/// `GfColorSpace`: `lin_rec709_scene` and `lin_ap1_scene`. Names are matched
/// exactly, as MaterialX and OpenUSD match them.
const WorkingColorSpace* FindWorkingColorSpace(const std::string& name);

/// The names `FindWorkingColorSpace` accepts, for a diagnostic.
const std::vector<std::string>& WorkingColorSpaceNames();

}  // namespace hdclaude

#endif  // HDCLAUDE_CORE_COLOR_SPACE_H
