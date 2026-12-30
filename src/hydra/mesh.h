#pragma once

#include "hdclaude/core/primvar.h"

#include "pxr/base/gf/vec3f.h"
#include "pxr/imaging/hd/mesh.h"

#include <vector>

PXR_NAMESPACE_OPEN_SCOPE

/// Publishes a Hydra mesh as a renderer prototype plus its instance transforms.
///
/// Geometry is kept object-space and instancing is expressed as transforms, so
/// one acceleration structure serves every copy (docs/architecture.md 7).
class HdClaudeMesh final : public HdMesh {
  public:
    explicit HdClaudeMesh(const SdfPath& id);
    ~HdClaudeMesh() override;

    HdDirtyBits GetInitialDirtyBitsMask() const override;

    void Sync(HdSceneDelegate* sceneDelegate, HdRenderParam* renderParam,
              HdDirtyBits* dirtyBits, const TfToken& reprToken) override;

    void Finalize(HdRenderParam* renderParam) override;

  protected:
    void _InitRepr(const TfToken& reprToken, HdDirtyBits* dirtyBits) override;
    HdDirtyBits _PropagateDirtyBits(HdDirtyBits bits) const override;

  private:
    /// Republish only the placements when nothing else is dirty. True when it
    /// did, and the full sync is skipped.
    bool _SyncPlacementOnly(HdSceneDelegate* sceneDelegate,
                            HdRenderParam* renderParam, HdDirtyBits dirtyBits);

    /// Whether the last full sync refined this mesh to a level its placements
    /// decided -- adaptive or per-face refinement of a subdivision surface --
    /// so that moving it changes its geometry and a placement-only sync
    /// would keep a refinement chosen for where it was.
    bool _refinementFollowsPlacement = true;

    /// What the last full sync loaded primvars for: the materials its subsets
    /// bind, and the primvars its materials read by name. A new binding that
    /// reads others needs them loaded, which a placement-only sync does not do.
    std::vector<SdfPath> _subsetMaterials;
    std::vector<hdclaude::PrimvarRead> _primvarReads;
    /// Whether any of them has a value per placement, so that a changed
    /// instancer changes it.
    bool _hasInstancePrimvars = false;

    /// What the published mesh was made of, but not how finely it is refined:
    /// a hash, or 0 for none. A sync that finds the same has only to refine it
    /// otherwise, which can wait.
    std::uint64_t _published = 0;
};

PXR_NAMESPACE_CLOSE_SCOPE
