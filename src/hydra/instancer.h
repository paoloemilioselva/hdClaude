#pragma once

// Point instancing.
//
// A renderer has to compute instance transforms itself. `HdInstancer` holds
// the primvars and the parent chain and computes nothing; the one call that
// looks as though it does the work -- `HdRprim::GetInstancerTransforms` --
// returns one matrix per instancer in the chain, which is the *instancer's*
// own transform, not the transform of each instance. Reading it as the latter
// renders a point-instanced prototype exactly once, at the instancer's root:
// hdClaude drew 21 objects for the OpenChessSet's 32 pieces and a board, and
// the missing pieces were the ones the instancer would have placed.

#include "pxr/imaging/hd/instancer.h"
#include "pxr/base/tf/hashmap.h"
#include "pxr/base/vt/value.h"

#include <cstdint>
#include <vector>

PXR_NAMESPACE_OPEN_SCOPE

struct HdClaudeShutter;

class HdClaudeInstancer : public HdInstancer {
  public:
    HdClaudeInstancer(HdSceneDelegate* delegate, const SdfPath& id);
    ~HdClaudeInstancer() override;

    void Sync(HdSceneDelegate* sceneDelegate, HdRenderParam* renderParam,
              HdDirtyBits* dirtyBits) override;

    /// One world-space transform per instance of `prototypeId`.
    ///
    /// Composed in the order USD defines: the instancer's own transform, then
    /// translate, rotate and scale from the instancer's primvars, then the
    /// per-instance `instanceTransform` matrix. Nested instancers multiply,
    /// so a prototype under two levels of instancing appears once per pair.
    ///
    /// With `shutterOffset`, where they are that many frames from now.
    VtMatrix4dArray ComputeInstanceTransforms(const SdfPath& prototypeId,
                                              const float* shutterOffset = nullptr);

    /// Whether any of its placements, or of its parents', moves while `shutter`
    /// is open.
    bool Moves(const HdClaudeShutter& shutter);

    /// The instance-rate primvar `name` as `prototypeId`'s placements see it:
    /// the authored array, and which of its elements each placement has, in the
    /// order ComputeInstanceTransforms returns them. False when no instancer in
    /// the chain has it.
    ///
    /// The instancer nearest the prototype that has the primvar supplies it,
    /// as the nearest opinion does down a namespace.
    bool ComputeInstancePrimvar(const SdfPath& prototypeId, const TfToken& name,
                                VtValue* value, std::vector<int>* elements);

    /// The light-linking categories of each instance of `prototypeId`, in the
    /// same order `ComputeInstanceTransforms` returns them.
    ///
    /// An instance is in a category when Hydra says so of it -- through
    /// `GetInstanceCategories`, which is how a native instance is linked -- or
    /// of the instancer, which is how a point instancer is linked and applies
    /// to all its instances. Nested instancers take the union with each of
    /// their parent's instances, since a collection that includes an outer
    /// instance includes everything inside it.
    std::vector<std::vector<TfToken>> ComputeInstanceCategories(
        const SdfPath& prototypeId);

  private:
    void _SyncPrimvars(HdSceneDelegate* delegate, HdDirtyBits dirtyBits);

    /// The instancer's primvars, by name. Held as `VtValue` because the
    /// authored types vary -- rotations arrive as quaternions or as vec4s
    /// depending on the asset's age -- and the composition below is the only
    /// place that needs to know which.
    TfHashMap<TfToken, VtValue, TfToken::HashFunctor> _primvars;

    /// The instancer prim's own visibility. An invisible instancer places
    /// nothing, at any depth of nesting, which is how USD defines visibility
    /// to inherit and how Storm's instancer answers. Read on DirtyVisibility,
    /// which Hydra sets on the instancer, not on its prototypes.
    bool _visible = true;
};

/// The light-linking categories of each of an rprim's `instanceCount`
/// placements: the rprim's own, united with its instancer's for each instance
/// when it has one. Empty when no placement is in any category, which is what
/// the scene store takes to mean the rprim is linked to nothing.
std::vector<std::vector<TfToken>> HdClaudeRprimCategories(
    HdSceneDelegate* delegate, const SdfPath& id, const SdfPath& instancerId,
    std::size_t instanceCount);

/// ComputeInstancePrimvar for rprim `id`, placed by `instancerId`; false when
/// it has no instancer.
bool HdClaudeInstancePrimvar(HdSceneDelegate* delegate, const SdfPath& id,
                             const SdfPath& instancerId, const TfToken& name,
                             VtValue* value, std::vector<int>* elements);

struct HdClaudeStageStats;

/// How many instancers stand above an rprim placed by `instancerId`: 0 when it
/// is empty, 1 for a point instancer or a native instance, one more for each
/// instancer that instances that one.
std::uint32_t HdClaudeInstancingDepth(HdRenderIndex& index,
                                      const SdfPath& instancerId);

/// Every world-space placement of rprim `id` through `instancerId`, in the
/// order HdClaudeInstancer::ComputeInstanceTransforms returns them, and the
/// depth of the chain that produced them. The one place an rprim asks its
/// instancer, so the time it takes is counted once, in `stats`
/// (instancingMilliseconds), however many kinds of rprim ask. Empty when the
/// instancer is not one of hdClaude's or places nothing.
VtMatrix4dArray HdClaudeInstancePlacements(HdSceneDelegate* delegate,
                                           const SdfPath& id,
                                           const SdfPath& instancerId,
                                           HdClaudeStageStats* stats,
                                           std::uint32_t* depth);

PXR_NAMESPACE_CLOSE_SCOPE
