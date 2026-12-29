#pragma once

#include "mealkit/render/SurfaceParams.h"
#include "mealkit/rhi/Rhi.h"

#include <functional>
#include <memory>
#include <string>

// Shader hot reload (for engine development, docs/ROADMAP.md stage 2 "Shader hot reload"). In dev builds (MEALKIT_SHADER_HOT_RELOAD,
// builds with debug UI), when .hlsl/Bindless.hlsli in MkRender's shaders/ change (third_party/mkrender/shaders, or the checkout given with MEALKIT_MKRENDER_DIR), recompiles with the same DXC and options as the build
// and swaps the pipelines. Compile errors are logged and the previous shader keeps being used. Shipping builds (build.bat Export) use only embedded
// bytecode and this does nothing. An engine
// installed from a package uses the shaders it came with and the DXC that the first game code build downloads (cmake/Dxc.cmake); off until then.
namespace mealkit::render {

class ShaderReloader {
public:
    // Receives bytecode and rebuilds the pipeline. false on failure (keeps using the previous one)
    using Apply = std::function<bool(const rhi::ShaderCode& vs, const rhi::ShaderCode& ps)>;

    ShaderReloader();
    ~ShaderReloader();
    ShaderReloader(const ShaderReloader&) = delete;
    ShaderReloader& operator=(const ShaderReloader&) = delete;

    // Vertex/pixel entry points of shaders/<file> (default VSMain + PSMain). defines is a single define like "LIGHTING_MODEL=1" (same as the
    // mkrender_shader variants in MkRender's CMakeLists.txt; none if empty)
    void add(const char* file, Apply apply, const char* vsEntry = "VSMain", const char* psEntry = "PSMain",
             const char* defines = "");
    // Project surface shaders (<name>.surface.hlsl, MkRender shaders/Surface.hlsli): one pixel shader per lighting model
    static constexpr u32 kSurfaceVariants = 3; // = mkrender::kLightingModelCount
    // With "//@vertex": main, outline and velocity vertex shaders, static then skinned (mkrender::SurfaceVertexCode)
    static constexpr u32 kSurfaceVertexVariants = 6;
    struct SurfaceBytes {
        std::string ps[kSurfaceVariants];
        std::string vs[kSurfaceVertexVariants]; // empty without surfOffset
        f32 maxOffset = 0.0f;                   // 0 without surfOffset
    };
    using SurfaceApply = std::function<bool(const SurfaceBytes& code)>;
    using SurfaceFailed = std::function<void(const std::string& compilerOutput)>;
    // Compiles now (blocks). false = an error, already logged with DXC's file:line; log gets the compiler's output
    bool compileSurface(const std::string& file, SurfaceBytes& out, std::string* log = nullptr);
    // Recompiles in update() when the file changes; an error keeps the previous shader
    void watchSurface(const std::string& file, SurfaceApply apply, SurfaceFailed failed);
    // Project particle shaders (<name>.particle.hlsl, MkRender shaders/ParticleSurface.hlsli): one pixel shader. Like the two above
    using ParticleApply = std::function<bool(const std::string& ps)>;
    bool compileParticle(const std::string& file, std::string& ps, std::string* log = nullptr);
    void watchParticle(const std::string& file, ParticleApply apply);
    // Counts per lighting model of the file's last successful compile. false = none yet
    bool surfaceCounts(const std::string& file, ShaderCounts (&out)[kSurfaceVariants]) const;
    // Every frame, outside a frame. Checks file times every 0.5 s, and compiles in a process without waiting
    void update();
    bool enabled() const;
    // This build could compile shaders but found no compiler yet. update() keeps looking, and enabled() turns true once there is one
    bool waiting() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};

// The .mksurf container (render/SurfaceCook.h): [0] = DXIL, [1] = SPIR-V, with the file's //@param and //@vertex lines
std::string writeCookedSurface(const std::string& params, const ShaderReloader::SurfaceBytes (&code)[2]);
// The .mkpart container: the pixel shader as [0] = DXIL, [1] = SPIR-V
std::string writeCookedParticle(const std::string (&code)[2]);
bool readCookedParticle(const std::string& bytes, bool spirv, std::string& ps);
bool readCookedSurface(const std::string& bytes, bool spirv, std::string& params, ShaderReloader::SurfaceBytes& out);

} // namespace mealkit::render
