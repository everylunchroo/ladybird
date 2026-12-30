/*
 * Copyright (c) 2026, Aliaksandr Kalenik <kalenik.aliaksandr@gmail.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/BitCast.h>
#include <AK/ByteBuffer.h>
#include <AK/HashTable.h>
#include <AK/ScopeGuard.h>
#include <Compositor/DisplayListRasterCache.h>
#include <Compositor/FontSkia.h>
#include <Compositor/SkiaBackendContext.h>
#include <Compositor/SkiaUtils.h>
#include <Compositor/VideoFrameSkia.h>
#include <LibCompositing/PainterTypesRustFFI.h>
#include <LibGfx/Bitmap.h>
#include <LibGfx/ColorSpace.h>
#include <LibGfx/DecodedImageFrame.h>
#include <LibGfx/RustFFI.h>
#include <LibGfx/YUVData.h>

#include <core/SkFont.h>
#include <core/SkImage.h>
#include <core/SkImageFilter.h>
#include <core/SkPath.h>
#include <core/SkTextBlob.h>
#include <core/SkYUVAPixmaps.h>
#include <gpu/ganesh/GrDirectContext.h>
#include <gpu/ganesh/SkImageGanesh.h>

namespace Compositor {

using namespace Compositing;

// The Skia filters of the layers, keyed on what the replay says stays the same for as long as a layer's filters do. An
// entry is only reused for the same filter bytes.
struct DisplayListRasterCache::LayerImageFilterCache {
    AK_ALLOC_WITH_KMALLOC;

    struct Entry {
        ByteBuffer filter_bytes;
        sk_sp<SkImageFilter> image_filter;
    };
    struct BackdropEntry {
        ByteBuffer filter_bytes;
        Gfx::IntRect region;
        Optional<Gfx::FloatRect> blur_edge;
        Gfx::CornerRadii corner_radii;
        Gfx::Color base_color;
        bool limited_to_region { false };
        sk_sp<SkImageFilter> image_filter;
    };
    HashMap<u64, Entry> entries;
    HashMap<u64, BackdropEntry> backdrop_entries;
};

static constexpr size_t max_image_frame_cache_bytes = 64 * MiB;

struct DisplayListRasterCache::ImageFrameImage : public DisplayListRasterCache::ImageFrameLruNode {
    AK_ALLOC_WITH_KMALLOC;

    ImageFrameImage(u64 frame_id, u64 pixel_identity, u64 gain_map_pixel_identity, RefPtr<Gfx::SkiaBackendContext> skia_backend_context)
        : ImageFrameLruNode(frame_id)
        , pixel_identity(pixel_identity)
        , gain_map_pixel_identity(gain_map_pixel_identity)
        , skia_backend_context(move(skia_backend_context))
    {
    }

    u64 pixel_identity { 0 };
    u64 gain_map_pixel_identity { 0 };
    RefPtr<Gfx::SkiaBackendContext> skia_backend_context;
    sk_sp<SkImage> image;
    sk_sp<SkImage> gain_map_image;
#ifdef AK_OS_MACOS
    // Only macOS IOSurface-backed GPU textures borrow the frame's pixels directly.
    Optional<Gfx::DecodedImageFrame> retained_iosurface_frame;
#endif
    size_t byte_size { 0 };
};

static void defer_release_video_frame_and_image(
    RefPtr<Gfx::SkiaBackendContext> skia_backend_context,
    u64 last_drawn_submission_id,
    Optional<RetainedVideoFrame> drawn_frame,
    sk_sp<SkImage> image)
{
    if (!skia_backend_context || last_drawn_submission_id == 0 || (!drawn_frame.has_value() && !image))
        return;
    auto& backend_context = *skia_backend_context;
    backend_context.defer_release_until_gpu_work_completes(
        last_drawn_submission_id,
        [drawn_frame = move(drawn_frame), image = move(image)]() mutable {
            // Release the GPU SkImage before dropping RetainedVideoFrame (which returns the surface to the decoder).
            image.reset();
            drawn_frame.clear();
        });
}

struct DisplayListRasterCache::VideoSinkImage {
    AK_ALLOC_WITH_KMALLOC;

    ~VideoSinkImage()
    {
        defer_release_video_frame_and_image(move(skia_backend_context), last_drawn_submission_id, move(drawn_frame), move(image));
    }

    u64 frame_id { 0 };
    // Drawing is recorded here but read by the GPU afterwards, so the frame stays held, and its surface's pixels
    // with it, until the GPU finishes the last submission that sampled it.
    Optional<RetainedVideoFrame> drawn_frame;
    RefPtr<Gfx::SkiaBackendContext> skia_backend_context;
    sk_sp<SkImage> image;
    Gfx::IntSize visible_size;
    u64 last_drawn_submission_id { 0 };
};

struct DisplayListRasterCache::TextBlob {
    AK_ALLOC_WITH_KMALLOC;

    TextBlob(ByteBuffer glyph_bytes, sk_sp<SkTextBlob> blob, size_t byte_size, MonotonicTime last_used)
        : glyph_bytes(move(glyph_bytes))
        , blob(move(blob))
        , byte_size(byte_size)
        , last_used(last_used)
    {
    }

    ByteBuffer glyph_bytes;
    sk_sp<SkTextBlob> blob;
    size_t byte_size { 0 };
    MonotonicTime last_used;
};

struct DisplayListRasterCache::ClipPath {
    AK_ALLOC_WITH_KMALLOC;

    explicit ClipPath(SkPath path)
        : path(move(path))
    {
    }

    SkPath path;
};

DisplayListRasterCache::DisplayListRasterCache() = default;

DisplayListRasterCache::~DisplayListRasterCache()
{
    m_image_frame_lru.clear();
    m_image_frame_cache_bytes = 0;
    m_image_frame_images.clear();
}

void DisplayListRasterCache::unlink_and_account_removed_image_frame(ImageFrameImage& entry)
{
    if (entry.lru_node.is_in_list())
        m_image_frame_lru.remove(entry);
    VERIFY(m_image_frame_cache_bytes >= entry.byte_size);
    m_image_frame_cache_bytes -= entry.byte_size;
    entry.byte_size = 0;
}

void DisplayListRasterCache::evict_image_frame_cache_to_fit(size_t bytes_needed, ImageFrameImage const* protected_entry)
{
    VERIFY(bytes_needed <= max_image_frame_cache_bytes);
    while (m_image_frame_cache_bytes > max_image_frame_cache_bytes - bytes_needed) {
        auto* oldest = m_image_frame_lru.first();
        if (!oldest || oldest == protected_entry)
            break;
        auto oldest_id = oldest->id;
        unlink_and_account_removed_image_frame(*static_cast<ImageFrameImage*>(oldest));
        m_image_frame_images.remove(oldest_id);
    }
}

void DisplayListRasterCache::forget_fonts(ReadonlySpan<u64> font_ids)
{
    if (font_ids.is_empty())
        return;
    HashTable<u64> forgotten_font_ids;
    for (auto id : font_ids)
        forgotten_font_ids.set(id);
    m_text_blobs.remove_all_matching([&](auto const& key, auto const& text_blob) {
        if (!forgotten_font_ids.contains(key.font_id))
            return false;
        m_text_blob_cache_bytes -= text_blob->byte_size;
        return true;
    });
}

void DisplayListRasterCache::forget_image_frames(ReadonlySpan<u64> image_frame_ids)
{
    // Filters retain the images of the image frames that they were made with.
    if (!image_frame_ids.is_empty())
        m_layer_image_filter_cache = nullptr;
    for (auto id : image_frame_ids) {
        if (auto it = m_image_frame_images.find(id); it != m_image_frame_images.end()) {
            unlink_and_account_removed_image_frame(*it->value);
            m_image_frame_images.remove(it);
        }
    }
}

void DisplayListRasterCache::forget_images()
{
    // Filters retain the images of the image frames that they were made with.
    if (!m_image_frame_images.is_empty())
        m_layer_image_filter_cache = nullptr;
    m_image_frame_lru.clear();
    m_image_frame_cache_bytes = 0;
    m_image_frame_images.clear();
    m_video_sink_images.clear();
}

DisplayListRasterCache::LayerImageFilterCache& DisplayListRasterCache::ensure_layer_image_filter_cache()
{
    if (!m_layer_image_filter_cache)
        m_layer_image_filter_cache = make<LayerImageFilterCache>();
    return *m_layer_image_filter_cache;
}

sk_sp<SkImageFilter> DisplayListRasterCache::layer_image_filter(ReplayLayer const& layer, Function<sk_sp<SkImageFilter>()> const& create)
{
    ReadonlyBytes filter_bytes { layer.filter_bytes, layer.filter_bytes_size };
    auto& entries = ensure_layer_image_filter_cache().entries;
    if (auto cached = entries.find(layer.filter_cache_key); cached != entries.end() && cached->value.filter_bytes.bytes() == filter_bytes)
        return cached->value.image_filter;
    auto image_filter = create();
    entries.set(layer.filter_cache_key, LayerImageFilterCache::Entry { MUST(ByteBuffer::copy(filter_bytes)), image_filter });
    return image_filter;
}

sk_sp<SkImageFilter> DisplayListRasterCache::backdrop_image_filter(ReplayLayer const& layer, Optional<Gfx::FloatRect> blur_edge, bool limited_to_region, Function<sk_sp<SkImageFilter>()> const& create)
{
    ReadonlyBytes filter_bytes { layer.backdrop_filter_bytes, layer.backdrop_filter_bytes_size };
    auto& entries = ensure_layer_image_filter_cache().backdrop_entries;
    if (auto cached = entries.find(layer.filter_cache_key); cached != entries.end()
        && cached->value.filter_bytes.bytes() == filter_bytes
        && cached->value.region == layer.backdrop_region
        && cached->value.blur_edge == blur_edge
        && cached->value.corner_radii == layer.backdrop_corner_radii
        && cached->value.base_color == layer.backdrop_base_color
        && cached->value.limited_to_region == limited_to_region)
        return cached->value.image_filter;
    auto image_filter = create();
    entries.set(layer.filter_cache_key, LayerImageFilterCache::BackdropEntry { MUST(ByteBuffer::copy(filter_bytes)), layer.backdrop_region, blur_edge, layer.backdrop_corner_radii, layer.backdrop_base_color, limited_to_region, image_filter });
    return image_filter;
}

void DisplayListRasterCache::keep_only_layer_filters(ReadonlySpan<u64> drawn_layer_filter_cache_keys)
{
    if (!m_layer_image_filter_cache)
        return;
    HashTable<u64> drawn;
    for (auto key : drawn_layer_filter_cache_keys)
        drawn.set(key);
    m_layer_image_filter_cache->entries.remove_all_matching([&](auto key, auto const&) { return !drawn.contains(key); });
    m_layer_image_filter_cache->backdrop_entries.remove_all_matching([&](auto key, auto const&) { return !drawn.contains(key); });
}

struct CreatedSkiaImage {
    sk_sp<SkImage> image;
#ifdef AK_OS_MACOS
    bool retains_iosurface { false };
#endif
};

static CreatedSkiaImage create_skia_image(Gfx::DecodedImageFrame const& frame, RefPtr<Gfx::SkiaBackendContext> const& skia_backend_context)
{
    if (skia_backend_context) {
        if (auto image = Gfx::sk_texture_image_sharing_pixels_of_decoded_image_frame(frame, *skia_backend_context)) {
#ifdef AK_OS_MACOS
            return { move(image), true };
#else
            return { move(image) };
#endif
        }
    }

    if (auto* gr_context = skia_backend_context ? skia_backend_context->sk_context() : nullptr) {
        // Borrow the decoded pixels strictly as a temporary upload source for TextureFromImage.
        auto upload_source = Gfx::sk_image_from_decoded_image_frame(frame);
        if (auto texture_image = SkImages::TextureFromImage(gr_context, upload_source.get(), skgpu::Mipmapped::kNo, skgpu::Budgeted::kYes))
            return { move(texture_image) };
    }

    // CPU raster fallback must own its pixel storage because ImageFrameImage does not retain a duplicate CPU frame.
    return { Gfx::tone_mapped_image(frame.color_space(), Gfx::sk_image_adopting_bitmap(frame.bitmap_sharing_pixels(), frame.color_space()), nullptr) };
}

sk_sp<SkImage> DisplayListRasterCache::image_for_image_frame(Gfx::DecodedImageFrame const& frame, ImageFrameResourceId id, RefPtr<Gfx::SkiaBackendContext> const& skia_backend_context, ImageRendition rendition)
{
    Gfx::DecodedImageFrame const* source_frame = &frame;
    if (rendition == ImageRendition::GainMap) {
        auto const* gain_map = frame.gain_map();
        if (!gain_map)
            return nullptr;
        source_frame = &gain_map->image;
    }

    auto const pixel_identity = frame.pixel_identity();
    auto const gain_map_pixel_identity = frame.gain_map() ? frame.gain_map()->image.pixel_identity() : 0;

    ImageFrameImage* cached = nullptr;
    if (auto it = m_image_frame_images.find(id.value()); it != m_image_frame_images.end()) {
        auto& existing = *it->value;
        if (existing.pixel_identity == pixel_identity
            && existing.gain_map_pixel_identity == gain_map_pixel_identity
            && existing.skia_backend_context.ptr() == skia_backend_context.ptr()) {
            cached = &existing;
        } else {
            unlink_and_account_removed_image_frame(existing);
            m_image_frame_images.remove(it);
        }
    }

    if (cached) {
        auto& cached_slot = rendition == ImageRendition::GainMap ? cached->gain_map_image : cached->image;
        if (cached_slot) {
            m_image_frame_lru.append(*cached);
            return cached_slot;
        }
    }

    auto const rendition_bytes = source_frame->size_in_bytes();
    auto created = create_skia_image(*source_frame, skia_backend_context);
    if (!created.image)
        return nullptr;

    // Giant images exceeding the cache budget bypass the cache without evicting the working set.
    if (rendition_bytes > max_image_frame_cache_bytes || (cached && cached->byte_size > max_image_frame_cache_bytes - rendition_bytes))
        return created.image;

    if (cached)
        m_image_frame_lru.append(*cached);
    evict_image_frame_cache_to_fit(rendition_bytes, cached);

    if (!cached) {
        auto entry = make<ImageFrameImage>(id.value(), pixel_identity, gain_map_pixel_identity, skia_backend_context);
        cached = entry.ptr();
        m_image_frame_images.set(id.value(), move(entry));
    }

    if (rendition == ImageRendition::GainMap)
        cached->gain_map_image = created.image;
    else
        cached->image = created.image;
#ifdef AK_OS_MACOS
    if (created.retains_iosurface && !cached->retained_iosurface_frame.has_value())
        cached->retained_iosurface_frame = frame;
#endif
    cached->byte_size += rendition_bytes;
    m_image_frame_cache_bytes += rendition_bytes;
    m_image_frame_lru.append(*cached);
    return created.image;
}

void DisplayListRasterCache::keep_only_video_sinks(ReadonlySpan<u64> drawn_video_sink_handles)
{
    m_video_sink_images.remove_all_matching([&](auto handle, auto const&) { return !drawn_video_sink_handles.contains_slow(handle); });
}

sk_sp<SkImage> DisplayListRasterCache::image_for_video_sink(Media::VideoSinkHandle handle, RetainedVideoFrame const& frame, RefPtr<Gfx::SkiaBackendContext> const& skia_backend_context, Gfx::IntSize& visible_size)
{
    auto& cached_image = *m_video_sink_images.ensure(handle.value(), [] { return make<VideoSinkImage>(); });
    auto cached_image_matches = [&] {
        if (!cached_image.image)
            return false;
        if (cached_image.skia_backend_context != skia_backend_context)
            return false;
        return cached_image.frame_id == frame.view().id;
    }();
    if (cached_image_matches) {
        cached_image.drawn_frame = frame;
        if (skia_backend_context)
            cached_image.last_drawn_submission_id = skia_backend_context->current_recording_submission_id();
        visible_size = cached_image.visible_size;
        return cached_image.image;
    }

    auto image = sk_image_from_video_frame(frame.view(), skia_backend_context);
    if (!image)
        return nullptr;

    defer_release_video_frame_and_image(
        move(cached_image.skia_backend_context),
        cached_image.last_drawn_submission_id,
        move(cached_image.drawn_frame),
        move(cached_image.image));
    cached_image.frame_id = frame.view().id;
    cached_image.drawn_frame = frame;
    cached_image.skia_backend_context = skia_backend_context;
    cached_image.image = image;
    cached_image.visible_size = size_of(frame.view());
    cached_image.last_drawn_submission_id = skia_backend_context ? skia_backend_context->current_recording_submission_id() : 0;
    visible_size = cached_image.visible_size;
    return image;
}

static u64 text_blob_glyph_hash(ReadonlySpan<DisplayListGlyph> glyphs)
{
    u64 hash = glyphs.size();
    for (auto const& glyph : glyphs) {
        u64 position = static_cast<u64>(bit_cast<u32>(glyph.position.x())) << 32 | bit_cast<u32>(glyph.position.y());
        hash = (hash ^ position) * 0x9e3779b97f4a7c15ULL;
        hash = (hash ^ glyph.glyph_id) * 0x9e3779b97f4a7c15ULL;
        hash ^= hash >> 32;
    }
    return hash;
}

static sk_sp<SkTextBlob> make_text_blob(Gfx::FFI::FontFacts const& font, float scale, ReadonlySpan<DisplayListGlyph> glyphs, FontSmoothing font_smoothing, bool uses_lcd_text)
{
    if (font.request.is_invisible)
        return nullptr;
    auto maybe_sk_font = skia_font(font, scale, uses_lcd_text);
    if (!maybe_sk_font.has_value())
        return nullptr;
    auto& sk_font = *maybe_sk_font;
    apply_font_smoothing(sk_font, font_smoothing);
    SkTextBlobBuilder builder;
    auto const& run = builder.allocRunPos(sk_font, glyphs.size());

    auto font_ascent = font.metrics.ascent;
    for (size_t i = 0; i < glyphs.size(); ++i) {
        run.glyphs[i] = glyphs[i].glyph_id;
        run.pos[i * 2] = glyphs[i].position.x() * scale;
        run.pos[i * 2 + 1] = (glyphs[i].position.y() + font_ascent) * scale;
    }
    return builder.make();
}

sk_sp<SkTextBlob> DisplayListRasterCache::text_blob(Gfx::FFI::FontFacts const& font, FontResourceId font_id, float scale, ReadonlySpan<DisplayListGlyph> glyphs, FontSmoothing font_smoothing, bool uses_lcd_text)
{
    constexpr size_t max_text_blob_cache_bytes = 4 * MiB;
    constexpr auto text_blob_idle_duration = AK::Duration::from_milliseconds(250);

    ReadonlyBytes glyph_bytes { reinterpret_cast<u8 const*>(glyphs.data()), glyphs.size() * sizeof(DisplayListGlyph) };
    TextBlobCacheKey key { font_id.value(), bit_cast<u32>(scale), font_smoothing, uses_lcd_text, text_blob_glyph_hash(glyphs) };
    auto now = MonotonicTime::now();

    if (auto cached = m_text_blobs.find(key); cached != m_text_blobs.end()) {
        auto& text_blob = *cached->value;
        if (text_blob.glyph_bytes.bytes() == glyph_bytes) {
            text_blob.last_used = now;
            return text_blob.blob;
        }
        m_text_blob_cache_bytes -= text_blob.byte_size;
        m_text_blobs.remove(cached);
    }

    auto blob = make_text_blob(font, scale, glyphs, font_smoothing, uses_lcd_text);
    if (!blob)
        return nullptr;

    auto byte_size = glyphs.size() * 24 + 256;
    if (m_text_blob_cache_bytes + byte_size > max_text_blob_cache_bytes) {
        if (now - m_text_blob_cache_sweep_time < text_blob_idle_duration)
            return blob;
        m_text_blob_cache_sweep_time = now;
        m_text_blobs.remove_all_matching([&](auto const&, auto const& text_blob) {
            if (now - text_blob->last_used < text_blob_idle_duration)
                return false;
            m_text_blob_cache_bytes -= text_blob->byte_size;
            return true;
        });
        if (m_text_blob_cache_bytes + byte_size > max_text_blob_cache_bytes)
            return blob;
    }

    m_text_blob_cache_bytes += byte_size;
    m_text_blobs.set(key, make<TextBlob>(MUST(ByteBuffer::copy(glyph_bytes)), blob, byte_size, now));
    return blob;
}

SkPath DisplayListRasterCache::clip_path(u64 path_identity, Gfx::PathData const& path)
{
    return m_clip_paths.ensure(path_identity, [&] { return make<ClipPath>(Gfx::to_skia_path(path)); })->path;
}

void DisplayListRasterCache::keep_only_clip_paths(ReadonlySpan<u64> drawn_path_identities)
{
    if (m_clip_paths.is_empty())
        return;
    HashTable<u64> drawn;
    for (auto identity : drawn_path_identities)
        drawn.set(identity);
    m_clip_paths.remove_all_matching([&](auto identity, auto const&) { return !drawn.contains(identity); });
}

}
