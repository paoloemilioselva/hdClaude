#pragma once

// The primvars a prim's materials read by name, found on the prim.
//
// Shared by every kind of rprim: which primvar a material's read resolves to,
// whether its type is the one asked for, and its values in the one form the
// renderer takes. What is left to each adapter is where the values lie on its
// geometry.

#include "hdclaude/core/primvar.h"
#include "hdclaude/gpu/scene.h"

#include "pxr/base/vt/value.h"
#include "pxr/imaging/hd/sceneDelegate.h"

#include <cstdint>
#include <string>
#include <vector>

PXR_NAMESPACE_OPEN_SCOPE

/// A primvar's values as the renderer holds them: the bits of floats or of
/// integers, every element's components in order.
struct HdClaudePrimvarValues {
    hdclaude::PrimvarKind kind;
    std::vector<std::uint32_t> bits;

    std::size_t Count() const { return bits.size() / kind.components; }
    /// The values as floats. Only for a kind that is not integer.
    std::vector<float> Floats() const;
    /// Replace them, keeping the kind.
    void SetFloats(const std::vector<float>& values);
    /// Element `from` of these for every entry of `elements`, or false when
    /// one is out of range.
    template <typename Index>
    bool Select(const std::vector<Index>& elements,
                std::vector<std::uint32_t>* out) const
    {
        const std::size_t width = kind.components;
        const std::size_t count = Count();
        out->resize(elements.size() * width);
        for (std::size_t i = 0; i < elements.size(); ++i) {
            const auto from = static_cast<std::size_t>(elements[i]);
            if (elements[i] < Index(0) || from >= count) {
                out->clear();
                return false;
            }
            for (std::size_t c = 0; c < width; ++c) {
                (*out)[i * width + c] = bits[from * width + c];
            }
        }
        return true;
    }
};

/// Read `value` -- an array or a single value, of halves, floats, doubles,
/// integers or booleans, one to four components -- or return false for a type
/// no MaterialX node reads.
bool HdClaudeReadPrimvarValues(const VtValue& value, HdClaudePrimvarValues* out);

/// A primvar a material reads, as the prim has it.
struct HdClaudePrimvar {
    std::string name;
    HdInterpolation interpolation = HdInterpolationConstant;
    HdClaudePrimvarValues values;
};

/// Find each of `reads` on prim `id`, or on what instances it.
///
/// The prim's own primvar first, whatever its interpolation, and then an
/// instance-rate one on the instancer above it, already expanded to one value
/// per placement. One the prim does not have is left out, and the material
/// uses the default its author gave: that is what a default is for. One whose
/// type is not the type the material reads is left out too, and said, since
/// nothing about the picture would.
///
/// `displayColor` is found as well when it varies over the prim or its
/// placements, whether or not `reads` has it, because geometry whose material
/// cannot be used is shaded by it.
std::vector<HdClaudePrimvar> HdClaudeFindPrimvars(
    HdSceneDelegate* delegate, const SdfPath& id, const SdfPath& instancerId,
    const std::vector<hdclaude::PrimvarRead>& reads);

/// Say once per prim and primvar that it is not used, and why.
void HdClaudeReportPrimvar(const SdfPath& id, const std::string& name,
                           const std::string& why);

/// `primvar` as the renderer takes it. The caller vouches for the count.
hdclaude::MeshPrimvar HdClaudeMakePrimvar(
    const HdClaudePrimvar& primvar, hdclaude::PrimvarInterpolation interpolation,
    std::vector<std::uint32_t> values);

PXR_NAMESPACE_CLOSE_SCOPE
