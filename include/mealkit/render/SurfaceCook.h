#pragma once

#include <string>

// Project surface shaders in exported games: the cook step compiles assets/shaders/<name>.surface.hlsl into "<source>.mksurf"
// (DXIL and SPIR-V, so a cross or other-backend export works), which Renderer::surfaceShader reads where it can't compile.
namespace mealkit::render {

inline constexpr const char* kCookedSurfaceSuffix = ".mksurf";

// Needs DXC and MkRender's shaders (dev builds). false = error says why; DXC's file:line output is in the log
bool cookSurfaceShader(const std::string& file, std::string& out, std::string& error);

} // namespace mealkit::render
