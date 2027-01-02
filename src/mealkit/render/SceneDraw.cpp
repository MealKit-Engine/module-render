#include "mealkit/render/SceneDraw.h"

#include "mealkit/asset/Animation.h"
#include "mealkit/asset/Scatter.h"
#include "mealkit/asset/Terrain.h"
#include "mealkit/jobs/Jobs.h"
#include "mealkit/render/ModelDraw.h"
#include "mealkit/render/SceneLights.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <map>
#include <tuple>

namespace mealkit::render {

f32 SceneDraw::poseRate(f32 size, bool inView) {
    if (!inView) return 10.0f;     // a shadow at most
    if (size < 0.015f) return 15.0f; // a person 60 m away
    if (size < 0.04f) return 30.0f;  // 25 m
    return 0.0f;
}

void SceneDraw::load(const scene::Scene& scene, const scene::TypeList* gameTypes, const std::function<bool(const scene::Entity&)>& owned) {
    m_groups.clear();
    m_terrains.clear();
    m_scatters.clear();
    m_places.clear();
    m_names.clear();
    m_undrawn = scene::undrawnObjects(scene, gameTypes);
    std::map<std::tuple<std::string, std::string, bool>, u32> found;
    for (const scene::Entity& e : scene.entities) {
        if (!scene::visibleInGame(e, gameTypes)) continue;
        if (e.is(scene::kTypeScatter)) {
            ScatterLayer& layer = m_scatters.emplace_back();
            layer.entity = e;
            layer.fields = scene::readObject<scene::ScatterFields>(e);
            layer.material = scene::materialField(e);
            layer.mix = asset::scatterModels(layer.fields.model, layer.fields.modelWeight, layer.fields.models);
            continue;
        }
        if (e.is(scene::kTypeTerrain)) {
            m_terrains.push_back(e);
            continue;
        }
        const std::string material = e.model.empty() ? std::string() : scene::materialField(e);
        const bool own = owned && owned(e);
        const auto [it, fresh] = found.try_emplace({e.model, material, own}, static_cast<u32>(m_groups.size()));
        if (fresh) {
            Group& g = m_groups.emplace_back();
            g.model = e.model;
            g.material = material;
            g.owned = own;
        }
        Group& g = m_groups[it->second];
        if (e.id >= m_places.size()) m_places.resize(static_cast<size_t>(e.id) + 1);
        m_places[e.id] = {it->second + 1, static_cast<u32>(g.instances.size())};
        g.instances.push_back({e.position, e.color, e.rotation, e.scale, e.flags});
        g.ids.push_back(e.id);
        if (!e.name.empty()) m_names.emplace_back(e.name, e.id);
        std::string anim = scene::animField(e);
        if (!anim.empty() || !g.anims.empty()) {
            g.anims.resize(g.instances.size());
            g.anims.back() = std::move(anim);
        }
    }
    for (Group& g : m_groups)
        if (!g.anims.empty()) g.anims.resize(g.instances.size());
    std::stable_sort(m_names.begin(), m_names.end(), [](const auto& a, const auto& b) { return a.first < b.first; }); // of two with one name the first in the scene
}

namespace {
// How draw() leaves an object out that a cutscene hides or draws itself. No object is made this small
constexpr Vec3 kLeftOut{0.0f, 0.0f, 0.0f};
bool leftOut(const InstanceData& i) { return i.scale.x == 0.0f && i.scale.y == 0.0f && i.scale.z == 0.0f; }
} // namespace

void SceneDraw::draw(asset::ModelCache& models, const FrameParams& frame, f64 seconds, DrawList& out, const Options& options) {
    const auto place = [&](u32 entity) -> InstanceData* {
        if (entity >= m_places.size() || !m_places[entity].first) return nullptr;
        return &m_groups[m_places[entity].first - 1].instances[m_places[entity].second];
    };
    m_kept.clear();
    if (options.moved)
        for (const Moved& moved : *options.moved) {
            InstanceData* instance = place(moved.entity);
            m_kept.push_back(instance ? *instance : InstanceData());
            if (instance) instance->position = moved.position, instance->rotation = moved.rotation;
        }

    const Vec3 eye = frame.cameraPos;
    m_staged.clear();
    if (const asset::StageFrame* stage = stageOf(frame)) {
        for (const asset::StageObject& o : stage->stage->objects) {
            if (o.actor()) continue;
            const auto named = std::lower_bound(m_names.begin(), m_names.end(), o.name, [](const auto& a, const std::string& name) { return a.first < name; });
            if (named == m_names.end() || named->first != o.name) continue;
            const Group& g = m_groups[m_places[named->second].first - 1];
            if (g.owned && !options.ownedByGame) continue; // the game's own
            InstanceData& instance = *place(named->second);
            m_staged.emplace_back(named->second, instance);
            if (asset::StageKey at; o.place(stage->seconds, at)) {
                instance.position = at.position, instance.rotation = at.rotation;
                instance.scale = instance.scale * at.scale;
            }
            if (!o.visible(stage->seconds)) {
                instance.scale = kLeftOut;
                continue;
            }
            if (o.clips.empty() && o.faces.empty()) continue;
            const asset::Model* model = g.model.empty() ? nullptr : models.view(g.model);
            if (!model || (!model->skinned() && !model->movedVertices)) continue;
            if (!g.material.empty()) model = models.withMaterial(g.model, g.material);
            addStaged(out, models, *model, *stage, o, instance, options.deforms, named->second, eye);
            instance.scale = kLeftOut;
        }
        addActors(out, models, *stage, options.deforms, eye);
    }

    addSceneOccluders(m_undrawn, out); // boxes that hide what is behind them
    for (Group& g : m_groups) {
        if (g.owned && !options.ownedByGame) continue;
        const asset::Model* model = g.model.empty() ? nullptr : models.view(g.model); // null while it streams in: boxes until then
        if (model && !g.material.empty()) model = models.withMaterial(g.model, g.material);
        if (!model) {
            const MeshId box = models.boxMesh();
            for (const InstanceData& instance : g.instances)
                if (!leftOut(instance)) out.add(box, instance);
        } else if (!model->skinned() && !model->movedVertices && !(options.deforms && model->deforms())) {
            for (const InstanceData& instance : g.instances)
                if (!leftOut(instance)) out.add(models.pickLod(*model, eye, instance.position, instance.scale), instance);
        } else if (model->movedVertices || (options.deforms && model->deforms())) {
            static const std::string none;
            for (size_t i = 0; i < g.instances.size(); ++i) {
                const InstanceData& instance = g.instances[i];
                if (leftOut(instance)) continue;
                const MeshId mesh = models.pickLod(*model, eye, instance.position, instance.scale);
                const std::string& anim = g.anims.empty() ? none : g.anims[i];
                if (options.deforms) addModel(out, *model, mesh, instance, anim, seconds, *options.deforms, g.ids[i]);
                else addModel(out, *model, mesh, instance, anim, seconds);
            }
        } else {
            drawSkinned(g, models, *model, frame, seconds, out);
        }
    }
    std::vector<asset::ScatterGround> grounds;
    u64 groundKey = 1469598103934665603ull; // changes with a terrain's file or place, so leaning instances are made again
    for (const scene::Entity& e : m_terrains)
        if (asset::Terrain* terrain = models.terrain(scene::terrainFile(e))) {
            addTerrain(out, models, *terrain, e.position, e.scale, e.color, e.flags, eye);
            if (m_scatters.empty()) continue;
            grounds.push_back({&terrain->map, e.position, e.scale});
            for (const u64 v : {static_cast<u64>(terrain->fileTime), static_cast<u64>(reinterpret_cast<uintptr_t>(terrain->map.samples.data()))})
                groundKey = (groundKey ^ v) * 1099511628211ull;
        }
    for (ScatterLayer& layer : m_scatters) drawScatter(layer, models, grounds, groundKey, eye, out);

    for (size_t i = m_staged.size(); i-- > 0;) *place(m_staged[i].first) = m_staged[i].second;
    if (options.moved) // back, last one first: an object given twice ends as loaded
        for (size_t i = options.moved->size(); i-- > 0;)
            if (InstanceData* instance = place((*options.moved)[i].entity)) *instance = m_kept[i];
}

void SceneDraw::drawSkinned(Group& g, const asset::ModelCache& models, const asset::Model& model, const FrameParams& frame, f64 seconds, DrawList& out) {
    if (g.animated.size() != g.instances.size()) {
        g.animated.assign(g.instances.size(), {});
        for (size_t i = 0; i < g.anims.size(); ++i) {
            const size_t space = g.anims[i].find(' ');
            g.animated[i].clip = g.anims[i].substr(0, space);
            if (space != std::string::npos) g.animated[i].offset = std::atof(g.anims[i].c_str() + space + 1);
        }
    }
    const Frustum view = Frustum::fromViewProj(frame.viewProj);
    const Vec3 middle = (model.boundsMin + model.boundsMax) * 0.5f;
    const f32 reach = length(model.boundsMax - model.boundsMin) * 0.5f * DrawList::kSkinnedBoundsScale; // limbs move out of the modeled pose's box
    m_due.clear();
    for (size_t i = 0; i < g.instances.size(); ++i) {
        const InstanceData& instance = g.instances[i];
        Animated& a = g.animated[i];
        a.drawn = !leftOut(instance) && models.pickLod(model, frame.cameraPos, instance.position, instance.scale) != kNoMesh; // too small on screen
        if (!a.drawn) continue;
        const f32 scale = std::max({std::fabs(instance.scale.x), std::fabs(instance.scale.y), std::fabs(instance.scale.z)});
        const Vec3 center = instance.position + rotate(instance.rotation, Vec3{middle.x * instance.scale.x, middle.y * instance.scale.y, middle.z * instance.scale.z});
        const f32 size = reach / DrawList::kSkinnedBoundsScale * scale / std::max(length(center - frame.cameraPos), 0.001f);
        f64 time = std::fmod(seconds + a.offset, 4096.0);
        f32 rate = poseRate(size, view.sphereVisible(center, reach * scale));
        if (a.clip.empty()) rate = 1.0f; // stands still: once in a while, in case the model is reloaded
        if (rate > 0.0f) { // on a grid of times, each object with its own shift: they don't all fall due in the same frame
            const f64 shift = static_cast<f64>(i % 7) / 7.0;
            time = std::max(0.0, (std::floor(time * rate + shift) - shift) / rate);
        }
        const f32 at = static_cast<f32>(time);
        if (at != a.at || a.palette.size() != model.skeleton.joints.size()) m_due.push_back({&a, at});
    }
    jobs::parallelFor(static_cast<u32>(m_due.size()), 8, [&](u32 begin, u32 end) {
        thread_local std::vector<asset::JointPose> pose;
        for (u32 k = begin; k < end; ++k) {
            Animated& a = *m_due[k].first;
            const asset::AnimationClip* clip = a.clip.empty() ? nullptr : asset::findClip(model.clips, a.clip);
            a.at = m_due[k].second;
            if (clip) asset::samplePose(model.skeleton, *clip, a.at, true, pose);
            else asset::restPose(model.skeleton, pose);
            asset::skinPalette(model.skeleton, pose, a.palette);
        }
    });
    for (size_t i = 0; i < g.instances.size(); ++i) {
        if (!g.animated[i].drawn) continue;
        const std::vector<BoneMatrix>& palette = g.animated[i].palette;
        out.addSkinned(model.lods[0], g.instances[i], palette.data(), static_cast<u32>(palette.size()));
    }
}

void SceneDraw::drawScatter(ScatterLayer& layer, asset::ModelCache& models, std::span<const asset::ScatterGround> grounds, u64 groundKey, Vec3 eye,
                            DrawList& out) {
    const scene::ScatterFields& f = layer.fields;
    if (f.file.empty()) return;
    asset::Scatter& s = models.scatter(f.file).scatter;
    if (s.items.empty()) return;
    if (!s.grouped) asset::groupScatter(s);
    std::array<const asset::Model*, asset::kMaxScatterModels> ready{}; // null while it streams in: boxes until then
    bool changed = layer.from != &s || layer.fromCount != s.items.size() || layer.boxes.size() != layer.mix.size() || (f.align > 0.0f && layer.grounds != groundKey);
    layer.boxes.resize(layer.mix.size());
    for (size_t i = 0; i < layer.mix.size(); ++i) {
        const std::string& path = layer.mix[i].model;
        if (!path.empty()) ready[i] = models.view(path);
        if (ready[i]) ready[i] = models.withMaterial(path, layer.material);
        const u8 box = ready[i] ? 0 : 1;
        changed |= layer.boxes[i] != box;
        layer.boxes[i] = box;
    }
    if (changed) {
        layer.from = &s;
        layer.fromCount = s.items.size();
        layer.grounds = groundKey;
        layer.biggest = 0.0f;
        layer.instances.clear();
        layer.instances.reserve(s.order.size());
        layer.which.clear();
        layer.which.reserve(s.order.size());
        for (const u32 at : s.order) {
            const asset::ScatterInstance& item = s.items[at];
            const u8 which = static_cast<u8>(asset::scatterPick(layer.mix, item.position));
            layer.which.push_back(which);
            const Vec3 up = asset::scatterUp(grounds.data(), grounds.size(), item, f.align);
            InstanceData& instance = layer.instances.emplace_back();
            instance.rotation = asset::scatterRotation(up, item.yaw);
            instance.color = ready[which] ? 0xFFFFFFFFu : layer.entity.color;
            instance.position = item.position;
            instance.scale = {item.scale, item.scale, item.scale};
            if (!ready[which]) { // placeholder: a small box standing on the ground
                instance.scale = Vec3{0.3f, 0.6f, 0.3f} * item.scale;
                instance.position = item.position + up * (instance.scale.y * 0.5f);
            }
            layer.biggest = std::max(layer.biggest, std::fabs(item.scale));
        }
    }
    const f32 radius = asset::kScatterCellSize * 0.75f; // of a cell: a bit over half its diagonal
    const f32 reach = f.drawDistance + radius;
    // Beyond this distance not even the layer's largest instance of any model is drawn (ModelCache::pickLod)
    f32 seen = 0.0f;
    for (size_t i = 0; i < layer.mix.size(); ++i) {
        const asset::Model* model = ready[i];
        const f32 cull = model ? models.kindSettings(model->kind).cullSize : 0.0f;
        seen = std::max(seen, cull > 0.0f ? std::min(reach, length(model->boundsMax - model->boundsMin) * 0.5f * layer.biggest / cull + radius) : reach);
    }
    for (const asset::ScatterCell& cell : s.cells) {
        const Vec3 d = cell.center - eye;
        const f32 flat = d.x * d.x + d.z * d.z; // instances of a cell may stand far above or below its center
        if (flat + d.y * d.y > reach * reach || flat > seen * seen) continue;
        for (u32 k = cell.first; k < cell.first + cell.count; ++k) {
            const InstanceData& instance = layer.instances[k];
            const asset::Model* model = ready[layer.which[k]];
            out.add(model ? models.pickLod(*model, eye, instance.position, instance.scale) : models.boxMesh(), instance);
        }
    }
}

} // namespace mealkit::render
