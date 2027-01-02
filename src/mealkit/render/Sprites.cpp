#include "mealkit/render/Sprites.h"

#include "mealkit/core/Log.h"
#include "mealkit/data/Tables.h"
#include "mealkit/jobs/Jobs.h"
#include "mealkit/platform/Paths.h"
#include "mealkit/render/TextureCache.h"

#include <mkrhi/BcDecode.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <vector>

// Sprite PNGs are decoded in shipping builds too (unlike model textures, which ship cooked). Static copy so it doesn't
// clash with the other stb_image copies (ui/StbImpl.cpp, asset/Terrain.cpp)
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#include "stb_image.h"

namespace mealkit::render {
namespace {

f32 toLinear(u8 v) {
    static const std::array<f32, 256> table = [] { // every pixel goes through here
        std::array<f32, 256> t{};
        for (size_t i = 0; i < t.size(); ++i) {
            const f32 c = static_cast<f32>(i) / 255.0f;
            t[i] = c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
        }
        return t;
    }();
    return table[v];
}

u8 toSrgb(f32 c) {
    if (c <= 0.0f) return 0; // most of a cut-out sprite is empty
    c = std::clamp(c, 0.0f, 1.0f);
    const f32 s = c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
    return static_cast<u8>(std::lround(s * 255.0f));
}

u32 pngU32(std::string_view png, size_t at) {
    u32 v = 0;
    for (size_t i = 0; i < 4; ++i) v = v << 8 | static_cast<u8>(png[at + i]);
    return v;
}
// Big enough to be worth compressing (kCompressedSpritePixels), from the header alone
bool largePng(std::string_view png) {
    return png.size() >= 33 && png.compare(12, 4, "IHDR") == 0 && static_cast<u64>(pngU32(png, 16)) * pngU32(png, 20) >= kCompressedSpritePixels;
}

// The compressed file: this header, then .mktex bytes (TextureCache.h) of the premultiplied picture padded to whole blocks
struct SpriteFileHeader {
    char magic[4] = {'M', 'K', 'S', 'P'};
    u32 version = 1;                // of this header; the compression's own is in the .mktex and the cache name
    u32 width = 0, height = 0;      // the picture inside the texture
    u32 shownWidth = 0, shownHeight = 0; // what Texture reports (originalSize)
};
// Cache names are per use of the same PNG: a value of its own beside asset::TextureUsage's
constexpr auto kSpriteUsage = static_cast<mkrender::TextureUsage>(100 + SpriteFileHeader{}.version);

std::vector<std::string>& compressedPaths() {
    static std::vector<std::string> paths;
    return paths;
}

f64 secondsNow() { return std::chrono::duration<f64>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

// RGBA8 straight sRGB → mip chain of premultiplied linear-filtered pixels, encoded back to sRGB (alpha stays linear)
// The size a PNG had before the browser cook halved it (game/Cook.h): chunk "mkSz" before IDAT, big-endian u32 width and height.
// false without one
bool originalSize(const std::string& png, u32& width, u32& height) {
    const auto be32 = [&](size_t at) {
        return static_cast<u32>(static_cast<u8>(png[at])) << 24 | static_cast<u32>(static_cast<u8>(png[at + 1])) << 16 |
               static_cast<u32>(static_cast<u8>(png[at + 2])) << 8 | static_cast<u32>(static_cast<u8>(png[at + 3]));
    };
    for (size_t at = 8; at + 12 <= png.size();) {
        const u32 length = be32(at);
        if (png.compare(at + 4, 4, "IDAT") == 0 || at + 12 + static_cast<size_t>(length) > png.size()) return false;
        if (length == 8 && png.compare(at + 4, 4, "mkSz") == 0) {
            const u32 w = be32(at + 8), h = be32(at + 12);
            if (!w || !h) return false;
            width = w;
            height = h;
            return true;
        }
        at += 12 + static_cast<size_t>(length);
    }
    return false;
}

std::vector<u8> buildMips(const u8* rgba, u32 width, u32 height, u32& mipCount) {
    std::vector<f32> level(static_cast<size_t>(width) * height * 4);
    for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i) {
        const f32 a = static_cast<f32>(rgba[i * 4 + 3]) / 255.0f;
        for (int c = 0; c < 3; ++c) level[i * 4 + c] = toLinear(rgba[i * 4 + c]) * a;
        level[i * 4 + 3] = a;
    }
    std::vector<u8> out;
    mipCount = 0;
    u32 w = width, h = height;
    while (true) {
        for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
            for (int c = 0; c < 3; ++c) out.push_back(toSrgb(level[i * 4 + c]));
            out.push_back(static_cast<u8>(std::lround(std::clamp(level[i * 4 + 3], 0.0f, 1.0f) * 255.0f)));
        }
        ++mipCount;
        if (w == 1 && h == 1) break;
        const u32 nw = std::max(1u, w / 2), nh = std::max(1u, h / 2);
        std::vector<f32> next(static_cast<size_t>(nw) * nh * 4);
        for (u32 y = 0; y < nh; ++y)
            for (u32 x = 0; x < nw; ++x)
                for (int c = 0; c < 4; ++c) { // 2x2 box (an odd last row/column is folded into the clamp)
                    const u32 x0 = std::min(x * 2, w - 1), x1 = std::min(x * 2 + 1, w - 1);
                    const u32 y0 = std::min(y * 2, h - 1), y1 = std::min(y * 2 + 1, h - 1);
                    const auto at = [&](u32 px, u32 py) { return level[(static_cast<size_t>(py) * w + px) * 4 + c]; };
                    next[(static_cast<size_t>(y) * nw + x) * 4 + c] = (at(x0, y0) + at(x1, y0) + at(x0, y1) + at(x1, y1)) * 0.25f;
                }
        level.swap(next);
        w = nw;
        h = nh;
    }
    return out;
}

} // namespace

void setCompressedSprites(std::string_view paths) {
    static std::string given;
    if (paths == given) return; // applyRenderStyle passes it whenever settings may have changed
    given = paths;
    std::vector<std::string>& out = compressedPaths();
    out.clear();
    while (!paths.empty()) {
        const size_t space = paths.find(' ');
        std::string path(paths.substr(0, space));
        std::replace(path.begin(), path.end(), '\\', '/');
        if (path.compare(0, 7, "assets/") == 0) path.erase(0, 7);
        while (!path.empty() && path.back() == '/') path.pop_back();
        if (!path.empty()) out.push_back(std::move(path));
        paths = space == std::string_view::npos ? std::string_view() : paths.substr(space + 1);
    }
}

bool isCompressedSprite(std::string_view assetPath) {
    const std::vector<std::string>& paths = compressedPaths();
    return std::any_of(paths.begin(), paths.end(), [&](const std::string& p) {
        return assetPath.compare(0, p.size(), p) == 0 && (assetPath.size() == p.size() || assetPath[p.size()] == '/');
    });
}

bool isCompressedSpriteFile(std::string_view bytes) { return bytes.size() > sizeof(SpriteFileHeader) && bytes.compare(0, 4, "MKSP") == 0; }

namespace {
bool readSpriteFile(const std::string& bytes, SpriteFileHeader& head, mkrender::CompressedTexture& texture) {
    if (!isCompressedSpriteFile(bytes)) return false;
    std::memcpy(&head, bytes.data(), sizeof(head));
    return head.version == SpriteFileHeader{}.version && mkrender::readTextureFile(bytes.substr(sizeof(head)), texture) && head.width && head.height &&
           head.width <= texture.width && head.height <= texture.height;
}
std::string cachedSpriteFile(const std::string& png) {
    return textureCacheFolder() + "/" + mkrender::textureCacheName(png.data(), png.size(), kSpriteUsage);
}
} // namespace

bool compressedSpritePixels(const std::string& bytes, u32& width, u32& height, std::vector<u8>& rgba) {
    SpriteFileHeader head;
    mkrender::CompressedTexture t;
    if (!readSpriteFile(bytes, head, t)) return false;
    std::vector<u8> padded(static_cast<size_t>(t.width) * t.height * 4);
    if (!mkrhi::decodeBlocksToRgba8(t.format, t.width, t.height, t.data.data(), padded.data())) return false; // mip 0 comes first
    width = head.width, height = head.height;
    rgba.resize(static_cast<size_t>(width) * height * 4);
    for (u32 y = 0; y < height; ++y)
        for (u32 x = 0; x < width; ++x) {
            const u8* p = &padded[(static_cast<size_t>(y) * t.width + x) * 4];
            u8* q = &rgba[(static_cast<size_t>(y) * width + x) * 4];
            for (int c = 0; c < 3; ++c) q[c] = p[3] == 255 || p[3] == 0 ? p[c] : toSrgb(std::min(toLinear(p[c]) * 255.0f / static_cast<f32>(p[3]), 1.0f));
            q[3] = p[3];
        }
    return true;
}

bool pictureSize(const std::string& bytes, u32& width, u32& height) {
    if (isCompressedSpriteFile(bytes)) {
        SpriteFileHeader head;
        std::memcpy(&head, bytes.data(), sizeof(head));
        width = head.shownWidth, height = head.shownHeight;
    } else {
        if (bytes.size() < 33 || bytes.compare(1, 3, "PNG") != 0 || bytes.compare(12, 4, "IHDR") != 0) return false;
        width = pngU32(bytes, 16), height = pngU32(bytes, 20);
        originalSize(bytes, width, height);
    }
    return width > 0 && height > 0;
}

bool compressedSpriteBytes(const std::string& png, std::string& out, std::string& error) {
    error.clear();
    if (!largePng(png)) return false;
    SpriteFileHeader head;
    mkrender::CompressedTexture t;
    const std::string file = cachedSpriteFile(png);
    if (readTextFile(file, out) && readSpriteFile(out, head, t)) return true; // a file cut off by a crash is made again
#if MEALKIT_ASSET_IMPORT
    int w = 0, h = 0, channels = 0;
    stbi_uc* pixels = stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(png.data()), static_cast<int>(png.size()), &w, &h, &channels, 4);
    if (!pixels) return error = std::string("cannot be decoded (") + stbi_failure_reason() + ")", false;
    head = {};
    head.width = head.shownWidth = static_cast<u32>(w);
    head.height = head.shownHeight = static_cast<u32>(h);
    originalSize(png, head.shownWidth, head.shownHeight);
    // Whole blocks: DirectX 12 and WebGPU take no other size. The padding repeats the edge, so filtering at the picture's edge is as before
    const u32 pw = (head.width + 3) / 4 * 4, ph = (head.height + 3) / 4 * 4;
    std::vector<u8> padded(static_cast<size_t>(pw) * ph * 4);
    for (u32 y = 0; y < ph; ++y)
        for (u32 x = 0; x < pw; ++x) {
            const u8* p = pixels + (static_cast<size_t>(std::min(y, head.height - 1)) * head.width + std::min(x, head.width - 1)) * 4;
            u8* q = &padded[(static_cast<size_t>(y) * pw + x) * 4];
            const f32 a = static_cast<f32>(p[3]) / 255.0f;
            for (int c = 0; c < 3; ++c) q[c] = p[3] == 255 ? p[c] : toSrgb(toLinear(p[c]) * a); // premultiplied, so averaging mips is right as it is
            q[3] = p[3];
        }
    stbi_image_free(pixels);
    if (!mkrender::compressTexture(padded.data(), pw, ph, mkrender::TextureUsage::Color, t)) return error = "texture compression is not built in (MKBAKE_BC)", false;
    out.assign(reinterpret_cast<const char*>(&head), sizeof(head));
    out += mkrender::textureFileBytes(t);
    if (!createDirectories(textureCacheFolder()) || !writeTextFile(file, out)) MEALKIT_WARN("Texture cache: cannot write %s", file.c_str());
    return true;
#else
    return error = "sprites are compressed by development builds only", false;
#endif
}

// An image read and decoded, ready to upload
struct SpriteTextures::Decoded {
    i64 writeTime = 0;
    std::vector<u8> mips; // empty: `error` says why
    u32 mipCount = 0;
    u32 width = 0, height = 0; // the texture's own
    rhi::Format format = rhi::Format::Rgba8Srgb;
    bool compressNext = false; // drawn plain now, compressed for the next load
    Texture size;              // what Texture reports (originalSize), and the picture's part of the texture
    std::string error;
};

struct SpriteTextures::Pending {
    std::string path, file, replaced; // replaced: platform/Paths.h replacedAssetFile
    Decoded image;
    bool started = false;
    bool compressed = false; // isCompressedSprite, asked on the main thread
    jobs::Task task; // last: destroyed (waited for) before what its job writes
};

SpriteTextures::SpriteTextures(Renderer& renderer) : m_renderer(renderer) {}
SpriteTextures::~SpriteTextures() { cancel(); }
void SpriteTextures::cancel() {
    m_pending.clear();
    m_compress.clear();
}

void SpriteTextures::decode(const std::string& file, const std::string& replaced, bool compressed, Decoded& out) {
    std::string bytes, before;
    // Whatever the picture's own size, it is drawn at the size of the one it stands in for
    struct AtSize {
        Texture& size;
        u32 width = 0, height = 0;
        ~AtSize() {
            if (width && size.width) size.width = width, size.height = height;
        }
    } shown{out.size};
    if (!replaced.empty() && readTextFile(replaced, before) && !pictureSize(before, shown.width, shown.height)) shown.width = 0;
    if (file.empty() || !readTextFile(file, bytes)) {
        out.error = "not found";
        return;
    }
    SpriteFileHeader head;
    mkrender::CompressedTexture t;
    bool ready = false;
    if (isCompressedSpriteFile(bytes)) { // from a pack
        ready = readSpriteFile(bytes, head, t);
        if (!ready) {
            out.error = "is a compressed sprite of another version (cook the game again)";
            return;
        }
    } else if (compressed && largePng(bytes)) {
        std::string cached;
        ready = readTextFile(cachedSpriteFile(bytes), cached) && readSpriteFile(cached, head, t);
        out.compressNext = !ready;
    }
    if (ready) {
        out.width = t.width;
        out.height = t.height;
        out.mipCount = t.mipLevels;
        out.format = t.format;
        out.mips = std::move(t.data);
        out.size.width = head.shownWidth;
        out.size.height = head.shownHeight;
        out.size.u = static_cast<f32>(head.width) / static_cast<f32>(t.width);
        out.size.v = static_cast<f32>(head.height) / static_cast<f32>(t.height);
        return;
    }
    int w = 0, h = 0, channels = 0;
    stbi_uc* pixels = stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(bytes.data()), static_cast<int>(bytes.size()), &w, &h, &channels, 4);
    if (!pixels) {
        out.error = std::string("cannot be decoded (") + stbi_failure_reason() + ")";
        return;
    }
    out.width = out.size.width = static_cast<u32>(w);
    out.height = out.size.height = static_cast<u32>(h);
    out.mips = buildMips(pixels, out.width, out.height, out.mipCount);
    stbi_image_free(pixels);
    originalSize(bytes, out.size.width, out.size.height);
}

const SpriteTextures::Texture& SpriteTextures::publish(const std::string& assetPath, const Decoded& image) {
    Entry& entry = m_entries[assetPath];
    entry.checked = secondsNow();
    entry.writeTime = image.writeTime; // a broken or missing file is tried again only when it changes
    entry.texture = {};
    if (image.mips.empty()) {
        MEALKIT_WARN("Sprite: %s %s", assetPath.c_str(), image.error.c_str());
        return m_white;
    }
    // A changed file gets a new texture; the old one stays in the bindless heap (this may run inside a frame that draws it)
    entry.texture = image.size;
    entry.texture.index = m_renderer.createTexture({image.width, image.height, image.mipCount, image.format, image.mips.data()});
#if MEALKIT_ASSET_IMPORT
    if (image.compressNext && jobs::workerCount() > 0 && mkrender::hasTextureCompression() &&
        std::none_of(m_compress.begin(), m_compress.end(), [&](const auto& p) { return p->path == assetPath; })) {
        m_compress.push_back(std::make_unique<Pending>());
        m_compress.back()->path = assetPath;
    }
#endif
    return entry.texture;
}

const SpriteTextures::Texture& SpriteTextures::get(const std::string& assetPath) {
    if (m_white.index == 0) {
        const u8 white[4] = {255, 255, 255, 255};
        m_white.index = m_renderer.createTexture({1, 1, 1, rhi::Format::Rgba8Srgb, white});
    }
    if (assetPath.empty()) return m_white;
    startCompressing();
    // Every sprite asks every frame: the file is looked at four times a second, not each time
    auto it = m_entries.find(assetPath);
    const f64 now = secondsNow();
    if (it != m_entries.end() && now - it->second.checked < 0.25) return it->second.texture.width ? it->second.texture : m_white;
    const std::string file = findAssetFile(assetPath);
    const i64 time = file.empty() ? 0 : static_cast<i64>(fileWriteTime(file));
    if (it != m_entries.end() && it->second.writeTime == time) {
        it->second.checked = now;
        return it->second.texture.width ? it->second.texture : m_white;
    }
    Decoded image;
    for (size_t i = 0; i < m_pending.size(); ++i) { // requested: take it over, at whatever point it is
        Pending& p = *m_pending[i];
        if (p.path != assetPath) continue;
        p.task.wait();
        if (p.started && p.image.writeTime == time) image = std::move(p.image);
        m_pending.erase(m_pending.begin() + static_cast<std::ptrdiff_t>(i));
        break;
    }
    if (image.mips.empty() && image.error.empty()) decode(file, replacedAssetFile(assetPath), isCompressedSprite(assetPath), image);
    image.writeTime = time;
    return publish(assetPath, image);
}

void SpriteTextures::request(const std::string& assetPath) {
    if (assetPath.empty() || m_entries.count(assetPath)) return;
    for (const auto& p : m_pending)
        if (p->path == assetPath) return;
    auto pending = std::make_unique<Pending>();
    pending->path = assetPath;
    m_pending.push_back(std::move(pending));
    startWaiting();
}

// Only a few at a time go to the pool, which physics and culling share, and decoded images waiting for upload stay few
void SpriteTextures::startWaiting() {
    const u32 most = jobs::workerCount() * 4;
    u32 running = 0;
    for (const auto& p : m_pending) {
        if (running >= most) break;
        ++running;
        if (p->started) continue;
        p->started = true;
        p->file = findAssetFile(p->path);
        p->image.writeTime = p->file.empty() ? 0 : static_cast<i64>(fileWriteTime(p->file));
        p->compressed = isCompressedSprite(p->path);
        p->replaced = replacedAssetFile(p->path);
        Pending* raw = p.get(); // stays valid: destroying a Pending waits for its task
        p->task = jobs::run([raw] { decode(raw->file, raw->replaced, raw->compressed, raw->image); });
    }
}

// A quarter of the workers at most and only while nothing waits to be shown: a large image takes one for seconds. Called by get as well
// as pump: a game may pump only while it loads
void SpriteTextures::startCompressing() {
    if (m_compress.empty()) return;
    const u32 most = std::max(jobs::workerCount() / 4, 1u);
    u32 running = 0;
    for (size_t i = 0; i < m_compress.size() && running < most;) {
        Pending* raw = m_compress[i].get(); // stays valid: destroying a Pending waits for its task
        if (raw->started && raw->task.isReady()) {
            raw->task.wait();
            m_compress.erase(m_compress.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        if (!raw->started) {
            if (!m_pending.empty()) return;
            raw->started = true;
            raw->file = findAssetFile(raw->path);
            raw->task = jobs::run([raw] {
                std::string png, made, error;
                if (readTextFile(raw->file, png) && !compressedSpriteBytes(png, made, error) && !error.empty())
                    MEALKIT_WARN("Sprite: %s %s", raw->path.c_str(), error.c_str());
            });
        }
        ++running;
        ++i;
    }
}

u32 SpriteTextures::pump(f64 budgetMs) {
    const auto start = std::chrono::steady_clock::now();
    u32 published = 0;
    for (size_t i = 0; i < m_pending.size();) {
        Pending& p = *m_pending[i];
        if (!p.started) {
            if (jobs::workerCount() > 0) break; // the rest wait for a worker
            p.started = true;
            p.file = findAssetFile(p.path);
            p.image.writeTime = p.file.empty() ? 0 : static_cast<i64>(fileWriteTime(p.file));
            decode(p.file, replacedAssetFile(p.path), isCompressedSprite(p.path), p.image);
        }
        if (!p.task.isReady()) {
            ++i;
            continue;
        }
        p.task.wait();
        publish(p.path, p.image);
        ++published;
        m_pending.erase(m_pending.begin() + static_cast<std::ptrdiff_t>(i));
        if (std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count() >= budgetMs) break;
    }
    startWaiting();
    startCompressing();
    return published;
}

void SpriteTextures::unload(const std::string& assetPath) {
    std::erase_if(m_pending, [&](const auto& p) { return p->path == assetPath; });
    const auto it = m_entries.find(assetPath);
    if (it == m_entries.end()) return;
    if (it->second.texture.width) m_renderer.destroyTexture(it->second.texture.index);
    m_entries.erase(it);
}

bool SpriteClips::load() {
    m_path = findAsset(std::string("assets/") + kSpriteClipTable);
    m_time = m_path.empty() ? 0 : fileWriteTime(m_path);
    m_table = {};
    if (!m_path.empty()) data::loadTable(m_table, kSpriteClipTable);
    return !m_path.empty();
}

bool SpriteClips::poll(f64 dt) {
    m_check -= dt;
    if (m_check > 0.0) return false;
    m_check = 0.25;
    const std::string path = findAsset(std::string("assets/") + kSpriteClipTable);
    const unsigned long long t = path.empty() ? 0 : fileWriteTime(path);
    if (path == m_path && t == m_time) return false;
    load();
    MEALKIT_INFO("Sprites: %u clip(s) from %s", count(), path.empty() ? "(no sprite_clips.table)" : path.c_str());
    return true;
}

const SpriteClip* SpriteClips::find(std::string_view name) const {
    const u32 row = m_table.find(name);
    return row == kNoRow ? nullptr : &m_table[row];
}

u32 SpriteClips::frameAt(const SpriteClip& clip, f64 seconds) {
    const i64 frames = std::max<i64>(clip.frames, 1);
    if (!(seconds > 0.0) || !(clip.fps > 0.0f)) return 0;
    const i64 step = static_cast<i64>(std::floor(seconds * static_cast<f64>(clip.fps)));
    return static_cast<u32>(clip.loop ? step % frames : std::min(step, frames - 1));
}

u32 SpriteClips::cellAt(const SpriteClip& clip, f64 seconds) {
    return static_cast<u32>(std::max(clip.firstCell, 0)) + frameAt(clip, seconds);
}

PixelView snapPixelView(Vec2 center, f32 halfHeight, f32 viewportHeightPixels, f32 pixelsPerUnit) {
    PixelView out{center, halfHeight, 0};
    if (!(pixelsPerUnit > 0.0f) || !(viewportHeightPixels >= 1.0f) || !(halfHeight > 0.0f)) return out;
    const f32 requested = viewportHeightPixels / (2.0f * halfHeight * pixelsPerUnit); // screen pixels per art pixel as asked
    const f32 zoom = std::max(1.0f, std::floor(requested + 0.5f));
    out.zoom = static_cast<u32>(zoom);
    out.halfHeight = viewportHeightPixels / (2.0f * pixelsPerUnit * zoom);
    const f32 step = 1.0f / (pixelsPerUnit * zoom); // one screen pixel in meters
    out.center.x = std::floor(center.x / step + 0.5f) * step;
    out.center.y = std::floor(center.y / step + 0.5f) * step;
    return out;
}

void spriteCell(Sprite& out, u32 columns, u32 rows, u32 cell) {
    columns = std::max(columns, 1u);
    rows = std::max(rows, 1u);
    cell = std::min(cell, columns * rows - 1);
    const f32 cw = 1.0f / static_cast<f32>(columns), ch = 1.0f / static_cast<f32>(rows);
    out.u0 = static_cast<f32>(cell % columns) * cw;
    out.v0 = static_cast<f32>(cell / columns) * ch;
    out.u1 = out.u0 + cw;
    out.v1 = out.v0 + ch;
}

void setTexture(Sprite& out, const SpriteTextures::Texture& texture) {
    out.texture = texture.index;
    out.u0 *= texture.u;
    out.u1 *= texture.u;
    out.v0 *= texture.v;
    out.v1 *= texture.v;
}

void addSprite(DrawList& out, SpriteTextures& textures, const scene::Entity& e, const scene::Transform& world, const SpriteAnim* anim) {
    scene::SpriteFields f = scene::readObject<scene::SpriteFields>(e);
    if (anim && anim->clips) { // a clip (the view's choice, else the object's) replaces image, sheet and cell; an unknown name keeps the object's own
        const std::string_view name = anim->clip.empty() ? std::string_view(f.clip) : anim->clip;
        if (const SpriteClip* clip = name.empty() ? nullptr : anim->clips->find(name)) {
            f.image = clip->image;
            f.columns = clip->columns;
            f.rows = clip->rows;
            f.cell = static_cast<i32>(SpriteClips::cellAt(*clip, anim->time - anim->start));
        }
    }
    const SpriteTextures::Texture& tex = textures.get(f.image);
    Sprite s;
    s.position = world.position;
    if (anim && anim->camera && f.parallax != 1.0f) { // view only: moves the drawn quad toward or away from the camera center
        s.position.x = anim->camera->x + (s.position.x - anim->camera->x) * f.parallax;
        s.position.y = anim->camera->y + (s.position.y - anim->camera->y) * f.parallax;
    }
    s.rotation = world.rotation;
    const u32 columns = static_cast<u32>(std::max(f.columns, 1)), rows = static_cast<u32>(std::max(f.rows, 1));
    spriteCell(s, columns, rows, static_cast<u32>(std::max(f.cell, 0)));
    setTexture(s, tex);
    if (f.pixelsPerUnit > 0.0f && tex.width) {
        s.width = static_cast<f32>(tex.width) / static_cast<f32>(columns) / f.pixelsPerUnit * world.scale.x;
        s.height = static_cast<f32>(tex.height) / static_cast<f32>(rows) / f.pixelsPerUnit * world.scale.y;
    } else {
        s.width = world.scale.x;
        s.height = world.scale.y;
    }
    s.pivotX = f.pivotX;
    s.pivotY = f.pivotY;
    s.color = e.color;
    s.layer = f.layer;
    s.flags = (f.flipX ? kSpriteFlipX : 0u) | (f.flipY ? kSpriteFlipY : 0u) | (f.pixelArt ? kSpritePoint : 0u) | (f.lit ? kSpriteLit : 0u);
    out.addSprite(s);
}

void addTilemap(DrawList& out, SpriteTextures& textures, const scene::Entity& e, const scene::Transform& world, const TileView* view) {
    const scene::TilemapFields f = scene::readObject<scene::TilemapFields>(e);
    const std::vector<i32> tiles = scene::parseTileCells(f.cells, f.width, f.height);
    if (f.width <= 0 || tiles.empty() || !(f.cellSize > 0.0f)) return;
    const i32 width = f.width, height = static_cast<i32>(tiles.size() / static_cast<size_t>(width));
    const SpriteTextures::Texture& tex = textures.get(f.image);
    const u32 columns = static_cast<u32>(std::max(f.columns, 1)), rows = static_cast<u32>(std::max(f.rows, 1));
    // Cell ranges the view touches
    i32 c0 = 0, c1 = width - 1, r0 = 0, r1 = height - 1;
    if (view) {
        const f32 cs = f.cellSize;
        c0 = std::max(c0, static_cast<i32>(std::floor((view->minX - world.position.x) / cs)));
        c1 = std::min(c1, static_cast<i32>(std::floor((view->maxX - world.position.x) / cs)));
        r0 = std::max(r0, static_cast<i32>(std::floor(static_cast<f32>(height) - (view->maxY - world.position.y) / cs)));
        r1 = std::min(r1, static_cast<i32>(std::floor(static_cast<f32>(height) - (view->minY - world.position.y) / cs)));
    }
    for (i32 r = r0; r <= r1; ++r) {
        for (i32 c = c0; c <= c1; ++c) {
            const i32 tile = tiles[static_cast<size_t>(r) * static_cast<size_t>(width) + static_cast<size_t>(c)];
            if (tile < 0) continue;
            Sprite s;
            s.position = {world.position.x + static_cast<f32>(c) * f.cellSize, world.position.y + static_cast<f32>(height - 1 - r) * f.cellSize, world.position.z};
            spriteCell(s, columns, rows, static_cast<u32>(tile));
            setTexture(s, tex);
            s.width = f.cellSize;
            s.height = f.cellSize;
            s.pivotX = 0.0f; // the cell's bottom left corner
            s.pivotY = 0.0f;
            s.color = e.color;
            s.layer = f.layer;
            s.flags = f.pixelArt ? kSpritePoint : 0u;
            out.addSprite(s);
        }
    }
}

} // namespace mealkit::render
