// Primvars, read by name.
//
// A generated module lists what its material reads -- the hash of each name and
// its type (include/hdclaude/core/primvar.h) -- in hdclaude_primvar_names and
// hdclaude_primvar_kinds, and defines HDCLAUDE_READS_PRIMVARS as how many. The
// material asks for one by its place in that list, with what to use where the
// geometry has none. This file costs a program that reads no primvar nothing.
//
// The kernel says where the material is evaluated with hdclaude_set_primvars,
// which reads all of the list: hdclaude_reconstruct for a surface, the fog walk
// for a point in a medium, and the displace kernel for a vertex. It reads them
// there and not where the material asks, because a kernel evaluates a material
// several times at one point and the driver copies whatever it calls into each
// of those: forty lookups made one program take four minutes to compile.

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

/// What was read: the bits of up to four components, and whether the geometry
/// has it at all.
uvec4 hdclaude_primvar_values[HDCLAUDE_READS_PRIMVARS];
bool hdclaude_primvar_found[HDCLAUDE_READS_PRIMVARS];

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

/// One row of the table at `site`. False when it has no value there.
bool hdclaude_read_primvar(PrimvarSite site, PrimvarEntry entry, out uvec4 bits)
{
    bits = uvec4(0u);
    uint interpolation = entry.format >> 4;
    uvec3 elements = uvec3(0u);
    bool varies = false;
    if (interpolation == HDCLAUDE_PRIMVAR_INSTANCE)
    {
        if (site.placement == HDCLAUDE_PRIMVAR_NONE)
        {
            return false;
        }
        elements = uvec3(site.placement - entry.firstPlacement);
    }
    else if (interpolation != HDCLAUDE_PRIMVAR_CONSTANT)
    {
        // The rest belong to a surface, which a point inside a medium has not
        // got: the material's default stands there.
        if (site.primitive == HDCLAUDE_PRIMVAR_NONE)
        {
            return false;
        }
        varies = interpolation != HDCLAUDE_PRIMVAR_PRIMITIVE;
        elements = !varies ? uvec3(site.primitive)
                           : (interpolation == HDCLAUDE_PRIMVAR_VERTEX
                                  ? site.vertices
                                  : site.corners);
    }

    uint components = entry.format & 7u;
    if ((entry.format & 8u) != 0u)
    {
        // An integer is a name rather than a quantity -- an id, a choice -- so
        // between vertices that differ it is the nearest one's, never a number
        // neither of them has.
        uint element = elements.x;
        if (varies)
        {
            vec3 w = site.weights;
            element = w.x >= w.y && w.x >= w.z
                          ? elements.x
                          : (w.y >= w.z ? elements.y : elements.z);
        }
        bits.x = PrimvarValues(entry.values).values[element * components];
        return true;
    }

    vec4 value = hdclaude_primvar_element(entry.values, components, elements.x);
    if (varies)
    {
        value = site.weights.x * value +
                site.weights.y *
                    hdclaude_primvar_element(entry.values, components, elements.y);
        if (site.weights.z != 0.0)
        {
            value += site.weights.z *
                     hdclaude_primvar_element(entry.values, components, elements.z);
        }
    }
    bits = floatBitsToUint(value);
    return true;
}

/// Read all that the module's materials ask for at `site`.
///
/// The list and the geometry's table are both sorted (PrimvarOrder), so one
/// pass over the two finds everything. Of two rows with one name and type the
/// first counts, which is the nearest to the geometry.
void hdclaude_set_primvars(PrimvarSite site)
{
    for (uint i = 0u; i < HDCLAUDE_READS_PRIMVARS; ++i)
    {
        hdclaude_primvar_found[i] = false;
    }
    uint read = 0u;
    uint row = 0u;
    while (row < site.count && read < HDCLAUDE_READS_PRIMVARS)
    {
        PrimvarEntry entry = PrimvarTable(site.table).values[row];
        uint name = hdclaude_primvar_names[read];
        uint kind = hdclaude_primvar_kinds[read];
        uint has = entry.format & 15u;
        if (name == entry.name && kind == has)
        {
            uvec4 bits;
            hdclaude_primvar_found[read] = hdclaude_read_primvar(site, entry, bits);
            hdclaude_primvar_values[read] = bits;
            ++read;
            ++row;
        }
        else if (name < entry.name || (name == entry.name && kind < has))
        {
            ++read;
        }
        else
        {
            ++row;
        }
    }
}

/// A float primvar, its components in the first of the result.
vec4 hdclaude_primvar(uint read, vec4 fallback)
{
    return hdclaude_primvar_found[read]
               ? uintBitsToFloat(hdclaude_primvar_values[read])
               : fallback;
}

int hdclaude_primvar_int(uint read, int fallback)
{
    return hdclaude_primvar_found[read] ? int(hdclaude_primvar_values[read].x)
                                        : fallback;
}

#endif  // HDCLAUDE_READS_PRIMVARS

#endif  // HDCLAUDE_PRIMVARS_GLSL
