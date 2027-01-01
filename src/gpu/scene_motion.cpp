#include "hdclaude/gpu/scene.h"

#include <algorithm>
#include <cmath>

namespace hdclaude {

namespace {

/// Between which two of a motion's keys a moment of the shutter is, and how far
/// from the first of them.
struct Between {
    std::uint32_t key;
    float t;
};

Between BetweenKeys(float u, std::uint32_t keys)
{
    const float position = std::clamp(u, 0.0f, 1.0f) * static_cast<float>(keys - 1);
    const std::uint32_t key = std::min(static_cast<std::uint32_t>(position), keys - 2u);
    return {key, position - static_cast<float>(key)};
}

}  // namespace

std::uint32_t ShutterPose(std::uint32_t pose, std::uint32_t poses)
{
    // The rank of each pose's radical inverse in base two, which for a number of
    // poses that is a power of two is the bits of its index, turned round.
    std::uint32_t bits = 0;
    while ((1u << bits) < poses) {
        ++bits;
    }
    std::uint32_t found = 0;
    for (std::uint32_t i = 0; i < (1u << bits); ++i) {
        std::uint32_t turned = 0;
        for (std::uint32_t b = 0; b < bits; ++b) {
            turned |= ((i >> b) & 1u) << (bits - 1u - b);
        }
        if (turned < poses) {
            if (found == pose) {
                return turned;
            }
            ++found;
        }
    }
    return 0;
}

bool SceneMoves(const Scene& scene)
{
    return !scene.instanceMotions.empty() ||
           std::any_of(scene.prototypes.begin(), scene.prototypes.end(),
                       [](const MeshPrototype& prototype) {
                           return !prototype.motion.empty();
                       });
}

void PoseScene(const Scene& base, float u, Scene* posed)
{
    for (std::size_t p = 0; p < base.prototypes.size(); ++p) {
        const MeshPrototype& from = base.prototypes[p];
        const std::size_t count = from.positions.size();
        if (from.motionKeys < 2 || count == 0 ||
            from.motion.size() != count * from.motionKeys) {
            continue;
        }
        const Between between = BetweenKeys(u, from.motionKeys);
        std::vector<float> positions(count);
        const float* at = from.positions.data();
        const float* a = from.motion.data() + count * between.key;
        const float* b = a + count;
        for (std::size_t i = 0; i < count; ++i) {
            positions[i] = at[i] + (a[i] + between.t * (b[i] - a[i]));
        }
        posed->prototypes[p].positions = std::move(positions);
    }
    for (const InstanceMotion& motion : base.instanceMotions) {
        if (!motion.transforms || motion.keys < 2) {
            continue;
        }
        const auto [key, t] = BetweenKeys(u, motion.keys);
        const Transform3x4* a =
            motion.transforms + std::size_t(key) * motion.count;
        const Transform3x4* b = a + motion.count;
        for (std::uint32_t i = 0; i < motion.count; ++i) {
            MeshInstance& instance = posed->instances[motion.first + i];
            for (int k = 0; k < 12; ++k) {
                instance.transform.m[k] =
                    a[i].m[k] + t * (b[i].m[k] - a[i].m[k]);
            }
            // Where it was a frame ago is for the motion a reconstruction
            // backend follows, and none follows a film.
            instance.hasPreviousTransform = false;
        }
    }
}

}  // namespace hdclaude
