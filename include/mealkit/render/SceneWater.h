#pragma once

#include "mealkit/render/SceneLights.h"
#include "mealkit/scene/Scene.h"

#include <mkrender/WaterSurface.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <vector>

// The surfaces of scene water objects (scene::kTypeWater with WaterFields::surface on). The engine and the editor call this for the scene that is
// shown (game/GameMain.cpp), so games have nothing to do. A game that draws its own water leaves `surface` off
namespace mealkit::render {

class SceneWater {
public:
    // Once per view (0..kMaxViews-1), outside a frame, when frame.cameraPos, the fog and the game's own frame.waterAreas are set.
    // skip: objects to leave out
    void add(const scene::Scene& scene, Renderer& renderer, u32 view, FrameParams& frame, DrawList& out,
             const std::function<bool(const scene::Entity&)>& skip = nullptr) {
        m_sheets.clear();
        for (const scene::Entity& e : scene.entities) {
            if (!e.is(scene::kTypeWater) || (skip && skip(e))) continue;
            const scene::WaterFields f = scene::readObject<scene::WaterFields>(e);
            if (!f.surface) continue;
            const scene::Transform t = scene::worldTransform(scene, e);
            const Vec3 half = Vec3{std::abs(t.scale.x), std::abs(t.scale.y), std::abs(t.scale.z)} * 0.5f;
            mkrender::WaterSheet s;
            s.min = t.position - half;
            s.max = t.position + half;
            s.flow = {f.flow.x, 0.0f, f.flow.z};
            const Vec3 shallow = srgbToLinear(f.shallowColor), deep = srgbToLinear(f.deepColor);
            s.shallowColor[0] = shallow.x, s.shallowColor[1] = shallow.y, s.shallowColor[2] = shallow.z;
            s.deepColor[0] = deep.x, s.deepColor[1] = deep.y, s.deepColor[2] = deep.z;
            s.clearness = std::max(f.clearness, 0.05f);
            s.waveHeight = std::max(f.waveHeight, 0.0f);
            s.waveLength = std::max(f.waveLength, 0.1f);
            s.foamWidth = std::max(f.foamWidth, 0.0f);
            s.caustics = std::max(f.caustics, 0.0f);
            s.wetBand = std::max(f.wetBand, 0.0f);
            s.mirror = f.mirror;
            m_sheets.push_back(s);
        }
        m_surfaces.draw(renderer, m_sheets, out);
        m_surfaces.apply(view, m_sheets, frame);
    }

private:
    mkrender::WaterSurfaces m_surfaces;
    std::vector<mkrender::WaterSheet> m_sheets;
};

} // namespace mealkit::render
