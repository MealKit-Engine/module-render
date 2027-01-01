#include "mealkit/render/Renderer.h"

#include "mealkit/core/Log.h"
#include "mealkit/jobs/Jobs.h"
#include "mealkit/platform/Image.h"
#include "mealkit/platform/Paths.h"
#include "mealkit/render/ShaderReload.h"
#include "mealkit/render/SurfaceCook.h"
#include "mealkit/render/TextureCache.h"

#include <algorithm>
#include <atomic>
#include "mealkit/rhi/GpuCapture.h"

namespace mealkit::render {
namespace {

void jobsParallelFor(u32 count, u32 minChunk, const std::function<void(u32 begin, u32 end)>& body) {
    jobs::parallelFor(count, minChunk, body);
}

void saveCapture(const mkrender::Image& captured, void* user) {
    std::string& path = *static_cast<std::string*>(user);
    mealkit::Image image;
    image.width = captured.width;
    image.height = captured.height;
    image.rgba = captured.rgba;
    if (image.width && savePng(path, image))
        MEALKIT_INFO("Screenshot saved: %s (%ux%u)", path.c_str(), image.width, image.height);
    else
        MEALKIT_WARN("Screenshot failed: %s", path.c_str());
    path.clear();
}

} // namespace

struct Renderer::Photo {
    std::string path;
    jobs::Task saving; // PNG compression of a large picture takes seconds
    std::atomic<PhotoState> state{PhotoState::Saving};
};

Renderer::Renderer() = default;
Renderer::~Renderer() { shutdown(); }

bool Renderer::init(const RendererDesc& desc) {
    rhi::connectLog();
    jobs::acquire(); // culling workers (shared with physics); released in shutdown
    m_jobs = true;
    m_shaderReload = std::make_unique<ShaderReloader>();
    mkrender::RendererDesc d;
    d.window = desc.window;
    d.width = desc.width;
    d.height = desc.height;
    d.vsync = desc.vsync;
    d.debugLayer = desc.debugLayer;
    if (desc.gpuCapture) d.beforeDeviceCreate = &rhi::loadGpuCaptureTool;
    d.pipelineCache = desc.pipelineCache;
#if MEALKIT_DEBUG_UI
    d.debugViews = true; // editor view modes; shipping builds have only DebugView::None
#endif
    d.parallelFor = &jobsParallelFor;
    if (m_shaderReload->enabled()) {
        d.shaderReload = [this](const char* file, const char* vs, const char* ps, const char* defines, ShaderApply apply) {
            m_shaderReload->add(file, std::move(apply), vs, ps, defines);
        };
    }
    return mkrender::Renderer::init(d);
}

namespace {
// The compiled bytes as mkrender takes them
struct SurfaceViews {
    rhi::ShaderCode ps[ShaderReloader::kSurfaceVariants];
    mkrender::SurfaceVertexCode vs;
    const mkrender::SurfaceVertexCode* vertex = nullptr; // null without surfOffset
    explicit SurfaceViews(const ShaderReloader::SurfaceBytes& code) {
        const auto view = [](const std::string& b) { return rhi::ShaderCode{b.data(), b.size()}; };
        for (u32 i = 0; i < ShaderReloader::kSurfaceVariants; ++i) ps[i] = view(code.ps[i]);
        if (code.maxOffset <= 0.0f) return;
        for (u32 skin = 0; skin < 2; ++skin) {
            vs.main[skin] = view(code.vs[skin]);
            vs.outline[skin] = view(code.vs[2 + skin]);
            vs.velocity[skin] = view(code.vs[4 + skin]);
        }
        vs.maxOffset = code.maxOffset;
        vertex = &vs;
    }
};
} // namespace

u32 Renderer::surfaceShader(const std::string& file) {
    static_assert(ShaderReloader::kSurfaceVariants == kLightingModelCount);
    if (const auto it = m_surfaces.find(file); it != m_surfaces.end()) return it->second;
    u32& id = m_surfaces[file];
    std::vector<SurfaceParam> params;
    ShaderReloader::SurfaceBytes code;
    const bool source = m_shaderReload && m_shaderReload->enabled() && fileExists(file);
    if (source) {
        readSurfaceParams(file, params);
        std::string log;
        if (!m_shaderReload->compileSurface(file, code, &log)) {
            m_surfaceErrors[file] = surfaceProblemsFrom(file, log);
            // A stand-in that changes nothing, so the fixed file takes its place through the reload
            const std::string stub = passthroughSurface();
            if (stub.empty() || !m_shaderReload->compileSurface(stub, code)) return 0;
        }
    } else {
        const std::string backend = mkrhi::backendName();
        std::string bytes, declarations, error;
        if (backend == "webgpu" || !readTextFile(file + kCookedSurfaceSuffix, bytes) ||
            !readCookedSurface(bytes, backend == "vulkan", declarations, code) || !parseSurfaceParams(declarations, file, params, error)) {
            if (m_shaderReload && m_shaderReload->waiting() && fileExists(file))
                MEALKIT_INFO("Surface shader %s: shows after the first game code build, which downloads the shader compiler", fileName(file).c_str());
            else MEALKIT_WARN("Surface shader %s: not cooked for this build, the material draws without it", file.c_str());
            return 0;
        }
    }
    const SurfaceViews views(code);
    id = createSurfaceShader(views.ps, views.vertex);
    if (id) m_surfaceParams[id] = std::move(params);
    if (id && source) {
        const u32 surface = id;
        m_shaderReload->watchSurface(file, [this, surface, file](const ShaderReloader::SurfaceBytes& next) {
            const SurfaceViews changed(next);
            if (!updateSurfaceShader(surface, changed.ps, changed.vertex)) return false;
            // The declarations may have changed with the code: lay every material's values out again
            m_surfaceErrors.erase(file);
            m_surfaceBaseline.clear(); // the renderer's own shader may be what changed
            readSurfaceParams(file, m_surfaceParams[surface]);
            for (auto& [material, state] : m_surfaceMaterials)
                if (state.surface == surface) applySurfaceValues(material, state);
            return true;
        }, [this, file](const std::string& log) { m_surfaceErrors[file] = surfaceProblemsFrom(file, log); });
    }
    return id;
}

u32 Renderer::particleShader(const std::string& file) {
    if (const auto it = m_particleShaders.find(file); it != m_particleShaders.end()) return it->second;
    u32& id = m_particleShaders[file];
    std::string code;
    if (m_shaderReload && m_shaderReload->enabled() && fileExists(file)) {
        m_shaderReload->watchParticle(file, [this, file](const std::string& next) {
            u32& now = m_particleShaders[file]; // 0 while it never compiled
            const rhi::ShaderCode ps{next.data(), next.size()};
            return now ? updateParticleShader(now, ps) : (now = createParticleShader(ps)) != 0;
        });
        if (!m_shaderReload->compileParticle(file, code)) return 0;
    } else {
        const std::string backend = mkrhi::backendName();
        std::string bytes;
        if (backend == "webgpu" || !readTextFile(file + kCookedParticleSuffix, bytes) || !readCookedParticle(bytes, backend == "vulkan", code)) {
            if (m_shaderReload && m_shaderReload->waiting() && fileExists(file))
                MEALKIT_INFO("Particle shader %s: shows after the first game code build, which downloads the shader compiler", fileName(file).c_str());
            else MEALKIT_WARN("Particle shader %s: not found, or not cooked for this build", file.c_str());
            return 0;
        }
    }
    return id = createParticleShader({code.data(), code.size()});
}

std::string Renderer::passthroughSurface() {
    const std::string stub = std::string(userDataDirectory()) + "/MealKit/passthrough.surface.hlsl";
    if (!createDirectories(parentDirectory(stub)) || !writeTextFile(stub, "Surface surf(SurfaceInput input) { return input.base; }\n")) return {};
    return stub;
}

std::vector<SurfaceStats> Renderer::surfaceStats() {
    std::vector<SurfaceStats> out;
    if (!m_shaderReload || !m_shaderReload->enabled() || m_surfaces.empty()) return out;
    constexpr u32 kCount = ShaderReloader::kSurfaceVariants;
    ShaderCounts counts[kCount];
    if (m_surfaceBaseline.empty()) {
        ShaderReloader::SurfaceBytes code;
        const std::string stub = passthroughSurface();
        // Tried once: a failure leaves a baseline nothing is above, so the list doesn't recompile on every call
        const ShaderCounts none{~0u, ~0u};
        m_surfaceBaseline.assign(kCount, none);
        if (!stub.empty() && m_shaderReload->compileSurface(stub, code) && m_shaderReload->surfaceCounts(stub, counts))
            m_surfaceBaseline.assign(counts, counts + kCount);
    }
    const auto over = [](u32 value, u32 base) { return value > base ? value - base : 0u; };
    for (const auto& [file, surface] : m_surfaces) {
        if (!fileExists(file)) continue; // deleted or renamed while the editor runs
        SurfaceStats stats;
        stats.file = file;
        stats.broken = m_surfaceErrors.count(file) != 0;
        f32 moves = 0.0f;
        std::string source, error;
        if (readTextFile(file, source)) parseSurfaceVertex(source, file, moves, error);
        // skinned x two sided x lighting model; with surfOffset also outline, shadow, velocity x skinned and the SSR pass
        stats.pipelines = 2 * 2 * kCount + (moves > 0.0f ? 7 : 0); // mkrender createSurfaceShader
        if (m_shaderReload->surfaceCounts(file, counts))
            for (u32 i = 0; i < kCount; ++i) {
                stats.added.instructions = std::max(stats.added.instructions, over(counts[i].instructions, m_surfaceBaseline[i].instructions));
                stats.added.samples = std::max(stats.added.samples, over(counts[i].samples, m_surfaceBaseline[i].samples));
            }
        for (const auto& [material, state] : m_surfaceMaterials)
            if (surface && state.surface == surface) ++stats.materials;
        out.push_back(std::move(stats));
    }
    std::sort(out.begin(), out.end(), [](const SurfaceStats& a, const SurfaceStats& b) { return a.file < b.file; });
    return out;
}

std::vector<SurfaceProblem> Renderer::surfaceProblems() const {
    std::vector<SurfaceProblem> out;
    for (const auto& [file, problems] : m_surfaceErrors) out.insert(out.end(), problems.begin(), problems.end());
    return out;
}

void Renderer::readSurfaceParams(const std::string& file, std::vector<SurfaceParam>& out) {
    std::string source, error;
    if (!readTextFile(file, source) || !parseSurfaceParams(source, file, out, error)) out.clear(); // the compile reports it
}

void Renderer::applySurfaceValues(u32 material, const SurfaceMaterial& state) {
    f32 block[kSurfaceParamFloats];
    const std::string assets = parentDirectory(parentDirectory(state.file)); // <assets>/shaders/<name>.surface.hlsl
    packSurfaceParams(m_surfaceParams[state.surface], state.values, block,
                      [this, &assets](const std::string& path, asset::TextureUsage usage) {
                          return pictureTexture(assets + "/" + path, assets + "/" + cookedTexturePath(path, usage), usage);
                      });
    setMaterialSurfaceParams(material, block);
}

u32 Renderer::pictureTexture(const std::string& source, const std::string& packed, asset::TextureUsage usage) {
    const bool exists = fileExists(source);
    const unsigned long long time = exists ? fileWriteTime(source) : 0;
    if (const auto it = m_pictures.find(packed); it != m_pictures.end() && it->second.first == time) return it->second.second;
    u32& index = (m_pictures[packed] = {time, ~0u}).second;
    CompressedTexture texture;
    std::string bytes, error;
    bool loaded = exists && readTextFile(source, bytes) && loadCompressedTexture(bytes.data(), bytes.size(), usage, texture, error);
    if (!loaded) loaded = fileExists(packed) && readTextFile(packed, bytes) && readCompressedTextureBytes(bytes, texture); // a shipped game, also when the picture itself is packed for something else
    if (!loaded) {
        MEALKIT_WARN("Material texture %s: %s", source.c_str(), error.empty() ? "cannot read the file" : error.c_str());
        return index;
    }
    index = createTexture({texture.width, texture.height, texture.mipLevels, textureFormat(texture.format), texture.data.data()});
    return index;
}

void Renderer::setMaterialSurfaceFile(u32 material, const std::string& file, const std::vector<asset::SurfaceValue>& values) {
    const u32 surface = surfaceShader(file);
    setMaterialSurface(material, surface);
    m_waitingSurfaces.erase(material);
    if (!surface) {
        if (m_shaderReload && m_shaderReload->waiting()) m_waitingSurfaces[material] = {0, file, values};
        return;
    }
    SurfaceMaterial& state = m_surfaceMaterials[material];
    state = {surface, file, values};
    applySurfaceValues(material, state);
}

const std::vector<SurfaceParam>* Renderer::materialSurfaceParams(u32 material) const {
    const auto it = m_surfaceMaterials.find(material);
    if (it == m_surfaceMaterials.end()) return nullptr;
    const auto params = m_surfaceParams.find(it->second.surface);
    return params == m_surfaceParams.end() ? nullptr : &params->second;
}

std::string Renderer::materialSurfaceFile(u32 material) const {
    const auto it = m_surfaceMaterials.find(material);
    return it == m_surfaceMaterials.end() ? std::string() : it->second.file;
}

asset::SurfaceValue Renderer::materialSurfaceValue(u32 material, const SurfaceParam& param) const {
    asset::SurfaceValue out{param.name, param.texture ? 0u : param.count, {param.value[0], param.value[1], param.value[2], param.value[3]}, param.path};
    if (const auto it = m_surfaceMaterials.find(material); it != m_surfaceMaterials.end())
        for (const asset::SurfaceValue& v : it->second.values)
            if (v.name == param.name && v.count == out.count) out = v;
    return out;
}

void Renderer::setMaterialSurfaceValue(u32 material, const asset::SurfaceValue& value) {
    const auto it = m_surfaceMaterials.find(material);
    if (it == m_surfaceMaterials.end()) return;
    std::vector<asset::SurfaceValue>& values = it->second.values;
    const auto same = std::find_if(values.begin(), values.end(), [&value](const asset::SurfaceValue& v) { return v.name == value.name; });
    if (same == values.end()) values.push_back(value);
    else *same = value;
    applySurfaceValues(material, it->second);
}

void Renderer::shutdown() {
    if (m_photo) m_photo->saving.wait();
    m_photo.reset();
    m_surfaces.clear();
    m_surfaceParams.clear();
    m_surfaceMaterials.clear();
    m_waitingSurfaces.clear();
    m_surfaceErrors.clear();
    m_pictures.clear();
    m_surfaceBaseline.clear();
    mkrender::Renderer::shutdown();
    m_shaderReload.reset();
    if (m_jobs) {
        jobs::release();
        m_jobs = false;
    }
}

// The compiler is there now: what had no shader for want of it is tried again
void Renderer::shadersFound() {
    std::erase_if(m_surfaces, [](const auto& s) { return s.second == 0; });
    std::erase_if(m_particleShaders, [](const auto& s) { return s.second == 0; });
    const auto waiting = std::move(m_waitingSurfaces);
    m_waitingSurfaces.clear();
    for (const auto& [material, state] : waiting) setMaterialSurfaceFile(material, state.file, state.values);
}

bool Renderer::beginFrame(const FrameParams& params) {
    if (m_shaderReload) {
        const bool waited = m_shaderReload->waiting();
        m_shaderReload->update(); // outside a frame (waits for the GPU when swapping pipelines)
        if (waited && m_shaderReload->enabled()) shadersFound();
    }
    return mkrender::Renderer::beginFrame(params);
}

void Renderer::requestCapture(const char* pngPath) {
    m_capturePath = pngPath;
    mkrender::Renderer::requestCapture(&saveCapture, &m_capturePath);
}

void Renderer::requestPhoto(const std::string& pngPath, u32 scale) {
    if (m_photo) m_photo->saving.wait();
    m_photo = std::make_unique<Photo>();
    m_photo->path = pngPath;
    mkrender::Renderer::requestPhoto(scale, [](const mkrender::Image& picture, void* user) {
        Photo& photo = *static_cast<Photo*>(user);
        photo.saving = jobs::run([&photo, picture = picture]() mutable { // already only the view (MkRender cuts the rest of an editor window off)
            mealkit::Image image;
            image.width = picture.width, image.height = picture.height;
            image.rgba = std::move(picture.rgba);
            const bool ok = image.width && image.height && savePng(photo.path, image);
            if (ok) MEALKIT_INFO("Photo saved: %s (%ux%u)", photo.path.c_str(), image.width, image.height);
            else MEALKIT_WARN("Photo failed: %s", photo.path.c_str());
            photo.state = ok ? PhotoState::Saved : PhotoState::Failed;
        });
    }, m_photo.get());
}

PhotoState Renderer::photoState() const { return m_photo ? m_photo->state.load() : PhotoState::None; }

void Renderer::setToonRamp(const mealkit::Image* ramp) {
    if (!ramp) {
        mkrender::Renderer::setToonRamp(nullptr);
        return;
    }
    mkrender::Image copy;
    copy.width = ramp->width;
    copy.height = ramp->height;
    copy.rgba = ramp->rgba;
    mkrender::Renderer::setToonRamp(&copy);
}

void Renderer::captureTarget(rhi::RenderTarget target, mealkit::Image* out) {
    if (!out) return;
    m_targetOut = out;
    mkrender::Renderer::captureTarget(target, &m_targetCapture);
}

void Renderer::endFrame() {
    mkrender::Renderer::endFrame();
    if (m_targetOut && m_targetCapture.width) {
        m_targetOut->width = m_targetCapture.width;
        m_targetOut->height = m_targetCapture.height;
        m_targetOut->rgba = std::move(m_targetCapture.rgba);
        m_targetCapture = {};
        m_targetOut = nullptr;
    }
}

} // namespace mealkit::render
