#include "mealkit/render/ModelDraw.h"

#include <mkrender/Trail.h>

#include "mealkit/asset/Animation.h"
#include "mealkit/asset/Scatter.h"
#include "mealkit/asset/Terrain.h"
#include "mealkit/render/Environment.h"
#include "mealkit/render/SurfaceParams.h"
#include "mealkit/render/TextureCache.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace mealkit::render {

MeshId ModelUploader::createMesh(const MeshData& mesh) { return m_renderer.createMesh(mesh); }

void ModelUploader::replaceMesh(MeshId id, const MeshData& mesh) { m_renderer.replaceMesh(id, mesh); }

u32 ModelUploader::createMaterial(const MaterialData& material) { return m_renderer.createMaterial(material); }
void ModelUploader::updateMaterial(u32 index, const MaterialData& material) { m_renderer.updateMaterial(index, material); }

void ModelUploader::setMaterialSurface(u32 material, const std::string& name, const std::vector<asset::SurfaceValue>& values) {
    m_renderer.setMaterialSurfaceFile(material, asset::ModelCache::assetsRoot() + "/shaders/" + name + ".surface.hlsl", values);
}

// Textures: compressed by the import (read from the texture cache or compressed, render/TextureCache.cpp), uploaded here
u32 ModelUploader::createTexture(const asset::CompressedTexture& t) {
    return m_renderer.createTexture({t.width, t.height, t.mipLevels, textureFormat(t.format), t.data.data()});
}

asset::TextureCompressor ModelUploader::textureCompressor() const { return &loadCompressedTexture; }

// A material instance's picture: the file itself, or in a shipped game what the cook made of it
u32 ModelUploader::pictureTexture(const std::string& path, asset::TextureUsage usage) {
    const std::string cooked = cookedTexturePath(path, usage), source = asset::ModelCache::resolve(path), packed = asset::ModelCache::resolve(cooked);
    return m_renderer.pictureTexture(source.empty() ? asset::ModelCache::assetsRoot() + "/" + path : source,
                                     packed.empty() ? asset::ModelCache::assetsRoot() + "/" + cooked : packed, usage);
}

// Sky HDRI: read from the cache or bake and upload (render/Environment.cpp)
u32 ModelUploader::createEnvironment(const std::string& file, std::string& error) {
    EnvironmentMap e;
    if (!loadEnvironment(file, e, error)) return 0;
    EnvironmentData d;
    std::memcpy(d.sh, e.sh, sizeof(d.sh));
    d.skySize = e.skySize;
    d.sky = e.sky.data();
    d.reflectSize = e.reflectSize;
    d.reflectMips = e.reflectMips;
    d.reflect = e.reflect.data();
    return m_renderer.createEnvironment(d);
}

// Reflection probes: the baked files from assets/probes/
u32 ModelUploader::createProbe(const std::string& file, std::string& error) {
    ProbeMap probe;
    if (!loadProbe(file, probe, error)) return 0;
    return m_renderer.createProbe(probe.size, probe.mips, probe.reflect.data());
}

// Color grading LUT: read the .cube and upload
u32 ModelUploader::createLut(const std::string& file, std::string& error) {
    std::vector<f32> rgb;
    if (!loadCubeLut(file, rgb, error)) return 0;
    return m_renderer.createLut(rgb.data());
}

namespace {

// Palette and clip weights of a scene model's anim field ("<clip> [seconds offset]")
void sceneAnim(const asset::Model& model, const std::string& anim, f64 seconds, std::vector<BoneMatrix>& palette, std::vector<f32>& weights) {
    const size_t space = anim.find(' ');
    const asset::AnimationClip* clip = anim.empty() ? nullptr : asset::findClip(model.clips, anim.substr(0, space));
    const f64 offset = space == std::string::npos ? 0.0 : std::atof(anim.c_str() + space + 1);
    const f32 at = static_cast<f32>(std::fmod(seconds + offset, 4096.0));
    weights.clear();
    if (clip) asset::sampleMorphs(*clip, static_cast<u32>(model.morphs.size()), at, true, weights);
    if (weights.empty()) asset::restMorphs(model.morphs, weights);
    palette.clear();
    if (!model.skinned()) return;
    thread_local std::vector<asset::JointPose> pose;
    if (clip) asset::samplePose(model.skeleton, *clip, at, true, pose);
    else asset::restPose(model.skeleton, pose);
    asset::skinPalette(model.skeleton, pose, palette);
}

thread_local std::vector<BoneMatrix> gPalette;
thread_local std::vector<f32> gWeights;

// gPalette and gWeights on a model whose cloth and spring bones have no state to move with
void addStill(DrawList& out, const asset::Model& model, const InstanceData& instance) {
    thread_local std::vector<VertexOffset> offsets; // shape keys without a state: no velocity, cloth as modeled
    offsets.clear();
    for (size_t i = 0; i < model.morphs.size(); ++i) {
        if (std::fabs(gWeights[i]) < 1e-4f) continue;
        offsets.resize(model.movedVertices);
        for (const asset::MorphDelta& d : model.morphs[i].deltas) {
            offsets[d.vertex].position += d.position * gWeights[i];
            offsets[d.vertex].normal += d.normal * gWeights[i];
        }
    }
    out.addSkinned(model.lods[0], instance, gPalette.data(), static_cast<u32>(gPalette.size()), nullptr, offsets.empty() ? nullptr : offsets.data(),
                   static_cast<u32>(offsets.size()));
}

void addTrails(DrawList& out, const asset::Model& model, const asset::AttachedState& state, f64 seconds) {
    thread_local std::vector<TrailEdge> edges;
    for (size_t i = 0; i < std::min(model.effects.size(), state.lines.size()); ++i) {
        const asset::ImportEffect& line = model.effects[i].line;
        const std::vector<asset::TrailPoint>& points = state.lines[i].points;
        if (!line.trail() || points.size() < 2) continue;
        edges.clear();
        for (const asset::TrailPoint& p : points) edges.push_back({p.base, p.tip, static_cast<f32>(seconds - p.at), p.first});
        TrailLook look;
        look.seconds = line.seconds;
        look.color = line.color;
        look.colorEnd = line.colorEnd;
        look.texture = state.lines[i].picture;
        look.flags = line.add ? kLookAdditive : 0u;
        addTrail(out, edges.data(), edges.size(), look);
    }
}

// What a held model is drawn with: the character's own view of the moment
struct Moment {
    f64 seconds = 0.0;
    Vec3 wind;
    f32 floor = -1e30f;
    const asset::AnimInstance* anim = nullptr;
};
void drawDeformed(DrawList& out, const asset::Model& model, const InstanceData& instance, const std::vector<BoneMatrix>& palette,
                  const std::vector<f32>* weights, asset::DeformState& state, const Moment& now, const std::vector<BoneMatrix>* prevPalette);

// The models at its attach points, in their rest pose, as big as the character is scaled. What they hold themselves is left out: a model may name itself
void addHeld(DrawList& out, const asset::Model& model, asset::AttachedState& state, const InstanceData& holder, const Moment& now) {
    for (size_t i = 0; i < std::min(model.effects.size(), state.lines.size()); ++i) {
        asset::AttachedState::Line& line = state.lines[i];
        if (!line.held) continue;
        InstanceData instance{line.position, 0xFFFFFFFFu, line.rotation, holder.scale, holder.flags & ~kInstancePrev}; // in its own colors, flashing and dissolving along
        if (!line.held->deforms() && !line.held->skinned()) {
            out.add(line.held->lods[0], instance);
            continue;
        }
        if (!line.deform) line.deform = std::make_shared<asset::DeformState>();
        std::vector<asset::JointPose> pose;
        std::vector<BoneMatrix> palette;
        if (line.held->skinned()) asset::restPose(line.held->skeleton, pose), asset::skinPalette(line.held->skeleton, pose, palette);
        drawDeformed(out, *line.held, instance, palette, nullptr, *line.deform, now, nullptr);
    }
}

void drawDeformed(DrawList& out, const asset::Model& model, const InstanceData& instance, const std::vector<BoneMatrix>& palette,
                  const std::vector<f32>* weights, asset::DeformState& state, const Moment& now, const std::vector<BoneMatrix>* prevPalette) {
    asset::DeformInput in;
    in.palette = &palette;
    in.weights = weights;
    in.position = instance.position;
    in.rotation = instance.rotation;
    in.scale = instance.scale;
    in.seconds = now.seconds;
    in.wind = now.wind;
    in.floor = now.floor;
    in.anim = now.anim;
    const bool moved = asset::deform(model, state, in);
    addTrails(out, model, state.attached, now.seconds);
    if (!model.skinned() && !model.movedVertices) { // a weapon: only effects at its attach points
        out.add(model.lods[0], instance);
        return;
    }
    const bool skinned = model.skinned() && !palette.empty(), springs = !state.palette.empty(); // springs: their palettes, this frame's and the last one's
    const std::vector<BoneMatrix>& drawn = springs ? state.palette : palette;
    if (springs) prevPalette = state.hadPrevious ? &state.previousPalette : nullptr;
    out.addSkinned(model.lods[0], instance, skinned ? drawn.data() : nullptr, skinned ? static_cast<u32>(drawn.size()) : 0u,
                   skinned && prevPalette && prevPalette->size() == drawn.size() ? prevPalette->data() : nullptr, moved ? state.offsets.data() : nullptr,
                   moved ? static_cast<u32>(state.offsets.size()) : 0u, moved && state.hadPrevious ? state.previous.data() : nullptr);
}

} // namespace

void addDeformed(DrawList& out, const asset::Model& model, const InstanceData& instance, const std::vector<BoneMatrix>& palette,
                 const std::vector<f32>* weights, asset::DeformState& state, f64 seconds, Vec3 wind, const std::vector<BoneMatrix>* prevPalette, f32 floor,
                 const asset::AnimInstance* anim) {
    const Moment now{seconds, wind, floor, anim};
    drawDeformed(out, model, instance, palette, weights, state, now, prevPalette);
    addHeld(out, model, state.attached, instance, now);
}

void addModel(DrawList& out, const asset::Model& model, MeshId mesh, const InstanceData& instance, const std::string& anim, f64 seconds) {
    if (mesh == kNoMesh) return; // pickLod: below the cull size
    if (!model.skinned() && !model.movedVertices) {
        out.add(mesh, instance);
        return;
    }
    sceneAnim(model, anim, seconds, gPalette, gWeights);
    addStill(out, model, instance);
}

void addModel(DrawList& out, const asset::Model& model, MeshId mesh, const InstanceData& instance, const std::string& anim, f64 seconds,
              asset::DeformStates& deforms, u64 key) {
    if (mesh == kNoMesh) return;
    if (!model.deforms()) return addModel(out, model, mesh, instance, anim, seconds);
    sceneAnim(model, anim, seconds, gPalette, gWeights);
    if (!model.skinned() && !model.movedVertices) { // only effects at its attach points: drawn as ever, with its LODs
        asset::DeformState& state = deforms.at(key);
        asset::DeformInput in;
        in.position = instance.position, in.rotation = instance.rotation, in.scale = instance.scale;
        in.seconds = deforms.seconds();
        asset::deform(model, state, in);
        addTrails(out, model, state.attached, deforms.seconds());
        out.add(mesh, instance);
        addHeld(out, model, state.attached, instance, {deforms.seconds(), deforms.wind()});
        return;
    }
    addDeformed(out, model, instance, gPalette, &gWeights, deforms.at(key), deforms.seconds(), deforms.wind());
}

void addStaged(DrawList& out, const asset::ModelCache& models, const asset::Model& model, const asset::StageFrame& stage, const asset::StageObject& object,
               const InstanceData& instance, asset::DeformStates* deforms, u64 key, Vec3 eye) {
    if (!model.skinned() && !model.movedVertices) { // a prop: as in a scene
        const MeshId mesh = models.pickLod(model, eye, instance.position, instance.scale);
        if (deforms) addModel(out, model, mesh, instance, {}, 0.0, *deforms, key);
        else addModel(out, model, mesh, instance);
        return;
    }
    gPalette.clear();
    if (model.skinned()) {
        thread_local std::vector<asset::JointPose> pose;
        asset::stagePose(object, model, stage.seconds, pose);
        asset::skinPalette(model.skeleton, pose, gPalette);
    }
    asset::stageFace(*stage.stage, object, model, stage.seconds, gWeights);
    if (deforms) addDeformed(out, model, instance, gPalette, &gWeights, deforms->at(key), deforms->seconds(), deforms->wind());
    else addStill(out, model, instance);
}

void addActors(DrawList& out, asset::ModelCache& models, const asset::StageFrame& stage, asset::DeformStates* deforms, Vec3 eye) {
    constexpr u64 kActors = 1ull << 48; // keys no entity and no game object uses
    for (size_t i = 0; i < stage.stage->objects.size(); ++i) {
        const asset::StageObject& o = stage.stage->objects[i];
        if (!o.actor() || !o.visible(stage.seconds)) continue;
        const asset::Model* model = models.view(o.model); // null while it streams in
        if (!model) continue;
        asset::StageKey at;
        o.place(stage.seconds, at);
        InstanceData instance;
        instance.position = at.position, instance.rotation = at.rotation, instance.scale = {at.scale, at.scale, at.scale};
        instance.color = 0xFFFFFFFFu;
        addStaged(out, models, *model, stage, o, instance, deforms, kActors | i, eye);
    }
}

void addTerrain(DrawList& out, asset::ModelCache& models, asset::Terrain& t, Vec3 center, Vec3 size, u32 color, u32 flags, Vec3 eye) {
    if (!models.buildTerrainMeshes(t, size)) return;
    const u32 chunks = t.chunks;
    const f32 cellX = size.x / static_cast<f32>(t.map.size - 1), cellZ = size.z / static_cast<f32>(t.map.size - 1);
    const f32 chunkWidth = std::max(cellX, cellZ) * static_cast<f32>(asset::kTerrainChunkCells);
    for (u32 cz = 0; cz < chunks; ++cz)
        for (u32 cx = 0; cx < chunks; ++cx) {
            const u32 chunk = cz * chunks + cx;
            const Vec3 middle = center - size * 0.5f +
                                Vec3{(static_cast<f32>(cx) + 0.5f) * cellX * asset::kTerrainChunkCells, size.y * 0.5f,
                                     (static_cast<f32>(cz) + 0.5f) * cellZ * asset::kTerrainChunkCells};
            const u32 lod = asset::terrainLod(length(middle - eye), chunkWidth);
            InstanceData inst;
            inst.position = center;
            inst.color = color;
            inst.flags = flags;
            out.add(t.meshes[chunk * asset::kTerrainLods + lod], inst);
        }
}

void addTerrain(DrawList& out, asset::ModelCache& models, asset::Terrain& t, const scene::TerrainFields& look, Vec3 center, Vec3 size,
                u32 color, u32 flags, Vec3 eye) {
    models.applyTerrainLook(t, look);
    addTerrain(out, models, t, center, size, color, flags, eye);
}

void heightFog(FrameParams& frame, const scene::PostFields& f) {
    frame.heightFogDensity = f.heightFogDensity;
    frame.heightFogBase = f.heightFogBase;
    frame.heightFogFalloff = f.heightFogFalloff;
    frame.heightFogMaxOpacity = f.heightFogMaxOpacity;
}

void addScatter(DrawList& out, asset::ModelCache& models, const scene::Entity& layer, Vec3 eye, u32 flags, std::span<const asset::ScatterGround> grounds) {
    const scene::ScatterFields f = scene::readObject<scene::ScatterFields>(layer);
    if (f.file.empty()) return;
    asset::Scatter& s = models.scatter(f.file).scatter;
    if (s.items.empty()) return;
    if (!s.grouped) asset::groupScatter(s);
    const std::vector<asset::ScatterModel> mix = asset::scatterModels(f.model, f.modelWeight, f.models);
    std::vector<const asset::Model*> ready(mix.size(), nullptr); // streamed: the box below shows until it is ready
    for (size_t i = 0; i < mix.size(); ++i) {
        if (!mix[i].model.empty()) ready[i] = models.view(mix[i].model);
        if (ready[i]) ready[i] = models.withMaterial(mix[i].model, scene::materialField(layer));
    }
    const MeshId box = models.boxMesh();
    const f32 reach = f.drawDistance + asset::kScatterCellSize * 0.75f; // cell half diagonal
    for (const asset::ScatterCell& cell : s.cells) {
        const Vec3 d = cell.center - eye;
        if (d.x * d.x + d.y * d.y + d.z * d.z > reach * reach) continue;
        for (u32 k = 0; k < cell.count; ++k) {
            const asset::ScatterInstance& item = s.items[s.order[cell.first + k]];
            const asset::Model* model = ready[asset::scatterPick(mix, item.position)];
            const Vec3 up = asset::scatterUp(grounds.data(), grounds.size(), item, f.align);
            InstanceData inst;
            inst.rotation = asset::scatterRotation(up, item.yaw);
            inst.color = model ? 0xFFFFFFFFu : layer.color;
            inst.flags = flags;
            if (model) {
                inst.position = item.position;
                inst.scale = {item.scale, item.scale, item.scale};
                out.add(models.pickLod(*model, eye, inst.position, inst.scale), inst);
            } else { // placeholder: a small box standing on the ground
                inst.scale = Vec3{0.3f, 0.6f, 0.3f} * item.scale;
                inst.position = item.position + up * (inst.scale.y * 0.5f);
                out.add(box, inst);
            }
        }
    }
}

PostParams postParams(asset::ModelCache& models, const scene::PostFields& f) {
    PostParams p;
    p.neutral = !f.toneMapping && f.neutral; // the scene says "without tone mapping", the renderer "another curve"
    p.toneMapping = f.toneMapping || p.neutral;
    p.punchy = f.punchy;
    p.exposure = f.exposure;
    p.lut = models.lut(f.lut);
    p.bloomIntensity = f.bloomIntensity;
    p.bloomThreshold = f.bloomThreshold;
    p.bloomTint = f.bloomTint;
    p.vignette = f.vignette;
    p.vignetteSmoothness = f.vignetteSmoothness;
    p.grain = f.grain;
    p.chromaticAberration = f.chromaticAberration;
    return p;
}

void probes(asset::ModelCache& models, const scene::Scene& scene, std::vector<ReflectionProbe>& out) {
    out.clear();
    const u32 limit = std::min(models.probeLimit(), kMaxReflectionProbes);
    for (const scene::Entity& e : scene.entities) {
        if (!e.is(scene::kTypeProbe) || out.size() >= limit) continue;
        const u32 id = models.probe(scene::probeFile(e));
        const scene::Transform world = scene::worldTransform(scene, e);
        if (id) out.push_back({world.position, Vec3{std::fabs(world.scale.x), std::fabs(world.scale.y), std::fabs(world.scale.z)} * 0.5f, id});
    }
}

} // namespace mealkit::render
