#pragma once

#include "mealkit/render/DrawList.h"
#include "mealkit/render/Renderer.h"
#include "mealkit/core/Reflect.h"
#include "mealkit/scene/Scene.h"
#include "mealkit/sim/Table.h"

#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// Sprites in the world (docs/DECISIONS.md 2026-11-10 "2D games run on the 3D engine"): sprite images and the scene's
// sprite objects (scene::kTypeSprite). View only: nothing here touches the simulation.
namespace mealkit::render {

// PNG images (relative to assets) uploaded once as sprite textures: premultiplied alpha, sRGB, full mip chain (filtered in
// linear premultiplied space, so edges don't darken when scaled down). A file that changed on disk is reloaded.
class SpriteTextures {
public:
    struct Texture {
        u32 index = 0;          // bindless index (Sprite::texture)
        // Pixels (0 for missing files, which draw white). A PNG the browser cook halved (game/Cook.h) gives its original size
        // from its mkSz chunk, so sprites sized from these keep their size on screen. A picture an asset overlay replaced
        // (platform/Paths.h setAssetOverlays) gives the size of the one it stands in for
        u32 width = 0, height = 0;
        // The part of the texture the picture fills. 1 except for a compressed one, whose texture is padded to whole 4x4 blocks:
        // setTexture puts them into a Sprite. Reading the index alone (decals, light cookies) shows up to 3 repeated edge pixels
        f32 u = 1.0f, v = 1.0f;
    };
    explicit SpriteTextures(Renderer& renderer);
    ~SpriteTextures(); // waits for the images still on workers (before the renderer shuts down, or after cancel())
    SpriteTextures(const SpriteTextures&) = delete;
    SpriteTextures& operator=(const SpriteTextures&) = delete;
    // Outside a frame or inside one before DrawList::submit. An empty path or a missing file gives the white texture.
    // An image that isn't loaded is loaded now (a requested one is only finished), so what is drawn is always right
    const Texture& get(const std::string& assetPath);

    // Loading ahead (docs/DECISIONS.md 2026-12-22 "Sprite images load ahead"): request() queues an image to be read and decoded on
    // the job workers, pump() once a frame uploads finished ones until budgetMs is spent (at least one) and returns how many.
    // Without workers (browser) pump() does the decoding too. pending() = requested and not uploaded
    void request(const std::string& assetPath);
    u32 pump(f64 budgetMs);
    u32 pending() const { return static_cast<u32>(m_pending.size()); }
    void cancel(); // drops every request not uploaded
    // Images waiting to be compressed for the next load (setCompressedSprites; dev builds). get() and pump() work them off
    u32 compressing() const { return static_cast<u32>(m_compress.size()); }
    // Frees an image and its GPU texture (outside a frame; waits for the GPU). The next get() or request() loads it again
    void unload(const std::string& assetPath);

private:
    struct Entry {
        Texture texture;
        i64 writeTime = 0;
        f64 checked = 0.0; // when the file's time was last read (seconds): four times a second at most
    };
    struct Decoded;
    struct Pending;
    // Any thread. replaced: platform/Paths.h replacedAssetFile; compressed: isCompressedSprite
    static void decode(const std::string& file, const std::string& replaced, bool compressed, Decoded& out);
    const Texture& publish(const std::string& assetPath, const Decoded& image);
    void startWaiting();
    void startCompressing();
    std::vector<std::unique_ptr<Pending>> m_pending; // in the order requested
    std::vector<std::unique_ptr<Pending>> m_compress; // the first few are on workers
    Renderer& m_renderer;
    std::unordered_map<std::string, Entry> m_entries;
    Texture m_white;
};

// Compressed sprite images: BC7, a quarter of the memory of the plain RGBA8 texture. Only for the PNG folders or files named here (relative
// to assets, separated by spaces; the project's `compressedSprites`, set by the game's and the editor's start), and only for images of at
// least kCompressedSpritePixels: small pictures and pixel art show the block edges and save little.
// A development build draws the plain picture the first time, compresses it on a worker and uses the result from the next load on
// (build/cache/textures); the cook packs the compressed bytes under the PNG's path, and get() tells the two apart by content.
inline constexpr u32 kCompressedSpritePixels = 256 * 256;
void setCompressedSprites(std::string_view paths);
bool isCompressedSprite(std::string_view assetPath); // named by setCompressedSprites (the size isn't looked at)
// PNG bytes -> the compressed file (from the cache, or made and cached; dev builds). False and an empty error: too small, stays a PNG
bool compressedSpriteBytes(const std::string& png, std::string& out, std::string& error);
bool isCompressedSpriteFile(std::string_view bytes);
// Its picture as straight sRGB RGBA8, for readers that need pixels (ui draws from an atlas). False for other bytes
bool compressedSpritePixels(const std::string& bytes, u32& width, u32& height, std::vector<u8>& rgba);
// The size a picture file (a PNG or a compressed sprite) is drawn at: SpriteTextures::Texture's width and height, without decoding it
bool pictureSize(const std::string& bytes, u32& width, u32& height);

// Flipbook clip (docs/DECISIONS.md 2026-11-23 "Flipbook clips are table data"): frames of a sheet played at a rate. One row of
// assets/tables/sprite_clips.table per clip, row id = clip name. Frames are cells firstCell .. firstCell + frames - 1, counted
// from the top left row by row (like SpriteFields::cell). View only: time is the view's clock, never the simulation tick.
MEALKIT_STRUCT(SpriteClip) {
    MEALKIT_FIELD(std::string, image, {}, "Sheet image (PNG relative to assets)");
    MEALKIT_FIELD(i32, columns, 1, "Sheet columns");
    MEALKIT_FIELD(i32, rows, 1, "Sheet rows");
    MEALKIT_FIELD(i32, firstCell, 0, "First cell");
    MEALKIT_FIELD(i32, frames, 1, "Frame count");
    MEALKIT_FIELD(f32, fps, 8.0f, "Frames per second");
    MEALKIT_FIELD(bool, loop, true, "Loop (off: stops on the last frame)");
};
inline constexpr const char* kSpriteClipTable = "tables/sprite_clips.table"; // relative to assets

class SpriteClips {
public:
    // Reads assets/tables/sprite_clips.table (false if missing: no clips)
    bool load();
    // Rereads the table when the file changed (checked every 0.25 s of dt). True if reloaded
    bool poll(f64 dt);
    const SpriteClip* find(std::string_view name) const; // nullptr if missing
    u32 count() const { return m_table.size(); }
    // Frame (0..frames-1) shown after `seconds` since the clip started (a negative time shows frame 0)
    static u32 frameAt(const SpriteClip& clip, f64 seconds);
    // Cell of the sheet shown after `seconds`
    static u32 cellAt(const SpriteClip& clip, f64 seconds);

private:
    sim::Table<SpriteClip> m_table;
    std::string m_path;
    unsigned long long m_time = 0;
    f64 m_check = 0.0;
};

// What game view code gives addSprite to play clips. clips == nullptr draws the object's own image and cell. clip (if not empty)
// replaces the object's `clip` field; start is the view time the clip began (restart a clip by passing a new start)
struct SpriteAnim {
    const SpriteClips* clips = nullptr;
    f64 time = 0.0;
    std::string_view clip;
    f64 start = 0.0;
    // Camera center (world x/y) for the `parallax` field: a sprite with parallax p is drawn at center + (position - center) * p (x/y only), so 1 is
    // where it stands, 0 stays fixed on screen and 0.5 drifts at half speed. Unset (nullptr): every parallax is ignored, as in the editor's scene view
    const Vec2* camera = nullptr;
};

// Pixel snapping for an orthographic 2D camera (docs/DECISIONS.md 2026-11-23 "Pixel snapping"). Makes every art pixel cover a
// whole number of screen pixels (zoom = screen pixels per art pixel, at least 1, rounded from the requested halfHeight) and puts the
// center on the screen-pixel grid so sprites don't shimmer while the camera moves. pixelsPerUnit <= 0 or a viewport without height
// returns the request unchanged. Sprite positions aren't touched. View only.
struct PixelView {
    Vec2 center;
    f32 halfHeight = 1.0f;
    u32 zoom = 1; // screen pixels per art pixel (0 when snapping is off)
};
PixelView snapPixelView(Vec2 center, f32 halfHeight, f32 viewportHeightPixels, f32 pixelsPerUnit);

// Fills a sprite for the image rect of one sheet cell (columns x rows, cell counted from the top left) and its pixel size
void spriteCell(Sprite& out, u32 columns, u32 rows, u32 cell);
// Gives a sprite its texture, once its u0..v1 (parts of the picture, 0..1) are set: they become parts of the texture (Texture::u, v)
void setTexture(Sprite& out, const SpriteTextures::Texture& texture);

// One scene sprite object (fields SpriteFields): world transform from the caller (flattened scene or worldTransform), the
// object's color as tint. The object's `lit` field sets kSpriteLit (point lights from the frame: render::addSceneLights). flags is added to the sprite's (none defined for highlight yet)
void addSprite(DrawList& out, SpriteTextures& textures, const scene::Entity& e, const scene::Transform& world, const SpriteAnim* anim = nullptr);

// World rectangle the camera sees (x/y, meters); tilemaps skip cells outside it. View only
struct TileView {
    f32 minX = -1e30f, minY = -1e30f, maxX = 1e30f, maxY = 1e30f;
};

// One tilemap scene object (fields TilemapFields; docs/DECISIONS.md 2026-11-24 "Tilemaps are one scene object"): every non-empty cell becomes
// a sprite of the sheet cell, all with one texture so they batch into one or two draws. Cells outside `view` (if given) are skipped, which
// keeps a big map under kMaxSpritesPerFrame. world.position is the grid's bottom left corner (rotation and scale are ignored, like the collision);
// the object's color tints every cell
void addTilemap(DrawList& out, SpriteTextures& textures, const scene::Entity& e, const scene::Transform& world, const TileView* view = nullptr);

} // namespace mealkit::render
