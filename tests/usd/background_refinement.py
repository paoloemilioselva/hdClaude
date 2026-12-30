"""Refining what is drawn already does not hold the window, or change the end.

The view that a mesh is refined for is known only after the first picture, so
all meshes are refined after it, and that is done on another thread while the
first picture stays. This has one engine, with a ring, and a cube whose refined
shape is far from its cage, and checks by picking, as incremental_sync.py does,
against an engine that refines in place:

  first      frames come back while the meshes are refined, none of them says it
             is finished, and the one that does has the refined shapes
  moved      a mesh moved while it is being refined again is where it was moved
             to, and refined
  removed    a mesh removed meanwhile is gone, and does not come back
  put back   and is there again when it is put back
  closed     the engine can be deleted meanwhile

A control compares the cages with the refined shapes, and must see a difference.

Usage: python background_refinement.py <output directory>
Runs in the OpenUSD environment, like incremental_sync.py.
"""

import math
import os
import sys
import time

os.environ["HDCLAUDE_SAMPLES_PER_PIXEL"] = "4"
os.environ["HDCLAUDE_RECONSTRUCTION"] = "off"
os.environ["HDCLAUDE_SUBDIVISION_LEVEL"] = "3"
os.environ["HDCLAUDE_PER_FACE_SUBDIVISION"] = "1"
# Refining takes milliseconds here, so it is held back for long enough to be sure
# that what is done meanwhile is.
os.environ["HDCLAUDE_REFINEMENT_HOLD_MS"] = "700"

from pxr import Gf, Usd, UsdGeom, UsdLux

from incremental_sync import (CUBE_COUNTS, CUBE_INDICES, CUBE_POINTS, View,
                              disagreements, gl_context)

AROUND = 60
RINGS = 40


def make_stage(path):
    if os.path.exists(path):
        os.remove(path)
    stage = Usd.Stage.CreateNew(path)
    UsdGeom.SetStageUpAxis(stage, UsdGeom.Tokens.y)
    camera = UsdGeom.Camera.Define(stage, "/camera")
    camera.AddTranslateOp().Set(Gf.Vec3d(0, 0, 6))
    camera.CreateFocalLengthAttr(35.0)
    camera.CreateHorizontalApertureAttr(36.0)
    camera.CreateVerticalApertureAttr(24.0)
    camera.CreateClippingRangeAttr(Gf.Vec2f(0.1, 100.0))
    UsdLux.DistantLight.Define(stage, "/World/Sun")

    cube = UsdGeom.Mesh.Define(stage, "/World/Cube")
    cube.CreatePointsAttr(CUBE_POINTS)
    cube.CreateFaceVertexCountsAttr(CUBE_COUNTS)
    cube.CreateFaceVertexIndicesAttr(CUBE_INDICES)
    cube.AddTranslateOp().Set(Gf.Vec3d(-1.6, 0.0, 0.0))

    ring = UsdGeom.Mesh.Define(stage, "/World/Ring")
    points, indices = [], []
    for r in range(RINGS):
        b = 2 * math.pi * r / RINGS
        for i in range(AROUND):
            a = 2 * math.pi * i / AROUND
            far = 0.9 + 0.35 * math.cos(b)
            points.append((far * math.cos(a), far * math.sin(a),
                           0.35 * math.sin(b)))
            r1, i1 = (r + 1) % RINGS, (i + 1) % AROUND
            indices += [r * AROUND + i, r * AROUND + i1, r1 * AROUND + i1,
                        r1 * AROUND + i]
    ring.CreatePointsAttr(points)
    ring.CreateFaceVertexCountsAttr([4] * (AROUND * RINGS))
    ring.CreateFaceVertexIndicesAttr(indices)
    ring.AddTranslateOp().Set(Gf.Vec3d(1.5, 0.0, 0.0))
    return stage


class Refining(View):
    """A view of which some settings are its own, and that waits for the end."""

    def __init__(self, stage, **settings):
        super().__init__(stage)
        self.asked = 0
        for key, value in settings.items():
            self.engine.SetRendererSetting(key, value)

    def frame(self):
        self.engine.Render(self.stage.GetPseudoRoot(), self.params)
        return self.engine.IsConverged()

    def render(self):
        end = time.time() + 60
        frames = 1
        while not self.frame():
            frames += 1
            if time.time() > end:
                raise SystemExit("FAIL: it does not finish")
        return frames

    def refine_again(self):
        """Ask for all meshes to be refined again, and leave it under way."""
        self.asked += 1
        self.engine.SetRendererSetting("retessellate", self.asked)
        return not any([self.frame(), self.frame()])


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else os.getcwd()
    os.makedirs(out, exist_ok=True)
    stage = make_stage(os.path.join(out, "background_refinement.usda"))
    context = gl_context()
    failures = 0

    def report(label, ok, said):
        nonlocal failures
        failures += not ok
        print("%s  %-9s %s" % ("ok  " if ok else "FAIL", label, said))

    def in_place(**settings):
        return Refining(stage, backgroundRefinement=False, **settings).probes()

    cages = in_place(subdivisionLevel=0)
    refined = in_place()
    seen = disagreements(cages, refined)
    report("control", seen > 0, "%d probes tell a cage from its surface" % seen)

    plain = Refining(stage, backgroundRefinement=False).render()
    # Said, because what one engine is told is the default of the next.
    live = Refining(stage, backgroundRefinement=True)
    frames = live.render()
    wrong = disagreements(live.probes(), refined)
    report("first", wrong == 0 and frames > plain + 5,
           "%d frames to the end and %d when refined in place, %d probes differ"
           % (frames, plain, wrong))

    ring = stage.GetPrimAtPath("/World/Ring")
    under_way = live.refine_again()
    UsdGeom.Mesh(ring).GetOrderedXformOps()[0].Set(Gf.Vec3d(1.2, 0.4, 0.3))
    moved = in_place()
    wrong = disagreements(live.probes(), moved)
    report("moved", under_way and wrong == 0 and disagreements(moved, refined) > 0,
           "%d probes differ" % wrong)

    under_way = live.refine_again()
    ring.SetActive(False)
    gone = in_place()
    wrong = disagreements(live.probes(), gone)
    report("removed", under_way and wrong == 0 and disagreements(gone, moved) > 0,
           "%d probes differ" % wrong)

    ring.SetActive(True)
    wrong = disagreements(live.probes(), moved)
    report("put back", wrong == 0, "%d probes differ" % wrong)

    under_way = live.refine_again()
    start = time.time()
    del live
    took = time.time() - start
    report("closed", under_way and took < 10, "in %.1f s" % took)

    del context
    print("usd background refinement: " +
          ("passed" if failures == 0 else "%d failed" % failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
