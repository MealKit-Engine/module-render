#include "mealkit/render/ShaderReload.h"

#include "mealkit/render/SurfaceCook.h"
#include "mealkit/render/SurfaceParams.h"

#include <cstring>

#if MEALKIT_SHADER_HOT_RELOAD
#include "mealkit/core/Clock.h"
#include "mealkit/core/Hash.h"
#include "mealkit/core/Log.h"
#include "mealkit/platform/Paths.h"
#include "mealkit/platform/Process.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <map>
#include <set>
#include <sstream>
#include <thread>
#include <vector>
#endif

namespace mealkit::render {

namespace {
constexpr u32 kSurfaceMagic = 0x3346534Du; // "MSF3"
constexpr u32 kParticleMagic = 0x3154504Du; // "MPT1"

// A blob is its size and its bytes
void putBlob(std::string& out, const std::string& bytes) {
    const u32 size = static_cast<u32>(bytes.size());
    out.append(reinterpret_cast<const char*>(&size), 4);
    out += bytes;
}

bool getBlob(const std::string& bytes, size_t& at, std::string& into) {
    u32 size = 0;
    if (at + 4 > bytes.size()) return false;
    std::memcpy(&size, bytes.data() + at, 4);
    at += 4;
    if (size > bytes.size() - at) return false;
    into.assign(bytes, at, size);
    at += size;
    return true;
}
} // namespace

// Magic, then blobs (size, bytes): the declaration lines, then for DXIL and for SPIR-V a pixel shader per lighting model and
// the vertex shaders (empty without surfOffset)
std::string writeCookedSurface(const std::string& params, const ShaderReloader::SurfaceBytes (&code)[2]) {
    std::string out(reinterpret_cast<const char*>(&kSurfaceMagic), 4);
    putBlob(out, params);
    for (const ShaderReloader::SurfaceBytes& format : code) {
        for (const std::string& bytes : format.ps) putBlob(out, bytes);
        for (const std::string& bytes : format.vs) putBlob(out, bytes);
    }
    return out;
}

std::string writeCookedParticle(const std::string (&code)[2]) {
    std::string out(reinterpret_cast<const char*>(&kParticleMagic), 4);
    for (const std::string& bytes : code) putBlob(out, bytes);
    return out;
}

bool readCookedParticle(const std::string& bytes, bool spirv, std::string& ps) {
    size_t at = 4;
    u32 magic = 0;
    std::string code[2];
    if (bytes.size() < 4 || (std::memcpy(&magic, bytes.data(), 4), magic != kParticleMagic) || !getBlob(bytes, at, code[0]) || !getBlob(bytes, at, code[1])) return false;
    ps = std::move(code[spirv ? 1 : 0]);
    return !ps.empty();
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
    const auto blob = [&bytes, &at](std::string& into) { return getBlob(bytes, at, into); };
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
constexpr f64 kFindSeconds = 2.0;          // interval for looking for a missing DXC
const char* const kProfiles[2] = {"vs_6_6", "ps_6_6"}; // same as mkrender_shader in MkRender's CMakeLists.txt
} // namespace

namespace {
struct ShaderTools {
    std::string dxc, sourceDir, outDir;
};
// Where the build had them, else where an engine installed from a package finds them: the build machine's folders don't exist there. The
// shaders come with the engine, and DXC lands in the tool cache (cmake/Dxc.cmake) with the first game code build. false = no compiler yet
bool findShaderTools(ShaderTools& out) {
    out = {MEALKIT_SHADER_DXC_PATH, MEALKIT_SHADER_SOURCE_DIR, MEALKIT_SHADER_HOT_DIR};
    if (!directoryExists(out.sourceDir)) {
        out.sourceDir = nativePath(executableDirectory() + "/../../../../third_party/mkrender/shaders"); // <engine>/build/<os>/<Config>/bin
        out.outDir = nativePath(userDataDirectory() + "/MealKit/shader-hot");
    }
    if (!fileExists(out.dxc)) {
        std::string built = out.dxc;
        std::replace(built.begin(), built.end(), '\\', '/');
        const size_t cache = built.rfind("/MealKit/tools/");
        if (cache == std::string::npos) return false;
        out.dxc = nativePath(userDataDirectory() + built.substr(cache));
    }
    return fileExists(out.dxc) && directoryExists(out.sourceDir) && createDirectories(out.outDir);
}

// Compiled surface shaders kept on disk, so opening a project doesn't run DXC again. The name is a hash of everything that
// goes into the compile: the compiler, the options, the wrapper and the contents of every file it includes
constexpr u32 kCacheMagic = 0x3143534Du; // "MSC1"
constexpr size_t kCacheEntries = 200;    // every edit of a shader adds one; the oldest go

std::string cacheKey(const std::string& dxc, const std::string& flags, const std::string& sourceDir, const std::string& wrapper) {
    Hasher hash;
    const auto add = [&hash](const std::string& text) {
        hash.add(static_cast<u64>(text.size()));
        hash.bytes(text.data(), text.size());
    };
    add(dxc);
    hash.add(static_cast<u64>(fileWriteTime(dxc)));
    add(flags);
    add(wrapper);
    // Every #include, also those under #if: hashing a file too many only costs a compile
    std::vector<std::pair<std::string, std::string>> texts = {{sourceDir, wrapper}}; // folder, contents
    std::set<std::string> seen;
    for (size_t i = 0; i < texts.size(); ++i) {
        const std::string folder = texts[i].first;
        std::istringstream lines(texts[i].second);
        for (std::string line; std::getline(lines, line);) {
            size_t at = line.find_first_not_of(" \t");
            if (at == std::string::npos || line[at] != '#') continue;
            at = line.find_first_not_of(" \t", at + 1);
            if (at == std::string::npos || line.compare(at, 7, "include") != 0) continue;
            const size_t open = line.find_first_of("\"<", at + 7);
            const size_t close = open == std::string::npos ? open : line.find_first_of("\">", open + 1);
            if (close == std::string::npos) continue;
            const std::string name = line.substr(open + 1, close - open - 1);
            // Beside the including file, then the -I folder, then as written (an absolute path)
            for (const std::string& path : {folder + "/" + name, sourceDir + "/" + name, name}) {
                std::string text;
                if (!fileExists(path) || !readTextFile(path, text)) continue;
                if (seen.insert(path).second) {
                    add(path);
                    add(text);
                    texts.emplace_back(std::filesystem::path(path).parent_path().string(), std::move(text));
                }
                break;
            }
        }
    }
    char name[17];
    std::snprintf(name, sizeof(name), "%016llx", static_cast<unsigned long long>(hash.value));
    return name;
}

// false = no entry, or one that isn't whole
bool readCache(const std::string& path, ShaderReloader::SurfaceBytes& out, ShaderCounts* counts) {
    std::string bytes;
    u32 magic = 0;
    size_t at = 4;
    if (!fileExists(path) || !readTextFile(path, bytes) || bytes.size() < 4) return false;
    std::memcpy(&magic, bytes.data(), 4);
    if (magic != kCacheMagic) return false;
    ShaderReloader::SurfaceBytes code;
    code.maxOffset = out.maxOffset; // from the file's own //@vertex line
    for (std::string& into : code.ps)
        if (!getBlob(bytes, at, into) || into.empty()) return false;
    for (std::string& into : code.vs)
        if (!getBlob(bytes, at, into) || into.empty() != (code.maxOffset <= 0.0f)) return false;
    std::string block;
    if (!getBlob(bytes, at, block) || block.size() != sizeof(ShaderCounts) * ShaderReloader::kSurfaceVariants || at != bytes.size())
        return false;
    std::memcpy(counts, block.data(), block.size());
    out = std::move(code);
    return true;
}

void writeCache(const std::string& folder, const std::string& path, const ShaderReloader::SurfaceBytes& code, const ShaderCounts* counts) {
    std::string bytes(reinterpret_cast<const char*>(&kCacheMagic), 4);
    for (const std::string& blob : code.ps) putBlob(bytes, blob);
    for (const std::string& blob : code.vs) putBlob(bytes, blob);
    putBlob(bytes, std::string(reinterpret_cast<const char*>(counts), sizeof(ShaderCounts) * ShaderReloader::kSurfaceVariants));
    if (!createDirectories(folder) || !writeTextFile(path, bytes)) {
        MEALKIT_WARN("Surface shader: cannot write the cache %s", path.c_str());
        return;
    }
    std::error_code ec;
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> entries;
    for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
        entries.emplace_back(it->last_write_time(ec), it->path());
    if (entries.size() <= kCacheEntries) return;
    std::sort(entries.begin(), entries.end());
    for (size_t i = 0; i < entries.size() - kCacheEntries; ++i) std::filesystem::remove(entries[i].second, ec);
}

// Compiles source to `into` through the file binary, waiting for it. what and file: for the log
bool runDxc(const std::string& dxc, const std::string& sourceDir, const std::string& options, const std::string& source, const std::string& binary, const char* what,
            const std::string& file, std::string& into, std::string* log) {
    const std::string line = "\"" + dxc + "\" -nologo " + options + " -I \"" + sourceDir + "\" -Fo \"" + binary + "\" \"" + source + "\"";
    ChildProcess process;
    std::string output;
    if (!process.start(line, sourceDir)) {
        MEALKIT_WARN("%s: cannot run %s", what, dxc.c_str());
        return false;
    }
    while (process.poll(output)) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    if (process.exitCode() != 0) {
        if (log) *log = output;
        MEALKIT_ERROR("%s %s failed to compile\n%s", what, file.c_str(), output.c_str());
        return false;
    }
    return readTextFile(binary, into);
}

// ParticleLook.hlsl PSLook with the file's surfParticle() (mkrender_particle_shader in MkRender's CMakeLists.txt)
bool compileParticleFile(const std::string& dxc, const std::string& sourceDir, const std::string& outDir, const std::string& file, const std::string& flags,
                         std::string& ps, std::string* log = nullptr) {
    const std::string wrapper = outDir + "/particle.wrapper.hlsl";
    if (!writeTextFile(wrapper, "#include \"ParticleSurface.hlsli\"\n#include \"" + file + "\"\n#define MK_PARTICLE_FILE 1\n#include \"ParticleLook.hlsl\"\n")) return false;
    const bool spirv = flags.find("-spirv") != std::string::npos;
    return runDxc(dxc, sourceDir, "-T ps_6_6 -E PSLook " + flags + (spirv ? " -fspv-entrypoint-name=PSMain" : ""), wrapper, outDir + "/particle.bin", "Particle shader", file, ps, log);
}

// Release options of MkRender's CMakeLists.txt, DXIL and SPIR-V: a cook makes both whatever this build's backend is
constexpr const char* kCookFlags[2] = {"-O3 -Qstrip_debug -Qstrip_reflect",
                                       "-O3 -spirv -fspv-target-env=vulkan1.1 -fspv-extension=SPV_EXT_descriptor_indexing "
                                       "-fspv-extension=SPV_EXT_demote_to_helper_invocation"};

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
    const std::string includes = "#include \"SurfaceTexture.hlsli\"\n" + surfaceParamsHlsl(params) + "#include \"Surface.hlsli\"\n#include \"" +
                                 file + "\"\n#define MK_SURFACE 1\n" + vertex + "#include \"Forward.hlsl\"\n";
    // Only the callers that want counts (compileSurface) use the cache: the export cook compiles other options once
    const std::string cacheDir = outDir + "/surface-cache";
    std::string cached;
    if (counts) {
        cached = cacheDir + "/" + cacheKey(dxc, flags, sourceDir, includes) + ".bin";
        if (readCache(cached, out, counts)) return true;
    }
    if (!writeTextFile(wrapper, includes)) return false;
    // SPIR-V renames every entry point to VSMain/PSMain, which the Vulkan backend builds pipelines with
    const bool spirv = flags.find("-spirv") != std::string::npos;
    const auto compile = [&](const char* profile, const char* entry, const char* renamed, const std::string& define,
                             const std::string& list, std::string& into) {
        const std::string options = std::string("-T ") + profile + " -E " + entry + " " + flags + (spirv ? std::string(" -fspv-entrypoint-name=") + renamed : std::string()) +
                                    define + (list.empty() ? std::string() : " -Fc \"" + list + "\"");
        return runDxc(dxc, sourceDir, options, wrapper, binary, "Surface shader", file, into, log);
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
    // Not stored if a file changed while DXC ran
    if (counts && cached == cacheDir + "/" + cacheKey(dxc, flags, sourceDir, includes) + ".bin") writeCache(cacheDir, cached, out, counts);
    return true;
}
} // namespace

bool cookSurfaceShader(const std::string& file, std::string& out, std::string& error) {
    ShaderTools tools;
    if (!findShaderTools(tools)) {
        error = "surface shaders need the shader compiler, which the first build of a game downloads";
        return false;
    }
    const auto& [dxc, sourceDir, outDir] = tools;
    ShaderReloader::SurfaceBytes code[2];
    for (u32 f = 0; f < 2; ++f)
        if (!compileVariants(dxc, sourceDir, outDir, file, kCookFlags[f], code[f])) {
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

bool cookParticleShader(const std::string& file, std::string& out, std::string& error) {
    ShaderTools tools;
    if (!findShaderTools(tools)) {
        error = "particle shaders need the shader compiler, which the first build of a game downloads";
        return false;
    }
    const auto& [dxc, sourceDir, outDir] = tools;
    std::string code[2];
    for (u32 f = 0; f < 2; ++f)
        if (!compileParticleFile(dxc, sourceDir, outDir, file, kCookFlags[f], code[f])) {
            error = "does not compile (see the log)";
            return false;
        }
    out = writeCookedParticle(code);
    return true;
}

struct ShaderReloader::Impl {
    struct Program {
        std::string file;
        std::string path;       // in sourceDir (built once: update() runs while the game does)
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
    struct ParticleFile {
        std::string file;
        ParticleApply apply;
        unsigned long long time = 0;
    };
    std::vector<ParticleFile> particles;
    unsigned long long particleIncludeTime = 0;
    std::vector<SurfaceFile> surfaces;
    std::map<std::string, std::array<ShaderCounts, kSurfaceVariants>> counts; // by file
    unsigned long long surfaceIncludeTime = 0;
    std::vector<Program> programs;
    std::string sourceDir, outDir, dxc;
    std::string bindlessPath, surfacePath, particlePath; // the shared includes, in sourceDir
    bool enabled = false;
    unsigned long long includeTime = 0;
    f64 nextCheck = 0.0;

    std::deque<size_t> queue; // programs to recompile
    ChildProcess process;
    std::string output;
    size_t job = 0;
    u32 stage = 0; // 0 = VS, 1 = PS
    bool busy = false;

    void find() {
        ShaderTools tools;
        enabled = findShaderTools(tools);
        dxc = tools.dxc;
        sourceDir = tools.sourceDir;
        outDir = tools.outDir;
        bindlessPath = source("Bindless.hlsli");
        surfacePath = source("Surface.hlsli");
        particlePath = source("ParticleLook.hlsl");
        if (enabled) includeTime = fileWriteTime(bindlessPath);
    }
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

ShaderReloader::ShaderReloader() : m(std::make_unique<Impl>()) { m->find(); }

ShaderReloader::~ShaderReloader() = default;

bool ShaderReloader::enabled() const { return m->enabled; }
bool ShaderReloader::waiting() const { return !m->enabled; }

void ShaderReloader::add(const char* file, Apply apply, const char* vsEntry, const char* psEntry, const char* defines) {
    if (!m->enabled) return;
    Impl::Program p;
    p.file = file;
    p.entries[0] = vsEntry;
    p.entries[1] = psEntry;
    p.defines = defines;
    p.apply = std::move(apply);
    p.path = m->source(file);
    p.time = fileWriteTime(p.path);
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
    m->surfaceIncludeTime = fileWriteTime(m->surfacePath);
    m->surfaces.push_back({file, std::move(apply), std::move(failed), fileWriteTime(file)});
}

bool ShaderReloader::compileParticle(const std::string& file, std::string& ps, std::string* log) {
    return m->enabled && compileParticleFile(m->dxc, m->sourceDir, m->outDir, file, MEALKIT_SHADER_HOT_FLAGS, ps, log);
}

void ShaderReloader::watchParticle(const std::string& file, ParticleApply apply) {
    if (!m->enabled) return;
    m->particleIncludeTime = fileWriteTime(m->particlePath);
    m->particles.push_back({file, std::move(apply), fileWriteTime(file)});
}

void ShaderReloader::update() {
    if (!m->enabled) { // the first game code build may bring the compiler while the editor runs
        const f64 now = nowSeconds();
        if (now < m->nextCheck) return;
        m->nextCheck = now + kFindSeconds;
        m->find();
        return;
    }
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
    const unsigned long long include = fileWriteTime(m->bindlessPath);
    const bool all = include != m->includeTime; // all when the common header changes
    m->includeTime = include;
    const unsigned long long surfaceInclude = fileWriteTime(m->surfacePath);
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
    if (!m->particles.empty()) {
        const unsigned long long look = fileWriteTime(m->particlePath);
        const bool allParticles = all || look != m->particleIncludeTime;
        m->particleIncludeTime = look;
        for (Impl::ParticleFile& p : m->particles) {
            const unsigned long long t = fileWriteTime(p.file);
            if (t == p.time && !allParticles) continue;
            p.time = t;
            std::string ps;
            if (compileParticle(p.file, ps) && p.apply(ps)) MEALKIT_INFO("Shader reloaded: %s", p.file.c_str());
        }
    }
    unsigned long long t = 0;
    for (size_t i = 0; i < m->programs.size(); ++i) {
        // The variants of one file are added one after the other: one look for all of them
        if (i == 0 || m->programs[i].path != m->programs[i - 1].path) t = fileWriteTime(m->programs[i].path);
        if (t != m->programs[i].time || all) m->enqueue(i);
        m->programs[i].time = t;
    }
}

#else // shipping builds: do nothing

struct ShaderReloader::Impl {};
ShaderReloader::ShaderReloader() = default;
ShaderReloader::~ShaderReloader() = default;
bool ShaderReloader::enabled() const { return false; }
bool ShaderReloader::waiting() const { return false; }
void ShaderReloader::add(const char*, Apply, const char*, const char*, const char*) {}
bool ShaderReloader::compileSurface(const std::string&, SurfaceBytes&, std::string*) { return false; }
void ShaderReloader::watchSurface(const std::string&, SurfaceApply, SurfaceFailed) {}
bool ShaderReloader::compileParticle(const std::string&, std::string&, std::string*) { return false; }
void ShaderReloader::watchParticle(const std::string&, ParticleApply) {}
bool cookParticleShader(const std::string&, std::string&, std::string& error) {
    error = "this build can't compile shaders";
    return false;
}
bool ShaderReloader::surfaceCounts(const std::string&, ShaderCounts (&)[kSurfaceVariants]) const { return false; }
bool cookSurfaceShader(const std::string&, std::string&, std::string& error) {
    error = "this build can't compile shaders";
    return false;
}
void ShaderReloader::update() {}

#endif

} // namespace mealkit::render
