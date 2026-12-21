#pragma once

#include "mealkit/asset/MeshData.h"

#include <functional>
#include <string>
#include <vector>

// Parameters a surface shader declares in comment lines (docs/DECISIONS.md 2026-12-21), read in HLSL as input.params.<name>:
//     //@param <float|float2|float3|float4|color> <name> <default ...> [range(min, max)]
//     //@param <texture|data|normal> <name> [path under assets]     (color picture, linear values, normal map)
// tools/blender-addon reads the same lines: keep the two parsers alike.
namespace mealkit::render {

struct SurfaceParam {
    std::string name;
    u32 count = 1;   // floats
    u32 offset = 0;  // first float in the material's block; never crosses a float4
    bool color = false;
    bool ranged = false;
    f32 min = 0.0f, max = 1.0f;
    f32 value[4] = {}; // default
    bool texture = false;
    asset::TextureUsage usage = asset::TextureUsage::Color;
    std::string path; // default texture ("" = none)
};

// The texture's place in the pack: "<path>.<kind>.mktex" (the same PNG read two ways is two entries)
std::string cookedTexturePath(const std::string& path, asset::TextureUsage usage);
// The bindless index of a texture, ~0u when it can't be had
using SurfaceTextureLoader = std::function<u32(const std::string& path, asset::TextureUsage usage)>;

// false on a bad line, with error = "<file>(<line>): error: ..." like DXC's
bool parseSurfaceParams(const std::string& source, const std::string& file, std::vector<SurfaceParam>& out, std::string& error);
// The file's "//@vertex <max meters>" line, which says it has surfOffset (MkRender shaders/Surface.hlsli): maxOffset = 0
// without one. false on a bad line, with error as above
bool parseSurfaceVertex(const std::string& source, const std::string& file, f32& maxOffset, std::string& error);
// struct SurfaceParams and mkSurfaceParams for MkRender's Surface.hlsli ("" without parameters)
std::string surfaceParamsHlsl(const std::vector<SurfaceParam>& params);
// The preamble a code editor puts before every HLSL file of the project: what the engine puts before a surface shader.
// params = every shader's (one struct with all the names, the first declaration of a name wins)
std::string surfaceEditorPreamble(const std::vector<SurfaceParam>& params);
// Where the public surface includes are ("" in a shipping build)
std::string surfaceIncludeDirectory();
// The material block: defaults, then the authored values that name a parameter with the same count
void packSurfaceParams(const std::vector<SurfaceParam>& params, const std::vector<asset::SurfaceValue>& values, f32 (&out)[16],
                       const SurfaceTextureLoader& texture = {});

// One compile error of a surface shader, for the editor's [Problems] list
struct SurfaceProblem {
    std::string file;
    int line = 1;
    std::string message;
};

// The errors in a compiler's output ("path:line:col: error: ...", or "path(line): error: ..." from the parameter lines) that are
// in the surface file. An error elsewhere (surf missing, a wrong return type) is reported at the file's first line, so there is
// always at least one
std::vector<SurfaceProblem> surfaceProblemsFrom(const std::string& file, const std::string& output);

// Budgets (docs/DECISIONS.md 2026-12-21): instructions and texture samples in DXC's listing (SPIR-V or DXIL), an estimate
struct ShaderCounts {
    u32 instructions = 0;
    u32 samples = 0;
};
ShaderCounts countShader(const std::string& listing);

// A project surface shader as the editor lists it. The counts are the net change from the plain material (the most expensive
// lighting model): 0 when surf() replaces more of the material's work than it adds. A loop's body counts once
struct SurfaceStats {
    std::string file;
    bool broken = false; // doesn't compile now: the counts are the last good ones, or 0
    ShaderCounts added;
    u32 pipelines = 0;
    u32 materials = 0; // materials loaded with it
};

} // namespace mealkit::render
