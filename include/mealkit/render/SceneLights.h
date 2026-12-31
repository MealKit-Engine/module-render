#pragma once

#include "mealkit/render/DrawList.h"
#include "mealkit/render/Renderer.h"
#include "mealkit/render/Sprites.h"
#include "mealkit/scene/Scene.h"

#include <mkrender/PostArea.h>

#include <algorithm>
#include <cmath>
#include <vector>

// Scene point light objects (scene::kTypePointLight) → render::PointLight (world coordinates, both hierarchical and flattened scenes).
// Shared by the editor and the game view. Appends to out (brief lights from view-side effects are added after).
// Occluder objects (scene::kTypeOccluder) → DrawList::addOccluder: addSceneOccluders
// Post area objects (scene::kTypePostArea) change the frame for the camera's place: applyPostAreas
namespace mealkit::render {

inline Vec3 srgbToLinear(Color c) {
    auto ch = [](u32 v) {
        const f32 x = static_cast<f32>(v & 0xFFu) / 255.0f;
        return x <= 0.04045f ? x / 12.92f : std::pow((x + 0.055f) / 1.055f, 2.4f);
    };
    return {ch(c.value), ch(c.value >> 8), ch(c.value >> 16)};
}

// pictures loads the cookies of spot lights (outside a frame, like SpriteTextures::get). Without it they shine without their cookie
inline void addSceneLights(const scene::Scene& scene, std::vector<PointLight>& out, SpriteTextures* pictures = nullptr) {
    for (const scene::Entity& e : scene.entities) {
        if (!e.is(scene::kTypePointLight)) continue;
        const scene::PointLightFields f = scene::readObject<scene::PointLightFields>(e);
        if (f.intensity <= 0.0f || f.range <= 0.0f) continue;
        const scene::Transform t = scene::worldTransform(scene, e);
        PointLight light{t.position, f.range, srgbToLinear(f.color) * f.intensity};
        light.castShadow = f.castShadow;
        light.shadowSize = std::max(f.lightSize, 0.0f);
        if (f.areaWidth > 0.0f && f.areaHeight > 0.0f) { // rectangle: faces the object's +z, the width along its x
            light.direction = rotate(t.rotation, Vec3{0.0f, 0.0f, 1.0f});
            light.areaRight = rotate(t.rotation, Vec3{1.0f, 0.0f, 0.0f});
            light.areaWidth = f.areaWidth;
            light.areaHeight = f.areaHeight;
        } else if (f.spotAngle > 0.0f) { // spot: the cone points along the object's +z, softness moves the inner angle
            const f32 outer = std::min(f.spotAngle, 88.0f) * 0.01745329f;
            light.direction = rotate(t.rotation, Vec3{0.0f, 0.0f, 1.0f});
            light.outerAngle = outer;
            light.innerAngle = outer * (1.0f - std::clamp(f.spotSoftness, 0.0f, 1.0f));
            if (pictures && !f.cookie.empty()) light.cookie = pictures->get(f.cookie).index;
        }
        out.push_back(light);
    }
}

// Occluder objects (scene::kTypeOccluder) -> boxes that hide what is wholly behind them from the camera (DrawList::addOccluder, main view only).
// Call it with the scene's objects each time the list is filled; a scene without occluders costs one pass over its objects
inline void addSceneOccluders(const scene::Scene& scene, DrawList& out) {
    for (const scene::Entity& e : scene.entities) {
        if (!e.is(scene::kTypeOccluder)) continue;
        const scene::Transform t = scene::worldTransform(scene, e);
        InstanceData box;
        box.position = t.position;
        box.rotation = t.rotation;
        box.scale = t.scale;
        out.addOccluder(box);
    }
}

inline PostArea postArea(const scene::Scene& scene, const scene::Entity& e) {
    const scene::PostAreaFields f = scene::readObject<scene::PostAreaFields>(e);
    const scene::Transform t = scene::worldTransform(scene, e);
    PostArea a;
    a.center = t.position;
    a.rotation = t.rotation;
    a.halfSize = Vec3{std::abs(t.scale.x), std::abs(t.scale.y), std::abs(t.scale.z)} * 0.5f;
    a.blend = std::max(f.blend, 0.0f);
    a.priority = f.priority;
    a.exposure = f.useExposure;
    a.post.exposure = f.exposure;
    a.bloom = f.useBloom;
    a.post.bloomIntensity = f.bloomIntensity;
    a.post.bloomThreshold = f.bloomThreshold;
    a.post.bloomTint = srgbToLinear(f.bloomTint);
    a.lens = f.useLens;
    a.post.vignette = f.vignette;
    a.post.vignetteSmoothness = f.vignetteSmoothness;
    a.post.grain = f.grain;
    a.post.chromaticAberration = f.chromaticAberration;
    a.fog = f.useFog;
    a.fogColor = srgbToLinear(f.fogColor);
    a.fogDensity = f.fogDensity;
    a.heightFog = f.useHeightFog;
    a.heightFogDensity = f.heightFogDensity;
    a.heightFogBase = f.heightFogBase;
    a.heightFogFalloff = f.heightFogFalloff;
    a.heightFogMaxOpacity = f.heightFogMaxOpacity;
    return a;
}

// Global illumination volumes (scene::kTypeGiVolume): the frame gets the one for the camera's place. applyPostAreas calls it
inline void applyGiVolumes(const scene::Scene& scene, FrameParams& frame) {
    std::vector<mkrender::GiVolume> volumes; // no allocation without volumes
    for (const scene::Entity& e : scene.entities) {
        if (!e.is(scene::kTypeGiVolume)) continue;
        const scene::Transform t = scene::worldTransform(scene, e);
        volumes.push_back({t.position, Vec3{std::abs(t.scale.x), std::abs(t.scale.y), std::abs(t.scale.z)} * 0.5f, scene::readObject<scene::GiVolumeFields>(e).intensity});
    }
    if (!volumes.empty()) mkrender::applyGiVolumes(frame, volumes);
}

// Moves the frame's exposure, bloom, lens effects and fog towards those of the areas the camera is in or near. Call it once a frame, after
// frame.cameraPos and the environment (fog, post, heightFog) are set. A scene without areas leaves the frame as it is
inline void applyPostAreas(const scene::Scene& scene, FrameParams& frame) {
    std::vector<PostArea> areas; // no allocation without areas
    for (const scene::Entity& e : scene.entities)
        if (e.is(scene::kTypePostArea)) areas.push_back(postArea(scene, e));
    if (!areas.empty()) mkrender::applyPostAreas(frame, areas);
    applyGiVolumes(scene, frame);
}

} // namespace mealkit::render
