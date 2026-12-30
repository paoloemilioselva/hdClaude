// Primvars a material reads by name.
//
// A MaterialX graph reads geometry data through `geompropvalue`, `texcoord`
// and `geomcolor` nodes, which name it and give a type and -- the first -- a
// default for geometry that has none. Which names a scene uses is its own
// affair, so the kernels know none of them: the generated material asks for a
// value by the hash of its name and its type (`hdclaude_primvar`,
// shaders/primvars.glsl), and each prototype carries a table of the ones it
// has, in PrimvarOrder. A material compiled once therefore reads whatever mesh it lands on, and
// a mesh without the primvar gives the node's own default.
//
// Everything both sides have to agree on is here: the hash, the type code, the
// interpolations, and the table's entry.

#ifndef HDCLAUDE_CORE_PRIMVAR_H
#define HDCLAUDE_CORE_PRIMVAR_H

#include <cstdint>
#include <string>
#include <string_view>

namespace hdclaude {

/// A primvar's type as a material names it: one to four components, floats or
/// integers. `color3` and `vector3` are one type here, as they are one type of
/// data in USD and one `vec3` in the generated code; a boolean is an integer.
struct PrimvarKind {
    std::uint8_t components = 1;
    bool integer = false;

    /// What the shader compares: the components, and bit 3 for integers.
    constexpr std::uint32_t Code() const
    {
        return static_cast<std::uint32_t>(components) | (integer ? 8u : 0u);
    }
    friend constexpr bool operator==(PrimvarKind a, PrimvarKind b)
    {
        return a.components == b.components && a.integer == b.integer;
    }
    friend constexpr bool operator!=(PrimvarKind a, PrimvarKind b)
    {
        return !(a == b);
    }
};

/// "float3", "int": the kind as USD spells it, for a message.
inline std::string PrimvarKindName(PrimvarKind kind)
{
    std::string name = kind.integer ? "int" : "float";
    if (kind.components > 1) {
        name += std::to_string(static_cast<int>(kind.components));
    }
    return name;
}

/// One primvar a material reads.
struct PrimvarRead {
    std::string name;
    PrimvarKind kind;

    friend bool operator==(const PrimvarRead& a, const PrimvarRead& b)
    {
        return a.name == b.name && a.kind == b.kind;
    }
    friend bool operator!=(const PrimvarRead& a, const PrimvarRead& b)
    {
        return !(a == b);
    }
    friend bool operator<(const PrimvarRead& a, const PrimvarRead& b)
    {
        return a.name != b.name ? a.name < b.name
                                : a.kind.Code() < b.kind.Code();
    }
};

/// How a prototype's values are laid out over it. Mirrors the
/// HDCLAUDE_PRIMVAR_* constants in shaders/primvars.glsl.
enum class PrimvarInterpolation : std::uint8_t {
    /// One value.
    Constant = 0,
    /// One per triangle or curve segment.
    Primitive = 1,
    /// One per vertex, interpolated over the triangle.
    Vertex = 2,
    /// Three per triangle, or two per curve segment, one at each end:
    /// interpolated within the primitive and unshared across its edges.
    Corner = 3,
    /// One per placement of the prototype, in the scene's order.
    Instance = 4,
};

/// FNV-1a over the name, which is how the generated code names a primvar.
constexpr std::uint32_t PrimvarNameHash(std::string_view name)
{
    std::uint32_t hash = 2166136261u;
    for (const char c : name) {
        hash ^= static_cast<std::uint8_t>(c);
        hash *= 16777619u;
    }
    return hash;
}

/// The order a material's reads and a prototype's table are both in, so that the
/// kernels find every read in one pass over the two.
constexpr std::uint64_t PrimvarOrder(std::uint32_t nameHash, std::uint32_t kindCode)
{
    return (static_cast<std::uint64_t>(nameHash) << 4) | (kindCode & 15u);
}

/// One row of a prototype's primvar table as the kernels read it. Mirrors
/// PrimvarEntry in shaders/primvars.glsl, scalar layout.
struct PrimvarEntry {
    /// Where the values are: components in order, tightly packed, floats or
    /// integers by the kind.
    std::uint64_t values = 0;
    std::uint32_t name = 0;
    /// PrimvarKind::Code() in bits 0 to 3, PrimvarInterpolation from bit 4.
    std::uint32_t format = 0;
    /// The scene index of the prototype's first placement, which an
    /// `Instance` primvar's values are counted from.
    std::uint32_t firstPlacement = 0;
    std::uint32_t reserved = 0;

    static constexpr std::uint32_t Format(PrimvarKind kind,
                                          PrimvarInterpolation interpolation)
    {
        return kind.Code() | (static_cast<std::uint32_t>(interpolation) << 4);
    }
    constexpr std::uint64_t Order() const { return PrimvarOrder(name, format); }
};
static_assert(sizeof(PrimvarEntry) == 24,
              "PrimvarEntry must be 24 bytes with no implicit padding; "
              "shaders/primvars.glsl mirrors this layout member for member");

}  // namespace hdclaude

#endif  // HDCLAUDE_CORE_PRIMVAR_H
