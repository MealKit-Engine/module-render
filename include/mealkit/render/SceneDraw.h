#pragma once

#include "mealkit/asset/Scatter.h"
#include "mealkit/asset/Deform.h"
#include "mealkit/asset/ModelCache.h"
#include "mealkit/render/DrawList.h"
#include "mealkit/render/Renderer.h"
#include "mealkit/scene/Scene.h"

#include <functional>
#include <span>
#include <string>
#include <vector>

// Draws a match's scene: its solids and decorations (boxes or models, with the material and animation set in the editor), terrain and scatter layers.
// load() sorts the objects once by what they are drawn with, so a frame costs a few nanoseconds per object instead of looking up kinds, files and
// fields by name again. Occluder objects are handed over too (addSceneOccluders). Models that stream in or are reloaded show by themselves.
//   m_draw.load(m_scene, &reflect::moduleObjectTypes());          // when the match (or the scene behind the menu) changes
//   m_draw.draw(ctx.models, frame, m_viewTime, out);              // every frame, after the camera set frame.viewProj and frame.cameraPos
// A cutscene that runs (camera::Brain::apply puts it into the frame) moves, hides and animates objects here, and its actors are drawn.
//   render::addSceneLights(m_draw.undrawn(), lights);             // lights, probes, areas: only those objects are searched
namespace mealkit::render {

class SceneDraw {
public:
    // An object the simulation moves (a physics body): drawn there in this frame
    struct Moved {
        u32 entity = 0; // scene::Entity::id
        Vec3 position;
        Quat rotation;
    };
    struct Options {
        bool ownedByGame = true;                // false: leaves out the objects load() was told the game draws itself (once the match runs)
        const std::vector<Moved>* moved = nullptr;
        asset::DeformStates* deforms = nullptr; // cloth, spring bones, shape keys that move, effects and trails at attach points (asset/Deform.h); null: shape keys only
    };

    // scene: flattened (scene::flattened). gameTypes: the game's object kinds. owned: objects the game draws itself during a match (doors, pickups)
    void load(const scene::Scene& scene, const scene::TypeList* gameTypes, const std::function<bool(const scene::Entity&)>& owned = nullptr);
    void draw(asset::ModelCache& models, const FrameParams& frame, f64 seconds, DrawList& out, const Options& options);
    void draw(asset::ModelCache& models, const FrameParams& frame, f64 seconds, DrawList& out) { draw(models, frame, seconds, out, Options()); }
    // The scene's markers and areas (scene::undrawnObjects) with its environment
    const scene::Scene& undrawn() const { return m_undrawn; }

    // How often a skinned object's pose is worked out: every frame near the camera, less often where nobody sees the difference. 0 = every frame.
    // size: bounding radius / distance (the LOD measure). Out of view only its shadow can show
    static f32 poseRate(f32 size, bool inView);

private:
    // An animated object: its clip ("<clip> [seconds offset]") and the pose made last
    struct Animated {
        std::string clip;
        f64 offset = 0.0;
        f32 at = -1.0f; // clip time of palette
        std::vector<BoneMatrix> palette;
        bool drawn = false;
    };
    // Objects drawn with the same model and material, in scene order
    struct Group {
        std::string model, material;
        bool owned = false;
        std::vector<InstanceData> instances;
        std::vector<u32> ids;
        std::vector<std::string> anims; // the kAnimField texts, empty when no object of the group has one
        std::vector<Animated> animated; // made on first use with a skinned model
    };
    // A scatter layer as instances, cell by cell (made when its file and model are there)
    struct ScatterLayer {
        scene::Entity entity;
        scene::ScatterFields fields;
        std::string material;
        std::vector<asset::ScatterModel> mix;   // the model and those mixed in
        const asset::Scatter* from = nullptr;   // what instances were made of
        size_t fromCount = 0;
        u64 grounds = 0;                        // the terrains they lean on, as they were
        std::vector<u8> boxes;                  // per model of the mix: a box stands in for it
        std::vector<u8> which;                  // per instance: its model
        std::vector<InstanceData> instances;
        f32 biggest = 0.0f; // largest scale
    };
    void drawSkinned(Group& group, const asset::ModelCache& models, const asset::Model& model, const FrameParams& frame, f64 seconds, DrawList& out);
    static void drawScatter(ScatterLayer& layer, asset::ModelCache& models, std::span<const asset::ScatterGround> grounds, u64 groundKey, Vec3 eye,
                            DrawList& out);

    std::vector<Group> m_groups;
    std::vector<scene::Entity> m_terrains;
    std::vector<ScatterLayer> m_scatters;
    std::vector<std::pair<u32, u32>> m_places; // by entity id: group + 1 (0 = not here), index in it
    std::vector<std::pair<std::string, u32>> m_names; // of the objects drawn here, sorted: what a cutscene calls them
    std::vector<InstanceData> m_kept;          // draw(): what Moved objects were loaded as
    std::vector<std::pair<u32, InstanceData>> m_staged; // draw(): what objects a cutscene moves were before it, by entity
    std::vector<std::pair<Animated*, f32>> m_due;
    scene::Scene m_undrawn;
};

} // namespace mealkit::render
