#include "instancer.h"

#include "motion.h"
#include "stage_stats.h"
#include "trace.h"

#include "pxr/base/gf/matrix4d.h"
#include "pxr/base/gf/matrix4f.h"
#include "pxr/base/gf/quatd.h"
#include "pxr/base/gf/quath.h"
#include "pxr/base/gf/rotation.h"
#include "pxr/base/gf/vec3d.h"
#include "pxr/base/gf/vec3f.h"
#include "pxr/base/gf/vec3h.h"
#include "pxr/base/gf/vec4f.h"
#include "pxr/base/tf/diagnostic.h"
#include "pxr/base/vt/typeHeaders.h"
#include "pxr/imaging/hd/renderIndex.h"
#include "pxr/imaging/hd/sceneDelegate.h"
#include "pxr/imaging/hd/tokens.h"
#include "pxr/imaging/hd/xformSchema.h"

#include <algorithm>
#include <chrono>

PXR_NAMESPACE_OPEN_SCOPE

HdClaudeInstancer::HdClaudeInstancer(HdSceneDelegate* delegate, const SdfPath& id)
    : HdInstancer(delegate, id)
{
}

HdClaudeInstancer::~HdClaudeInstancer() = default;

void HdClaudeInstancer::Sync(HdSceneDelegate* sceneDelegate,
                             HdRenderParam* /*renderParam*/,
                             HdDirtyBits* dirtyBits)
{
    // The parent chain first: a nested instancer's transforms are composed
    // from its parent's, so the parent has to be synced before this one is
    // asked for anything.
    _UpdateInstancer(sceneDelegate, dirtyBits);

    if (*dirtyBits & HdChangeTracker::DirtyVisibility) {
        _visible = sceneDelegate->GetVisible(GetId());
    }

    if (HdChangeTracker::IsAnyPrimvarDirty(*dirtyBits, GetId())) {
        _SyncPrimvars(sceneDelegate, *dirtyBits);
    }
}

namespace {

template <typename To, typename From>
VtValue Converted(const VtArray<From>& from)
{
    VtArray<To> to(from.size());
    To* out = to.data();
    for (std::size_t i = 0; i < from.size(); ++i) {
        out[i] = To(from[i]);
    }
    return VtValue(to);
}

/// A primvar in a type ComputeInstanceTransforms reads, or nothing where it
/// has none. USD authors placements as `point3f`, `float3` and `matrix4d`, but
/// what reaches a delegate is whatever a scene index or a host made of them.
/// Doubles stay doubles: a position far from the origin needs them.
VtValue Readable(const TfToken& name, const VtValue& value)
{
    if (name == HdInstancerTokens->instanceTranslations ||
        name == HdInstancerTokens->instanceScales) {
        if (value.IsHolding<VtVec3hArray>()) {
            return Converted<GfVec3f>(value.UncheckedGet<VtVec3hArray>());
        }
        return value.IsHolding<VtVec3fArray>() || value.IsHolding<VtVec3dArray>()
                   ? value
                   : VtValue();
    }
    if (name == HdInstancerTokens->instanceTransforms) {
        if (value.IsHolding<VtMatrix4fArray>()) {
            return Converted<GfMatrix4d>(value.UncheckedGet<VtMatrix4fArray>());
        }
        return value.IsHolding<VtMatrix4dArray>() ? value : VtValue();
    }
    if (name == HdInstancerTokens->instanceRotations) {
        return value.IsHolding<VtQuathArray>() ||
                       value.IsHolding<VtQuatfArray>() ||
                       value.IsHolding<VtQuatdArray>() ||
                       value.IsHolding<VtVec4fArray>()
                   ? value
                   : VtValue();
    }
    return value;
}

/// Element `index` of a translation or scale primvar, in either precision.
bool VectorAt(const VtValue& value, std::size_t index, GfVec3d* out)
{
    if (value.IsHolding<VtVec3fArray>()) {
        const VtVec3fArray& values = value.UncheckedGet<VtVec3fArray>();
        if (index >= values.size()) return false;
        *out = GfVec3d(values[index]);
        return true;
    }
    if (value.IsHolding<VtVec3dArray>()) {
        const VtVec3dArray& values = value.UncheckedGet<VtVec3dArray>();
        if (index >= values.size()) return false;
        *out = values[index];
        return true;
    }
    return false;
}

}  // namespace

void HdClaudeInstancer::_SyncPrimvars(HdSceneDelegate* delegate,
                                      HdDirtyBits dirtyBits)
{
    const SdfPath& id = GetId();
    const HdPrimvarDescriptorVector descriptors =
        delegate->GetPrimvarDescriptors(id, HdInterpolationInstance);

    // A primvar the instancer no longer has is forgotten, not kept: removing
    // an instance's scale must stop scaling it, and only the descriptors say
    // it is gone -- nothing below is ever asked about it again.
    // Gathered first: TfHashMap's erase returns no iterator to continue from.
    std::vector<TfToken> gone;
    for (const auto& [name, value] : _primvars) {
        if (std::none_of(descriptors.begin(), descriptors.end(),
                         [&](const HdPrimvarDescriptor& descriptor) {
                             return descriptor.name == name;
                         })) {
            gone.push_back(name);
        }
    }
    for (const TfToken& name : gone) {
        _primvars.erase(name);
    }

    for (const HdPrimvarDescriptor& descriptor : descriptors) {
        if (!HdChangeTracker::IsPrimvarDirty(dirtyBits, id, descriptor.name)) {
            continue;
        }
        // Empty is how a blocked primvar arrives, and it means none, not the
        // value it had before.
        const VtValue value = delegate->Get(id, descriptor.name);
        if (value.IsEmpty()) {
            _primvars.erase(descriptor.name);
            continue;
        }
        VtValue readable = Readable(descriptor.name, value);
        if (readable.IsEmpty()) {
            // Dropped it would leave every instance unplaced, unscaled or
            // unrotated, with nothing to say why.
            TF_WARN("hdClaude: <%s> has \"%s\" as %s, which cannot be read as "
                    "an instance's placement; it is ignored.",
                    id.GetText(), descriptor.name.GetText(),
                    value.GetTypeName().c_str());
            _primvars.erase(descriptor.name);
        } else {
            _primvars[descriptor.name] = std::move(readable);
        }
    }
}

namespace {

/// A rotation primvar, whichever of the two authored forms it arrives in.
///
/// USD authors instancer orientations as quaternions; older assets and some
/// exporters carry a `vec4`. Both mean the same rotation, and refusing one of
/// them silently drops every instance's orientation while leaving its position
/// correct -- which reads as an asset with badly modelled pieces rather than as
/// a renderer that ignored a primvar.
bool RotationAt(const VtValue& value, std::size_t index, GfQuatd* out)
{
    if (value.IsHolding<VtQuathArray>()) {
        const VtQuathArray& rotations = value.UncheckedGet<VtQuathArray>();
        if (index >= rotations.size()) return false;
        const GfQuath& q = rotations[index];
        *out = GfQuatd(q.GetReal(), GfVec3d(q.GetImaginary()));
        return true;
    }
    if (value.IsHolding<VtQuatfArray>()) {
        const VtQuatfArray& rotations = value.UncheckedGet<VtQuatfArray>();
        if (index >= rotations.size()) return false;
        const GfQuatf& q = rotations[index];
        *out = GfQuatd(q.GetReal(), GfVec3d(q.GetImaginary()));
        return true;
    }
    if (value.IsHolding<VtQuatdArray>()) {
        const VtQuatdArray& rotations = value.UncheckedGet<VtQuatdArray>();
        if (index >= rotations.size()) return false;
        *out = rotations[index];
        return true;
    }
    if (value.IsHolding<VtVec4fArray>()) {
        // (real, imaginary) in USD's authored order.
        const VtVec4fArray& rotations = value.UncheckedGet<VtVec4fArray>();
        if (index >= rotations.size()) return false;
        const GfVec4f& r = rotations[index];
        *out = GfQuatd(r[0], GfVec3d(r[1], r[2], r[3]));
        return true;
    }
    return false;
}

}  // namespace

bool HdClaudeInstancer::Moves(const HdClaudeShutter& shutter)
{
    HdSceneDelegate* delegate = GetDelegate();
    const HdContainerDataSourceHandle prim =
        HdClaudePrimDataSource(delegate, GetId());
    if (prim) {
        const HdXformSchema xform = HdXformSchema::GetFromParent(prim);
        if (xform && HdClaudeMoves(xform.GetMatrix(), shutter)) {
            return true;
        }
        for (const TfToken& name :
             {HdInstancerTokens->instanceTranslations,
              HdInstancerTokens->instanceRotations, HdInstancerTokens->instanceScales,
              HdInstancerTokens->instanceTransforms}) {
            if (HdClaudeMoves(HdClaudePrimvarSource(prim, name), shutter)) {
                return true;
            }
        }
    }
    auto* parent = GetParentId().IsEmpty()
                       ? nullptr
                       : dynamic_cast<HdClaudeInstancer*>(
                             delegate->GetRenderIndex().GetInstancer(GetParentId()));
    return parent != nullptr && parent->Moves(shutter);
}

VtMatrix4dArray HdClaudeInstancer::ComputeInstanceTransforms(
    const SdfPath& prototypeId, const float* shutterOffset)
{
    // Hidden, this instancer places nothing; and a nested one whose parent is
    // hidden composes with no parent placements, so it places nothing either.
    if (!_visible) {
        return {};
    }

    HdSceneDelegate* delegate = GetDelegate();
    const SdfPath& id = GetId();

    GfMatrix4d instancerTransform = delegate->GetInstancerTransform(id);
    const VtIntArray indices = delegate->GetInstanceIndices(id, prototypeId);

    // At another time the same primvars, as far as they have a value there.
    TfHashMap<TfToken, VtValue, TfToken::HashFunctor> then;
    if (shutterOffset != nullptr) {
        then = _primvars;
        if (const HdContainerDataSourceHandle prim =
                HdClaudePrimDataSource(delegate, id)) {
            HdClaudeTransformAt(prim, *shutterOffset, &instancerTransform);
            for (const TfToken& name :
                 {HdInstancerTokens->instanceTranslations,
                  HdInstancerTokens->instanceRotations,
                  HdInstancerTokens->instanceScales,
                  HdInstancerTokens->instanceTransforms}) {
                const auto now = then.find(name);
                const HdSampledDataSourceHandle source =
                    now == then.end() ? nullptr : HdClaudePrimvarSource(prim, name);
                if (source) {
                    VtValue value = Readable(name, source->GetValue(*shutterOffset));
                    if (!value.IsEmpty()) {
                        now->second = std::move(value);
                    }
                }
            }
        }
    }
    const auto& primvars = shutterOffset != nullptr ? then : _primvars;

    VtMatrix4dArray transforms;
    transforms.reserve(indices.size());

    // Looked up once: a stage can have millions of instances.
    const auto translate = primvars.find(HdInstancerTokens->instanceTranslations);
    const auto rotate = primvars.find(HdInstancerTokens->instanceRotations);
    const auto scale = primvars.find(HdInstancerTokens->instanceScales);
    const auto instanced = primvars.find(HdInstancerTokens->instanceTransforms);

    for (const int index : indices) {
        const auto at = static_cast<std::size_t>(index);
        GfMatrix4d transform = instancerTransform;

        GfVec3d vector;
        if (translate != primvars.end() &&
            VectorAt(translate->second, at, &vector)) {
            GfMatrix4d step(1.0);
            step.SetTranslate(vector);
            transform = step * transform;
        }

        if (rotate != primvars.end()) {
            GfQuatd rotation;
            if (RotationAt(rotate->second, at, &rotation)) {
                GfMatrix4d step(1.0);
                step.SetRotate(rotation);
                transform = step * transform;
            }
        }

        if (scale != primvars.end() && VectorAt(scale->second, at, &vector)) {
            GfMatrix4d step(1.0);
            step.SetScale(vector);
            transform = step * transform;
        }

        if (instanced != primvars.end() &&
            instanced->second.IsHolding<VtMatrix4dArray>()) {
            const VtMatrix4dArray& values =
                instanced->second.UncheckedGet<VtMatrix4dArray>();
            if (at < values.size()) {
                transform = values[at] * transform;
            }
        }

        transforms.push_back(transform);
    }

    // Nested instancing multiplies: this instancer's own placements, each
    // repeated once per placement of the instancer itself.
    if (GetParentId().IsEmpty()) {
        return transforms;
    }

    HdInstancer* parent =
        delegate->GetRenderIndex().GetInstancer(GetParentId());
    auto* claudeParent = dynamic_cast<HdClaudeInstancer*>(parent);
    if (claudeParent == nullptr) {
        return transforms;
    }

    const VtMatrix4dArray parentTransforms =
        claudeParent->ComputeInstanceTransforms(id, shutterOffset);

    VtMatrix4dArray composed;
    composed.reserve(parentTransforms.size() * transforms.size());
    for (const GfMatrix4d& outer : parentTransforms) {
        for (const GfMatrix4d& inner : transforms) {
            composed.push_back(inner * outer);
        }
    }
    return composed;
}

bool HdClaudeInstancer::ComputeInstancePrimvar(const SdfPath& prototypeId,
                                               const TfToken& name,
                                               VtValue* value,
                                               std::vector<int>* elements)
{
    elements->clear();
    // As ComputeInstanceTransforms, so the two stay the same length.
    if (!_visible) {
        return false;
    }
    HdSceneDelegate* delegate = GetDelegate();
    const SdfPath& id = GetId();
    const VtIntArray indices = delegate->GetInstanceIndices(id, prototypeId);
    auto* parent =
        GetParentId().IsEmpty()
            ? nullptr
            : dynamic_cast<HdClaudeInstancer*>(
                  delegate->GetRenderIndex().GetInstancer(GetParentId()));

    const auto own = _primvars.find(name);
    if (own != _primvars.end()) {
        *value = own->second;
        // Once for each placement of this instancer.
        const std::size_t outer =
            parent == nullptr ? 1 : parent->ComputeInstanceTransforms(id).size();
        elements->reserve(outer * indices.size());
        for (std::size_t i = 0; i < outer; ++i) {
            elements->insert(elements->end(), indices.begin(), indices.end());
        }
        return true;
    }
    std::vector<int> outer;
    if (parent == nullptr ||
        !parent->ComputeInstancePrimvar(id, name, value, &outer)) {
        return false;
    }
    elements->reserve(outer.size() * indices.size());
    for (const int element : outer) {
        elements->insert(elements->end(), indices.size(), element);
    }
    return true;
}

bool HdClaudeInstancePrimvar(HdSceneDelegate* delegate, const SdfPath& id,
                             const SdfPath& instancerId, const TfToken& name,
                             VtValue* value, std::vector<int>* elements)
{
    elements->clear();
    if (instancerId.IsEmpty()) {
        return false;
    }
    auto* instancer = dynamic_cast<HdClaudeInstancer*>(
        delegate->GetRenderIndex().GetInstancer(instancerId));
    return instancer != nullptr &&
           instancer->ComputeInstancePrimvar(id, name, value, elements);
}

namespace {

/// `into` with every token of `from` it does not already hold.
void Union(std::vector<TfToken>* into, const std::vector<TfToken>& from)
{
    for (const TfToken& token : from) {
        if (std::find(into->begin(), into->end(), token) == into->end()) {
            into->push_back(token);
        }
    }
}

}  // namespace

std::vector<std::vector<TfToken>> HdClaudeInstancer::ComputeInstanceCategories(
    const SdfPath& prototypeId)
{
    // As ComputeInstanceTransforms, so the two stay the same length.
    if (!_visible) {
        return {};
    }

    HdSceneDelegate* delegate = GetDelegate();
    const SdfPath& id = GetId();

    const VtArray<TfToken> shared = delegate->GetCategories(id);
    const std::vector<VtArray<TfToken>> perInstance =
        delegate->GetInstanceCategories(id);
    const VtIntArray indices = delegate->GetInstanceIndices(id, prototypeId);

    // The same walk as ComputeInstanceTransforms, so entry i here is the
    // instance entry i there places.
    std::vector<std::vector<TfToken>> categories;
    categories.reserve(indices.size());
    for (const int index : indices) {
        std::vector<TfToken> own(shared.begin(), shared.end());
        const auto at = static_cast<std::size_t>(index);
        if (at < perInstance.size()) {
            Union(&own, std::vector<TfToken>(perInstance[at].begin(),
                                             perInstance[at].end()));
        }
        categories.push_back(std::move(own));
    }

    if (GetParentId().IsEmpty()) {
        return categories;
    }
    auto* claudeParent = dynamic_cast<HdClaudeInstancer*>(
        delegate->GetRenderIndex().GetInstancer(GetParentId()));
    if (claudeParent == nullptr) {
        return categories;
    }

    const std::vector<std::vector<TfToken>> parentCategories =
        claudeParent->ComputeInstanceCategories(id);
    std::vector<std::vector<TfToken>> composed;
    composed.reserve(parentCategories.size() * categories.size());
    for (const std::vector<TfToken>& outer : parentCategories) {
        for (const std::vector<TfToken>& inner : categories) {
            std::vector<TfToken> both = inner;
            Union(&both, outer);
            composed.push_back(std::move(both));
        }
    }
    return composed;
}

std::vector<std::vector<TfToken>> HdClaudeRprimCategories(
    HdSceneDelegate* delegate, const SdfPath& id, const SdfPath& instancerId,
    std::size_t instanceCount)
{
    const VtArray<TfToken> ownArray = delegate->GetCategories(id);
    const std::vector<TfToken> own(ownArray.begin(), ownArray.end());

    std::vector<std::vector<TfToken>> categories;
    if (!instancerId.IsEmpty()) {
        if (auto* instancer = dynamic_cast<HdClaudeInstancer*>(
                delegate->GetRenderIndex().GetInstancer(instancerId))) {
            categories = instancer->ComputeInstanceCategories(id);
        }
    }
    categories.resize(instanceCount);

    bool any = false;
    for (std::vector<TfToken>& placement : categories) {
        Union(&placement, own);
        any = any || !placement.empty();
    }
    if (!any) {
        categories.clear();
    }
    return categories;
}

std::uint32_t HdClaudeInstancingDepth(HdRenderIndex& index,
                                      const SdfPath& instancerId)
{
    // Bounded, because a parent chain that loops is a broken scene and a
    // diagnostic must not be the thing that hangs on it.
    constexpr std::uint32_t kMaxDepth = 64;
    std::uint32_t depth = 0;
    SdfPath current = instancerId;
    while (!current.IsEmpty() && depth < kMaxDepth) {
        ++depth;
        const HdInstancer* instancer = index.GetInstancer(current);
        if (instancer == nullptr) {
            break;
        }
        current = instancer->GetParentId();
    }
    return depth;
}

VtMatrix4dArray HdClaudeInstancePlacements(HdSceneDelegate* delegate,
                                           const SdfPath& id,
                                           const SdfPath& instancerId,
                                           HdClaudeStageStats* stats,
                                           std::uint32_t* depth)
{
    const auto start = std::chrono::steady_clock::now();
    VtMatrix4dArray transforms;
    HdRenderIndex& index = delegate->GetRenderIndex();
    if (auto* claudeInstancer =
            dynamic_cast<HdClaudeInstancer*>(index.GetInstancer(instancerId))) {
        transforms = claudeInstancer->ComputeInstanceTransforms(id);
    }
    if (depth != nullptr) {
        *depth = HdClaudeInstancingDepth(index, instancerId);
    }
    if (stats != nullptr) {
        HdClaudeAddMilliseconds(
            stats->instancingMilliseconds,
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start)
                .count());
    }
    return transforms;
}

PXR_NAMESPACE_CLOSE_SCOPE
