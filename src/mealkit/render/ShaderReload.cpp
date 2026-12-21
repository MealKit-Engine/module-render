#include "mealkit/render/ShaderReload.h"

#include "mealkit/render/SurfaceCook.h"
#include "mealkit/render/SurfaceParams.h"

#include <cstring>

#if MEALKIT_SHADER_HOT_RELOAD
#include "mealkit/core/Clock.h"
#include "mealkit/core/Log.h"
#include "mealkit/platform/Paths.h"
#include "mealkit/platform/Process.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <map>
#include <sstream>
#include <thread>
#include <vector>
#endif

namespace mealkit::render {

namespace {
constexpr u32 kSurfaceMagic = 0x3346534Du; // "MSF3"
} // namespace

// Magic, then blobs (size, bytes): the declaration lines, then for DXIL and for SPIR-V a pixel shader per lighting model and
// the vertex shaders (empty without surfOffset)
std::string writeCookedSurface(const std::string& params, const ShaderReloader::SurfaceBytes (&code)[2]) {
    std::string out(reinterpret_cast<const char*>(&kSurfaceMagic), 4);
    const auto blob = [&out](const std::string& bytes) {
        const u32 size = static_cast<u32>(bytes.size());
        out.append(reinterpret_cast<const char*>(&size), 4);
        out += bytes;
    };
    blob(params);
    for (const ShaderReloader::SurfaceBytes& format : code) {
        for (const std::string& bytes : format.ps) blob(bytes);
        for (const std::string& bytes : format.vs) blob(bytes);
    }
    return out;
}

std::string surfaceIncludeDirectory() {
#if MEALKIT_SHADER_HOT_RELOAD
    return MEALKIT_SHADER_SOURCE_DIR;
#else
    return {};
#endif
}

bool readCookedSurface(const std::string& bytes, bool spirv, std::string& params, ShaderReloader::SurfaceBytes& out) {
    size_t at = 4;
    u32 magic = 0;
    if (bytes.size() < 4 || (std::memcpy(&magic, bytes.data(), 4), magic != kSurfaceMagic)) return false;
    const auto blob = [&bytes, &at](std::string& into) {
        u32 size = 0;
        if (at + 4 > bytes.size()) return false;
        std::memcpy(&size, bytes.data() + at, 4);
        at += 4;
        if (size > bytes.size() - at) return false;
        into.assign(bytes, at, size);
        at += size;
        return true;
    };
    ShaderReloader::SurfaceBytes code[2];
    if (!blob(params)) return false;
    for (ShaderReloader::SurfaceBytes& format : code) {
        for (std::string& into : format.ps)
            if (!blob(into) || into.empty()) return false;
        for (std::string& into : format.vs)
            if (!blob(into)) return false;
    }
    out = std::move(code[spirv ? 1 : 0]);
    std::string error;
    return parseSurfaceVertex(params, "cooked surface", out.maxOffset, error) && (out.maxOffset > 0.0f) == !out.vs[0].empty();
}

#if MEALKIT_SHADER_HOT_RELOAD

namespace {
constexpr f64 kCheckSeconds = 0.5;         // interval for checking file times
const char* const kProfiles[2] = {"vs_6_6", "ps_6_6"}; // same as mkrender_shader in MkRender's CMakeLists.txt
} // namespace

namespace {
// Forward.hlsl PSMain per lighting model with the file's surf(), and with "//@vertex" its vertex entry points with surfOffset
bool compileVariants(const std::string& dxc, const std::string& sourceDir, const std::string& outDir, const std::string& file,
                     const std::string& flags, ShaderReloader::SurfaceBytes& out, std::string* log = nullptr, ShaderCounts* counts = nullptr) {
    // The wrapper only includes, so DXC reports errors at the surface file's own lines (mkrender_surface_shader in MkRender's CMakeLists.txt)
    const std::string wrapper = outDir + "/surface.wrapper.hlsl", binary = outDir + "/surface.bin", listing = outDir + "/surface.txt";
    std::string source, error;
    std::vector<SurfaceParam> params;
    out = {};
    if (!readTextFile(file, source) || !parseSurfaceParams(source, file, params, error) ||
        !parseSurfaceVertex(source, file, out.maxOffset, error)) {
        if (error.empty()) error = "error: cannot read the file";
        if (log) *log = error;
        MEALKIT_ERROR("Surface shader %s failed to compile\n%s", file.c_str(), error.c_str());
        return false;
    }
    const std::string vertex = out.maxOffset > 0.0f ? "#define MK_SURFACE_VERTEX " + std::to_string(out.maxOffset) + "\n" : std::string();
    if (!writeTextFile(wrapper, "#include \"SurfaceTexture.hlsli\"\n" + surfaceParamsHlsl(params) + "#include \"Surface.hlsli\"\n#include \"" +
                                    file + "\"\n#define MK_SURFACE 1\n" + vertex + "#include \"Forward.hlsl\"\n"))
        return false;
    // SPIR-V renames every entry point to VSMain/PSMain, which the Vulkan backend builds pipelines with
    const bool spirv = flags.find("-spirv") != std::string::npos;
    const auto compile = [&](const char* profile, const char* entry, const char* renamed, const std::string& define,
                             const std::string& list, std::string& into) {
        const std::string line = "\"" + dxc + "\" -nologo -T " + profile + " -E " + entry + " " + flags +
                                 (spirv ? std::string(" -fspv-entrypoint-name=") + renamed : std::string()) + define + " -I \"" + sourceDir +
                                 "\" -Fo \"" + binary + "\"" + (list.empty() ? std::string() : " -Fc \"" + list + "\"") + " \"" + wrapper + "\"";
        ChildProcess process;
        std::string output;
        if (!process.start(line, sourceDir)) {
            MEALKIT_WARN("Surface shader: cannot run %s", dxc.c_str());
            return false;
        }
        while (process.poll(output)) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (process.exitCode() != 0) {
            if (log) *log = output;
            MEALKIT_ERROR("Surface shader %s failed to compile\n%s", file.c_str(), output.c_str());
            return false;
        }
        return readTextFile(binary, into);
    };
    for (u32 i = 0; i < ShaderReloader::kSurfaceVariants; ++i) {
        if (!compile(kProfiles[1], "PSMain", "PSMain", " -D LIGHTING_MODEL=" + std::to_string(i), counts ? listing : std::string(), out.ps[i]))
            return false;
        std::string text;
        if (counts && readTextFile(listing, text)) counts[i] = countShader(text);
    }
    const char* const entries[3] = {"VSMain", "VSOutline", "VSVelocity"}; // the order of mkrender::SurfaceVertexCode
    for (u32 i = 0; out.maxOffset > 0.0f && i < ShaderReloader::kSurfaceVertexVariants; ++i)
        if (!compile(kProfiles[0], entries[i / 2], "VSMain", i % 2 ? " -D SKINNED=1" : "", {}, out.vs[i])) return false;
    return true;
}
} // namespace

bool cookSurfaceShader(const std::string& file, std::string& out, std::string& error) {
    const std::string outDir = MEALKIT_SHADER_HOT_DIR, dxc = MEALKIT_SHADER_DXC_PATH, sourceDir = MEALKIT_SHADER_SOURCE_DIR;
    if (!directoryExists(sourceDir) || !fileExists(dxc) || !createDirectories(outDir)) {
        error = "surface shaders need DXC and the engine's shader folder (build the engine on this PC)";
        return false;
    }
    // Release options of MkRender's CMakeLists.txt, both formats whatever this build's backend is
    const char* const flags[2] = {"-O3 -Qstrip_debug -Qstrip_reflect",
                                  "-O3 -spirv -fspv-target-env=vulkan1.1 -fspv-extension=SPV_EXT_descriptor_indexing "
                                  "-fspv-extension=SPV_EXT_demote_to_helper_invocation"};
    ShaderReloader::SurfaceBytes code[2];
    for (u32 f = 0; f < 2; ++f)
        if (!compileVariants(dxc, sourceDir, outDir, file, flags[f], code[f])) {
            error = "does not compile (see the log)";
            return false;
        }
    std::string source, declarations;
    readTextFile(file, source);
    std::istringstream lines(source);
    for (std::string line; std::getline(lines, line);)
        if (const size_t at = line.find_first_not_of(" \t"); at != std::string::npos && (line.compare(at, 8, "//@param") == 0 || line.compare(at, 9, "//@vertex") == 0))
            declarations += line + "\n";
    out = writeCookedSurface(declarations, code);
    return true;
}

struct ShaderReloader::Impl {
    struct Program {
        std::string file;
        std::string entries[2]; // VS, PS
        std::string defines;
        Apply apply;
        unsigned long long time = 0;
    };
    struct SurfaceFile {
        std::string file;
        SurfaceApply apply;
        SurfaceFailed failed;
        unsigned long long time = 0;
    };
    std::vector<SurfaceFile> surfaces;
    std::map<std::string, std::array<ShaderCounts, kSurfaceVariants>> counts; // by file
    unsigned long long surfaceIncludeTime = 0;
    std::vector<Program> programs;
    std::string sourceDir = MEALKIT_SHADER_SOURCE_DIR;
    std::string outDir = MEALKIT_SHADER_HOT_DIR;
    std::string dxc = MEALKIT_SHADER_DXC_PATH;
    bool enabled = false;
    unsigned long long includeTime = 0;
    f64 nextCheck = 0.0;

    std::deque<size_t> queue; // programs to recompile
    ChildProcess process;
    std::string output;
    size_t job = 0;
    u32 stage = 0; // 0 = VS, 1 = PS
    bool busy = false;

    std::string source(const std::string& file) const { return sourceDir + "/" + file; }
    // A different file name per variant (lighting model) of the same file
    std::string binary(size_t program, u32 s) const {
        return outDir + "/" + programs[program].file + "." + std::to_string(program) + "." + programs[program].entries[s] + ".bin";
    }

    void startStage() {
        // ChildProcess wraps it in cmd.exe /s /c "..."
        const Program& p = programs[job];
        const std::string define = p.defines.empty() ? std::string() : " -D " + p.defines;
        // SPIR-V (Vulkan builds) renames entry points to VSMain/PSMain (same as mkrender_shader in MkRender's CMakeLists.txt)
        const std::string flags = MEALKIT_SHADER_HOT_FLAGS;
        const std::string entryName =
            flags.find("-spirv") != std::string::npos ? std::string(" -fspv-entrypoint-name=") + (stage == 0 ? "VSMain" : "PSMain") : "";
        const std::string line = "\"" + dxc + "\" -nologo -T " + kProfiles[stage] + " -E " + p.entries[stage] + " " +
                                 flags + entryName + define + " -Fo \"" + binary(job, stage) + "\" \"" + source(p.file) + "\"";
        output.clear();
        busy = process.start(line, sourceDir);
        if (!busy) MEALKIT_WARN("Shader reload: cannot run %s", dxc.c_str());
    }

    void finishProgram() {
        std::string vs, ps;
        if (!readTextFile(binary(job, 0), vs) || !readTextFile(binary(job, 1), ps)) {
            MEALKIT_WARN("Shader reload: cannot read the compiled %s", programs[job].file.c_str());
            return;
        }
        if (programs[job].apply({vs.data(), vs.size()}, {ps.data(), ps.size()}))
            MEALKIT_INFO("Shader reloaded: %s", programs[job].file.c_str());
        else MEALKIT_WARN("Shader reload: pipeline for %s not replaced, keeping the old one", programs[job].file.c_str());
    }

    void enqueue(size_t i) {
        for (size_t q : queue)
            if (q == i) return;
        queue.push_back(i);
    }
};

ShaderReloader::ShaderReloader() : m(std::make_unique<Impl>()) {
    m->enabled = directoryExists(m->sourceDir) && fileExists(m->dxc) && createDirectories(m->outDir);
    if (m->enabled) m->includeTime = fileWriteTime(m->source("Bindless.hlsli"));
}

ShaderReloader::~ShaderReloader() = default;

bool ShaderReloader::enabled() const { return m->enabled; }

void ShaderReloader::add(const char* file, Apply apply, const char* vsEntry, const char* psEntry, const char* defines) {
    if (!m->enabled) return;
    Impl::Program p;
    p.file = file;
    p.entries[0] = vsEntry;
    p.entries[1] = psEntry;
    p.defines = defines;
    p.apply = std::move(apply);
    p.time = fileWriteTime(m->source(file));
    m->programs.push_back(std::move(p));
}

bool ShaderReloader::compileSurface(const std::string& file, SurfaceBytes& out, std::string* log) {
    std::array<ShaderCounts, kSurfaceVariants> counts{};
    if (!m->enabled || !compileVariants(m->dxc, m->sourceDir, m->outDir, file, MEALKIT_SHADER_HOT_FLAGS, out, log, counts.data())) return false;
    m->counts[file] = counts;
    return true;
}

bool ShaderReloader::surfaceCounts(const std::string& file, ShaderCounts (&out)[kSurfaceVariants]) const {
    const auto it = m->counts.find(file);
    if (it == m->counts.end()) return false;
    std::copy(it->second.begin(), it->second.end(), out);
    return true;
}

void ShaderReloader::watchSurface(const std::string& file, SurfaceApply apply, SurfaceFailed failed) {
    if (!m->enabled) return;
    m->surfaceIncludeTime = fileWriteTime(m->source("Surface.hlsli"));
    m->surfaces.push_back({file, std::move(apply), std::move(failed), fileWriteTime(file)});
}

void ShaderReloader::update() {
    if (!m->enabled) return;
    if (m->busy) {
        if (m->process.poll(m->output)) return; // still compiling
        m->busy = false;
        if (m->process.exitCode() != 0) { // error: log it and keep using the previous shader
            MEALKIT_ERROR("Shader reload: %s (%s) failed, keeping the old shader\n%s", m->programs[m->job].file.c_str(),
                          m->programs[m->job].entries[m->stage].c_str(), m->output.c_str());
        } else if (m->stage == 0) {
            m->stage = 1;
            m->startStage();
            return;
        } else {
            m->finishProgram();
        }
    }
    if (!m->queue.empty()) {
        m->job = m->queue.front();
        m->queue.pop_front();
        m->stage = 0;
        m->startStage();
        return;
    }

    const f64 now = nowSeconds();
    if (now < m->nextCheck) return;
    m->nextCheck = now + kCheckSeconds;
    const unsigned long long include = fileWriteTime(m->source("Bindless.hlsli"));
    const bool all = include != m->includeTime; // all when the common header changes
    m->includeTime = include;
    const unsigned long long surfaceInclude = fileWriteTime(m->source("Surface.hlsli"));
    const bool allSurfaces = all || surfaceInclude != m->surfaceIncludeTime;
    m->surfaceIncludeTime = surfaceInclude;
    for (Impl::SurfaceFile& s : m->surfaces) {
        const unsigned long long t = fileWriteTime(s.file);
        if (t == s.time && !allSurfaces) continue;
        s.time = t;
        SurfaceBytes code;
        std::string log;
        if (!compileSurface(s.file, code, &log)) {
            s.failed(log);
            continue;
        }
        if (s.apply(code)) MEALKIT_INFO("Shader reloaded: %s", s.file.c_str());
    }
    for (size_t i = 0; i < m->programs.size(); ++i) {
        const unsigned long long t = fileWriteTime(m->source(m->programs[i].file));
        if (t != m->programs[i].time || all) m->enqueue(i);
        m->programs[i].time = t;
    }
}

#else // shipping builds: do nothing

struct ShaderReloader::Impl {};
ShaderReloader::ShaderReloader() = default;
ShaderReloader::~ShaderReloader() = default;
bool ShaderReloader::enabled() const { return false; }
void ShaderReloader::add(const char*, Apply, const char*, const char*, const char*) {}
bool ShaderReloader::compileSurface(const std::string&, SurfaceBytes&, std::string*) { return false; }
void ShaderReloader::watchSurface(const std::string&, SurfaceApply, SurfaceFailed) {}
bool ShaderReloader::surfaceCounts(const std::string&, ShaderCounts (&)[kSurfaceVariants]) const { return false; }
bool cookSurfaceShader(const std::string&, std::string&, std::string& error) {
    error = "this build can't compile shaders";
    return false;
}
void ShaderReloader::update() {}

#endif

} // namespace mealkit::render
