// Checks that a save or savestate the user can't read (save-permission: no
// permission on the file or on its folder) is not taken for a new game or an
// empty slot: the game runs, the host says so (libretro_host_save_unreadable,
// libretro_host_state_unreadable) and never writes over the game's save; a
// savestate slot, which the player saves himself, can be saved over.
// POSIX only (chmod), and skipped as root (root reads anything).
//
// Usage: host_libretro_save_permission_test <test core> <scratch folder>
// Exit code 0 = all checks passed. Each failure is printed.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

#include "host_fs.h"
#include "host_log.h"
#include "libretro_host.h"
#include "libretro_host_internal.h"
#include "test_check.h"

// Is the file at `path` exactly `size` bytes of `expected`?
static bool file_is(const std::string* path, const uint8_t* expected, size_t size)
{
    uint8_t* data = nullptr;
    size_t read = 0;
    if (!host_fs_read_file(path->c_str(), &data, &read))
    {
        return false;
    }
    bool same = read == size && std::memcmp(data, expected, size) == 0;
    delete[] data;
    return same;
}

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::printf("FAIL usage: host_libretro_save_permission_test <test core> <scratch folder>\n");
        return 1;
    }
    if (geteuid() == 0)
    {
        std::printf("save permission: all checks passed (skipped: running as root)\n");
        return 0;
    }
    host_log_set_min_level(LogLevel::warning);
    std::string scratch = argv[2];
    std::string saves = scratch + "/saves";
    std::string states = scratch + "/states";
    // Without content the game is named after the core: <core>/<core>.srm.
    char core_name[256] = {};
    check(libretro_core_short_name(argv[1], core_name, sizeof(core_name)), "the core's short name");
    std::string save_folder = saves + "/" + core_name;
    std::string state_folder = states + "/" + core_name;
    // An earlier run that failed may have left a folder closed.
    chmod(save_folder.c_str(), 0700);
    chmod(state_folder.c_str(), 0700);
    host_fs_make_directories(save_folder.c_str());
    host_fs_make_directories(state_folder.c_str());
    std::string srm = save_folder + "/" + core_name + ".srm";
    host_fs_remove_file(srm.c_str());

    LibretroHost* host = new LibretroHost{};
    LibretroHostConfig config;
    config.saves_directory = saves.c_str();
    config.states_directory = states.c_str();
    check(libretro_host_load_core(host, argv[1], &config) && libretro_host_load_game(host, nullptr), "test core loaded");
    check(!libretro_host_save_unreadable(host), "no save yet: a new game, nothing unreadable");
    char state_path[LIBRETRO_PATH_MAX] = {};
    check(libretro_host_state_path(host, 1, state_path, sizeof(state_path)) && libretro_host_save_state(host, 1),
          "slot 1 saved");
    std::string state = state_path;
    check(!libretro_host_load_state(host, 2) && !libretro_host_state_unreadable(host, 2),
          "a missing slot is empty, not unreadable");
    libretro_host_unload_game(host);
    check(!host_fs_exists(srm.c_str()), "a game that never saved leaves no file");
    check(libretro_host_load_game(host, nullptr), "the game again");
    size_t size = 0;
    uint8_t* memory = static_cast<uint8_t*>(libretro_host_memory_region(host, RETRO_MEMORY_SAVE_RAM, &size));
    check(memory != nullptr && size > 0, "the core has save RAM");
    memory[0] = static_cast<uint8_t>(memory[0] + 1u);
    libretro_host_unload_game(host);
    check(host_fs_exists(srm.c_str()), "the save RAM was written at unload");
    check(host_fs_set_mtime(srm.c_str(), 1700000000) && libretro_host_load_game(host, nullptr), "and again");
    libretro_host_unload_game(host);
    uint64_t bytes = 0;
    uint64_t modified = 0;
    check(host_fs_file_info(srm.c_str(), &bytes, &modified) && modified == 1700000000, "an unchanged save keeps its date");
    check(libretro_host_load_game(host, nullptr), "and once more");
    host_fs_remove_file(srm.c_str());
    libretro_host_unload_game(host);
    check(host_fs_exists(srm.c_str()), "one that went away while it ran is written again");

    // The player's save, then its folder closed.
    uint8_t kept[32];
    for (uint32_t i = 0; i < sizeof(kept); i++)
    {
        kept[i] = static_cast<uint8_t>(0xA0 + i);
    }
    check(host_fs_write_file(srm.c_str(), kept, sizeof(kept)), "the player's save written");
    chmod(save_folder.c_str(), 0);
    check(libretro_host_load_game(host, nullptr), "the game loads with its save folder closed");
    check(libretro_host_save_unreadable(host), "a save in a folder that can't be entered is unreadable, not new");
    libretro_host_unload_game(host);
    chmod(save_folder.c_str(), 0700);
    check(file_is(&srm, kept, sizeof(kept)), "the unreadable save was never written over");

    // The save file itself without read permission.
    chmod(srm.c_str(), 0);
    check(libretro_host_load_game(host, nullptr), "the game loads with its save unreadable");
    check(libretro_host_save_unreadable(host), "a save without read permission is unreadable");
    libretro_host_unload_game(host);
    chmod(srm.c_str(), 0600);
    check(file_is(&srm, kept, sizeof(kept)), "and it was never written over");

    // A savestate without read permission: not loaded, but the player may save over it.
    check(libretro_host_load_game(host, nullptr), "the game loads again");
    check(!libretro_host_save_unreadable(host), "the save reads again");
    chmod(state.c_str(), 0);
    check(!libretro_host_load_state(host, 1) && libretro_host_state_unreadable(host, 1),
          "an unreadable slot is not loaded and is said unreadable, not empty");
    check(libretro_host_save_state(host, 1) && !libretro_host_state_unreadable(host, 1),
          "an unreadable slot is saved over, and is unreadable no more");
    check(libretro_host_load_state(host, 1), "and the new state loads");
    chmod(state.c_str(), 0);
    check(libretro_host_save_state(host, 1) && libretro_host_load_state(host, 1),
          "saved over without a load before it too");

    // The states folder closed: a slot there is unreadable, not empty.
    chmod(state_folder.c_str(), 0);
    check(!libretro_host_load_state(host, 3) && libretro_host_state_unreadable(host, 3),
          "a slot in a folder that can't be entered is unreadable, not empty");
    check(!libretro_host_save_state(host, 3) && libretro_host_state_unreadable(host, 3),
          "nor can it be saved: it says unreadable");
    chmod(state_folder.c_str(), 0700);
    libretro_host_unload_game(host);

    check(libretro_host_load_game(host, nullptr), "the next game");
    check(!libretro_host_state_unreadable(host, 3) && libretro_host_load_state(host, 1),
          "a new game forgets slot 3, and slot 1 loads");
    libretro_host_unload_game(host);

    libretro_host_unload_core(host);
    delete host;
    return test_result("save permission");
}
