// Checks that the host refuses to peek a core whose library is already loaded,
// however its path is spelled (fix for review 2026-11-12, fix 1): peeking the
// running core would call retro_set_environment a second time on it. And that
// a second host refuses to load it (core-reload, 2026-12-01), with the code
// already_loaded, until the first unloads it.
//
// Usage: host_libretro_peek_loaded_test <core> <same core, other spelling>...
//   1. load <core> in a host and run a few frames;
//   2. peek every other spelling: must fail with already_loaded;
//   3. load every spelling in a second host: must fail with already_loaded;
//   4. the loaded core must still run frames;
//   5. after unloading, peeking those spellings works again, and so does
//      loading them in the second host, one after the other;
//   6. a library still in memory that no host has open is peeked, and the
//      answer says that it may be an older file's (maybe_old).
//
// Exit code 0 = all checks passed. Each failure is printed.

#include <cstdio>

#include "dynamic_library.h"
#include "libretro_host.h"
#include "test_check.h"

static void check(bool condition, const char* what, const char* detail)
{
    if (!condition)
    {
        std::printf("FAIL %s (%s)\n", what, detail);
        g_test_failures++;
    }
}

static bool run_frames(LibretroHost* host, int count)
{
    for (int i = 0; i < count; i++)
    {
        if (!libretro_host_run_frame(host))
        {
            return false;
        }
    }
    return true;
}

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::printf("usage: %s <core> <other spelling of the same core>...\n", argv[0]);
        return 2;
    }

    // ~20 KB of path buffers: on the heap.
    LibretroHost* host = new LibretroHost{};
    LibretroHostConfig config = {};
    bool loaded = libretro_host_load_core(host, argv[1], &config) && libretro_host_load_game(host, nullptr);
    check(loaded, "load the core", argv[1]);
    check(loaded && run_frames(host, 5), "run frames before peeking", argv[1]);

    for (int i = 2; i < argc; i++)
    {
        LibretroCoreInfo info = {};
        bool peeked = libretro_host_peek_core(argv[i], &info);
        check(!peeked, "peek of a loaded core refused", argv[i]);
        check(info.already_loaded, "refusal says already_loaded", argv[i]);
        check(info.error_code == LibretroCoreError::already_loaded, "refusal's code is already_loaded", argv[i]);
        std::printf("peek %s while loaded: %s\n", argv[i], peeked ? "allowed" : info.error);
    }

    LibretroHost* second = new LibretroHost{};
    for (int i = 1; i < argc; i++)
    {
        bool again = libretro_host_load_core(second, argv[i], &config);
        check(!again, "a second host's load of a loaded core refused", argv[i]);
        check(second->load_error == LibretroCoreError::already_loaded, "its load_error is already_loaded", argv[i]);
        check(second->core.library.handle == nullptr, "and it holds nothing", argv[i]);
        if (again)
        {
            libretro_host_unload_core(second);
        }
    }

    check(loaded && run_frames(host, 5), "the loaded core still runs frames after the refused peeks and loads", argv[1]);

    libretro_host_unload_core(host);
    delete host;

    for (int i = 1; i < argc; i++)
    {
        bool again = libretro_host_load_core(second, argv[i], &config);
        check(again && second->load_error == LibretroCoreError::none, "after the unload, a second host loads it",
              argv[i]);
        libretro_host_unload_core(second);
    }
    delete second;

    for (int i = 1; i < argc; i++)
    {
        LibretroCoreInfo info = {};
        bool peeked = libretro_host_peek_core(argv[i], &info);
        check(peeked && !info.already_loaded && !info.maybe_old, "peek after unload works", argv[i]);
        check(info.error_code == LibretroCoreError::none, "a usable core's code is none", argv[i]);
        std::printf("peek %s after unload: %s\n", argv[i], peeked ? info.name : info.error);
    }

    DynamicLibrary stays;
    check(dynamic_library_open(&stays, argv[1]), "keep the library in memory", argv[1]);
    LibretroCoreInfo info = {};
    check(libretro_host_peek_core(argv[1], &info) && info.maybe_old, "a library that stayed is peeked, and told", argv[1]);
    dynamic_library_close(&stays);

    return test_result("peek loaded");
}
