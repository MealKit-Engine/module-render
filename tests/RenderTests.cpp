// Unit tests of the render module, built into the engine's mealkit_tests (engine repo builds only; docs/ENGINE_MODULES.md "Tests").
//   mealkit_tests --only render
#include <limits>
#include <atomic>

#include "mealkit/core/SystemRegistry.h"
#include "mealkit/core/Composition.h"
#include "mealkit/core/DetMath.h"
#include "mealkit/core/Hash.h"
#include "mealkit/core/Log.h"
#include "mealkit/core/Memory.h"
#include "mealkit/core/Random.h"
#include "mealkit/asset/AnimStates.h"
#include "mealkit/render/SceneDecals.h"
#include "mealkit/render/SceneDraw.h"
#include "mealkit/render/SurfaceParams.h"
#if MEALKIT_TEST_FRONT // front end (bug reports, audio): not in the Linux/macOS headless build
#include "mealkit/platform/ProcessPool.h"
#include <chrono>
#include <thread>
#endif
#include "mealkit/core/Zip.h"
#include "mealkit/jobs/Jobs.h"
#include "mealkit/core/Clock.h"
#include "mealkit/platform/Socket.h"
#include "mealkit/core/Reflect.h"
#include "mealkit/core/TextFormat.h"
#include "mealkit/platform/Image.h"
#include "mealkit/platform/Input.h"
#include "mealkit/platform/Pack.h"
#include "mealkit/platform/Paths.h"
#include "mealkit/scene/Scene.h"
#include "mealkit/scene/SceneParts.h"
#include "mealkit/render/Environment.h"
#include "mealkit/render/TextureCache.h"
#include "mealkit/render/SceneLights.h"
#include "mealkit/render/Sprites.h"
#include "mealkit/render/ModelDraw.h" // asset::ModelCache + its drawing
#include "mealkit/render/Culling.h"
#include "mealkit/asset/Scatter.h"

#include "TestRegistry.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using namespace mealkit;

namespace {

#if MEALKIT_TEST_UI

// Sprites: a built-in view-only kind with fields, drawn in the game; sheet cells map to image rects counted from the top left
TEST_CASE(render, scene_sprites) {
    const reflect::TypeInfo* type = scene::findType(scene::kTypeSprite, nullptr);
    TEST_CHECK(type && type->field("image") && type->field("pixelsPerUnit") && (type->flags & reflect::kObjectCosmetic));
    scene::Scene s;
    scene::Entity& e = s.add(scene::kTypeSprite, "Hero");
    TEST_CHECK(scene::visibleInGame(e, nullptr));
    e.fields = {{"image", "sprites/hero.png"}, {"columns", "4"}, {"rows", "2"}, {"cell", "5"}, {"flipX", "true"}};
    const scene::SpriteFields f = scene::readObject<scene::SpriteFields>(e);
    TEST_CHECK(f.image == "sprites/hero.png" && f.columns == 4 && f.cell == 5 && f.flipX && !f.pixelArt && f.pivotX == 0.5f);
    render::Sprite cell;
    render::spriteCell(cell, 4, 2, 5); // second row, second column
    TEST_CHECK(cell.u0 == 0.25f && cell.u1 == 0.5f && cell.v0 == 0.5f && cell.v1 == 1.0f);
    render::spriteCell(cell, 4, 2, 99); // past the end: the last cell
    TEST_CHECK(cell.u0 == 0.75f && cell.v0 == 0.5f);
    scene::Scene empty; // cosmetic kinds stay out of the content hash
    TEST_CHECK(s.contentHash() == empty.contentHash());
}
#endif

#if MEALKIT_TEST_UI

// Compressed sprite images: which paths, the padding to whole blocks and the picture's part of the texture, the cache
TEST_CASE(render, compressed_sprites) {
    render::setCompressedSprites("assets/textures/units/ textures/one.png");
    TEST_CHECK(render::isCompressedSprite("textures/units/a/b.png") && render::isCompressedSprite("textures/one.png"));
    TEST_CHECK(!render::isCompressedSprite("textures/units_small/a.png") && !render::isCompressedSprite("textures/one.png.png"));
    render::setCompressedSprites("");
    TEST_CHECK(!render::isCompressedSprite("textures/units/a/b.png"));

    render::Sprite s;
    render::spriteCell(s, 2, 1, 1);
    render::SpriteTextures::Texture texture;
    texture.index = 7;
    texture.u = 0.5f, texture.v = 0.75f;
    render::setTexture(s, texture);
    TEST_CHECK(s.texture == 7 && s.u0 == 0.25f && s.u1 == 0.5f && s.v0 == 0.0f && s.v1 == 0.75f);

#if MEALKIT_TEST_FRONT && MEALKIT_ASSET_IMPORT // only builds that load source assets compress sprites
    std::string made, error;
    TEST_CHECK(!render::compressedSpriteBytes("not a picture", made, error) && error.empty()); // stays as it is
    if (!mkrender::hasTextureCompression()) return;
    Image image; // 301 x 258: neither side is whole blocks
    image.width = 301, image.height = 258;
    image.rgba.resize(static_cast<size_t>(image.width) * image.height * 4);
    for (size_t i = 0; i < image.rgba.size(); i += 4) {
        const u32 x = static_cast<u32>(i / 4) % image.width;
        image.rgba[i] = static_cast<u8>(x * 255 / image.width);
        image.rgba[i + 1] = 40, image.rgba[i + 2] = 200, image.rgba[i + 3] = x < 150 ? 255 : 128;
    }
    const std::string file = executableDirectory() + "/test_sprite.png";
    std::string png;
    TEST_CHECK(savePng(file, image) && readTextFile(file, png));
    TEST_CHECK(render::compressedSpriteBytes(png, made, error) && render::isCompressedSpriteFile(made) && !render::isCompressedSpriteFile(png));
    u32 head[6] = {};
    std::memcpy(head, made.data(), sizeof(head));
    TEST_CHECK(head[2] == 301 && head[3] == 258 && head[4] == 301 && head[5] == 258);
    mkrender::CompressedTexture t;
    TEST_CHECK(mkrender::readTextureFile(made.substr(sizeof(head)), t) && t.width == 304 && t.height == 260 && t.format == rhi::Format::Bc7Srgb && t.mipLevels == 9);
    u32 w = 0, h = 0; // back to pixels, for the UI: straight alpha again, close to what went in
    std::vector<u8> pixels;
    TEST_CHECK(!render::compressedSpritePixels(png, w, h, pixels) && render::compressedSpritePixels(made, w, h, pixels) && w == 301 && h == 258);
    int off = 0;
    for (size_t i = 0; i < pixels.size(); ++i) off = std::max(off, std::abs(static_cast<int>(pixels[i]) - static_cast<int>(image.rgba[i])));
    TEST_CHECK(off <= 8);
    u32 pw = 0, ph = 0; // without decoding, from either file
    TEST_CHECK(render::pictureSize(png, pw, ph) && pw == 301 && ph == 258);
    TEST_CHECK(render::pictureSize(made, pw = 0, ph = 0) && pw == 301 && ph == 258 && !render::pictureSize("not a picture", pw, ph));
    std::string again; // from the cache, the same bytes
    TEST_CHECK(render::compressedSpriteBytes(png, again, error) && again == made);
    const auto cacheFile = [&] { return render::textureCacheFolder() + "/" + mkrender::textureCacheName(png.data(), png.size(), static_cast<mkrender::TextureUsage>(101)); };
    std::remove(cacheFile().c_str());
    if (render::setMobileTextures(true)) { // the same picture for a phone
        TEST_CHECK(render::compressedSpriteBytes(png, again, error) && again != made && again.size() == made.size());
        TEST_CHECK(mkrender::readTextureFile(again.substr(sizeof(head)), t) && t.format == rhi::Format::Astc4x4Srgb);
        TEST_CHECK(render::compressedSpritePixels(again, w, h, pixels) && w == 301 && h == 258);
        off = 0;
        for (size_t i = 0; i < pixels.size(); ++i) off = std::max(off, std::abs(static_cast<int>(pixels[i]) - static_cast<int>(image.rgba[i])));
        TEST_CHECK(off <= 10);
        std::remove(cacheFile().c_str());
        render::setMobileTextures(false);
    }
    std::remove(file.c_str());
#endif
}

TEST_CASE(render, sprite_clips) {
    const reflect::TypeInfo* type = scene::findType(scene::kTypeSprite, nullptr);
    TEST_CHECK(type && type->field("clip"));
    TEST_CHECK(type->field("parallax") && type->field("lit")); // 2D lights and parallax (view fields, defaults 1 and false)
    { // pixel snapping (render::snapPixelView): whole-number zoom, center on the screen-pixel grid, off with pixelsPerUnit 0
        const render::PixelView off = render::snapPixelView({1.3f, 2.7f}, 7.0f, 720.0f, 0.0f);
        TEST_CHECK(off.zoom == 0 && off.halfHeight == 7.0f && off.center.x == 1.3f && off.center.y == 2.7f);
        // 720 px high, 16 px per meter, 7 m half height asks 3.2 screen pixels per art pixel: zoom 3, half height 720 / (2 * 16 * 3) = 7.5
        const render::PixelView v = render::snapPixelView({1.3f, 2.7f}, 7.0f, 720.0f, 16.0f);
        TEST_CHECK(v.zoom == 3 && std::fabs(v.halfHeight - 7.5f) < 1e-5f);
        const f32 step = 1.0f / 48.0f; // one screen pixel in meters
        TEST_CHECK(std::fabs(v.center.x / step - std::round(v.center.x / step)) < 1e-3f && std::fabs(v.center.x - 1.3f) <= step * 0.5f + 1e-5f);
        TEST_CHECK(std::fabs(v.center.y / step - std::round(v.center.y / step)) < 1e-3f && std::fabs(v.center.y - 2.7f) <= step * 0.5f + 1e-5f);
        TEST_CHECK(render::snapPixelView({0, 0}, 100.0f, 720.0f, 16.0f).zoom == 1); // never below 1 (a tall view keeps whole pixels)
    }
    render::SpriteClip c;
    c.firstCell = 4;
    c.frames = 3;
    c.fps = 10.0f;
    TEST_CHECK(render::SpriteClips::frameAt(c, 0.0) == 0 && render::SpriteClips::frameAt(c, 0.05) == 0);
    TEST_CHECK(render::SpriteClips::frameAt(c, 0.1) == 1 && render::SpriteClips::frameAt(c, 0.25) == 2);
    TEST_CHECK(render::SpriteClips::frameAt(c, 0.3) == 0 && render::SpriteClips::frameAt(c, 1.15) == 2); // looped
    TEST_CHECK(render::SpriteClips::frameAt(c, -1.0) == 0);
    TEST_CHECK(render::SpriteClips::cellAt(c, 0.15) == 5);
    c.loop = false;
    TEST_CHECK(render::SpriteClips::frameAt(c, 0.3) == 2 && render::SpriteClips::frameAt(c, 100.0) == 2);
    c.fps = 0.0f; // no rate: the first frame
    TEST_CHECK(render::SpriteClips::frameAt(c, 5.0) == 0);
    scene::Scene s;
    scene::Entity& e = s.add(scene::kTypeSprite, "Coin");
    e.fields = {{"clip", "coin.spin"}};
    TEST_CHECK(scene::readObject<scene::SpriteFields>(e).clip == "coin.spin");
    render::SpriteClips none; // no table: nothing found
    TEST_CHECK(none.count() == 0 && !none.find("coin.spin"));
}
#endif

#if MEALKIT_TEST_UI

// Tilemaps: cells text round trip, solid tile lists, merged collision boxes (runs, then equal rows), content hash covers the grid
// and `solid` but not the look fields, and the draw skips empty cells and cells outside the view
TEST_CASE(render, scene_tilemaps) {
    const reflect::TypeInfo* type = scene::findType(scene::kTypeTilemap, nullptr);
    TEST_CHECK(type && type->field("cells") && type->field("solid") && !(type->flags & reflect::kObjectCosmetic));
    const std::vector<i32> tiles = scene::parseTileCells("1 . 2 x 3 4", 3, 2);
    TEST_CHECK(tiles.size() == 6 && tiles[0] == 1 && tiles[1] == scene::kNoTile && tiles[2] == 2 && tiles[3] == scene::kNoTile && tiles[5] == 4);
    TEST_CHECK(scene::formatTileCells(tiles, 3, 2) == "1 . 2 . 3 4");
    TEST_CHECK(scene::parseTileCells("1", 2, 2).size() == 4 && scene::parseTileCells("", 0, 5).empty());
    TEST_CHECK(scene::tileIsSolid("3 5 8-11", 3) && scene::tileIsSolid("3 5 8-11", 10) && !scene::tileIsSolid("3 5 8-11", 7) && !scene::tileIsSolid("3", -1));
    scene::Scene s;
    scene::Entity& e = s.add(scene::kTypeTilemap, "Ground");
    e.position = {10.0f, 20.0f, 0.5f};
    e.scale = {1.0f, 1.0f, 2.0f};
    // 4 x 3 grid, solid tile 1:   1 1 . .     row 0 (top)
    //                             1 1 . 1     row 1
    //                             1 1 1 1     row 2 (bottom)
    e.fields = {{"width", "4"}, {"height", "3"}, {"cellSize", "2"}, {"solid", "1"}, {"cells", "1 1 . . 1 1 . 1 1 1 1 1"}, {"columns", "2"}, {"rows", "1"}};
    const std::vector<scene::TileBox> boxes = scene::tilemapBoxes(e);
    TEST_CHECK(boxes.size() == 3);
    if (boxes.size() == 3) { // the left two columns merge over rows 0 and 1; the single cell and the bottom row stay apart
        TEST_CHECK(boxes[0].size.x == 4.0f && boxes[0].size.y == 4.0f && boxes[0].size.z == 2.0f);
        TEST_CHECK(boxes[0].center.x == 12.0f && boxes[0].center.y == 24.0f && boxes[0].center.z == 0.5f);
        TEST_CHECK(boxes[1].size.x == 2.0f && boxes[1].size.y == 2.0f && boxes[1].center.x == 17.0f && boxes[1].center.y == 23.0f);
        TEST_CHECK(boxes[2].size.x == 8.0f && boxes[2].size.y == 2.0f && boxes[2].center.x == 14.0f && boxes[2].center.y == 21.0f);
    }
    const u64 base = s.contentHash();
    e.fields.emplace_back("layer", "3");
    e.fields.emplace_back("pixelArt", "false");
    e.fields.emplace_back("image", "tiles/ground.png");
    TEST_CHECK(s.contentHash() == base); // look fields are view only
    for (auto& [key, value] : e.fields)
        if (key == "solid") value = "0";
    TEST_CHECK(s.contentHash() != base && scene::tilemapBoxes(e).empty());
    scene::Scene empty;
    TEST_CHECK(empty.contentHash() != base);
}
#endif

#if MEALKIT_TEST_UI

// Point lights: a built-in kind but with fields; scene object → render::PointLight (world position, linear color × intensity, disabled lights excluded)
TEST_CASE(render, scene_point_lights) {
    const reflect::TypeInfo* type = scene::findType(scene::kTypePointLight, nullptr);
    TEST_CHECK(type && type->field("range") && (type->flags & reflect::kObjectCosmetic));
    scene::Scene s;
    scene::Entity& parent = s.add(scene::kTypeSolid, "Parent");
    parent.position = {10, 0, 0};
    const u32 parentId = parent.id; // if add grows the vector, earlier references become invalid
    scene::Entity& lamp = s.add(scene::kTypePointLight, "Lamp");
    lamp.parent = parentId;
    lamp.position = {0, 2, 0};
    lamp.fields = {{"color", "#FFFFFF"}, {"intensity", "2"}, {"range", "5"}};
    scene::Entity& off = s.add(scene::kTypePointLight, "Off");
    off.fields = {{"intensity", "0"}};
    std::vector<render::PointLight> lights;
    render::addSceneLights(s, lights);
    TEST_CHECK(lights.size() == 1);
    TEST_CHECK(lights[0].position.x == 10.0f && lights[0].position.y == 2.0f && lights[0].range == 5.0f);
    TEST_CHECK(lights[0].outerAngle == 0.0f); // no spotAngle: a point light
    for (scene::Entity& e : s.entities) // lamp may dangle after add() grew the vector
        if (e.name == "Lamp") e.fields = {{"color", "#FFFFFF"}, {"intensity", "2"}, {"range", "5"}, {"spotAngle", "30"}, {"spotSoftness", "0.5"}};
    lights.clear();
    render::addSceneLights(s, lights);
    TEST_CHECK(lights.size() == 1 && std::abs(lights[0].outerAngle - 0.5235988f) < 1e-4f && std::abs(lights[0].innerAngle - 0.2617994f) < 1e-4f);
    TEST_CHECK(std::abs(lights[0].direction.z - 1.0f) < 1e-5f); // unrotated: along +z
    TEST_CHECK(std::abs(lights[0].color.x - 2.0f) < 1e-5f);
    TEST_CHECK(std::abs(render::srgbToLinear(Color::rgb(188, 188, 188)).x - 0.5f) < 0.01f);
    // Both sizes: a rectangle, also with a spot angle left over. One size alone changes nothing
    for (scene::Entity& e : s.entities)
        if (e.name == "Lamp") e.fields = {{"range", "5"}, {"spotAngle", "30"}, {"areaWidth", "2"}, {"areaHeight", "0.5"}};
    lights.clear();
    render::addSceneLights(s, lights);
    TEST_CHECK(lights.size() == 1 && lights[0].areaWidth == 2.0f && lights[0].areaHeight == 0.5f && lights[0].outerAngle == 0.0f);
    TEST_CHECK(std::abs(lights[0].direction.z - 1.0f) < 1e-5f && std::abs(lights[0].areaRight.x - 1.0f) < 1e-5f);
    for (scene::Entity& e : s.entities)
        if (e.name == "Lamp") e.fields = {{"range", "5"}, {"spotAngle", "30"}, {"areaWidth", "2"}};
    lights.clear();
    render::addSceneLights(s, lights);
    TEST_CHECK(lights.size() == 1 && lights[0].areaWidth == 0.0f && lights[0].outerAngle > 0.0f);
}

// Scene drawing sorted once: what is drawn, in scene order, where moved objects are, and that they are back the next frame
namespace {
struct CountingGpu final : asset::ModelGpu {
    u32 meshes = 0;
    asset::MeshId createMesh(const asset::MeshData&) override { return static_cast<asset::MeshId>(meshes++); }
    void replaceMesh(asset::MeshId, const asset::MeshData&) override {}
    u32 createMaterial(const asset::MaterialData&) override { return 0; }
    u32 createTexture(const asset::CompressedTexture&) override { return asset::kNoTexture; }
    asset::TextureCompressor textureCompressor() const override { return nullptr; }
    u32 createEnvironment(const std::string&, std::string&) override { return 0; }
    u32 createProbe(const std::string&, std::string&) override { return 0; }
    u32 createLut(const std::string&, std::string&) override { return 0; }
};
} // namespace

TEST_CASE(render, scene_draw) {
    CountingGpu gpu;
    asset::ModelCache models;
    models.setGpu(&gpu);
    scene::Scene s;
    s.add(scene::kTypeSolid, "Floor").position = {1, 0, 0};
    s.add(scene::kTypePointLight, "Lamp");
    s.add(scene::kTypeSolid, "Door").position = {2, 0, 0};
    s.add(scene::kTypeDecoration, "Bush").position = {3, 0, 0};
    const u32 floorId = s.entities[0].id;
    render::SceneDraw draw;
    draw.load(s, nullptr, [](const scene::Entity& e) { return e.name == "Door"; });
    TEST_CHECK(draw.undrawn().entities.size() == 1 && draw.undrawn().entities[0].name == "Lamp");
    const render::FrameParams frame;
    render::DrawList list;
    const auto xs = [&] {
        std::vector<f32> out;
        for (const render::InstanceData& i : list.buckets()[models.boxMesh()]) out.push_back(i.position.x);
        list.clear();
        std::sort(out.begin(), out.end());
        return out;
    };
    draw.draw(models, frame, 0.0, list);
    TEST_CHECK(xs() == (std::vector<f32>{1, 2, 3}));
    const std::vector<render::SceneDraw::Moved> moved{{floorId, {7, 0, 0}, {}}, {floorId, {8, 0, 0}, {}}, {999, {}, {}}}; // the last one isn't in the scene
    draw.draw(models, frame, 0.0, list, {.ownedByGame = false, .moved = &moved});
    TEST_CHECK(xs() == (std::vector<f32>{3, 8}));
    draw.draw(models, frame, 0.0, list);
    TEST_CHECK(xs() == (std::vector<f32>{1, 2, 3}));
    TEST_CHECK(render::SceneDraw::poseRate(0.5f, true) == 0.0f && render::SceneDraw::poseRate(0.01f, true) == 15.0f && render::SceneDraw::poseRate(0.5f, false) == 10.0f);
}

// A scatter layer of a mix that leans: every instance is drawn (boxes while the models aren't there), tipped with the slope when told the terrain
TEST_CASE(render, scatter_mix_lean) {
    CountingGpu gpu;
    asset::ModelCache models;
    models.setGpu(&gpu);
    asset::Scatter& layer = models.scatter("terrain/mix.scatter").scatter;
    layer.items = {{{-2, 6, 0}, 0.0f, 1.0f}, {{0, 8, 0}, 0.0f, 1.0f}, {{2, 30, 0}, 0.0f, 1.0f}}; // two on the ramp, one high above it
    layer.grouped = false;
    asset::Heightmap ramp; // rising along +x by one meter a meter, 0..16 over x -8..8
    ramp.size = 33;
    for (u32 z = 0; z < 33; ++z)
        for (u32 x = 0; x < 33; ++x) ramp.samples.push_back(static_cast<u16>(x * 65535 / 32));
    const asset::ScatterGround ground{&ramp, {0, 8, 0}, {16, 16, 16}};
    scene::Entity e;
    e.kind = scene::kTypeScatter;
    e.fields = {{"file", "terrain/mix.scatter"}, {"models", "1 models/gone.glb"}, {"align", "1"}};
    render::DrawList list;
    const auto tipped = [&] {
        u32 n = 0, all = 0;
        for (const render::InstanceData& i : list.buckets()[models.boxMesh()]) ++all, n += std::fabs(i.rotation.z) > 0.3f;
        list.clear();
        return std::make_pair(all, n);
    };
    render::addScatter(list, models, e, {0, 8, 0}, 0, std::span<const asset::ScatterGround>(&ground, 1));
    TEST_CHECK(tipped() == std::make_pair(3u, 2u));
    render::addScatter(list, models, e, {0, 8, 0});
    TEST_CHECK(tipped() == std::make_pair(3u, 0u));
    scene::Scene s; // SceneDraw without a terrain in the scene: upright
    s.add(scene::kTypeScatter, "grass").fields = e.fields;
    render::SceneDraw draw;
    draw.load(s, nullptr);
    const render::FrameParams frame;
    draw.draw(models, frame, 0.0, list);
    TEST_CHECK(tipped() == std::make_pair(3u, 0u));
}

// A cutscene that plays: its objects move, are hidden and come back, its actors are drawn only while they are shown
TEST_CASE(render, scene_cutscene) {
    const std::string dir = executableDirectory() + "/test_scene_cutscene";
    const f32 corners[9] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    TEST_CHECK(createDirectories(dir + "/assets/models") &&
               writeTextFile(dir + "/assets/models/tri.bin", std::string(reinterpret_cast<const char*>(corners), sizeof(corners))) &&
               writeTextFile(dir + "/assets/models/actor.gltf", R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],"buffers":[{"uri":"tri.bin","byteLength":36}],
"bufferViews":[{"buffer":0,"byteLength":36}],"accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]}],
"meshes":[{"primitives":[{"attributes":{"POSITION":0}}]}]})"));
    const std::string project = projectRoot();
    setProjectRoot(dir);
    {
        CountingGpu gpu;
        asset::ModelCache models;
        models.setGpu(&gpu);
        scene::Scene s;
        s.add(scene::kTypeSolid, "Floor").position = {1, 0, 0};
        s.add(scene::kTypeSolid, "Gate").position = {2, 0, 0};
        s.add(scene::kTypeSolid, "Cart").position = {3, 0, 0};
        render::SceneDraw draw;
        draw.load(s, nullptr, {});
        auto stage = std::make_shared<asset::Stage>();
        asset::StageObject gate, cart, actor;
        gate.name = "Gate", gate.shown = {{1.0f, false}};
        cart.name = "Cart", cart.keys.resize(1), cart.keys[0].position = {9, 0, 0};
        actor.name = "Mina", actor.model = "models/actor.gltf", actor.keys.resize(1), actor.keys[0].position = {5, 0, 0}, actor.shown = {{1.0f, true}};
        stage->objects = {gate, cart, actor};
        asset::StageFrame now{stage, 0.0f, 1};
        render::FrameParams frame;
        render::DrawList list;
        asset::DeformStates states;
        const asset::Model* look = models.get("models/actor.gltf");
        TEST_CHECK(look);
        size_t actors = 0;
        const auto xs = [&] {
            states.begin(now.seconds, {});
            draw.draw(models, frame, now.seconds, list, {.deforms = &states});
            std::vector<f32> out;
            for (const render::InstanceData& i : list.buckets()[models.boxMesh()]) out.push_back(i.position.x);
            actors = look && look->lods[0] < list.buckets().size() ? list.buckets()[look->lods[0]].size() : 0;
            list.clear();
            std::sort(out.begin(), out.end());
            return out;
        };
        frame.staging = &now;
        TEST_CHECK(xs() == (std::vector<f32>{1, 2, 9}) && actors == 0);
        now.seconds = 2.0f;
        TEST_CHECK(xs() == (std::vector<f32>{1, 9}) && actors == 1);
        frame.staging = nullptr; // over: everything is where it was
        TEST_CHECK(xs() == (std::vector<f32>{1, 2, 3}) && actors == 0);
    }
    setProjectRoot(project);
}

TEST_CASE(render, post_neutral) {
    asset::ModelCache models;
    scene::PostFields fields;
    const auto curve = [&](bool toneMapping, bool neutral) {
        fields.toneMapping = toneMapping, fields.neutral = neutral;
        const render::PostParams p = render::postParams(models, fields);
        return (p.toneMapping ? 1 : 0) + (p.neutral ? 2 : 0);
    };
    TEST_CHECK(curve(true, false) == 1 && curve(false, false) == 0); // as before the field was there
    TEST_CHECK(curve(false, true) == 3 && curve(true, true) == 1);   // neutral counts only without tone mapping
}

// Trails at attach points: drawn with the model, also for one without a skeleton, and not without a DeformState
TEST_CASE(render, weapon_trails) {
    asset::Model sword;
    sword.valid = true;
    sword.lods[0] = 3, sword.lodCount = 1;
    std::vector<std::string> problems;
    const asset::ImportOptions options = asset::readImportOptions("attach base 0 0 0 0 0 0 -\nattach tip 0 1 0 0 0 0 -\ntrail base tip 0.2 #FF8000 #0000FF80 add\n", "x.import", problems);
    sword.attachPoints = options.attach;
    sword.effects = asset::linkEffects(options.effects, options.attach, {}, problems);
    TEST_CHECK(problems.empty() && sword.effects.size() == 1);
    asset::DeformStates states;
    render::DrawList list;
    f32 most = 0.0f;
    for (int i = 0; i < 30; ++i) { // half a turn in half a second
        list.clear();
        states.begin(10.0 + i / 60.0, {});
        render::addModel(list, sword, 3, {{1, 2, 3}, 0xFFFFFFFFu, quatFromAxisAngle({0, 0, 1}, 0.1f * static_cast<f32>(i)), {1, 1, 1}}, {}, 0.0, states, 7);
        for (const render::ParticleLook& p : list.particleLooks()) { // the arc is round: every piece's edges have the sword's length
            most = std::max({most, std::abs(p.size - 1.0f), std::abs(p.sizeEnd - 1.0f)});
            TEST_CHECK((p.flags & render::kLookSheet) && (p.flags & render::kLookAdditive) && length(p.position - Vec3{1, 2, 3}) < 0.6f);
        }
    }
    TEST_CHECK(list.buckets().size() > 3 && list.buckets()[3].size() == 1 && most < 0.01f);
    TEST_CHECK(list.particleLooks().size() >= 12 && list.particleLooks().size() < 40);
    if (!list.particleLooks().empty()) {
        const u32 newest = list.particleLooks().back().colorEnd, oldest = list.particleLooks().front().color;
        TEST_CHECK(newest == 0xFF0080FFu && oldest == 0x80FF0000u);
    }
    list.clear();
    render::addModel(list, sword, 3, {});
    TEST_CHECK(list.particleLooks().empty() && list.buckets()[3].size() == 1);
}

// `hold` lines: the other model is drawn at the attach point with its own trails, and one that names itself ends there
TEST_CASE(render, held_models) {
    const std::string dir = executableDirectory() + "/test_held_models", assets = dir + "/assets/";
    const f32 corners[9] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    TEST_CHECK(createDirectories(assets + "models") && writeTextFile(assets + "models/tri.bin", std::string(reinterpret_cast<const char*>(corners), sizeof(corners))));
    const char* gltf = R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],"buffers":[{"uri":"tri.bin","byteLength":36}],
"bufferViews":[{"buffer":0,"byteLength":36}],"accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]}],
"meshes":[{"primitives":[{"attributes":{"POSITION":0}}]}]})";
    TEST_CHECK(writeTextFile(assets + "models/body.gltf", gltf) && writeTextFile(assets + "models/sword.gltf", gltf));
    TEST_CHECK(writeTextFile(assets + "models/body.gltf.import", "@format import 1\nattach grip 0 2 0 0 90 0 -\nhold models/sword.gltf grip\nhold models/body.gltf grip\n"
                                                                 "hold models/sword.gltf grip on Draw off Sheathe stay\nhold models/none.gltf grip\n"));
    TEST_CHECK(writeTextFile(assets + "models/sword.gltf.import", "@format import 1\nattach base 0 0 0 0 0 0 -\nattach tip 0 1 0 0 0 0 -\ntrail base tip 0.2 #FFFFFF\n"));
    const std::string project = projectRoot();
    setProjectRoot(dir);
    {
        struct Gpu final : asset::ModelGpu { // numbers for meshes, nothing else
            render::MeshId next = 1;
            render::MeshId createMesh(const render::MeshData&) override { return next++; }
            void replaceMesh(render::MeshId, const render::MeshData&) override {}
            u32 createMaterial(const render::MaterialData&) override { return 1; }
            void updateMaterial(u32, const render::MaterialData&) override {}
            void setMaterialSurface(u32, const std::string&, const std::vector<asset::SurfaceValue>&) override {}
            u32 createTexture(const asset::CompressedTexture&) override { return 0; }
            asset::TextureCompressor textureCompressor() const override { return nullptr; }
            u32 pictureTexture(const std::string&, asset::TextureUsage) override { return 0; }
            u32 createEnvironment(const std::string&, std::string&) override { return 0; }
            u32 createProbe(const std::string&, std::string&) override { return 0; }
            u32 createLut(const std::string&, std::string&) override { return 0; }
        } gpu;
        asset::ModelCache models;
        models.setGpu(&gpu);
        const asset::Model* body = models.get("models/body.gltf");
        const asset::Model* sword = models.get("models/sword.gltf");
        TEST_CHECK(body && sword && body->effects.size() == 4);
        if (body && sword && body->effects.size() == 4) {
            const auto count = [](const render::DrawList& list, render::MeshId mesh) { return mesh < list.buckets().size() ? list.buckets()[mesh].size() : size_t{0}; };
            asset::DeformState state;
            asset::AnimInstance anim;
            render::DrawList list;
            const auto draw = [&](f64 seconds) {
                list.clear();
                render::addDeformed(list, *body, {{static_cast<f32>(seconds), 0, 5}, 0xFF0000FFu, quatFromAxisAngle({0, 1, 0}, 1.5707963f), {2, 2, 2}}, {}, nullptr, state, seconds, {}, nullptr,
                                    -1e30f, &anim);
            };
            for (int i = 0; i < 10; ++i) draw(1.0 + i / 60.0);
            TEST_CHECK(count(list, body->lods[0]) == 2 && count(list, sword->lods[0]) == 1 && !list.particleLooks().empty());
            const render::InstanceData& held = list.buckets()[sword->lods[0]][0];
            const Vec3 x = rotate(held.rotation, {1, 0, 0}); // 90 and 90 degrees
            TEST_CHECK(length(held.position - Vec3{1.15f, 4, 5}) < 1e-4f && held.color == 0xFFFFFFFFu && held.scale.x == 2.0f && length(x - Vec3{-1, 0, 0}) < 1e-3f);
            anim.fired.push_back({"Draw", ++anim.order});
            draw(1.2);
            TEST_CHECK(count(list, sword->lods[0]) == 2);
            anim.fired.push_back({"Sheathe", ++anim.order});
            draw(1.3);
            TEST_CHECK(count(list, sword->lods[0]) == 1);
            asset::DeformStates states; // a model of the scene
            states.begin(1.0, {});
            list.clear();
            render::addModel(list, *body, body->lods[0], {}, {}, 0.0, states, 7);
            TEST_CHECK(count(list, body->lods[0]) == 2 && count(list, sword->lods[0]) == 1);
        }
    }
    setProjectRoot(project);
}

// Decals: a built-in area kind; what it draws needs a renderer, so only the kind and the switch for Renderer::setDecals are checked here
TEST_CASE(render, scene_decals) {
    const reflect::TypeInfo* type = scene::findType(scene::kTypeDecal, nullptr);
    TEST_CHECK(type && type->field("image") && type->field("fadeDistance") && (type->flags & reflect::kObjectCosmetic) && (type->flags & reflect::kObjectArea));
    scene::Scene s;
    s.add(scene::kTypeSolid, "Floor");
    TEST_CHECK(!render::hasDecals(s));
    s.add(scene::kTypeDecal, "Scorch");
    TEST_CHECK(render::hasDecals(s));
}

// Post areas: scene object → the frame of a camera inside, on the fading edge and outside; only the groups switched on change
TEST_CASE(render, scene_post_areas) {
    const reflect::TypeInfo* type = scene::findType(scene::kTypePostArea, nullptr);
    TEST_CHECK(type && type->field("useFog") && (type->flags & reflect::kObjectCosmetic) && (type->flags & reflect::kObjectArea));
    scene::Scene s;
    render::FrameParams plain;
    plain.fogDensity = 0.01f;
    plain.post.exposure = 1.0f;
    plain.post.vignette = 0.3f;
    render::FrameParams none = plain;
    render::applyPostAreas(s, none);
    TEST_CHECK(none.fogDensity == 0.01f && none.post.exposure == 1.0f);

    scene::Entity& cave = s.add(scene::kTypePostArea, "Cave");
    cave.position = {100, 0, 0};
    cave.scale = {10, 10, 10};
    cave.fields = {{"blend", "4"}, {"useExposure", "true"}, {"exposure", "3"}, {"useFog", "true"}, {"fogDensity", "0.05"}, {"vignette", "0.9"}};
    const auto at = [&](f32 x) {
        render::FrameParams frame = plain;
        frame.cameraPos = {x, 0, 0};
        render::applyPostAreas(s, frame);
        return frame;
    };
    TEST_CHECK(at(100).post.exposure == 3.0f && at(100).fogDensity == 0.05f);
    TEST_CHECK(at(100).post.vignette == 0.3f); // its group is off
    TEST_CHECK(std::abs(at(107).post.exposure - 2.0f) < 1e-4f); // halfway through the 4 m outside the box
    TEST_CHECK(at(0).post.exposure == 1.0f && at(0).fogDensity == 0.01f);
}
#endif

#if MEALKIT_TEST_UI

// Frustum culling: camera (0,0,-10) looking at the origin (reversed-Z, near plane 0.1, far plane 100)
TEST_CASE(render, frustum_culling) {
    const Mat4 vp = lookAtLH({0, 0, -10}, {0, 0, 0}, {0, 1, 0}) * perspectiveReversedZ(1.0f, 1.0f, 0.1f, 100.0f);
    const render::Frustum f = render::Frustum::fromViewProj(vp);
    TEST_CHECK(f.count == 6);
    TEST_CHECK(f.sphereVisible({0, 0, 0}, 1.0f));
    TEST_CHECK(!f.sphereVisible({100, 0, 0}, 1.0f));  // to the side
    TEST_CHECK(!f.sphereVisible({0, 0, -20}, 1.0f));  // behind
    TEST_CHECK(!f.sphereVisible({0, 0, 200}, 1.0f));  // beyond the far plane
    TEST_CHECK(f.sphereVisible({0, 0, 200}, 120.0f)); // straddles the far plane
    TEST_CHECK(f.sphereVisible({8, 0, 0}, 3.0f));     // straddles a side plane (screen edge about 5.5)
    const Vec3 pts[] = {{-1, 0, 0}, {3, 0, 0}, {1, 2, 0}};
    const render::BoundingSphere b = render::boundingSphere(pts, 3);
    TEST_CHECK(std::abs(b.center.x - 1.0f) < 1e-6f && std::abs(b.center.y - 1.0f) < 1e-6f && std::abs(b.radius - std::sqrt(5.0f)) < 1e-5f);
}
#endif

} // namespace

#if MEALKIT_TEST_UI // the renderer glue: not in the Linux/macOS headless build
TEST_CASE(render, surface_params) {
    std::vector<render::SurfaceParam> params;
    std::string error;
    TEST_CHECK(render::parseSurfaceParams("//@param float a 1 range(0, 2)\n  //@param color c 1, 0.5, 0\n//@param float2 d 3 4\nSurface surf();\n",
                                          "x.hlsl", params, error));
    TEST_CHECK(params.size() == 3 && params[0].ranged && params[0].max == 2.0f && params[1].color);
    // c fills the first float4 behind a, so d starts the second
    TEST_CHECK(params[1].offset == 1 && params[2].offset == 4);
    TEST_CHECK(render::surfaceParamsHlsl(params).find("p.c = v[0].yzw;") != std::string::npos);
    f32 block[16];
    render::packSurfaceParams(params, {{"c", 3, {0.1f, 0.2f, 0.3f}}, {"a", 2, {9.0f, 9.0f}}}, block);
    TEST_CHECK(block[0] == 1.0f && block[1] == 0.1f && block[5] == 4.0f); // a value of the wrong size keeps the default
    TEST_CHECK(render::parseSurfaceParams("//@param float2 a 0 0\n//@param float3 b 0 0 0\n", "x.hlsl", params, error));
    TEST_CHECK(params[1].offset == 4); // b doesn't fit behind a
    for (const char* bad : {"//@param int a 1", "//@param float 1a 1", "//@param float3 a 1", "//@param float a 1 range(2, 1)",
                            "//@param float a 1\n//@param float a 2", "//@param float4 a 0 0 0 0\n//@param float4 b 0 0 0 0\n"
                            "//@param float4 c 0 0 0 0\n//@param float4 d 0 0 0 0\n//@param float e 0"})
        TEST_CHECK(!render::parseSurfaceParams(bad, "x.hlsl", params, error));
}

TEST_CASE(render, surface_vertex) {
    f32 most = -1.0f;
    std::string error;
    TEST_CHECK(render::parseSurfaceVertex("//@param float a 1\nSurface surf();\n", "x.hlsl", most, error) && most == 0.0f);
    TEST_CHECK(render::parseSurfaceVertex("  //@vertex 0.5\r\n", "x.hlsl", most, error) && most == 0.5f);
    for (const char* bad : {"//@vertex", "//@vertex 0", "//@vertex -1", "//@vertex 1 2", "//@vertex far", "//@vertex 1\n//@vertex 1"})
        TEST_CHECK(!render::parseSurfaceVertex(bad, "x.hlsl", most, error));
}

TEST_CASE(render, surface_problems) {
    const auto found = render::surfaceProblemsFrom("/p/assets/shaders/a.surface.hlsl",
                                                   "In file included from /tmp/surface.wrapper.hlsl:3:\n"
                                                   "/p/assets/shaders/a.surface.hlsl:7:12: error: use of undeclared identifier 'x'\n    return x;\n");
    TEST_CHECK(found.size() == 1 && found[0].line == 7 && found[0].message == "use of undeclared identifier 'x'");
    const auto param = render::surfaceProblemsFrom("a.surface.hlsl", "a.surface.hlsl(2): error: unknown type 'int'");
    TEST_CHECK(param.size() == 1 && param[0].line == 2);
    const auto elsewhere = render::surfaceProblemsFrom("a.surface.hlsl", "/s/Forward.hlsl:1073:21: error: no matching function 'surf'");
    TEST_CHECK(elsewhere.size() == 1 && elsewhere[0].line == 1 && elsewhere[0].file == "a.surface.hlsl");
}

TEST_CASE(render, surface_counts) {
    const render::ShaderCounts spirv = render::countShader("%1 = OpTypeVoid\n     %PSMain = OpFunction %void None %3\n          %5 = OpLabel\n"
                                                           "         %6 = OpLoad %float %x\n         %7 = OpImageSampleImplicitLod %v4float %a %b\n"
                                                           "               OpReturn\n               OpFunctionEnd\n");
    TEST_CHECK(spirv.instructions == 3 && spirv.samples == 1);
    const render::ShaderCounts dxil = render::countShader("target triple\ndefine void @PSMain() {\n  %1 = call float @dx.op.sample.f32(i32 60)\n"
                                                          "; <label>:2\n  ret void\n}\n");
    TEST_CHECK(dxil.instructions == 2 && dxil.samples == 1);
}

TEST_CASE(render, surface_texture_params) {
    std::vector<render::SurfaceParam> params;
    std::string error;
    TEST_CHECK(render::parseSurfaceParams("//@param texture foam textures/foam.png\n//@param normal bumps\n", "x.hlsl", params, error));
    TEST_CHECK(params.size() == 2 && params[0].texture && params[0].path == "textures/foam.png" && params[1].usage == asset::TextureUsage::Normal);
    TEST_CHECK(render::surfaceParamsHlsl(params).find("p.bumps = mkSurfaceTexture(v[0].y") != std::string::npos);
    f32 block[16];
    asset::SurfaceValue bumps;
    bumps.name = "bumps";
    bumps.path = "textures/b.png";
    render::packSurfaceParams(params, {bumps}, block, [](const std::string& path, asset::TextureUsage) { return path == "textures/b.png" ? 7u : ~0u; });
    TEST_CHECK(block[0] == 0.0f && block[1] == 8.0f); // a texture that can't be loaded reads as none
    TEST_CHECK(!render::parseSurfaceParams("//@param texture a ../b.png", "x.hlsl", params, error));
}

TEST_CASE(render, surface_editor_preamble) {
    std::vector<render::SurfaceParam> a, b;
    std::string error;
    TEST_CHECK(render::parseSurfaceParams("//@param float speed 1\n", "a", a, error) && render::parseSurfaceParams("//@param float speed 2\n//@param color tint 1 1 1\n", "b", b, error));
    a.insert(a.end(), b.begin(), b.end());
    const std::string text = render::surfaceEditorPreamble(a);
    TEST_CHECK(text.find("float speed;") == text.rfind("float speed;") && text.find("float3 tint;") != std::string::npos);
    TEST_CHECK(text.find("#include \"Surface.hlsli\"") > text.find("struct SurfaceParams"));
}
#endif
