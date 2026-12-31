#pragma once

#include "mealkit/render/DrawList.h"
#include "mealkit/render/Sprites.h"
#include "mealkit/scene/Scene.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <utility>
#include <vector>

// Scene decal objects (scene::kTypeDecal) → render::Decal (world coordinates, both hierarchical and flattened scenes). The engine and the editor call
// this for the scene that is shown (game/GameMain.cpp), so games have nothing to do. Drawn only while Renderer::setDecals is on: turn it on while
// hasDecals, because it keeps the scene depth
namespace mealkit::render {

inline bool hasDecals(const scene::Scene& scene) {
    return std::any_of(scene.entities.begin(), scene.entities.end(), [](const scene::Entity& e) { return e.is(scene::kTypeDecal); });
}

// pictures loads the images: call it outside a frame, like SpriteTextures::get. eye: the camera, for fadeDistance. skip: objects to leave out
inline void addSceneDecals(const scene::Scene& scene, SpriteTextures& pictures, Vec3 eye, DrawList& out,
                           const std::function<bool(const scene::Entity&)>& skip = nullptr) {
    std::vector<std::pair<i32, Decal>> found; // no allocation without decals
    for (const scene::Entity& e : scene.entities) {
        if (!e.is(scene::kTypeDecal) || (skip && skip(e))) continue;
        const scene::DecalFields f = scene::readObject<scene::DecalFields>(e);
        const scene::Transform t = scene::worldTransform(scene, e);
        f32 opacity = std::clamp(f.opacity, 0.0f, 1.0f);
        if (f.fadeDistance > 0.0f) // over the last fifth
            opacity *= std::clamp((f.fadeDistance - length(t.position - eye)) / (f.fadeDistance * 0.2f), 0.0f, 1.0f);
        const Vec3 half = Vec3{std::abs(t.scale.x), std::abs(t.scale.y), std::abs(t.scale.z)} * 0.5f;
        if (f.image.empty() || opacity <= 0.0f || half.x <= 0.0f || half.y <= 0.0f || half.z <= 0.0f) continue;
        const SpriteTextures::Texture& picture = pictures.get(f.image);
        if (!picture.width) continue; // a missing file is a white picture
        Decal d;
        d.position = t.position;
        d.texture = picture.index;
        d.rotation = t.rotation;
        d.halfExtents = half;
        d.color = (f.tint.value & 0x00FFFFFFu) | (static_cast<u32>(opacity * 255.0f + 0.5f) << 24);
        d.u1 = picture.u; // a compressed picture doesn't fill its texture
        d.v1 = picture.v;
        found.push_back({f.order, d});
    }
    std::stable_sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [order, decal] : found) out.addDecal(decal);
}

} // namespace mealkit::render
