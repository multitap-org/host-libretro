// Checks LibretroCoreInfo::error_code: each way libretro_host_peek_core can
// refuse a file gets its own code (a path too long, a file the OS can't load,
// a missing retro_* symbol, another libretro API version; "already loaded" is
// in peek_loaded_test), `error` keeps its English text, and every code has a
// key and English words, the key read back by libretro_core_error_from_key.
//
// Usage: host_libretro_peek_errors_test <test core> <core missing a symbol>
//        <core with another API version> <file that isn't a library> <path that doesn't exist>
// Exit code 0 = all checks passed. Each failure is printed.

#include <cstdio>
#include <cstring>
#include <string>

#include "libretro_host.h"

static int g_failures = 0;

static void check(bool condition, const char* what)
{
    if (!condition)
    {
        std::printf("FAIL %s\n", what);
        g_failures++;
    }
}

// Peeks `path` and checks the result, the code and that `error` is set with it.
static void check_peek(const char* path, LibretroCoreError expected, const char* what)
{
    LibretroCoreInfo info = {};
    bool peeked = libretro_host_peek_core(path, &info);
    std::printf("peek %s: %s (%s)\n", what, peeked ? "usable" : info.error, libretro_core_error_key(info.error_code));
    check(peeked == (expected == LibretroCoreError::none), what);
    check(info.error_code == expected, what);
    check((info.error[0] == '\0') == (expected == LibretroCoreError::none), what);
}

static void check_keys()
{
    static const LibretroCoreError ALL[] = {
        LibretroCoreError::path_too_long, LibretroCoreError::already_loaded, LibretroCoreError::cant_load,
        LibretroCoreError::missing_symbol, LibretroCoreError::api_version, LibretroCoreError::crashed,
        LibretroCoreError::unknown,
    };
    check(libretro_core_error_key(LibretroCoreError::none)[0] == '\0', "none has no key");
    check(libretro_core_error_english(LibretroCoreError::none)[0] == '\0', "none has no words");
    check(libretro_core_error_from_key("") == LibretroCoreError::none, "\"\" reads as none");
    check(libretro_core_error_from_key(nullptr) == LibretroCoreError::none, "nullptr reads as none");
    check(libretro_core_error_from_key("core_error_from_the_future") == LibretroCoreError::unknown,
          "a key this version doesn't have reads as unknown");
    check(std::strcmp(libretro_core_error_key(LibretroCoreError::missing_symbol), "core_error_missing_symbol") == 0,
          "keys are core_error_<name>");
    for (LibretroCoreError error : ALL)
    {
        const char* key = libretro_core_error_key(error);
        check(std::strncmp(key, "core_error_", 11) == 0, "each reason's key starts with core_error_");
        check(libretro_core_error_english(error)[0] != '\0', "each reason has English words");
        check(libretro_core_error_from_key(key) == error, "each key reads back as its reason");
        for (LibretroCoreError other : ALL)
        {
            check(other == error || std::strcmp(key, libretro_core_error_key(other)) != 0, "keys are distinct");
        }
    }
}

int main(int argc, char** argv)
{
    if (argc != 6)
    {
        std::printf("usage: %s <test core> <missing symbol> <api version> <not a library> <no such file>\n", argv[0]);
        return 2;
    }
    check_peek(argv[1], LibretroCoreError::none, "the test core");
    check_peek(argv[2], LibretroCoreError::missing_symbol, "a core missing retro_run");
    check_peek(argv[3], LibretroCoreError::api_version, "a core with another API version");
    check_peek(argv[4], LibretroCoreError::cant_load, "a file that isn't a library");
    check_peek(argv[5], LibretroCoreError::cant_load, "a file that doesn't exist");
    std::string long_path(LIBRETRO_PATH_MAX + 16, 'a');
    check_peek(long_path.c_str(), LibretroCoreError::path_too_long, "a path too long");
    check_keys();

    if (g_failures == 0)
    {
        std::printf("peek errors: all checks passed\n");
        return 0;
    }
    std::printf("peek errors: %d check(s) failed\n", g_failures);
    return 1;
}
