// Caustics: light that a mirror-smooth surface focuses onto something else.
//
// A path from the camera cannot find a distant light through water, or a small
// lamp. Next-event
// estimation is stopped by the surface, and a scattered ray refracts into half
// a degree of sky about once in a hundred thousand tries. So that light is
// traced from the light instead (docs/caustics.md): each sample first sends
// `frame.causticPhotons` photons through the ordinary `extend` and `shade`
// kernels, storing one wherever a photon that has crossed at least one
// mirror-smooth surface meets something that is not, and the camera's paths then
// gather the ones around each of their own vertices.
//
// What is delivered is exactly one class of path: light, one or more scatterings
// by smooth lobes, one by a lobe that is not. The camera's paths estimate every
// other class. They leave this one alone at both of the places they would find
// it: where a ray reaches the light (environment.comp.glsl), and where a smooth
// lobe, whose width is small but not zero, is sampled towards it
// (shade.comp.glsl). HDCLAUDE_PATH_ROUGH and HDCLAUDE_PATH_CAUSTIC say which
// paths those are.
//
// A photon has four wavelengths of its own, spread evenly over the range, and
// carries what has happened to the light on the way rather than the light: its
// spectrum is put in at the wavelengths of the path that collects it. So a path
// takes a photon whose wavelengths are near its own, and all that is blurred
// across the spectrum is the way's own colour (hdclaude_caustic_flux).

#ifndef HDCLAUDE_CAUSTICS_GLSL
#define HDCLAUDE_CAUSTICS_GLSL

struct CausticPhoton {
    vec3 direction;     // the way it was travelling
    uint tag;           // emission cell, and how it is filed (below)
    // Power per lane, for a light of one unit at every wavelength; in a medium,
    // fluence times volume.
    vec4 flux;
};

// As a photon is stored, before they are sorted.
struct CausticStored {
    vec4 spot;          // its position, and the first lane's wavelength
    CausticPhoton photon;
    uint bucket;
};

// In a tag: whether it lies in a medium, and the hash grid's level it is filed
// at (hdclaude_caustic_tag).
#define HDCLAUDE_CAUSTIC_VOLUME (1u << 30)
#define HDCLAUDE_CAUSTIC_LEVELS 18
#define HDCLAUDE_CAUSTIC_FILED  (HDCLAUDE_CAUSTIC_VOLUME | (0x1ffu << HDCLAUDE_CAUSTIC_LEVELS))
#define HDCLAUDE_CAUSTIC_NONE   0xffffffffu

// Mirrored in path_tracer.cpp.
#define HDCLAUDE_CAUSTIC_LIGHTS 4u
#define HDCLAUDE_CAUSTIC_GRID   256u
#define HDCLAUDE_CAUSTIC_CELLS \
    (HDCLAUDE_CAUSTIC_LIGHTS * HDCLAUDE_CAUSTIC_GRID * HDCLAUDE_CAUSTIC_GRID)
#define HDCLAUDE_CAUSTIC_BUCKETS  (1u << 20)
#define HDCLAUDE_CAUSTIC_RING   262144u
// About how many of those one sample writes for each vertex of its paths.
#define HDCLAUDE_CAUSTIC_VOTES  22938u

layout(set = 0, binding = 44, scalar) buffer CausticPhotons {
    CausticStored values[];
} causticPhotons;

// The photons of each bucket of the hash grid: where they start among the sorted
// ones, and where they end. While photons are traced, `y` counts them.
layout(set = 0, binding = 45, scalar) buffer CausticBuckets {
    uvec2 values[];
} causticBuckets;

// The photons again, those of a bucket next to each other (caustics.comp.glsl).
// Where each is and its first wavelength apart from what it carries, because a
// path that gathers turns most of them down on those alone.
layout(set = 0, binding = 47, scalar) buffer CausticSpots {
    vec4 values[];
} causticSpots;

layout(set = 0, binding = 48, scalar) buffer CausticSorted {
    CausticPhoton values[];
} causticSorted;

// Where the light should be sent. Each light has a square grid: a distant one
// across the scene, seen along the light, and a lamp over the directions it
// shines in. `ring` lists the cells the last few samples'
// camera paths wanted light from, `counts` is its histogram, and `density` the
// histogram blurred, which is the density photons are emitted with. A few
// samples rather than one, because a cell that is seldom asked for and then
// forgotten sends few photons with a great deal in each, which are bright dots.
layout(set = 0, binding = 46, scalar) buffer CausticGuide {
    uint photonCount;
    uint stored;        // over the whole call, for the host
    uint ringCount;     // ever written; the ring holds the last of them
    uint sorted;        // places handed out among the sorted photons
    uint ring[HDCLAUDE_CAUSTIC_RING];
    uint counts[HDCLAUDE_CAUSTIC_CELLS];
    float density[HDCLAUDE_CAUSTIC_CELLS];
    // A bit for each bucket of the hash grid that holds a photon. Most of those
    // a path asks about are empty, and this is small enough to stay in a cache.
    uint occupied[HDCLAUDE_CAUSTIC_BUCKETS / 32u];
} causticGuide;

// --- The grid of a light -------------------------------------------------------

/// The sphere around a lamp that its photons are aimed at: its radius, and the
/// sine of half the angle of the cap of it the lamp's light goes through.
///
/// All of a lamp's light crosses a sphere around it once, on the way out, so
/// points on that sphere stand for all of it as points on the plane across the
/// scene do for a distant light. Its size is free. This one passes through the
/// scene's middle, where the two directions, from the lamp's centre and from the
/// point of it a photon leaves, agree best.
vec2 hdclaude_caustic_cap(Light light)
{
    float bound = light.type == HDCLAUDE_LIGHT_RECT ||
                          light.type == HDCLAUDE_LIGHT_CYLINDER
                      ? length(vec3(length(light.uAxis), length(light.vAxis),
                                    light.radius))
                      : light.radius;
    float reach = max(4.0 * bound, distance(light.position, frame.causticScene.xyz));
    // A rectangle and a disk shine from one face, and a cone cuts off sooner. A
    // photon that leaves the lamp's edge meets the sphere a little further
    // round than it is headed, by no more than the lamp's size in it.
    float widest = light.type == HDCLAUDE_LIGHT_RECT ||
                           light.type == HDCLAUDE_LIGHT_DISK
                       ? 1.57079632679
                       : 3.14159265359;
    if (light.coneCosAngle > -1.0)
    {
        widest = min(widest, acos(clamp(light.coneCosAngle, -1.0, 1.0)));
    }
    widest = min(widest + asin(clamp(bound / max(reach, 1.0e-20), 0.0, 1.0)) + 1.0e-3,
                 3.14159265359);
    return vec2(reach, sin(0.5 * widest));
}

// A sun's cells are even across a scene that is about as large as what is looked at.
// Across one that goes on to a horizon they would be tens of metres each, and next to
// no photon would come down where the camera is. There they grow with the distance
// from `frame.causticFocus`, as a pixel does.

/// The focus in the plane facing the light, -1 to 1 across the scene.
vec2 hdclaude_caustic_focus(vec3 t, vec3 b)
{
    vec3 offset = (frame.causticFocus.xyz - frame.causticScene.xyz) /
                  frame.causticScene.w;
    return clamp(vec2(dot(offset, t), dot(offset, b)), vec2(-0.9), vec2(0.9));
}

/// Where a place in that plane is on the grid, -1 to 1 too.
vec2 hdclaude_caustic_squeeze(vec2 at, vec2 focus)
{
    float k = frame.causticFocus.w;
    if (!(k > 0.0))
    {
        return at;
    }
    vec2 off = at - focus;
    vec2 room = vec2(1.0) - focus * sign(off);
    return sign(off) * log(vec2(1.0) + k * abs(off) / room) / log(1.0 + k);
}

/// The other way round. `area` is how much larger the plane is there than the grid.
vec2 hdclaude_caustic_spread(vec2 grid, vec2 focus, out float area)
{
    float k = frame.causticFocus.w;
    area = 1.0;
    if (!(k > 0.0))
    {
        return grid;
    }
    vec2 room = vec2(1.0) - focus * sign(grid);
    float rate = log(1.0 + k);
    vec2 grown = exp(abs(grid) * rate);
    area = room.x * room.y * grown.x * grown.y * rate * rate / (k * k);
    return focus + sign(grid) * room * (grown - 1.0) / k;
}

/// The cell of `slot`'s grid whose light would pass through `position` if
/// nothing bent it, or HDCLAUDE_CAUSTIC_NONE outside the grid.
uint hdclaude_caustic_cell(uint slot, vec3 position)
{
    Light light = lights.values[frame.causticLights[slot]];
    vec3 t, b;
    vec2 at;
    if (light.type == HDCLAUDE_LIGHT_DISTANT)
    {
        hdclaude_light_basis(normalize(-light.direction), t, b);
        vec3 offset = (position - frame.causticScene.xyz) / frame.causticScene.w;
        at = hdclaude_caustic_squeeze(vec2(dot(offset, t), dot(offset, b)),
                                      hdclaude_caustic_focus(t, b));
    }
    else
    {
        // Lambert's azimuthal map, which keeps areas: the distance from the
        // middle goes as the sine of half the angle off the lamp's axis.
        vec3 axis = normalize(light.direction);
        vec3 towards = normalize(position - light.position);
        hdclaude_light_basis(axis, t, b);
        float sine = sqrt(max(0.5 - 0.5 * dot(towards, axis), 0.0)) /
                     hdclaude_caustic_cap(light).y;
        vec2 around = vec2(dot(towards, t), dot(towards, b));
        at = around * (sine / max(length(around), 1.0e-20));
        // The square's corners are off the cap.
        if (!(sine < 1.0))
        {
            return HDCLAUDE_CAUSTIC_NONE;
        }
    }
    at = (at * 0.5 + 0.5) * float(HDCLAUDE_CAUSTIC_GRID);
    if (any(lessThan(at, vec2(0.0))) ||
        any(greaterThanEqual(at, vec2(float(HDCLAUDE_CAUSTIC_GRID)))))
    {
        return HDCLAUDE_CAUSTIC_NONE;
    }
    uvec2 cell = uvec2(at);
    return (slot * HDCLAUDE_CAUSTIC_GRID + cell.y) * HDCLAUDE_CAUSTIC_GRID + cell.x;
}

void hdclaude_caustic_want_cell(uint cell)
{
    if (cell == HDCLAUDE_CAUSTIC_NONE)
    {
        return;
    }
    uint entry = atomicAdd(causticGuide.ringCount, 1u);
    uint replaced =
        atomicExchange(causticGuide.ring[entry % HDCLAUDE_CAUSTIC_RING], cell);
    atomicAdd(causticGuide.counts[cell], 1u);
    if (replaced != HDCLAUDE_CAUSTIC_NONE)
    {
        atomicAdd(causticGuide.counts[replaced], 0xffffffffu);
    }
}

/// Whether this vertex is one of those that say where light is wanted. A draw
/// of its own rather than from the path's stream, and rare enough that the ring
/// holds several samples' worth.
bool hdclaude_caustic_votes(uint path, uint rng)
{
    uint state = rng ^ (path * 2654435761u) ^ 0x3c6ef372u;
    return hdclaude_random(state) <
           float(HDCLAUDE_CAUSTIC_VOTES) / float(frame.pathCount);
}

/// Ask for more light by the way a photon that has just been collected came.
///
/// As often as it carried much: a photon sent where few are carries the more
/// for it, and if its cell were asked for no more often than any other, few is
/// what it would stay. The usual photon it is measured against is that of a
/// cell taken from the ring.
void hdclaude_caustic_want_photon(uint cell, uint path, uint rng)
{
    uint state = rng ^ (path * 2246822519u) ^ 0x51ed270bu;
    uint total = min(causticGuide.ringCount, HDCLAUDE_CAUSTIC_RING);
    if (cell == HDCLAUDE_CAUSTIC_NONE || total == 0u)
    {
        return;
    }
    uint usual = causticGuide.ring[
        min(uint(hdclaude_random(state) * float(total)), total - 1u)];
    float ratio = usual == HDCLAUDE_CAUSTIC_NONE
                      ? 1.0
                      : causticGuide.density[usual] /
                            max(causticGuide.density[cell], 1.0e-30);
    float votes = ratio * float(HDCLAUDE_CAUSTIC_VOTES) / float(frame.pathCount);
    // Enough to be noticed; what it leads to asks for the rest.
    int count = int(min(votes, 32.0) + hdclaude_random(state));
    for (int i = 0; i < count; ++i)
    {
        hdclaude_caustic_want_cell(cell);
    }
}

/// Ask for light at `position`, from one of the lights.
void hdclaude_caustic_want(vec3 position, uint path, uint rng)
{
    uint slot = (path + frame.sampleIndex) % frame.causticLightCount;
    hdclaude_caustic_want_cell(hdclaude_caustic_cell(slot, position));
}

// --- The store ----------------------------------------------------------------

/// How far around `position` photons are gathered: a few pixels as the camera
/// sees them, so the blur is the same in the picture at any distance.
float hdclaude_caustic_radius(vec3 position, bool volume)
{
    float radius = frame.causticRadius.x *
                       distance(position, frame.cameraToWorld[3].xyz) +
                   frame.causticRadius.y;
    // The light in water changes slowly across a beam's width, and there is far
    // less of it stored for a given radius.
    return volume ? 4.0 * radius : radius;
}

/// The hash grid's level for a gather radius: cells of 2^level, one to two radii
/// across. Larger ones hold more photons out of reach, smaller ones are more to
/// look in.
int hdclaude_caustic_level(float radius)
{
    return int(ceil(log2(max(radius, 1.0e-20))));
}

uint hdclaude_caustic_bucket(ivec3 cell, int level, bool volume)
{
    uint h = uint(cell.x) * 73856093u ^ uint(cell.y) * 19349663u ^
             uint(cell.z) * 83492791u ^ uint(level) * 2654435761u ^
             (volume ? 0x9e3779b9u : 0u);
    h ^= h >> 16;
    h *= 2246822519u;
    h ^= h >> 13;
    h *= 3266489917u;
    h ^= h >> 16;
    return h & (HDCLAUDE_CAUSTIC_BUCKETS - 1u);
}

uint hdclaude_caustic_tag(int level, bool volume)
{
    return (uint(level + 256) << HDCLAUDE_CAUSTIC_LEVELS) |
           (volume ? HDCLAUDE_CAUSTIC_VOLUME : 0u);
}

void hdclaude_caustic_store(vec3 position, vec3 direction, vec4 flux, uint path,
                            bool volume)
{
    uint index = atomicAdd(causticGuide.photonCount, 1u);
    if (index >= uint(causticPhotons.values.length()))
    {
        return;
    }
    atomicAdd(causticGuide.stored, 1u);
    int level = hdclaude_caustic_level(hdclaude_caustic_radius(position, volume));
    ivec3 cell = ivec3(floor(position * exp2(float(-level))));
    uint bucket = hdclaude_caustic_bucket(cell, level, volume);

    CausticStored stored;
    stored.spot = vec4(position, pathWavelengths.values[path].x);
    stored.photon.direction = direction;
    stored.photon.tag = pathPixel.values[path] | hdclaude_caustic_tag(level, volume);
    stored.photon.flux = flux;
    stored.bucket = bucket;
    causticPhotons.values[index] = stored;
    atomicAdd(causticBuckets.values[bucket].y, 1u);
}

/// Whether light `index` sends photons.
bool hdclaude_sends_photons(uint index)
{
    for (uint slot = 0u; slot < frame.causticLightCount; ++slot)
    {
        if (frame.causticLights[slot] == index)
        {
            return frame.causticPhotons > 0u;
        }
    }
    return false;
}

/// The light a photon came from.
uint hdclaude_caustic_light(CausticPhoton photon)
{
    uint cell = photon.tag & (HDCLAUDE_CAUSTIC_CELLS - 1u);
    return frame.causticLights[cell / (HDCLAUDE_CAUSTIC_GRID * HDCLAUDE_CAUSTIC_GRID)];
}

/// Each sending light's spectrum at a path's wavelengths.
void hdclaude_caustic_spectra(vec4 lambda,
                              out vec4 spectra[HDCLAUDE_CAUSTIC_LIGHTS])
{
    for (uint slot = 0u; slot < HDCLAUDE_CAUSTIC_LIGHTS; ++slot)
    {
        spectra[slot] = vec4(0.0);
        if (slot < frame.causticLightCount)
        {
            // Unshaped: what a lamp's cone leaves of it is in its photons.
            Light light = lights.values[frame.causticLights[slot]];
            spectra[slot] = hdclaude_upsample_emission(
                light.radiance, lambda, light.colorTemperature,
                light.temperatureScale);
        }
    }
}

/// How far from its own wavelengths a path takes a photon's, in all, as a share
/// of the distance between two lanes: half of 117.5 nm.
const float kHdclaudeCausticBand = 0.5;

/// The nearest of a photon's lanes to a path's first, and how far off it is, both
/// in lanes.
vec2 hdclaude_caustic_lane(float hero, float first)
{
    const float stride = 0.25 * (kHdclaudeLambdaMax - kHdclaudeLambdaMin);
    float lanes = (first - hero) / stride;
    float nearest = floor(lanes + 0.5);
    return vec2(nearest, abs(lanes - nearest));
}

bool hdclaude_caustic_near(float hero, float first)
{
    return hdclaude_caustic_lane(hero, first).y <= 0.5 * kHdclaudeCausticBand;
}

/// What a photon near a path of wavelengths `lambda` brings it.
///
/// Lanes are a quarter of the range apart and wrap around it, in a photon as in
/// a path, so all four of one are the same distance from the nearest of the
/// other's. A dispersive surface leaves a packet its first lane, times four: the
/// path that lane matches is found one time in four.
vec4 hdclaude_caustic_flux(CausticPhoton photon, float hero, vec4 lambda,
                           vec4 spectra[HDCLAUDE_CAUSTIC_LIGHTS])
{
    int first = int(hdclaude_caustic_lane(hero, lambda.x).x);
    uint cell = photon.tag & (HDCLAUDE_CAUSTIC_CELLS - 1u);
    return vec4(photon.flux[first & 3], photon.flux[(first + 1) & 3],
                photon.flux[(first + 2) & 3], photon.flux[(first + 3) & 3]) *
           spectra[cell / (HDCLAUDE_CAUSTIC_GRID * HDCLAUDE_CAUSTIC_GRID)] /
           kHdclaudeCausticBand;
}

// Every photon within the square root of `reach2` of `position` whose
// wavelengths are near `lambda`, one `BODY` each with `photon` in scope.
//
// Most photons looked at are turned down, on their distance or on their
// wavelength, so those two are read by themselves (CausticSpots) and the rest
// only for a photon that passes.
//
// Photons are filed by the radius at their own position, which near the edge
// between two levels is not the one at the vertex, so both are searched. Two
// cells can share a bucket: a photon counts only from the cell it lies in.
#define HDCLAUDE_CAUSTIC_FOR_EACH(position_, radius_, reach2_, volume_, lambda_, BODY) \
    {                                                                           \
        int low_ = hdclaude_caustic_level((radius_) * 0.9);                     \
        int high_ = hdclaude_caustic_level((radius_) * 1.1);                    \
        for (int level_ = low_; level_ <= high_; ++level_)                      \
        {                                                                       \
            float scale_ = exp2(float(-level_));                                \
            uint tag_ = hdclaude_caustic_tag(level_, volume_);                  \
            ivec3 from_ = ivec3(floor(((position_) - (radius_)) * scale_));     \
            ivec3 to_ = ivec3(floor(((position_) + (radius_)) * scale_));       \
            for (int z_ = from_.z; z_ <= to_.z; ++z_)                           \
            for (int y_ = from_.y; y_ <= to_.y; ++y_)                           \
            for (int x_ = from_.x; x_ <= to_.x; ++x_)                           \
            {                                                                   \
                ivec3 cell_ = ivec3(x_, y_, z_);                                \
                /* A corner of the box around the search, out of its reach. */  \
                vec3 gap_ = (position_) * scale_ -                              \
                            clamp((position_) * scale_, vec3(cell_),            \
                                  vec3(cell_) + 1.0);                           \
                if (dot(gap_, gap_) >= (reach2_) * scale_ * scale_ * 1.001)     \
                {                                                               \
                    continue;                                                   \
                }                                                               \
                uint bucket_ = hdclaude_caustic_bucket(cell_, level_, volume_); \
                if ((causticGuide.occupied[bucket_ >> 5u] &                     \
                     (1u << (bucket_ & 31u))) == 0u)                            \
                {                                                               \
                    continue;                                                   \
                }                                                               \
                uvec2 range_ = causticBuckets.values[bucket_];                  \
                for (uint at_ = range_.x; at_ < range_.y; ++at_)                \
                {                                                               \
                    vec4 spot_ = causticSpots.values[at_];                      \
                    vec3 offset_ = spot_.xyz - (position_);                     \
                    if (dot(offset_, offset_) >= (reach2_) ||                   \
                        !hdclaude_caustic_near(spot_.w, (lambda_).x) ||         \
                        any(notEqual(ivec3(floor(spot_.xyz * scale_)), cell_))) \
                    {                                                           \
                        continue;                                               \
                    }                                                           \
                    CausticPhoton photon = causticSorted.values[at_];           \
                    if ((photon.tag & HDCLAUDE_CAUSTIC_FILED) != tag_)          \
                    {                                                           \
                        continue;                                               \
                    }                                                           \
                    BODY                                                        \
                }                                                               \
            }                                                                   \
        }                                                                       \
    }

/// What the photons in a medium around `position` scatter back along a camera
/// path travelling in `direction`: the integral of the phase function times
/// L / n^2, per lane. Henyey-Greenstein with asymmetry `g`.
vec4 hdclaude_caustic_in_scatter(vec3 position, vec3 direction, float g,
                                 uint path, uint rng)
{
    float radius = hdclaude_caustic_radius(position, true);
    vec4 lambda = pathWavelengths.values[path];
    vec4 spectra[HDCLAUDE_CAUSTIC_LIGHTS];
    hdclaude_caustic_spectra(lambda, spectra);
    vec4 sum = vec4(0.0);
    uint chosen = HDCLAUDE_CAUSTIC_NONE;
    float total = 0.0;
    uint state = rng ^ 0x7f4a7c15u;
    HDCLAUDE_CAUSTIC_FOR_EACH(position, radius, radius * radius, true, lambda,
    {
        float inside = 1.0 - dot(offset_, offset_) / (radius * radius);
        if (inside > 0.0)
        {
            float cosTheta = dot(direction, -photon.direction);
            float base = max(1.0 + g * g - 2.0 * g * cosTheta, 1.0e-6);
            float phase = (1.0 - g * g) / (12.5663706144 * base * sqrt(base));
            vec4 carried = hdclaude_caustic_flux(photon, spot_.w, lambda, spectra) *
                           (phase * inside);
            sum += carried;
            float weight = dot(abs(carried), vec4(1.0));
            total += weight;
            if (hdclaude_random(state) * total < weight)
            {
                chosen = photon.tag & (HDCLAUDE_CAUSTIC_CELLS - 1u);
            }
        }
    })
    if (hdclaude_caustic_votes(path, rng))
    {
        hdclaude_caustic_want(position, path, rng);
    }
    hdclaude_caustic_want_photon(chosen, path, rng);
    // Epanechnikov's kernel in three dimensions.
    float index = pathIndex.values[path];
    return sum * (15.0 / (8.0 * 3.14159265359 * radius * radius * radius) /
                  (index * index));
}

#endif
