// The host's current instance (the one thread_local pointer) and every callback handed
// to the core: environment, video, audio, input poll and state, rumble. The input
// state callback answers from host->input through libretro_input_read
// (libretro_input.cpp). The rest of the host: libretro_host.cpp (load, unload, run),
// libretro_host_files.cpp, libretro_host_states.cpp, libretro_host_events.cpp,
// libretro_host_peek.cpp; what they share is in libretro_host_internal.h.

#include "libretro_host.h"

#include <cassert>

#include "host_log.h"
#include "libretro_environment.h"
#include "libretro_host_internal.h"

// ---------------------------------------------------------------------------
// Current instance
// ---------------------------------------------------------------------------
//
// libretro callbacks have no userdata pointer, so a callback can't know which
// LibretroHost it belongs to. We set this pointer before every call into the
// core and clear it after. thread_local because each instance's core runs on
// one thread; two instances on two threads each see their own pointer.
//
// Rule: every call into the core goes through libretro_host_enter()/libretro_host_leave().

static thread_local LibretroHost* g_current_host = nullptr;

void libretro_host_enter(LibretroHost* host)
{
    // No nesting: the core never calls back into "load core" etc. (checked in
    // debug builds only: assert).
    assert(g_current_host == nullptr);
    g_current_host = host;
}

void libretro_host_leave(LibretroHost* host)
{
    assert(g_current_host == host);
    (void)host;
    g_current_host = nullptr;
}

// The host whose core this thread is inside (nullptr outside): for the link
// interface's functions (libretro_link_session.cpp), which carry no context.
LibretroHost* libretro_host_current()
{
    return g_current_host;
}

// ---------------------------------------------------------------------------
// Callbacks given to the core
// ---------------------------------------------------------------------------

bool RETRO_CALLCONV libretro_host_environment_callback(unsigned command, void* data)
{
    LibretroHost* host = g_current_host;
    if (host == nullptr)
    {
        // A core calling us outside retro_* calls (e.g. from its own thread).
        // Log it so we notice; refusing is safer than guessing an instance.
        host_log(LogLevel::error, "env %s called with no current instance (core thread?)",
                 libretro_environment_command_name(command));
        return false;
    }
    return libretro_environment_handle(host, command, data);
}

// A core's own thread (audio, video) calls the callbacks with no current
// host, once per sample or per frame: the first call of each thread says so,
// the rest are quiet.
static void log_no_instance(const char* callback)
{
    static thread_local bool told = false;
    if (!told)
    {
        told = true;
        host_log(LogLevel::error, "%s called with no current instance (from a thread of the core? further calls on this thread are not logged)",
                 callback);
    }
}

// The callbacks below find their host through g_current_host. They are only
// valid inside retro_run (and load/unload); outside it they log and do nothing.

void RETRO_CALLCONV libretro_host_video_refresh_callback(const void* data, unsigned width, unsigned height, size_t pitch)
{
    LibretroHost* host = g_current_host;
    if (host == nullptr)
    {
        log_no_instance("video_refresh");
        return;
    }

    // A hidden frame: nothing to show, nothing to copy. But one a rollback runs
    // again is kept if the core sends it: a NULL in the frame shown after it means
    // that picture, not the one from before the rollback.
    if (host->hidden && host->hidden_picture == LibretroHiddenPicture::dropped)
    {
        return;
    }

    // NULL = "same image as last frame" (we said yes to GET_CAN_DUPE). Keep the old copy.
    if (data == nullptr)
    {
        host->stats.video_duplicates += host->hidden ? 0 : 1;
        return;
    }

    // Hardware-rendered frames (OpenGL/Vulkan cores) aren't supported yet.
    if (data == RETRO_HW_FRAME_BUFFER_VALID)
    {
        if (host->stats.video_errors == 0)
        {
            host_log(LogLevel::error, "The core sent a hardware-rendered frame; not supported yet");
        }
        host->stats.video_errors++;
        return;
    }

    if (!libretro_video_store_frame(&host->video, data, width, height, pitch, host->pixel_format,
                                    host->native_pixel_formats))
    {
        if (host->stats.video_errors == 0)
        {
            host_log(LogLevel::error, "Could not store a %ux%u video frame", width, height);
        }
        host->stats.video_errors++;
        return;
    }
    host->video.views = host->views_pending;
    host->stats.video_frames += host->hidden ? 0 : 1;   // (the frames shown)
}

// Both audio callbacks copy into host->audio (the core's pointer is only valid
// during the call). The frontend plays it after retro_run returns.
static void store_audio(LibretroHost* host, const int16_t* samples, size_t frames)
{
    if (host->hidden)
    {
        return;   // a frame run again: its sound was heard the first time
    }
    if (!libretro_audio_append(&host->audio, samples, frames))
    {
        if (host->stats.audio_errors == 0)
        {
            host_log(LogLevel::error, "Could not store %zu audio frames (out of memory)", frames);
        }
        host->stats.audio_errors++;
        return;
    }
    host->stats.audio_frames += frames;
}

void RETRO_CALLCONV libretro_host_audio_sample_callback(int16_t left, int16_t right)
{
    LibretroHost* host = g_current_host;
    if (host == nullptr)
    {
        log_no_instance("audio_sample");
        return;
    }
    int16_t frame[2] = { left, right };
    store_audio(host, frame, 1);
}

size_t RETRO_CALLCONV libretro_host_audio_sample_batch_callback(const int16_t* data, size_t frames)
{
    LibretroHost* host = g_current_host;
    if (host == nullptr)
    {
        log_no_instance("audio_sample_batch");
        return 0;
    }
    if (data == nullptr)
    {
        return 0;
    }
    store_audio(host, data, frames);

    // We always report everything as consumed, even if storing failed: the
    // return value is meant for cores that pace themselves on it, and telling
    // them "0" would make some of them retry forever inside retro_run.
    return frames;
}

void RETRO_CALLCONV libretro_host_input_poll_callback(void)
{
    // The frontend already handed us this frame's input (libretro_host_set_input).
    LibretroHost* host = g_current_host;
    if (host != nullptr)
    {
        host->stats.input_polls++;
    }
}

static bool RETRO_CALLCONV set_rumble_state_callback(unsigned port, enum retro_rumble_effect effect, uint16_t strength)
{
    LibretroHost* host = g_current_host;
    if (host == nullptr || port >= LIBRETRO_MAX_PORTS || (effect != RETRO_RUMBLE_STRONG && effect != RETRO_RUMBLE_WEAK))
    {
        return false;
    }
    host->rumble[port][effect == RETRO_RUMBLE_STRONG ? 0 : 1] = strength;
    return true;
}

retro_set_rumble_state_t libretro_host_rumble_callback()
{
    return set_rumble_state_callback;
}

int16_t RETRO_CALLCONV libretro_host_input_state_callback(unsigned port, unsigned device, unsigned index, unsigned id)
{
    LibretroHost* host = g_current_host;
    if (host == nullptr || port >= LIBRETRO_MAX_PORTS)
    {
        return 0;
    }

    if ((device & RETRO_DEVICE_MASK) == RETRO_DEVICE_MOUSE)
    {
        host->mouse_read_frame = host->stats.frames_run + 1;
    }
    return libretro_input_read(&host->input, port, device, index, id);
}
