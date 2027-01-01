#include "camera.h"

#include "render_param.h"

#include <cmath>

PXR_NAMESPACE_OPEN_SCOPE

HdClaudeCamera::HdClaudeCamera(const SdfPath& id) : HdCamera(id) {}
HdClaudeCamera::~HdClaudeCamera() = default;

void HdClaudeCamera::Sync(HdSceneDelegate* sceneDelegate,
                          HdRenderParam* renderParam, HdDirtyBits* dirtyBits)
{
    HdCamera::Sync(sceneDelegate, renderParam, dirtyBits);
    if (auto* param = static_cast<HdClaudeRenderParam*>(renderParam)) {
        param->SuggestShutter({GetShutterOpen(), GetShutterClose()});
    }
}

HdClaudeCameraResult HdClaudeMakeRenderCamera(const GfMatrix4d& worldToView,
                                              const GfMatrix4d& projection)
{
    HdClaudeCameraResult result;

    const GfMatrix4d viewToWorld = worldToView.GetInverse();
    // GfMatrix4d is row-major and GLSL's mat4 is column-major, so the transpose
    // is the conversion, not a handedness fix. USD's camera already looks down
    // -Z, which is what raygen assumes.
    for (int column = 0; column < 4; ++column) {
        for (int row = 0; row < 4; ++row) {
            result.camera.cameraToWorld[column * 4 + row] =
                static_cast<float>(viewToWorld[column][row]);
        }
    }

    // World to clip, in the same transposition and for the same reason. USD
    // composes row-vector transforms left to right, so a world point reaches
    // clip space as p * worldToView * projection.
    const GfMatrix4d worldToClip = worldToView * projection;
    for (int column = 0; column < 4; ++column) {
        for (int row = 0; row < 4; ++row) {
            result.camera.worldToClip[column * 4 + row] =
                static_cast<float>(worldToClip[column][row]);
            result.camera.viewToClip[column * 4 + row] =
                static_cast<float>(projection[column][row]);
        }
    }

    // P[3][3] is 0 for a perspective projection and 1 for an orthographic one.
    const bool orthographic = std::abs(projection[3][3] - 1.0) < 1e-6;

    const double focalY = projection[1][1];
    const double focalX = projection[0][0];
    if (orthographic) {
        // No field of view: P[1][1] is 2 / height, so 1 / P[1][1] is the
        // half-height in world units. The rays come from `worldToClip`.
        result.camera.tanHalfFov = 0.0f;
        if (std::abs(focalY) > 1e-9) {
            result.camera.orthographicHalfHeight =
                static_cast<float>(1.0 / std::abs(focalY));
        }
    } else if (std::abs(focalY) > 1e-9) {
        result.camera.tanHalfFov = static_cast<float>(1.0 / std::abs(focalY));
        if (std::abs(focalX) > 1e-9) {
            result.camera.aspect =
                static_cast<float>(std::abs(focalY) / std::abs(focalX));
        }
    }
    // The far plane, which an OpenGL projection puts at a clip z of w. Read from
    // the doubles: what tells it from infinity is lost to a float. A projection
    // of another convention, reversed or without a far plane, gives no distance
    // beyond the near one, and is left unlimited.
    const double p22 = projection[2][2];
    const double p32 = projection[3][2];
    const double nearPlane = orthographic ? (p32 + 1.0) / p22 : p32 / (p22 - 1.0);
    const double farPlane = orthographic ? (p32 - 1.0) / p22 : p32 / (p22 + 1.0);
    if (std::isfinite(farPlane) && farPlane > nearPlane && farPlane > 0.0 &&
        farPlane < 1.0e30) {
        result.camera.farDistance = static_cast<float>(farPlane);
    }
    return result;
}

PXR_NAMESPACE_CLOSE_SCOPE
