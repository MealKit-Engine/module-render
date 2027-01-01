#pragma once

#include "mealkit/render/Culling.h"
#include "mealkit/render/Mesh.h"
#include "mealkit/rhi/Rhi.h"

#include <mkrender/Renderer.h>

#include <memory>
#include <string>
#include <unordered_map>

namespace mealkit {
struct Image; // platform/Image.h
}

// Engine glue for mkrender (MkRender, third_party/mkrender): the renderer itself is the engine-free library, fed with the engine's own
// math/mesh/image types (render/MkRenderConfig.h). mealkit::render names it for engine and game code (render::InstanceData, FrameParams ...)
// and adds what needs the engine: the job system for culling, GPU capture tools, shader hot reload and PNG screenshots.
#include "mealkit/render/SurfaceParams.h"

#include <map>

namespace mealkit::render {

using namespace ::mkrender;

struct RendererDesc {
    void* window = nullptr; // HWND
    u32 width = 0;
    u32 height = 0;
    bool vsync = true;
    bool debugLayer = false;
    bool gpuCapture = false;   // --gpu-capture (rhi/GpuCapture.h)
    std::string pipelineCache; // rhi::DeviceDesc::pipelineCache (user folder; empty = off)
};

// Where the last requestPhoto is: Saving until its file is written
enum class PhotoState : u8 { None, Saving, Saved, Failed };

class ShaderReloader;

// mkrender::Renderer with the engine's services. Everything else (meshes, frames, post, UI ...) is the library's API
class Renderer : public mkrender::Renderer {
public:
    Renderer();
    ~Renderer();

    // Engine log, culling on the job workers (jobs::acquire until shutdown), capture tools under gpuCapture, view mode pipelines in
    // builds with debug UI, shader hot reload in dev builds (render/ShaderReload.h)
    bool init(const RendererDesc& desc);
    void shutdown();
    // Applies finished shader reloads first (outside a frame), then mkrender::Renderer::beginFrame
    bool beginFrame(const FrameParams& params);
    // Saves the back buffer as a PNG at the next endFrame
    void requestCapture(const char* pngPath);
    using mkrender::Renderer::requestCapture;
    // Photo (mkrender::Renderer::requestPhoto): the next frame's view (FrameParams::viewport) at scale times its size, without UI, as a PNG.
    // Written on a job worker; shutdown waits for it
    void requestPhoto(const std::string& pngPath, u32 scale);
    using mkrender::Renderer::requestPhoto;
    PhotoState photoState() const;
    // The engine's Image (platform/Image.h) for the toon ramp and offscreen captures; converted to mkrender::Image
    void setToonRamp(const mealkit::Image* ramp);
    void captureTarget(rhi::RenderTarget target, mealkit::Image* out);
    // The id of a project surface shader file for setMaterialSurface, compiled on first use and reloaded when it changes. A file
    // with errors draws as the plain material until fixed. 0 where shader hot reload is off (shipping builds: not cooked yet)
    u32 surfaceShader(const std::string& file);
    // Draws the material with that file, its parameters set from the material's values (the file's defaults for the rest)
    void setMaterialSurfaceFile(u32 material, const std::string& file, const std::vector<asset::SurfaceValue>& values);
    // A material's picture as a texture: compressed from the PNG (cached by its time, so an edited file is read at the next load), or the packed
    // .mktex (cookedTexturePath) where the PNG isn't shipped. kNoTexture (warns) when there is neither. Outside a frame
    u32 pictureTexture(const std::string& source, const std::string& packed, asset::TextureUsage usage);
    // The id of a project particle shader file (assets/shaders/<name>.particle.hlsl) for DrawList::addParticleLook, compiled on first use and reloaded
    // when it changes. 0 (particles without it): it doesn't compile, or it isn't cooked for this build. Outside a frame
    u32 particleShader(const std::string& file);
    // Every surface shader asked for so far, with its cost (empty without shader hot reload)
    std::vector<SurfaceStats> surfaceStats();
    // Compile errors of the surface shaders that are broken right now (the material keeps the last shader that compiled)
    std::vector<SurfaceProblem> surfaceProblems() const;
    // For [Look Dev]: the parameters of a material's surface shader (nullptr = it has none), its file, and a value to read or
    // preview. Previewed values last until the model is loaded again
    const std::vector<SurfaceParam>* materialSurfaceParams(u32 material) const;
    std::string materialSurfaceFile(u32 material) const;
    asset::SurfaceValue materialSurfaceValue(u32 material, const SurfaceParam& param) const;
    void setMaterialSurfaceValue(u32 material, const asset::SurfaceValue& value);
    // mkrender::Renderer::endFrame, then hands a finished captureTarget to its Image
    void endFrame();

private:
    struct SurfaceMaterial {
        u32 surface = 0;
        std::string file;
        std::vector<asset::SurfaceValue> values;
    };
    // The stand-in that changes nothing: drawn for a broken file, and the baseline the counts are measured against
    static std::string passthroughSurface();
    static void readSurfaceParams(const std::string& file, std::vector<SurfaceParam>& out);
    void applySurfaceValues(u32 material, const SurfaceMaterial& state);
    void shadersFound(); // see ShaderReloader::waiting
    std::unordered_map<u32, SurfaceMaterial> m_waitingSurfaces; // by material
    std::map<std::string, std::pair<unsigned long long, u32>> m_pictures; // pictureTexture, by packed name: file time, index

    std::unique_ptr<ShaderReloader> m_shaderReload;
    std::unordered_map<u32, std::vector<SurfaceParam>> m_surfaceParams; // by mkrender surface id
    std::unordered_map<u32, SurfaceMaterial> m_surfaceMaterials;        // by material
    std::map<std::string, std::vector<SurfaceProblem>> m_surfaceErrors;  // by file
    std::vector<ShaderCounts> m_surfaceBaseline;                         // per lighting model, measured on first use
    std::unordered_map<std::string, u32> m_surfaces; // file -> mkrender surface id
    std::unordered_map<std::string, u32> m_particleShaders; // file -> mkrender id
    std::string m_capturePath;
    struct Photo;
    std::unique_ptr<Photo> m_photo;
    mkrender::Image m_targetCapture;
    mealkit::Image* m_targetOut = nullptr;
    bool m_jobs = false;
};

} // namespace mealkit::render
