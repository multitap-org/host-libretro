// Checks the video views map (RETRO_ENVIRONMENT_SET_VIDEO_VIEWS):
// libretro_video_views_check against libretro.h's rules, and
// libretro_video_views_fit against a frame's size.
//
// Exit code 0 = all checks passed. Each failure is printed.

#include <cmath>
#include <cstdio>

#include "libretro_video.h"

static int g_failures = 0;

static void check(bool condition, const char* what)
{
    if (!condition)
    {
        std::printf("FAIL %s\n", what);
        g_failures++;
    }
}

// A DS's two screens stacked at 2x: TOP 0,0 and BOTTOM 0,384, 512 x 384 each.
static void ds(retro_video_view* views)
{
    views[0] = {0, 0, 512, 384, 0, RETRO_VIDEO_VIEW_EYE_NONE, 0.0f};
    views[1] = {0, 384, 512, 384, 1, RETRO_VIDEO_VIEW_EYE_NONE, 4.0f / 3.0f};
}

static bool accepts(const retro_video_view* views, unsigned count, LibretroVideoViews* out)
{
    retro_video_views map = {};
    map.views = views;
    map.num_views = count;
    char why[128] = {};
    return libretro_video_views_check(&map, out, why, sizeof(why));
}

int main()
{
    retro_video_view views[RETRO_VIDEO_VIEWS_MAX] = {};
    LibretroVideoViews out = {};

    ds(views);
    check(accepts(views, 2, &out) && out.count == 2 && out.view[1].y == 384, "a DS map is accepted and copied");
    check(libretro_video_views_fit(&out, 512, 768), "it fits the 512 x 768 frame");
    check(!libretro_video_views_fit(&out, 512, 700), "not a shorter one (that frame is shown packed)");

    check(accepts(views, 0, &out) && out.count == 0, "0 views clears the map");

    ds(views);
    accepts(views, 2, &out);
    views[1].screen = 2;
    check(!accepts(views, 2, &out) && out.count == 2, "a gap in the screens' numbers is refused, the old map stays");

    ds(views);
    views[1].width = 0;
    check(!accepts(views, 2, &out), "a view with no width is refused");

    ds(views);
    views[0].aspect_ratio = 200.0f;
    check(!accepts(views, 2, &out), "an aspect above 100 is refused");
    views[0].aspect_ratio = std::nanf("");
    check(!accepts(views, 2, &out), "a NaN aspect is refused");
    views[0].aspect_ratio = -1.0f;
    check(accepts(views, 2, &out), "an aspect at or below 0 means width / height");

    ds(views);
    views[1].screen = 0;
    check(!accepts(views, 2, &out), "two plain views of one screen are refused");

    // Stereo: one LEFT and one RIGHT of equal size on screen 0.
    views[0] = {0, 0, 400, 240, 0, RETRO_VIDEO_VIEW_EYE_LEFT, 0.0f};
    views[1] = {400, 0, 400, 240, 0, RETRO_VIDEO_VIEW_EYE_RIGHT, 0.0f};
    check(accepts(views, 2, &out), "a left / right pair is accepted");
    views[1].width = 300;
    check(!accepts(views, 2, &out), "eyes of different sizes are refused");
    views[1] = {400, 0, 400, 240, 0, 7, 0.0f};
    check(!accepts(views, 2, &out), "an unknown eye is refused");

    retro_video_views none = {};
    none.num_views = 3;
    char why[128] = {};
    check(!libretro_video_views_check(&none, &out, why, sizeof(why)), "views missing for a count above 0");

    if (g_failures > 0)
    {
        std::printf("video views: %d checks failed\n", g_failures);
        return 1;
    }
    std::printf("video views: all checks passed\n");
    return 0;
}
