#pragma once

#include "mealkit/asset/Scatter.h"
#include "mealkit/asset/Deform.h"
#include "mealkit/asset/ModelCache.h"
#include "mealkit/asset/Stage.h"
#include "mealkit/render/DrawList.h"
#include "mealkit/render/Renderer.h"
#include "mealkit/scene/Scene.h"

#include <span>
#include <string>
#include <vector>

// The view side of asset::ModelCache: uploads to the renderer and drawing models, terrain and scatter layers
// (docs/ENGINE_MODULES.md "Modules": asset holds CPU data only and never includes render).
namespace mealkit::render {

// asset::ModelGpu on a renderer: models.setGpu(&uploader) once after Renderer::init (headless sets none)
class ModelUploader final : public asset::ModelGpu {
public:
    explicit ModelUploader(Renderer& renderer) : m_renderer(renderer) {}
    MeshId createMesh(const MeshData& mesh) override;
    void replaceMesh(MeshId id, const MeshData& mesh) override;
    u32 createMaterial(const MaterialData& material) override;
    void updateMaterial(u32 index, const MaterialData& material) override;
    void setMaterialSurface(u32 material, const std::string& name, const std::vector<asset::SurfaceValue>& values) override; // <assets>/shaders/<name>.surface.hlsl
    u32 createTexture(const asset::CompressedTexture& texture) override;
    asset::TextureCompressor textureCompressor() const override;
    u32 pictureTexture(const std::string& path, asset::TextureUsage usage) override;
    u32 createEnvironment(const std::string& file, std::string& error) override;
    u32 createProbe(const std::string& file, std::string& error) override;
    u32 createLut(const std::string& file, std::string& error) override;

private:
    Renderer& m_renderer;
};

// Adds one model to the list: static models via add, skinned models via addSkinned with a palette looping anim ("<clip> [seconds offset]", the scene's kAnimField)
// at seconds (rest pose if no or empty clip). mesh is the ModelCache::pickLod result (lods[0] for skinned models)
void addModel(DrawList& out, const asset::Model& model, MeshId mesh, const InstanceData& instance, const std::string& anim = {},
              f64 seconds = 0.0);
// The same with its shape keys (from the clip), cloth and spring bones moving: deforms is the scene view's (asset/Deform.h), key the entity. The overload above
// shows the clip's shape keys and holds the others still
void addModel(DrawList& out, const asset::Model& model, MeshId mesh, const InstanceData& instance, const std::string& anim, f64 seconds,
              asset::DeformStates& deforms, u64 key);
// One model with a palette the game made (animPose, skinPalette): weights per morph target (asset::animMorphs, setMorph; null: rest weights).
// palette and prevPalette (last frame's, for motion blur) are ignored without a skeleton. floor: world height the cloth doesn't fall below.
// Spring bones (asset/SpringBone.h) turn the palette here; draw with this whenever model.deforms()
// Also plays the model's effects and draws its trails and what it holds (asset/Attached.h). anim: the character's animation states, whose events switch those with "on"
void addDeformed(DrawList& out, const asset::Model& model, const InstanceData& instance, const std::vector<BoneMatrix>& palette,
                 const std::vector<f32>* weights, asset::DeformState& state, f64 seconds, Vec3 wind, const std::vector<BoneMatrix>* prevPalette = nullptr,
                 f32 floor = -1e30f, const asset::AnimInstance* anim = nullptr);

// The cutscene that runs in the view this frame is of (asset/Stage.h), nullptr without one or for one that only moves the camera. camera::Brain::apply puts it there
inline const asset::StageFrame* stageOf(const FrameParams& frame) { return static_cast<const asset::StageFrame*>(frame.staging); }
// A model the cutscene animates, at the instance: its clips and face as they are at stage.seconds. deforms: as in SceneDraw::Options, null holds cloth and hair still
void addStaged(DrawList& out, const asset::ModelCache& models, const asset::Model& model, const asset::StageFrame& stage, const asset::StageObject& object,
               const InstanceData& instance, asset::DeformStates* deforms, u64 key, Vec3 eye);
// The models that only the cutscene shows
void addActors(DrawList& out, asset::ModelCache& models, const asset::StageFrame& stage, asset::DeformStates* deforms, Vec3 eye);

// Terrain chunks with LOD by distance (instance at the box center, culled per chunk by the draw list). Builds stale meshes first (outside a frame)
void addTerrain(DrawList& out, asset::ModelCache& models, asset::Terrain& terrain, Vec3 center, Vec3 size, u32 color, u32 flags, Vec3 eye);
// Same with the terrain object's look fields (layered material and splat map, ModelCache::applyTerrainLook)
void addTerrain(DrawList& out, asset::ModelCache& models, asset::Terrain& terrain, const scene::TerrainFields& look, Vec3 center, Vec3 size,
                u32 color, u32 flags, Vec3 eye);

// A scatter object's instances (fields ScatterFields): whole cells beyond drawDistance are skipped, the rest go per instance through the draw list.
// grounds: the scene's terrains at their world places, for a layer whose instances lean with them (ScatterFields::align); empty: all upright
void addScatter(DrawList& out, asset::ModelCache& models, const scene::Entity& layer, Vec3 eye, u32 flags = 0,
                std::span<const asset::ScatterGround> grounds = {});

// Scene environment post values → FrameParams::post (LUT file indexed via ModelCache::lut)
PostParams postParams(asset::ModelCache& models, const scene::PostFields& fields);
// Scene height fog values (PostFields heightFog*) → FrameParams (they're frame values, not post: the forward shaders apply them)
void heightFog(FrameParams& frame, const scene::PostFields& fields);

// Scene reflection probe objects (scene::kTypeProbe, baked ones only) → FrameParams::probes. Positions in world coordinates (both hierarchical and flattened scenes).
// Probes over ModelCache::probeLimit (project setting probeMaxCount) and kMaxReflectionProbes are dropped
void probes(asset::ModelCache& models, const scene::Scene& scene, std::vector<ReflectionProbe>& out);

} // namespace mealkit::render
