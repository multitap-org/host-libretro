// A core linked into the program (libretro_linked_core.h): the test core is
// compiled into this executable, registered under a file name, and then
// loaded, peeked and run through the normal host API by a path that doesn't
// exist on disk (only the file name matters). It is there twice, as for two of
// the link cable's consoles: each copy has variables of its own.
//
// Exit code 0 = all checks passed. Each failure is printed.

#include <cstdint>
#include <cstring>

#include "dynamic_library.h"
#include "libretro.h"
#include "libretro_host.h"
#include "libretro_linked_core.h"
#include "test_check.h"

// The two copies at once, one run for more frames than the other: with
// variables in common, their RAM (it follows their frames) would be the same.
static void check_two_consoles()
{
    check(libretro_linked_core_consoles() == 2, "two consoles");
    check(std::strcmp(libretro_linked_core_file(1), "test_core_libretro.so") == 0, "console 1 is the core's own name");
    check(std::strcmp(libretro_linked_core_file(2), "console2_test_core_libretro.so") == 0, "console 2 has its own name");
    check(libretro_linked_core_file(0) == nullptr && libretro_linked_core_file(3) == nullptr, "no other console");

    LibretroHost* hosts[2] = {new LibretroHost{}, new LibretroHost{}};
    LibretroHostConfig config = {};
    bool loaded = true;
    for (uint32_t i = 0; i < 2; i++)
    {
        loaded = loaded && libretro_host_load_core(hosts[i], libretro_linked_core_file(i + 1), &config) &&
                 libretro_host_load_game(hosts[i], nullptr);
    }
    check(loaded, "load both copies");
    check(hosts[0]->core.library.handle != hosts[1]->core.library.handle, "they are two libraries");
    for (int i = 0; loaded && i < 5; i++)
    {
        libretro_host_run_frame(hosts[0]);
        if (i < 2)
        {
            libretro_host_run_frame(hosts[1]);
        }
    }
    const uint8_t* ram[2] = {};
    size_t size[2] = {};
    bool read = loaded && libretro_host_memory(hosts[0], RETRO_MEMORY_SYSTEM_RAM, &ram[0], &size[0]) &&
                libretro_host_memory(hosts[1], RETRO_MEMORY_SYSTEM_RAM, &ram[1], &size[1]);
    check(read && size[0] == size[1] && ram[0] != ram[1], "each has its RAM");
    check(read && std::memcmp(ram[0], ram[1], size[0]) != 0, "and its own frames");
    for (uint32_t i = 0; i < 2; i++)
    {
        libretro_host_unload_game(hosts[i]);
        libretro_host_unload_core(hosts[i]);
        delete hosts[i];
    }
}

int main()
{
    const char* path = "/no/such/folder/test_core_libretro.so";
    libretro_linked_core_register("test_core_libretro.so");

    check(!dynamic_library_is_loaded(path), "not loaded before opening");

    LibretroCoreInfo info = {};
    check(libretro_host_peek_core(path, &info), "peek the linked core");
    check(info.supports_no_game, "peek: it says it runs without a game");

    // ~20 KB of path buffers: on the heap.
    LibretroHost* host = new LibretroHost{};
    LibretroHostConfig config = {};
    bool loaded = libretro_host_load_core(host, path, &config) && libretro_host_load_game(host, nullptr);
    check(loaded, "load the linked core");
    check(dynamic_library_is_loaded(path), "loaded while open");
    LibretroCoreInfo again = {};
    check(!libretro_host_peek_core(path, &again) && again.already_loaded, "peek refused while it runs");
    for (int i = 0; loaded && i < 3; i++)
    {
        check(libretro_host_run_frame(host), "run a frame");
    }
    libretro_host_unload_game(host);
    libretro_host_unload_core(host);
    delete host;

    check(!dynamic_library_is_loaded(path), "not loaded after unloading");
    DynamicLibrary other = {};
    check(!dynamic_library_open(&other, "/no/such/folder/other_libretro.so"), "another file name isn't linked");

    check_two_consoles();

    return test_result("linked core");
}
