#include "mealkit/render/SurfaceParams.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>

namespace mealkit::render {

namespace {
constexpr u32 kFloats = 16; // = mkrender::kSurfaceParamFloats
constexpr const char* kMarker = "//@param";

bool identifier(const std::string& s) {
    return !s.empty() && !std::isdigit(static_cast<unsigned char>(s[0])) &&
           std::all_of(s.begin(), s.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
}

bool number(const std::string& s, f32& out) {
    char* end = nullptr;
    out = std::strtof(s.c_str(), &end);
    return !s.empty() && *end == '\0';
}

// One declaration after the marker; returns what is wrong with it, or ""
std::string parseLine(std::string text, SurfaceParam& p) {
    for (char& c : text)
        if (c == ',' || c == '(' || c == ')') c = ' ';
    std::istringstream in(text);
    std::string type, word;
    if (!(in >> type >> p.name)) return "expected: //@param <type> <name> <default>";
    if (type == "float") p.count = 1;
    else if (type == "float2") p.count = 2;
    else if (type == "float3" || type == "color") p.count = 3;
    else if (type == "float4") p.count = 4;
    else if (type == "texture" || type == "data" || type == "normal") {
        p.texture = true;
        p.usage = type == "texture" ? asset::TextureUsage::Color : type == "data" ? asset::TextureUsage::Linear : asset::TextureUsage::Normal;
    } else
        return "unknown type '" + type + "' (float, float2, float3, float4, color, texture, data, normal)";
    p.color = type == "color";
    if (!identifier(p.name)) return "'" + p.name + "' is not a name";
    if (p.texture) {
        if (in >> p.path && !asset::isAssetRelativePath(p.path)) return "'" + p.path + "' is not a path under assets";
        return (in >> word) ? "only one path can follow a texture's name" : "";
    }
    for (u32 i = 0; i < p.count; ++i)
        if (!(in >> word) || !number(word, p.value[i])) return "'" + p.name + "' needs " + std::to_string(p.count) + " default value(s)";
    if (in >> word) {
        std::string lo, hi;
        if (word != "range" || !(in >> lo >> hi) || !number(lo, p.min) || !number(hi, p.max) || p.min > p.max || (in >> word))
            return "after the default only range(min, max) can follow";
        p.ranged = true;
    }
    return "";
}
} // namespace

bool parseSurfaceParams(const std::string& source, const std::string& file, std::vector<SurfaceParam>& out, std::string& error) {
    out.clear();
    std::istringstream lines(source);
    std::string line;
    u32 offset = 0;
    for (u32 n = 1; std::getline(lines, line); ++n) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t at = line.find_first_not_of(" \t");
        if (at == std::string::npos || line.compare(at, 8, kMarker) != 0) continue;
        SurfaceParam p;
        std::string problem = parseLine(line.substr(at + 8), p);
        for (const SurfaceParam& other : out)
            if (problem.empty() && other.name == p.name) problem = "'" + p.name + "' is declared twice";
        if (offset % 4 + p.count > 4) offset += 4 - offset % 4;
        if (problem.empty() && offset + p.count > kFloats) problem = "too many parameters (16 floats at most)";
        if (!problem.empty()) {
            error = file + "(" + std::to_string(n) + "): error: " + problem;
            return false;
        }
        p.offset = offset;
        offset += p.count;
        out.push_back(std::move(p));
    }
    return true;
}

bool parseSurfaceVertex(const std::string& source, const std::string& file, f32& maxOffset, std::string& error) {
    maxOffset = 0.0f;
    std::istringstream lines(source);
    std::string line;
    bool seen = false;
    for (u32 n = 1; std::getline(lines, line); ++n) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t at = line.find_first_not_of(" \t");
        if (at == std::string::npos || line.compare(at, 9, "//@vertex") != 0) continue;
        std::istringstream in(line.substr(at + 9));
        std::string word, extra;
        if (seen || !(in >> word) || !number(word, maxOffset) || !(maxOffset > 0.0f && maxOffset <= 100.0f) || (in >> extra)) {
            error = file + "(" + std::to_string(n) + "): error: " +
                    (seen ? "//@vertex is written twice" : "expected: //@vertex <max meters> (above 0, 100 at most)");
            maxOffset = 0.0f;
            return false;
        }
        seen = true;
    }
    return true;
}

std::string cookedTexturePath(const std::string& path, asset::TextureUsage usage) {
    const char* kind = usage == asset::TextureUsage::Color ? "color" : usage == asset::TextureUsage::Normal ? "normal" : "data";
    return path + "." + kind + ".mktex";
}

std::string surfaceEditorPreamble(const std::vector<SurfaceParam>& params) {
    std::vector<SurfaceParam> all;
    for (const SurfaceParam& p : params)
        if (std::none_of(all.begin(), all.end(), [&p](const SurfaceParam& a) { return a.name == p.name; })) all.push_back(p);
    return "// Written by the MealKit editor for code completion and checking; the game doesn't compile it\n"
           "#ifndef MK_SURFACE_EDITOR\n#define MK_SURFACE_EDITOR\n#include \"SurfaceTexture.hlsli\"\n" +
           surfaceParamsHlsl(all) + "#include \"Surface.hlsli\"\n"
           // The extension compiles a surface file as a DXC library, and SPIR-V refuses one without an entry point
           "[shader(\"compute\")] [numthreads(1, 1, 1)] void mkEditorEntry() {}\n#endif\n";
}

std::string surfaceParamsHlsl(const std::vector<SurfaceParam>& params) {
    if (params.empty()) return "";
    std::string fields, loads;
    for (const SurfaceParam& p : params) {
        const std::string slot = "v[" + std::to_string(p.offset / 4) + "]." + std::string("xyzw").substr(p.offset % 4, p.count);
        if (p.texture) {
            // Unset: white, or a flat normal
            const char* fallback = p.usage == asset::TextureUsage::Normal ? "float4(0.5, 0.5, 1.0, 1.0)" : "float4(1.0, 1.0, 1.0, 1.0)";
            fields += "    SurfaceTexture " + p.name + ";\n";
            loads += "    p." + p.name + " = mkSurfaceTexture(" + slot + ", " + fallback + ");\n";
            continue;
        }
        fields += "    float" + (p.count > 1 ? std::to_string(p.count) : std::string()) + " " + p.name + ";\n";
        loads += "    p." + p.name + " = " + slot + ";\n";
    }
    return "#define MK_SURFACE_PARAMS 1\nstruct SurfaceParams\n{\n" + fields + "};\nSurfaceParams mkSurfaceParams(float4 v[4])\n{\n    SurfaceParams p;\n" +
           loads + "    return p;\n}\n";
}

void packSurfaceParams(const std::vector<SurfaceParam>& params, const std::vector<asset::SurfaceValue>& values, f32 (&out)[16],
                       const SurfaceTextureLoader& texture) {
    std::fill(std::begin(out), std::end(out), 0.0f);
    for (const SurfaceParam& p : params) {
        if (p.texture) {
            const std::string* path = &p.path;
            for (const asset::SurfaceValue& v : values)
                if (v.name == p.name && !v.path.empty()) path = &v.path;
            const u32 index = texture && !path->empty() ? texture(*path, p.usage) : ~0u;
            if (index != ~0u) out[p.offset] = static_cast<f32>(index + 1); // exact in a float far past any texture count
            continue;
        }
        const f32* from = p.value;
        for (const asset::SurfaceValue& v : values)
            if (v.name == p.name && v.count == p.count) from = v.value;
        std::copy(from, from + p.count, out + p.offset);
    }
}

std::vector<SurfaceProblem> surfaceProblemsFrom(const std::string& file, const std::string& output) {
    // DXC may write either slash
    const auto slashes = [](std::string s) {
        std::replace(s.begin(), s.end(), '\\', '/');
        return s;
    };
    const std::string path = slashes(file);
    std::vector<SurfaceProblem> out;
    std::string elsewhere;
    std::istringstream lines(output);
    for (std::string line; std::getline(lines, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t error = line.find("error: ");
        if (error == std::string::npos) continue;
        const std::string message = line.substr(error + 7);
        const size_t at = slashes(line).find(path);
        const size_t number = at == std::string::npos ? std::string::npos : at + path.size();
        if (number < error && (line[number] == ':' || line[number] == '('))
            out.push_back({file, std::max(std::atoi(line.c_str() + number + 1), 1), message});
        else if (elsewhere.empty()) elsewhere = message;
    }
    if (out.empty()) out.push_back({file, 1, elsewhere.empty() ? std::string("does not compile (see the log)") : elsewhere});
    return out;
}

ShaderCounts countShader(const std::string& listing) {
    ShaderCounts out;
    std::istringstream lines(listing);
    bool inside = false;
    for (std::string line; std::getline(lines, line);) {
        if (!inside) { // SPIR-V "%x = OpFunction", DXIL "define void @PSMain() {"
            inside = line.find(" OpFunction ") != std::string::npos || line.compare(0, 7, "define ") == 0;
            continue;
        }
        if (line.find("OpFunctionEnd") != std::string::npos || line.compare(0, 1, "}") == 0) {
            inside = false;
            continue;
        }
        const size_t at = line.find_first_not_of(" \t");
        // Comments, DXIL block labels and SPIR-V labels aren't instructions
        if (at == std::string::npos || line[at] == ';' || line.find("OpLabel") != std::string::npos) continue;
        if (line.find("Op") == std::string::npos && at == 0) continue;
        ++out.instructions;
        for (const char* sample : {"OpImageSample", "OpImageGather", "@dx.op.sample", "@dx.op.textureGather"})
            if (line.find(sample) != std::string::npos) ++out.samples;
    }
    return out;
}

} // namespace mealkit::render
