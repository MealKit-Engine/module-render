#include "mealkit/render/Renderer.h"

#include "mealkit/core/Log.h"
#include "mealkit/jobs/Jobs.h"
#include "mealkit/platform/Image.h"
#include "mealkit/platform/Paths.h"
#include "mealkit/render/ShaderReload.h"
#include "mealkit/render/SurfaceCook.h"

#include <algorithm>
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

u32 Renderer::surfaceShader(const std::string& file) {
    static_assert(ShaderReloader::kSurfaceVariants == kLightingModelCount);
    if (const auto it = m_surfaces.find(file); it != m_surfaces.end()) return it->second;
    u32& id = m_surfaces[file];
    std::vector<SurfaceParam> params;
    constexpr u32 kCount = ShaderReloader::kSurfaceVariants;
    std::string code[kCount];
    const bool source = m_shaderReload && m_shaderReload->enabled() && fileExists(file);
    if (source) {
        readSurfaceParams(file, params);
        std::string log;
        if (!m_shaderReload->compileSurface(file, code, &log)) {
            m_surfaceErrors[file] = surfaceProblemsFrom(file, log);
            // A stand-in that changes nothing, so the fixed file takes its place through the reload
            const std::string stub = std::string(userDataDirectory()) + "/MealKit/passthrough.surface.hlsl";
            if (!createDirectories(parentDirectory(stub)) || !writeTextFile(stub, "Surface surf(SurfaceInput input) { return input.base; }\n") ||
                !m_shaderReload->compileSurface(stub, code))
                return 0;
        }
    } else {
        const std::string backend = mkrhi::backendName();
        std::string bytes, declarations, error;
        if (backend == "webgpu" || !readTextFile(file + kCookedSurfaceSuffix, bytes) ||
            !readCookedSurface(bytes, backend == "vulkan", declarations, code) || !parseSurfaceParams(declarations, file, params, error)) {
            MEALKIT_WARN("Surface shader %s: not cooked for this build, the material draws without it", file.c_str());
            return 0;
        }
    }
    const rhi::ShaderCode ps[kCount] = {{code[0].data(), code[0].size()}, {code[1].data(), code[1].size()}, {code[2].data(), code[2].size()}};
    id = createSurfaceShader(ps);
    if (id) m_surfaceParams[id] = std::move(params);
    if (id && source) {
        const u32 surface = id;
        m_shaderReload->watchSurface(file, [this, surface, file](const rhi::ShaderCode (&next)[kCount]) {
            if (!updateSurfaceShader(surface, next)) return false;
            // The declarations may have changed with the code: lay every material's values out again
            m_surfaceErrors.erase(file);
            readSurfaceParams(file, m_surfaceParams[surface]);
            for (auto& [material, state] : m_surfaceMaterials)
                if (state.surface == surface) applySurfaceValues(material, state);
            return true;
        }, [this, file](const std::string& log) { m_surfaceErrors[file] = surfaceProblemsFrom(file, log); });
    }
    return id;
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
    packSurfaceParams(m_surfaceParams[state.surface], state.values, block);
    setMaterialSurfaceParams(material, block);
}

void Renderer::setMaterialSurfaceFile(u32 material, const std::string& file, const std::vector<asset::SurfaceValue>& values) {
    const u32 surface = surfaceShader(file);
    setMaterialSurface(material, surface);
    if (!surface) return;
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
    asset::SurfaceValue out{param.name, param.count, {param.value[0], param.value[1], param.value[2], param.value[3]}};
    if (const auto it = m_surfaceMaterials.find(material); it != m_surfaceMaterials.end())
        for (const asset::SurfaceValue& v : it->second.values)
            if (v.name == param.name && v.count == param.count) out = v;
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
    m_surfaces.clear();
    m_surfaceParams.clear();
    m_surfaceMaterials.clear();
    m_surfaceErrors.clear();
    mkrender::Renderer::shutdown();
    m_shaderReload.reset();
    if (m_jobs) {
        jobs::release();
        m_jobs = false;
    }
}

bool Renderer::beginFrame(const FrameParams& params) {
    if (m_shaderReload) m_shaderReload->update(); // outside a frame (waits for the GPU when swapping pipelines)
    return mkrender::Renderer::beginFrame(params);
}

void Renderer::requestCapture(const char* pngPath) {
    m_capturePath = pngPath;
    mkrender::Renderer::requestCapture(&saveCapture, &m_capturePath);
}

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
