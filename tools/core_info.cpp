// libretro_core_info: loads a libretro core (and optionally content) through
// host-libretro, logs every environment call, prints system and AV info,
// optionally runs some frames headless (no window, no input), then unloads
// everything cleanly. A development tool for testing the host, not a frontend.
//
// Usage:
//   libretro_core_info [--verbose] [--frames N] [--system DIR] [--save DIR]
//                      [--options-version N] [--data-dir DIR] [--load-state N] [--save-state N]
//                      [--set KEY=VALUE]... [--saved KEY=VALUE]... [--device PORT=ID]... [--dump-frame FILE]
//                      [--peek] [--run-ahead N] [--sample-rate HZ] [--text-answer TEXT | --text-cancel]
//                      <core> [content]
//   libretro_core_info [options] --subsystem IDENT <core> <content|none>...
//
// Without content, cores that support it are started with no game.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "host_libretro_version.h"
#include "host_log.h"
#include "libretro_host.h"

static void print_usage()
{
    std::fprintf(stderr,
                 "usage: libretro_core_info [--verbose] [--frames N] [--system DIR] [--save DIR]\n"
                 "                          [--options-version N] [--sample-rate HZ] [--data-dir DIR] [--load-state N] [--save-state N]\n"
                 "                          [--set KEY=VALUE]... [--saved KEY=VALUE]... [--device PORT=ID]...\n"
                 "                          [--adapter PHYSICAL=ID|auto]...\n"
                 "                          [--dump-frame FILE] <core> [content]\n"
                 "       libretro_core_info [options] --subsystem IDENT <core> <content|none>...\n"
                 "  --verbose            also log repeated environment calls and core debug output\n"
                 "  --frames N           run N frames after loading (headless, no input)\n"
                 "  --run-ahead N        the frontend's run-ahead (a core with its own takes it, libretro_extensions.h)\n"
                 "  --text-answer TEXT   answer a core's text request with TEXT (libretro_extensions.h)\n"
                 "  --text-cancel        cancel a core's text request instead\n"
                 "  --system DIR         directory returned for GET_SYSTEM_DIRECTORY (default: none)\n"
                 "  --save DIR           directory returned for GET_SAVE_DIRECTORY (default: none)\n"
                 "  --options-version N  core options version to report: 2, 1 or 0 (default 2)\n"
                 "  --sample-rate HZ     what GET_TARGET_SAMPLE_RATE answers (default: not answered)\n"
                 "  --data-dir DIR       SRAM in DIR/saves, savestates in DIR/states (default: none)\n"
                 "  --peek               only ask the core about itself (no retro_init), print it, exit\n"
                 "  --load-state N       load savestate slot N before running frames\n"
                 "  --save-state N       save savestate slot N after running frames\n"
                 "  --set KEY=VALUE      change a core option after loading the game (repeatable)\n"
                 "  --saved KEY=VALUE    a saved core option value, applied when the core declares it (repeatable)\n"
                 "  --device PORT=ID     plug device ID (a number) into PORT (from 0) after loading, then list\n"
                 "                       the port's input descriptors (repeatable)\n"
                 "  --dump-frame FILE    write the last video frame to FILE as a binary PPM (P6)\n"
                 "  --subsystem IDENT    start the core's subsystem IDENT with one content file per\n"
                 "                       subsystem file, in order (\"none\" leaves an optional one out)\n");
}

// Prints every option the core declared, one line each, in a fixed format that
// tests can match: "Option KEY = VALUE (v1|v2|...) [category] [hidden]".
static void print_options(const LibretroOptions* options)
{
    host_log(LogLevel::info, "Options: %zu declared with API v%u, %zu categories", options->options.size(), options->api_used,
             options->categories.size());
    for (size_t i = 0; i < options->options.size(); i++)
    {
        const LibretroOption* option = &options->options[i];
        char values[512] = {};
        size_t used = 0;
        for (size_t v = 0; v < option->values.size() && used < sizeof(values); v++)
        {
            int written = std::snprintf(values + used, sizeof(values) - used, "%s%s", v > 0 ? "|" : "",
                                        option->values[v].c_str());
            if (written < 0)
            {
                break;
            }
            used += static_cast<size_t>(written);
        }
        bool categorized = !option->category_key.empty();
        host_log(LogLevel::info, "Option %s = %s (%s)%s%s%s%s", option->key.c_str(),
                 option->values[option->current_index].c_str(), values, categorized ? " [" : "", option->category_key.c_str(),
                 categorized ? "]" : "", option->visible ? "" : " [hidden]");
    }
}

// Every subsystem and its content files, one line each, for tests to match:
// "Subsystem IDENT \"DESC\" id N: \"ROM\" (EXTS, required, by path, memory .EXT 0xTYPE) + ...".
static void print_subsystems(const LibretroSubsystems* subsystems)
{
    host_log(LogLevel::info, "Subsystems: %zu", subsystems->list.size());
    for (size_t i = 0; i < subsystems->list.size(); i++)
    {
        const LibretroSubsystem* subsystem = &subsystems->list[i];
        std::string roms;
        for (size_t r = 0; r < subsystem->roms.size(); r++)
        {
            const LibretroSubsystemRom* rom = &subsystem->roms[r];
            char text[512] = {};
            std::snprintf(text, sizeof(text), "%s\"%s\" (%s, %s, %s", r > 0 ? " + " : "", rom->description, rom->extensions,
                          rom->required ? "required" : "optional", rom->need_fullpath ? "by path" : "from memory");
            roms += text;
            for (uint32_t m = 0; m < rom->memory_count; m++)
            {
                std::snprintf(text, sizeof(text), ", memory .%s 0x%x", rom->memory[m].extension, rom->memory[m].type);
                roms += text;
            }
            roms += ")";
        }
        host_log(LogLevel::info, "Subsystem %s \"%s\" id %u: %s", subsystem->ident, subsystem->description, subsystem->id,
                 roms.c_str());
    }
}

constexpr int MAX_OPTION_SETS = 16;
constexpr int MAX_DEVICE_SETS = 8;
constexpr int MAX_SPECIAL_CONTENT = 8;

// The host's last frame (XRGB8888) as a binary PPM: to look at what a core drew.
static bool dump_frame(const LibretroVideoFrame* frame, const char* path)
{
    if (frame->pixels == nullptr || frame->width == 0 || frame->height == 0 || frame->format != RETRO_PIXEL_FORMAT_XRGB8888)
    {
        host_log(LogLevel::error, "--dump-frame: no XRGB8888 frame to write");
        return false;
    }
    std::FILE* file = std::fopen(path, "wb");
    if (file == nullptr)
    {
        host_log(LogLevel::error, "--dump-frame: can't write %s", path);
        return false;
    }
    std::fprintf(file, "P6\n%u %u\n255\n", frame->width, frame->height);
    for (unsigned y = 0; y < frame->height; y++)
    {
        const uint8_t* row = frame->pixels + static_cast<size_t>(y) * frame->width * 4;
        for (unsigned x = 0; x < frame->width; x++)
        {
            uint32_t pixel = 0;
            std::memcpy(&pixel, row + static_cast<size_t>(x) * 4, sizeof(pixel));
            unsigned char rgb[3] = {static_cast<unsigned char>(pixel >> 16), static_cast<unsigned char>(pixel >> 8),
                                    static_cast<unsigned char>(pixel)};
            std::fwrite(rgb, 1, sizeof(rgb), file);
        }
    }
    bool written = std::fclose(file) == 0;
    host_log(LogLevel::info, "Frame written to %s (%ux%u)", path, frame->width, frame->height);
    return written;
}

// The descriptors the core sent for one port, by their names.
static void print_port_descriptors(const LibretroHost* host, unsigned port)
{
    std::string names;
    uint32_t count = 0;
    for (uint32_t d = 0; d < host->input_info.descriptor_count; d++)
    {
        const LibretroInputDescriptor* descriptor = &host->input_info.descriptors[d];
        if (descriptor->port == port)
        {
            names += count == 0 ? "" : ", ";
            names += descriptor->description;
            count++;
        }
    }
    host_log(LogLevel::info, "Port %u descriptors: %u (%s)", port, count, names.c_str());
}

int main(int argc, char** argv)
{
    LibretroHostConfig config = {};
    std::string data_saves;    // --data-dir: the config points into these
    std::string data_states;
    const char* option_sets[MAX_OPTION_SETS] = {};
    unsigned device_ports[MAX_DEVICE_SETS] = {};
    unsigned device_ids[MAX_DEVICE_SETS] = {};
    int device_set_count = 0;
    unsigned adapter_ports[MAX_DEVICE_SETS] = {};   // --adapter PHYSICAL=ID|auto (physical ports from 1)
    unsigned adapter_ids[MAX_DEVICE_SETS] = {};
    int adapter_set_count = 0;
    const char* dump_frame_path = nullptr;
    bool peek_only = false;
    long load_state_slot = -1;   // -1 = don't
    long save_state_slot = -1;
    int option_set_count = 0;
    char saved_keys[MAX_OPTION_SETS][256] = {};
    LibretroOptionValue saved[MAX_OPTION_SETS] = {};
    int saved_count = 0;
    const char* core_path = nullptr;
    const char* content_path = nullptr;
    const char* subsystem = nullptr;   // --subsystem: then every content argument is one of these
    const char* special_paths[MAX_SPECIAL_CONTENT] = {};
    uint32_t special_count = 0;
    unsigned long frames_to_run = 0;
    unsigned run_ahead = 0;
    const char* text_answer = nullptr;   // --text-answer: what a TEXT request gets
    bool text_cancel = false;

    // The core's own lines are what this tool shows (and its tests read):
    // none held back by the cores' floor, only by the log's own level.
    host_log_set_core_min_level(LogLevel::debug, false);

    for (int i = 1; i < argc; i++)
    {
        const char* argument = argv[i];

        if (std::strcmp(argument, "--verbose") == 0)
        {
            host_log_set_min_level(LogLevel::debug);
        }
        else if (std::strcmp(argument, "--frames") == 0 && i + 1 < argc)
        {
            i++;
            frames_to_run = std::strtoul(argv[i], nullptr, 10);
        }
        else if (std::strcmp(argument, "--text-answer") == 0 && i + 1 < argc)
        {
            i++;
            text_answer = argv[i];
        }
        else if (std::strcmp(argument, "--text-cancel") == 0)
        {
            text_cancel = true;
        }
        else if (std::strcmp(argument, "--run-ahead") == 0 && i + 1 < argc)
        {
            i++;
            run_ahead = static_cast<unsigned>(std::strtoul(argv[i], nullptr, 10));
        }
        else if (std::strcmp(argument, "--system") == 0 && i + 1 < argc)
        {
            i++;
            config.system_directory = argv[i];
        }
        else if (std::strcmp(argument, "--save") == 0 && i + 1 < argc)
        {
            i++;
            config.save_directory = argv[i];
        }
        else if (std::strcmp(argument, "--options-version") == 0 && i + 1 < argc)
        {
            i++;
            config.core_options_version = static_cast<uint32_t>(std::strtoul(argv[i], nullptr, 10));
        }
        else if (std::strcmp(argument, "--sample-rate") == 0 && i + 1 < argc)
        {
            i++;
            config.target_sample_rate = static_cast<uint32_t>(std::strtoul(argv[i], nullptr, 10));
        }
        else if (std::strcmp(argument, "--peek") == 0)
        {
            peek_only = true;
        }
        else if (std::strcmp(argument, "--load-state") == 0 && i + 1 < argc)
        {
            i++;
            load_state_slot = static_cast<long>(std::strtol(argv[i], nullptr, 10));
        }
        else if (std::strcmp(argument, "--save-state") == 0 && i + 1 < argc)
        {
            i++;
            save_state_slot = static_cast<long>(std::strtol(argv[i], nullptr, 10));
        }
        else if (std::strcmp(argument, "--data-dir") == 0 && i + 1 < argc)
        {
            i++;
            // <dir>/saves and <dir>/states, like a program folder.
            data_saves = argv[i];
            data_saves += "/saves";
            data_states = argv[i];
            data_states += "/states";
            config.saves_directory = data_saves.c_str();
            config.states_directory = data_states.c_str();
        }
        else if (std::strcmp(argument, "--set") == 0 && i + 1 < argc && option_set_count < MAX_OPTION_SETS)
        {
            i++;
            option_sets[option_set_count] = argv[i];
            option_set_count++;
        }
        else if (std::strcmp(argument, "--dump-frame") == 0 && i + 1 < argc)
        {
            i++;
            dump_frame_path = argv[i];
        }
        else if (std::strcmp(argument, "--adapter") == 0 && i + 1 < argc && adapter_set_count < MAX_DEVICE_SETS)
        {
            i++;
            char* end = nullptr;
            unsigned long physical = std::strtoul(argv[i], &end, 10);
            if (end == argv[i] || *end != '=' || physical < 1)
            {
                print_usage();
                return 2;
            }
            const char* id_text = end + 1;
            unsigned long id = LIBRETRO_ADAPTER_AUTO;
            if (std::strcmp(id_text, "auto") != 0)
            {
                id = std::strtoul(id_text, &end, 10);
                if (end == id_text || *end != '\0')
                {
                    print_usage();
                    return 2;
                }
            }
            adapter_ports[adapter_set_count] = static_cast<unsigned>(physical - 1);
            adapter_ids[adapter_set_count] = static_cast<unsigned>(id);
            adapter_set_count++;
        }
        else if (std::strcmp(argument, "--device") == 0 && i + 1 < argc && device_set_count < MAX_DEVICE_SETS)
        {
            i++;
            char* end = nullptr;
            unsigned long port = std::strtoul(argv[i], &end, 10);
            if (end == argv[i] || *end != '=')
            {
                print_usage();
                return 2;
            }
            const char* id_text = end + 1;
            unsigned long id = std::strtoul(id_text, &end, 10);
            if (end == id_text || *end != '\0')
            {
                print_usage();
                return 2;
            }
            device_ports[device_set_count] = static_cast<unsigned>(port);
            device_ids[device_set_count] = static_cast<unsigned>(id);
            device_set_count++;
        }
        else if (std::strcmp(argument, "--saved") == 0 && i + 1 < argc && saved_count < MAX_OPTION_SETS)
        {
            i++;
            const char* equals = std::strchr(argv[i], '=');
            size_t key_length = equals != nullptr ? static_cast<size_t>(equals - argv[i]) : 0;
            if (equals == nullptr || key_length == 0 || key_length >= sizeof(saved_keys[0]))
            {
                print_usage();
                return 2;
            }
            std::memcpy(saved_keys[saved_count], argv[i], key_length);
            saved[saved_count].key = saved_keys[saved_count];
            saved[saved_count].value = equals + 1;
            saved_count++;
        }
        else if (std::strcmp(argument, "--subsystem") == 0 && i + 1 < argc)
        {
            i++;
            subsystem = argv[i];
        }
        else if (argument[0] == '-')
        {
            print_usage();
            return 2;
        }
        else if (core_path == nullptr)
        {
            core_path = argument;
        }
        else if (subsystem != nullptr && special_count < MAX_SPECIAL_CONTENT)
        {
            special_paths[special_count] = std::strcmp(argument, "none") == 0 ? nullptr : argument;
            special_count++;
        }
        else if (subsystem == nullptr && content_path == nullptr)
        {
            content_path = argument;
        }
        else
        {
            print_usage();
            return 2;
        }
    }

    if (core_path == nullptr)
    {
        print_usage();
        return 2;
    }
    host_log(LogLevel::info, "host-libretro %s", HOST_LIBRETRO_VERSION);

    if (peek_only)
    {
        LibretroCoreInfo info = {};
        if (!libretro_host_peek_core(core_path, &info))
        {
            host_log(LogLevel::error, "Peek: %s", info.error);
            return 1;
        }
        host_log(LogLevel::info, "Peek: name \"%s\", version \"%s\"", info.name, info.version);
        host_log(LogLevel::info, "Peek: extensions \"%s\", need_fullpath %s, block_extract %s, no game %s",
                 info.extensions, info.need_fullpath ? "yes" : "no", info.block_extract ? "yes" : "no",
                 info.supports_no_game ? "yes" : "no");
        host_log(LogLevel::info, "Peek: %u core options (API v%u), libretro API %u", info.option_count,
                 info.options_api, info.api_version);
        print_subsystems(&info.subsystems);
        if (content_path != nullptr)
        {
            host_log(LogLevel::info, "Peek: %s %s", libretro_core_info_accepts(&info, content_path) ? "accepts" : "does NOT accept",
                     content_path);
        }
        return 0;
    }

    // LibretroHost holds a few path buffers (~16 KB); keep it off the stack.
    LibretroHost* host = new LibretroHost{};
    int exit_code = 0;

    config.saved_options = saved;
    config.saved_option_count = static_cast<uint32_t>(saved_count);
    libretro_host_set_run_ahead(host, run_ahead);
    if (!libretro_host_load_core(host, core_path, &config))
    {
        exit_code = 1;
    }
    else if (subsystem != nullptr)
    {
        if (!libretro_host_load_game_special(host, subsystem, special_paths, special_count))
        {
            exit_code = 1;
        }
    }
    else if (content_path != nullptr || host->supports_no_game)
    {
        // --adapter: picked before the game, like a frontend's saved choice.
        for (int i = 0; exit_code == 0 && i < adapter_set_count; i++)
        {
            if (!libretro_host_set_port_adapter(host, adapter_ports[i], adapter_ids[i]))
            {
                exit_code = 2;
            }
        }
        if (exit_code == 0 && !libretro_host_load_game(host, content_path))
        {
            exit_code = 1;
        }
    }
    else
    {
        host_log(LogLevel::info, "No content given and the core needs content: skipping retro_load_game");
    }

    if (host->core.library.handle != nullptr)
    {
        print_options(&host->options);
    }

    // --set KEY=VALUE: like a user changing an option in a menu while the game runs.
    for (int i = 0; exit_code == 0 && i < option_set_count; i++)
    {
        char key[256] = {};
        const char* equals = std::strchr(option_sets[i], '=');
        size_t key_length = equals != nullptr ? static_cast<size_t>(equals - option_sets[i]) : 0;
        if (equals == nullptr || key_length == 0 || key_length >= sizeof(key))
        {
            host_log(LogLevel::error, "--set needs KEY=VALUE, got '%s'", option_sets[i]);
            exit_code = 2;
            break;
        }
        std::memcpy(key, option_sets[i], key_length);
        if (!libretro_host_set_option(host, key, equals + 1))
        {
            exit_code = 1;
        }
    }

    // --device PORT=ID: like a user picking a controller type for a port.
    for (int i = 0; exit_code == 0 && host->game_loaded && i < device_set_count; i++)
    {
        if (!libretro_host_set_port_device(host, device_ports[i], device_ids[i]))
        {
            host_log(LogLevel::error, "--device: no port %u", device_ports[i]);
            exit_code = 2;
            break;
        }
        print_port_descriptors(host, device_ports[i]);
    }

    if (exit_code == 0 && host->game_loaded && load_state_slot >= 0 &&
        !libretro_host_load_state(host, static_cast<uint32_t>(load_state_slot)))
    {
        exit_code = 1;
    }

    if (exit_code == 0 && host->game_loaded && frames_to_run > 0)
    {
        unsigned long frame = 0;
        for (frame = 0; frame < frames_to_run; frame++)
        {
            if (!libretro_host_run_frame(host))
            {
                break;
            }
            // Multitap's text input extension: answer a TEXT request between frames.
            if (host->text_input.mode == RETRO_EXT_TEXT_INPUT_TEXT && (text_answer != nullptr || text_cancel))
            {
                libretro_host_text_input_answer(host, text_cancel ? nullptr : text_answer);
            }
        }
        const LibretroHostStats* stats = &host->stats;
        host_log(LogLevel::info, "Ran %llu frames: %llu video frames (%ux%u), %llu duplicates, %llu video errors, "
                                 "%llu audio frames, %llu input polls",
                 static_cast<unsigned long long>(stats->frames_run), static_cast<unsigned long long>(stats->video_frames),
                 host->video.width, host->video.height, static_cast<unsigned long long>(stats->video_duplicates),
                 static_cast<unsigned long long>(stats->video_errors), static_cast<unsigned long long>(stats->audio_frames),
                 static_cast<unsigned long long>(stats->input_polls));
        if (stats->video_errors > 0)
        {
            exit_code = 1;
        }
        if (dump_frame_path != nullptr && !dump_frame(&host->video, dump_frame_path))
        {
            exit_code = 1;
        }
    }

    if (exit_code == 0 && host->game_loaded && save_state_slot >= 0 &&
        !libretro_host_save_state(host, static_cast<uint32_t>(save_state_slot)))
    {
        exit_code = 1;
    }

    libretro_host_unload_core(host);
    delete host;
    return exit_code;
}
