#include "hdclaude/gpu/scene.h"

#include <algorithm>
#include <cmath>

namespace hdclaude {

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
        if (from.motion.size() != from.positions.size() || from.motion.empty()) {
            continue;
        }
        // `positions` is where they are at the frame itself.
        const float along = u - base.shutterNow;
        std::vector<float> positions(from.positions.size());
        const float* at = from.positions.data();
        const float* gone = from.motion.data();
        for (std::size_t i = 0; i < positions.size(); ++i) {
            positions[i] = at[i] + along * gone[i];
        }
        posed->prototypes[p].positions = std::move(positions);
    }
    for (const InstanceMotion& motion : base.instanceMotions) {
        if (!motion.transforms || motion.keys < 2) {
            continue;
        }
        const float position = std::clamp(u, 0.0f, 1.0f) *
                               static_cast<float>(motion.keys - 1);
        const std::uint32_t key =
            std::min(static_cast<std::uint32_t>(position), motion.keys - 2u);
        const float t = position - static_cast<float>(key);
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
