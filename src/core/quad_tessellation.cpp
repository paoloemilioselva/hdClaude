#include "hdclaude/core/quad_tessellation.h"

#include <algorithm>
#include <cmath>

namespace hdclaude {

namespace {

/// The corners of the domain, in the order a quad's vertices are given.
constexpr float kCorner[4][2] = {{0.0f, 0.0f}, {1.0f, 0.0f},
                                 {1.0f, 1.0f}, {0.0f, 1.0f}};

/// A point `t` of the way along side `side`, with t in [0, 1].
void OnSide(int side, float t, float* u, float* v)
{
    const float* from = kCorner[side];
    const float* to = kCorner[(side + 1) % 4];
    *u = from[0] + (to[0] - from[0]) * t;
    *v = from[1] + (to[1] - from[1]) * t;
}

/// How finely the inside is cut along u and along v: each at the larger of the
/// two sides that run its way. With anything cut at all there is at least one
/// point inside, for the sides to be stitched to.
void InnerRates(const int rate[4], int* across, int* up)
{
    *across = std::max(rate[0], rate[2]);
    *up = std::max(rate[1], rate[3]);
    if (*across > 1 || *up > 1) {
        *across = std::max(*across, 2);
        *up = std::max(*up, 2);
    }
}

}  // namespace

int EdgeTessellationRate(float lengthInPixels, float targetPixels)
{
    const float target = std::max(targetPixels, 0.01f);
    if (!(lengthInPixels > target)) {
        return 1;
    }
    // The next power of two at or above the ratio, which is the same rounding
    // a refinement level gets: one more level is one more halving.
    const float exponent = std::ceil(std::log2(lengthInPixels / target) - 1.0e-4f);
    const int rate = 1 << std::clamp(static_cast<int>(exponent), 0, 20);
    return std::clamp(rate, 1, kMaxEdgeRate);
}

int EdgeRateForLevel(int level)
{
    const int clamped = std::clamp(level, 0, 20);
    return std::clamp(1 << clamped, 1, kMaxEdgeRate);
}

std::size_t QuadTriangleCount(const int edgeRates[4])
{
    int rate[4];
    std::size_t perimeter = 0;
    for (int side = 0; side < 4; ++side) {
        rate[side] = std::clamp(edgeRates[side], 1, kMaxEdgeRate);
        perimeter += static_cast<std::size_t>(rate[side]);
    }
    int across = 1;
    int up = 1;
    InnerRates(rate, &across, &up);
    if (across < 2) {
        return 2;
    }
    // The grid inside, and between it and the sides one triangle for every
    // segment of either.
    const auto i = static_cast<std::size_t>(across - 2);
    const auto j = static_cast<std::size_t>(up - 2);
    return 2 * i * j + perimeter + 2 * (i + j);
}

QuadTessellation TessellateQuad(const int edgeRates[4])
{
    QuadTessellation result;

    int rate[4];
    for (int side = 0; side < 4; ++side) {
        rate[side] = std::clamp(edgeRates[side], 1, kMaxEdgeRate);
    }
    int across = 1;
    int up = 1;
    InnerRates(rate, &across, &up);

    const auto addSample = [&result](float u, float v) {
        const auto index = static_cast<std::uint32_t>(result.SampleCount());
        result.uv.push_back(u);
        result.uv.push_back(v);
        return index;
    };
    const auto addTriangle = [&result](std::uint32_t a, std::uint32_t b,
                                       std::uint32_t c) {
        if (a == b || b == c || a == c) {
            // Two samples of a stitch can coincide where a side's rate and the
            // interior's agree at a corner. A triangle of no area is not a
            // triangle, and one in an acceleration structure is a primitive
            // that can never be hit but is always tested.
            return;
        }
        result.indices.push_back(a);
        result.indices.push_back(b);
        result.indices.push_back(c);
    };

    // --- The boundary ---------------------------------------------------------
    //
    // Walked from (0, 0) round, each side contributing its samples but not its
    // last -- that one is the next side's first, and a boundary that repeated
    // it would be two rings rather than one.
    std::vector<std::uint32_t> boundary;
    std::vector<int> sideStart(5, 0);
    for (int side = 0; side < 4; ++side) {
        sideStart[side] = static_cast<int>(boundary.size());
        for (int step = 0; step < rate[side]; ++step) {
            float u = 0.0f;
            float v = 0.0f;
            OnSide(side, static_cast<float>(step) /
                             static_cast<float>(rate[side]), &u, &v);
            boundary.push_back(addSample(u, v));
        }
    }
    sideStart[4] = static_cast<int>(boundary.size());
    result.boundarySamples = result.SampleCount();

    // Every side one segment: the domain is its four corners and nothing else.
    if (across < 2) {
        addTriangle(boundary[0], boundary[1], boundary[2]);
        addTriangle(boundary[0], boundary[2], boundary[3]);
        return result;
    }

    // --- The interior grid ----------------------------------------------------
    //
    // The points strictly inside, each axis at the larger rate of the two sides
    // along it. Its own border is what the sides are stitched to, and
    // everything within that border is a regular grid of quads.
    //
    // One rate for both axes would cut a long thin face as finely across as
    // along: a hundred times the triangles, for a face no better described.
    const int columns = across - 1;
    const int rows = up - 1;
    std::vector<std::uint32_t> grid(static_cast<std::size_t>(rows) * columns);
    for (int j = 0; j < rows; ++j) {
        for (int i = 0; i < columns; ++i) {
            const float u = static_cast<float>(i + 1) / static_cast<float>(across);
            const float v = static_cast<float>(j + 1) / static_cast<float>(up);
            grid[static_cast<std::size_t>(j) * columns + i] = addSample(u, v);
        }
    }
    const auto at = [&grid, columns](int i, int j) {
        return grid[static_cast<std::size_t>(j) * columns + i];
    };

    for (int j = 0; j + 1 < rows; ++j) {
        for (int i = 0; i + 1 < columns; ++i) {
            addTriangle(at(i, j), at(i + 1, j), at(i + 1, j + 1));
            addTriangle(at(i, j), at(i + 1, j + 1), at(i, j + 1));
        }
    }

    // --- Stitching ------------------------------------------------------------
    //
    // Each side against the run of the interior border that faces it, from one
    // interior corner to the next. Both runs are walked together, advancing
    // whichever has the nearer next sample, which is what makes the result
    // depend on the rates alone and not on which of the two is finer.
    //
    // The corner wedges need no special case: side e's walk starts on the same
    // pair that side e-1's ends on, so the wedge between them is covered by the
    // first triangle of one and the last of the other.
    const auto innerRun = [&](int side) {
        const int length = side % 2 == 0 ? columns : rows;
        std::vector<std::uint32_t> run;
        run.reserve(static_cast<std::size_t>(length));
        for (int k = 0; k < length; ++k) {
            switch (side) {
                case 0: run.push_back(at(k, 0)); break;
                case 1: run.push_back(at(columns - 1, k)); break;
                case 2: run.push_back(at(columns - 1 - k, rows - 1)); break;
                default: run.push_back(at(0, rows - 1 - k)); break;
            }
        }
        return run;
    };

    for (int side = 0; side < 4; ++side) {
        // The side's own samples, this time including its last, which is the
        // next side's first.
        std::vector<std::uint32_t> outer;
        outer.reserve(static_cast<std::size_t>(rate[side]) + 1);
        for (int step = 0; step <= rate[side]; ++step) {
            const int index = sideStart[side] + step;
            outer.push_back(boundary[static_cast<std::size_t>(index) %
                                     boundary.size()]);
        }

        const std::vector<std::uint32_t> in = innerRun(side);
        const int outerSteps = rate[side];
        const int innerSteps = static_cast<int>(in.size()) - 1;

        std::size_t o = 0;
        std::size_t i = 0;
        while (o < outer.size() - 1 || i + 1 < in.size()) {
            // Where each walk has reached, as a fraction of its own run, so
            // the two are compared on the same scale.
            const float outerAt =
                static_cast<float>(o) / static_cast<float>(outerSteps);
            const float innerAt =
                innerSteps > 0
                    ? static_cast<float>(i) / static_cast<float>(innerSteps)
                    : 1.0f;
            const bool advanceOuter =
                i + 1 >= in.size() ||
                (o + 1 < outer.size() && outerAt <= innerAt);
            if (advanceOuter) {
                addTriangle(outer[o], outer[o + 1], in[i]);
                ++o;
            } else {
                addTriangle(outer[o], in[i + 1], in[i]);
                ++i;
            }
        }
    }

    return result;
}

}  // namespace hdclaude
