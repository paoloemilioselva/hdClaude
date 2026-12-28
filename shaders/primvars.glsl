// Primvars, read by name.
//
// A generated material asks for a value with `hdclaude_primvar`, giving the
// hash of the primvar's name, its type and what to use where the geometry has
// none (include/hdclaude/core/primvar.h). The generated module declares these
// two functions and defines HDCLAUDE_READS_PRIMVARS; this file defines them,
// and costs a program that reads no primvar nothing.
//
// What they read is a global, `hdclaude_primvars`, because the call is made
// from deep inside generated code that has no idea which triangle it is on.
// hdclaude_reconstruct sets it for a surface, the fog walk for a point in a
// medium, and the displace kernel for a vertex.

#ifndef HDCLAUDE_PRIMVARS_GLSL
#define HDCLAUDE_PRIMVARS_GLSL

#ifdef HDCLAUDE_READS_PRIMVARS

/// Mirrors PrimvarEntry in include/hdclaude/core/primvar.h: 24 bytes.
struct PrimvarEntry {
    uint64_t values;
    uint name;
    /// The type in bits 0 to 3 and the interpolation from bit 4.
    uint format;
    uint firstPlacement;
    uint reserved;
};

// Aligned as the data is, not to the 16 bytes a buffer reference defaults to:
// small primvars are packed into one buffer end to end.
layout(buffer_reference, scalar, buffer_reference_align = 8) readonly buffer PrimvarTable  { PrimvarEntry values[]; };
layout(buffer_reference, scalar, buffer_reference_align = 4) readonly buffer PrimvarValues { uint values[]; };

// Mirrors hdclaude::PrimvarInterpolation.
const uint HDCLAUDE_PRIMVAR_CONSTANT  = 0u;
const uint HDCLAUDE_PRIMVAR_PRIMITIVE = 1u;
const uint HDCLAUDE_PRIMVAR_VERTEX    = 2u;
const uint HDCLAUDE_PRIMVAR_CORNER    = 3u;
const uint HDCLAUDE_PRIMVAR_INSTANCE  = 4u;

/// No primitive, or no placement: the point is not on one.
const uint HDCLAUDE_PRIMVAR_NONE = 0xFFFFFFFFu;

/// Where the material is being evaluated.
struct PrimvarSite {
    uint64_t table;
    uint count;
    uint primitive;
    /// The primitive's vertices, and the position of its first corner's value
    /// in a `Corner` primvar: three to a triangle, two to a curve segment.
    uvec3 vertices;
    uvec3 corners;
    /// One weight per vertex, summing to one. A curve segment has two, and a
    /// third of zero.
    vec3 weights;
    uint placement;
};

PrimvarSite hdclaude_primvars =
    PrimvarSite(0ul, 0u, HDCLAUDE_PRIMVAR_NONE, uvec3(0u), uvec3(0u),
                vec3(1.0, 0.0, 0.0), HDCLAUDE_PRIMVAR_NONE);

/// Find `name` with type `kind` where the material is being evaluated: the
/// three elements to blend, or false when the geometry has no such primvar.
/// One element, repeated, for an interpolation that does not vary here.
bool hdclaude_find_primvar(uint name, uint kind, out uint64_t values,
                           out uvec3 elements, out bool varies)
{
    values = 0ul;
    elements = uvec3(0u);
    varies = false;
    // A handful at most: a mesh carries only the primvars its materials read.
    for (uint i = 0u; i < hdclaude_primvars.count; ++i)
    {
        PrimvarEntry entry = PrimvarTable(hdclaude_primvars.table).values[i];
        if (entry.name != name || (entry.format & 15u) != kind)
        {
            continue;
        }
        values = entry.values;
        uint interpolation = entry.format >> 4;
        if (interpolation == HDCLAUDE_PRIMVAR_CONSTANT)
        {
            return true;
        }
        if (interpolation == HDCLAUDE_PRIMVAR_INSTANCE)
        {
            elements = uvec3(hdclaude_primvars.placement - entry.firstPlacement);
            return hdclaude_primvars.placement != HDCLAUDE_PRIMVAR_NONE;
        }
        // The rest belong to a surface, which a point inside a medium has not
        // got: the material's default stands there.
        if (hdclaude_primvars.primitive == HDCLAUDE_PRIMVAR_NONE)
        {
            return false;
        }
        if (interpolation == HDCLAUDE_PRIMVAR_PRIMITIVE)
        {
            elements = uvec3(hdclaude_primvars.primitive);
            return true;
        }
        elements = interpolation == HDCLAUDE_PRIMVAR_VERTEX
                       ? hdclaude_primvars.vertices
                       : hdclaude_primvars.corners;
        varies = true;
        return true;
    }
    return false;
}

vec4 hdclaude_primvar_element(uint64_t values, uint components, uint element)
{
    PrimvarValues source = PrimvarValues(values);
    vec4 value = vec4(0.0);
    for (uint c = 0u; c < components; ++c)
    {
        value[c] = uintBitsToFloat(source.values[element * components + c]);
    }
    return value;
}

/// A float primvar of `components` components, in the first of the result.
vec4 hdclaude_primvar(uint name, uint components, vec4 fallback)
{
    uint64_t values;
    uvec3 elements;
    bool varies;
    if (!hdclaude_find_primvar(name, components, values, elements, varies))
    {
        return fallback;
    }
    vec4 value = hdclaude_primvar_element(values, components, elements.x);
    if (varies)
    {
        value = hdclaude_primvars.weights.x * value +
                hdclaude_primvars.weights.y *
                    hdclaude_primvar_element(values, components, elements.y);
        if (hdclaude_primvars.weights.z != 0.0)
        {
            value += hdclaude_primvars.weights.z *
                     hdclaude_primvar_element(values, components, elements.z);
        }
    }
    return value;
}

/// An integer primvar. An integer is a name rather than a quantity -- an id, a
/// choice -- so between vertices that differ it is the nearest one's, never a
/// number neither of them has.
int hdclaude_primvar_int(uint name, int fallback)
{
    uint64_t values;
    uvec3 elements;
    bool varies;
    if (!hdclaude_find_primvar(name, 1u | 8u, values, elements, varies))
    {
        return fallback;
    }
    uint element = elements.x;
    if (varies)
    {
        vec3 w = hdclaude_primvars.weights;
        element = w.x >= w.y && w.x >= w.z ? elements.x
                                           : (w.y >= w.z ? elements.y : elements.z);
    }
    return int(PrimvarValues(values).values[element]);
}

#endif  // HDCLAUDE_READS_PRIMVARS

#endif  // HDCLAUDE_PRIMVARS_GLSL
