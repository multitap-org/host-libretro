// Checks four things of the host's callbacks: a core thread's calls (no
// current host) are logged once, not at every sample; a long text answer is
// kept in the recorded event cut at a UTF-8 character, not through one; a
// core's status line resent every frame is logged only when it changes; and
// whether the core reads a mouse is known while it does.
//
// Usage: host_libretro_callbacks_test <test core>
// Exit code 0 = all checks passed. Each failure is printed.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>

#include "host_log.h"
#include "libretro_host.h"
#include "libretro_host_internal.h"
#include "libretro_link_session.h"
#include "test_check.h"

static LibretroHostEvent g_event = LibretroHostEvent::reset;
static uint8_t           g_data[512] = {};
static uint32_t          g_size = 0;

static void heard(void* userdata, LibretroHostEvent event, const uint8_t* data, uint32_t size)
{
    (void)userdata;
    g_event = event;
    g_size = size <= sizeof(g_data) ? size : 0;
    if (g_size > 0)
    {
        std::memcpy(g_data, data, g_size);
    }
}

// How many lines the log gets while `calls` runs: stderr goes to a file for
// the time.
static int log_lines_during(const char* scratch, void (*calls)())
{
    std::string path = std::string(scratch) + ".log";
    std::fflush(stderr);
    int saved = dup(2);
    std::FILE* file = std::fopen(path.c_str(), "w+");
    if (saved < 0 || file == nullptr)
    {
        return -1;
    }
    dup2(fileno(file), 2);
    calls();
    std::fflush(stderr);
    dup2(saved, 2);
    close(saved);
    std::rewind(file);
    int lines = 0;
    for (int c = std::fgetc(file); c != EOF; c = std::fgetc(file))
    {
        lines += c == '\n' ? 1 : 0;
    }
    std::fclose(file);
    std::remove(path.c_str());
    return lines;
}

static void audio_calls_without_a_host()
{
    for (int i = 0; i < 1000; i++)
    {
        libretro_host_audio_sample_callback(1, 2);
    }
    libretro_host_video_refresh_callback(nullptr, 0, 0, 0);
}

// A core's status line resent every frame (melonDS DS's on-screen status),
// then a new one, then the empty line it sent when it had nothing to show.
static LibretroHost* g_status_host = nullptr;

static void send_status(const char* text)
{
    retro_message_ext message = {};
    message.msg = text;
    message.duration = 60;
    message.level = RETRO_LOG_WARN;   // above the cores' default floor, so each line shows
    message.target = RETRO_MESSAGE_TARGET_OSD;
    message.type = RETRO_MESSAGE_TYPE_STATUS;
    message.progress = -1;
    libretro_host_enter(g_status_host);
    libretro_host_environment_callback(RETRO_ENVIRONMENT_SET_MESSAGE_EXT, &message);
    libretro_host_leave(g_status_host);
}

static void status_lines()
{
    for (int i = 0; i < 100; i++)
    {
        send_status("Layout 1/2");
    }
    send_status("Layout 2/2");
    send_status("");
    send_status("");
}

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::printf("FAIL usage: host_libretro_callbacks_test <test core> <scratch>\n");
        return 1;
    }
    host_log_set_min_level(LogLevel::warning);

    // The same thread, no current host: one line for the audio callback and
    // one for the video one, not a thousand.
    int lines = log_lines_during(argv[2], audio_calls_without_a_host);
    check(lines >= 0 && lines <= 2, "calls with no current host are logged once per callback and thread");

    LibretroHost* host = new LibretroHost{};
    LibretroHostConfig config;
    check(libretro_host_load_core(host, argv[1], &config) && libretro_host_load_game(host, nullptr), "test core loaded");
    for (int i = 0; i < 3; i++)
    {
        libretro_host_run_frame(host);
    }
    check(host->text_input.mode == RETRO_EXT_TEXT_INPUT_TEXT, "the test core asks for text");
    libretro_host_set_event_listener(host, heard, nullptr);

    // "x" and 200 two-byte characters: the 256-byte cut falls between the
    // two bytes of one.
    std::string answer = "x";
    for (int i = 0; i < 200; i++)
    {
        answer += "\xC3\xA9";
    }
    libretro_host_text_input_answer(host, answer.c_str());
    check(g_event == LibretroHostEvent::text_answer && g_size > 2, "the answer is recorded");
    if (g_size > 2)
    {
        size_t length = g_size - 2;   // the flag byte and the '\0'
        check(g_data[0] == 1 && g_data[1 + length] == 0, "the recorded answer is ended");
        check(length <= LIBRETRO_TEXT_ANSWER_MAX, "the recorded answer is cut to the maximum");
        // Whole characters only: the text after the 'x' is pairs of C3 A9.
        check((length - 1) % 2 == 0 && g_data[length] == 0xA9, "the cut does not split a character");
    }

    // A status line resent every frame: logged when it changes, not each time;
    // an empty one is not logged. (The environment call's own line is at debug.)
    g_status_host = host;
    lines = log_lines_during(argv[2], status_lines);
    check(lines == 2, "a status line is logged only when it changes");

    // The test core reads only the RetroPad; a mouse read counts for a while.
    check(!libretro_host_reads_mouse(host), "no mouse read: the game has no mouse");
    libretro_host_enter(host);
    libretro_host_input_state_callback(1, RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_MOUSE, 1), 0, RETRO_DEVICE_ID_MOUSE_X);
    libretro_host_leave(host);
    check(libretro_host_reads_mouse(host), "a mouse read, a subclass too: it has one");
    for (uint64_t i = 0; i + 1 < LIBRETRO_MOUSE_READ_FRAMES; i++)
    {
        libretro_host_run_frame(host);
    }
    check(libretro_host_reads_mouse(host), "... and still a moment later");
    libretro_host_run_frame(host);
    libretro_host_run_frame(host);
    check(!libretro_host_reads_mouse(host), "not read any more: it has none");

    // The core changes its speed while it runs: its console's own clock follows.
    LibretroLinkSession* session = new LibretroLinkSession{};
    host->link = session;
    host->link_console = 1;
    retro_system_av_info av_info = host->av_info;
    av_info.timing.fps = 50.0;
    libretro_host_enter(host);
    check(libretro_host_environment_callback(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &av_info), "a new speed taken");
    libretro_host_leave(host);
    check(session->consoles[1].frame_ns == 20000000, "a console's clock follows its core's new speed");
    host->link = nullptr;
    host->link_console = 0;
    delete session;

    libretro_host_unload_core(host);
    delete host;
    return test_result("callbacks");
}
