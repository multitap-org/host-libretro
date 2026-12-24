// The core's frame kept in our own buffer: converting each pixel format, storing a
// frame, making the core's numbers safe, and checking its map of views.

#include "libretro_video.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>

// Expands an N-bit channel to 8 bits by repeating its top bits, so full
// intensity maps to 255 (not 248) and black stays 0.
static uint32_t expand_5_bits(uint32_t value)
{
    return (value << 3) | (value >> 2);
}

static uint32_t expand_6_bits(uint32_t value)
{
    return (value << 2) | (value >> 4);
}

static constexpr uint32_t ALPHA_OPAQUE = 0xFF000000u;

// Pixel x of a converted row (memcpy: no alignment or aliasing assumptions;
// compilers turn it into a plain store).
static void store_pixel(uint8_t* row, unsigned x, uint32_t pixel)
{
    std::memcpy(row + x * 4u, &pixel, sizeof(pixel));
}

static void convert_row_xrgb8888(uint8_t* destination, const uint8_t* source, unsigned width)
{
    for (unsigned x = 0; x < width; x++)
    {
        uint32_t pixel = 0;
        std::memcpy(&pixel, source + x * 4u, sizeof(pixel));   // memcpy: the core's rows need not be 4-byte aligned
        store_pixel(destination, x, pixel | ALPHA_OPAQUE);
    }
}

static void convert_row_rgb565(uint8_t* destination, const uint8_t* source, unsigned width)
{
    for (unsigned x = 0; x < width; x++)
    {
        uint16_t pixel = 0;
        std::memcpy(&pixel, source + x * 2u, sizeof(pixel));
        uint32_t red   = expand_5_bits((pixel >> 11) & 0x1Fu);
        uint32_t green = expand_6_bits((pixel >> 5) & 0x3Fu);
        uint32_t blue  = expand_5_bits(pixel & 0x1Fu);
        store_pixel(destination, x, ALPHA_OPAQUE | (red << 16) | (green << 8) | blue);
    }
}

static void convert_row_0rgb1555(uint8_t* destination, const uint8_t* source, unsigned width)
{
    for (unsigned x = 0; x < width; x++)
    {
        uint16_t pixel = 0;
        std::memcpy(&pixel, source + x * 2u, sizeof(pixel));
        uint32_t red   = expand_5_bits((pixel >> 10) & 0x1Fu);
        uint32_t green = expand_5_bits((pixel >> 5) & 0x1Fu);
        uint32_t blue  = expand_5_bits(pixel & 0x1Fu);
        store_pixel(destination, x, ALPHA_OPAQUE | (red << 16) | (green << 8) | blue);
    }
}

// 4 for XRGB8888, 2 for RGB565 / 0RGB1555, 0 for anything else.
static unsigned bytes_per_pixel(retro_pixel_format format)
{
    switch (format)
    {
        case RETRO_PIXEL_FORMAT_XRGB8888: return 4;
        case RETRO_PIXEL_FORMAT_RGB565:   return 2;
        case RETRO_PIXEL_FORMAT_0RGB1555: return 2;
        default:                          return 0;
    }
}

bool libretro_video_store_frame(LibretroVideoFrame* frame, const void* source, unsigned width, unsigned height,
                                size_t source_pitch, retro_pixel_format format, bool native)
{
    size_t source_bytes_per_pixel = bytes_per_pixel(format);
    if (source_bytes_per_pixel == 0)
    {
        return false;
    }

    // A row in the core's buffer can't be shorter than the pixels it holds; reading
    // with such a pitch would run past the end of the core's buffer.
    size_t source_row_bytes = static_cast<size_t>(width) * source_bytes_per_pixel;
    if (width == 0 || height == 0 || source_pitch < source_row_bytes)
    {
        return false;
    }
    // Width and height are the core's: bound them before they size a buffer.
    if (width > LIBRETRO_VIDEO_MAX_SIDE || height > LIBRETRO_VIDEO_MAX_SIDE)
    {
        return false;
    }

    size_t stored_bytes_per_pixel = native ? source_bytes_per_pixel : 4u;
    size_t row_bytes = static_cast<size_t>(width) * stored_bytes_per_pixel;
    size_t needed = row_bytes * static_cast<size_t>(height);
    if (needed > frame->capacity_bytes)
    {
        uint8_t* bigger = new (std::nothrow) uint8_t[needed];
        if (bigger == nullptr)
        {
            return false;
        }
        delete[] frame->pixels;
        frame->pixels = bigger;
        frame->capacity_bytes = needed;
    }

    const uint8_t* source_bytes = static_cast<const uint8_t*>(source);
    if (native)
    {
        // Only the padding at the end of each row goes; one copy if there is none.
        if (source_pitch == row_bytes)
        {
            std::memcpy(frame->pixels, source_bytes, needed);
        }
        else
        {
            for (unsigned y = 0; y < height; y++)
            {
                std::memcpy(frame->pixels + static_cast<size_t>(y) * row_bytes,
                            source_bytes + static_cast<size_t>(y) * source_pitch, row_bytes);
            }
        }
    }
    else
    {
        for (unsigned y = 0; y < height; y++)
        {
            const uint8_t* source_row = source_bytes + static_cast<size_t>(y) * source_pitch;
            uint8_t* destination_row = frame->pixels + static_cast<size_t>(y) * row_bytes;

            switch (format)
            {
                case RETRO_PIXEL_FORMAT_XRGB8888: convert_row_xrgb8888(destination_row, source_row, width); break;
                case RETRO_PIXEL_FORMAT_RGB565:   convert_row_rgb565(destination_row, source_row, width);   break;
                case RETRO_PIXEL_FORMAT_0RGB1555: convert_row_0rgb1555(destination_row, source_row, width); break;
                default: break;
            }
        }
    }

    frame->width = width;
    frame->height = height;
    frame->format = native ? format : RETRO_PIXEL_FORMAT_XRGB8888;
    frame->bytes_per_pixel = static_cast<unsigned>(stored_bytes_per_pixel);
    frame->serial++;
    return true;
}

static unsigned clamp_side(unsigned side)
{
    return side > LIBRETRO_VIDEO_MAX_SIDE ? LIBRETRO_VIDEO_MAX_SIDE : side;
}

// NaN, infinity and negative numbers all become 0 ("no value").
static double finite_or_zero(double value)
{
    return (std::isfinite(value) && value > 0.0) ? value : 0.0;
}

void libretro_av_info_sanitize(retro_system_av_info* info)
{
    info->geometry.base_width  = clamp_side(info->geometry.base_width);
    info->geometry.base_height = clamp_side(info->geometry.base_height);
    info->geometry.max_width   = clamp_side(info->geometry.max_width);
    info->geometry.max_height  = clamp_side(info->geometry.max_height);
    info->geometry.aspect_ratio = static_cast<float>(finite_or_zero(static_cast<double>(info->geometry.aspect_ratio)));
    info->timing.fps         = finite_or_zero(info->timing.fps);
    info->timing.sample_rate = finite_or_zero(info->timing.sample_rate);
}

void libretro_video_free(LibretroVideoFrame* frame)
{
    delete[] frame->pixels;
    *frame = LibretroVideoFrame{};
}

bool libretro_video_views_check(const retro_video_views* map, LibretroVideoViews* out, char* why, size_t why_size)
{
    if (map->num_views == 0)
    {
        *out = LibretroVideoViews{};
        return true;
    }
    if (map->num_views > RETRO_VIDEO_VIEWS_MAX || map->views == nullptr)
    {
        std::snprintf(why, why_size, "%u views (1 to %u, and a list)", map->num_views, RETRO_VIDEO_VIEWS_MAX);
        return false;
    }
    // Per screen: how many views of each eye it has, and their size.
    unsigned none[RETRO_VIDEO_VIEWS_MAX] = {};
    unsigned left[RETRO_VIDEO_VIEWS_MAX] = {};
    unsigned right[RETRO_VIDEO_VIEWS_MAX] = {};
    unsigned eye_width[RETRO_VIDEO_VIEWS_MAX] = {};
    unsigned eye_height[RETRO_VIDEO_VIEWS_MAX] = {};
    unsigned screens = 0;
    for (unsigned i = 0; i < map->num_views; i++)
    {
        const retro_video_view* view = &map->views[i];
        if (view->width == 0 || view->height == 0 || view->width > LIBRETRO_VIDEO_MAX_SIDE || view->height > LIBRETRO_VIDEO_MAX_SIDE
            || view->x > LIBRETRO_VIDEO_MAX_SIDE || view->y > LIBRETRO_VIDEO_MAX_SIDE)
        {
            std::snprintf(why, why_size, "view %u: %ux%u at %u,%u", i, view->width, view->height, view->x, view->y);
            return false;
        }
        if (view->screen >= RETRO_VIDEO_VIEWS_MAX)
        {
            std::snprintf(why, why_size, "view %u: screen %u", i, view->screen);
            return false;
        }
        // NaN fails both comparisons: refused too.
        if (view->aspect_ratio > 0.0f && !(view->aspect_ratio >= 0.01f && view->aspect_ratio <= 100.0f))
        {
            std::snprintf(why, why_size, "view %u: aspect %.4f", i, static_cast<double>(view->aspect_ratio));
            return false;
        }
        if (!(view->aspect_ratio > 0.0f) && !(view->aspect_ratio <= 0.0f))
        {
            std::snprintf(why, why_size, "view %u: aspect is not a number", i);
            return false;
        }
        if (view->eye == RETRO_VIDEO_VIEW_EYE_NONE)
        {
            none[view->screen]++;
        }
        else if (view->eye == RETRO_VIDEO_VIEW_EYE_LEFT || view->eye == RETRO_VIDEO_VIEW_EYE_RIGHT)
        {
            unsigned* count = view->eye == RETRO_VIDEO_VIEW_EYE_LEFT ? left : right;
            count[view->screen]++;
            if (eye_width[view->screen] == 0)
            {
                eye_width[view->screen] = view->width;
                eye_height[view->screen] = view->height;
            }
            else if (eye_width[view->screen] != view->width || eye_height[view->screen] != view->height)
            {
                std::snprintf(why, why_size, "screen %u: its two eyes differ in size", view->screen);
                return false;
            }
        }
        else
        {
            std::snprintf(why, why_size, "view %u: eye %u", i, view->eye);
            return false;
        }
        if (view->screen + 1 > screens)
        {
            screens = view->screen + 1;
        }
    }
    // Screens number from 0 with no gaps; each one is one NONE view or one LEFT + one RIGHT.
    for (unsigned s = 0; s < screens; s++)
    {
        bool mono = none[s] == 1 && left[s] == 0 && right[s] == 0;
        bool stereo = none[s] == 0 && left[s] == 1 && right[s] == 1;
        if (!mono && !stereo)
        {
            std::snprintf(why, why_size, "screen %u: %u plain, %u left, %u right views", s, none[s], left[s], right[s]);
            return false;
        }
    }
    out->count = map->num_views;
    for (unsigned i = 0; i < map->num_views; i++)
    {
        out->view[i] = map->views[i];
    }
    return true;
}

bool libretro_video_views_fit(const LibretroVideoViews* views, unsigned width, unsigned height)
{
    for (unsigned i = 0; i < views->count; i++)
    {
        const retro_video_view* view = &views->view[i];
        if (view->x + view->width > width || view->y + view->height > height)
        {
            return false;
        }
    }
    return true;
}
