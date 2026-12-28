#include "primvars.h"

#include "instancer.h"
#include "trace.h"

#include "pxr/base/gf/half.h"
#include "pxr/base/gf/vec2d.h"
#include "pxr/base/gf/vec2f.h"
#include "pxr/base/gf/vec2h.h"
#include "pxr/base/gf/vec3d.h"
#include "pxr/base/gf/vec3f.h"
#include "pxr/base/gf/vec3h.h"
#include "pxr/base/gf/vec4d.h"
#include "pxr/base/gf/vec4f.h"
#include "pxr/base/gf/vec4h.h"
#include "pxr/base/tf/diagnostic.h"
#include "pxr/base/vt/array.h"
#include "pxr/imaging/hd/tokens.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <set>
#include <utility>

PXR_NAMESPACE_OPEN_SCOPE

namespace {

std::uint32_t FloatBits(float value)
{
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

/// `value` as an array or a single element of `T`, each component converted
/// by `bits`.
template <typename T, typename Append>
bool ReadAs(const VtValue& value, std::uint8_t components, bool integer,
            HdClaudePrimvarValues* out, const Append& append)
{
    if (value.IsHolding<VtArray<T>>()) {
        const VtArray<T>& values = value.UncheckedGet<VtArray<T>>();
        out->kind = {components, integer};
        out->bits.reserve(values.size() * components);
        for (const T& element : values) {
            append(element, &out->bits);
        }
        return true;
    }
    if (value.IsHolding<T>()) {
        out->kind = {components, integer};
        append(value.UncheckedGet<T>(), &out->bits);
        return true;
    }
    return false;
}

template <typename T>
bool ReadScalar(const VtValue& value, HdClaudePrimvarValues* out)
{
    return ReadAs<T>(value, 1, false, out,
                     [](const T& element, std::vector<std::uint32_t>* bits) {
                         bits->push_back(FloatBits(static_cast<float>(element)));
                     });
}

template <typename T>
bool ReadVector(const VtValue& value, HdClaudePrimvarValues* out)
{
    return ReadAs<T>(value, static_cast<std::uint8_t>(T::dimension), false, out,
                     [](const T& element, std::vector<std::uint32_t>* bits) {
                         for (std::size_t c = 0; c < T::dimension; ++c) {
                             bits->push_back(
                                 FloatBits(static_cast<float>(element[c])));
                         }
                     });
}

template <typename T>
bool ReadInteger(const VtValue& value, HdClaudePrimvarValues* out)
{
    return ReadAs<T>(value, 1, true, out,
                     [](const T& element, std::vector<std::uint32_t>* bits) {
                         bits->push_back(static_cast<std::uint32_t>(
                             static_cast<std::int32_t>(element)));
                     });
}

}  // namespace

std::vector<float> HdClaudePrimvarValues::Floats() const
{
    std::vector<float> values(bits.size());
    if (!bits.empty()) {
        std::memcpy(values.data(), bits.data(), bits.size() * sizeof(float));
    }
    return values;
}

void HdClaudePrimvarValues::SetFloats(const std::vector<float>& values)
{
    bits.resize(values.size());
    if (!values.empty()) {
        std::memcpy(bits.data(), values.data(), values.size() * sizeof(float));
    }
}

bool HdClaudeReadPrimvarValues(const VtValue& value, HdClaudePrimvarValues* out)
{
    out->bits.clear();
    return ReadScalar<float>(value, out) || ReadVector<GfVec3f>(value, out) ||
           ReadVector<GfVec2f>(value, out) || ReadVector<GfVec4f>(value, out) ||
           ReadScalar<GfHalf>(value, out) || ReadVector<GfVec3h>(value, out) ||
           ReadVector<GfVec2h>(value, out) || ReadVector<GfVec4h>(value, out) ||
           ReadScalar<double>(value, out) || ReadVector<GfVec3d>(value, out) ||
           ReadVector<GfVec2d>(value, out) || ReadVector<GfVec4d>(value, out) ||
           ReadInteger<int>(value, out) || ReadInteger<bool>(value, out) ||
           ReadInteger<unsigned int>(value, out) ||
           ReadInteger<unsigned char>(value, out);
}

void HdClaudeReportPrimvar(const SdfPath& id, const std::string& name,
                           const std::string& why)
{
    // Once, though an animated prim is synced every frame. Rprims sync in
    // parallel.
    static std::mutex mutex;
    static std::set<std::pair<SdfPath, std::string>> reported;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (!reported.emplace(id, name).second) {
            return;
        }
    }
    TF_WARN("hdClaude: <%s> has a primvar \"%s\" its material reads, and it is "
            "not used: %s. The material's default stands in for it.",
            id.GetText(), name.c_str(), why.c_str());
}

std::vector<HdClaudePrimvar> HdClaudeFindPrimvars(
    HdSceneDelegate* delegate, const SdfPath& id, const SdfPath& instancerId,
    const std::vector<hdclaude::PrimvarRead>& reads)
{
    // The colour of last resort, where it is not the one constant every
    // placement carries (MeshInstance::displayColor).
    const hdclaude::PrimvarRead color{HdTokens->displayColor.GetString(), {3, false}};
    std::vector<hdclaude::PrimvarRead> wanted = reads;
    const bool colorRead =
        std::find(reads.begin(), reads.end(), color) != reads.end();
    if (!colorRead) {
        wanted.push_back(color);
    }

    HdPrimvarDescriptorVector descriptors[HdInterpolationCount];
    for (int i = 0; i < HdInterpolationCount; ++i) {
        descriptors[i] =
            delegate->GetPrimvarDescriptors(id, static_cast<HdInterpolation>(i));
    }

    std::vector<HdClaudePrimvar> found;
    for (const hdclaude::PrimvarRead& read : wanted) {
        const TfToken name(read.name);
        const bool lastResort = !colorRead && read == color;

        HdClaudePrimvar primvar;
        primvar.name = read.name;
        VtValue value;
        std::vector<int> elements;
        bool have = false;
        for (int i = 0; i < HdInterpolationCount && !have; ++i) {
            for (const HdPrimvarDescriptor& descriptor : descriptors[i]) {
                if (descriptor.name == name) {
                    value = delegate->Get(id, name);
                    primvar.interpolation = static_cast<HdInterpolation>(i);
                    have = !value.IsEmpty();
                    break;
                }
            }
        }
        if (!have && HdClaudeInstancePrimvar(delegate, id, instancerId, name,
                                             &value, &elements)) {
            primvar.interpolation = HdInterpolationInstance;
            have = true;
        }
        if (!have) {
            HdClaudeTrace("<%s> has no primvar \"%s\"; the default is used",
                          id.GetText(), read.name.c_str());
            continue;
        }
        if (lastResort && primvar.interpolation == HdInterpolationConstant) {
            continue;
        }

        if (!HdClaudeReadPrimvarValues(value, &primvar.values) ||
            primvar.values.kind != read.kind) {
            // The first UV set read as a `vector3` is `st` with a zero where
            // it has two components, so having two is no mismatch.
            if (read.name == "st" &&
                primvar.values.kind == hdclaude::PrimvarKind{2, false}) {
                continue;
            }
            HdClaudeReportPrimvar(
                id, read.name,
                "it is " + value.GetTypeName() + ", and the material reads " +
                    hdclaude::PrimvarKindName(read.kind));
            continue;
        }
        if (primvar.interpolation == HdInterpolationInstance) {
            std::vector<std::uint32_t> placed;
            if (!primvar.values.Select(elements, &placed)) {
                HdClaudeReportPrimvar(
                    id, read.name,
                    "its instancer has " + std::to_string(primvar.values.Count()) +
                        " values, too few for its instances");
                continue;
            }
            primvar.values.bits = std::move(placed);
        }
        found.push_back(std::move(primvar));
    }
    return found;
}

hdclaude::MeshPrimvar HdClaudeMakePrimvar(
    const HdClaudePrimvar& primvar, hdclaude::PrimvarInterpolation interpolation,
    std::vector<std::uint32_t> values)
{
    hdclaude::MeshPrimvar out;
    out.name = primvar.name;
    out.kind = primvar.values.kind;
    out.interpolation = interpolation;
    out.values = std::move(values);
    return out;
}

PXR_NAMESPACE_CLOSE_SCOPE
