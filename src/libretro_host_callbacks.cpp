// The host's current instance (the one thread_local pointer) and every callback handed
// to the core: environment, video, audio, input poll and state, rumble. The input
// state callback answers from host->input (libretro_input.h has what a core says
// about its input). The rest of the host: libretro_host.cpp (load, unload, run),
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

// The callbacks below find their host through g_current_host. They are only
// valid inside retro_run (and load/unload); outside it they log and do nothing.

void RETRO_CALLCONV libretro_host_video_refresh_callback(const void* data, unsigned width, unsigned height, size_t pitch)
{
    LibretroHost* host = g_current_host;
    if (host == nullptr)
    {
        host_log(LogLevel::error, "video_refresh called with no current instance");
        return;
    }

    // A hidden frame (rollback, run-ahead): nothing to show, nothing to copy.
    if (host->hidden)
    {
        return;
    }

    // NULL = "same image as last frame" (we said yes to GET_CAN_DUPE). Keep the old copy.
    if (data == nullptr)
    {
        host->video.duplicates++;
        host->stats.video_duplicates++;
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
    host->stats.video_frames++;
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
        host_log(LogLevel::error, "audio_sample called with no current instance");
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
        host_log(LogLevel::error, "audio_sample_batch called with no current instance");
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

static int16_t joypad_state(const LibretroInputState* input, unsigned port, unsigned id)
{
    if (id == RETRO_DEVICE_ID_JOYPAD_MASK)
    {
        // All 16 buttons at once (we answered yes to GET_INPUT_BITMASKS).
        // int16_t holds 16 bits; the core reads them back as a bitmask.
        return static_cast<int16_t>(input->joypad_buttons[port]);
    }
    if (id < 16)
    {
        return (input->joypad_buttons[port] & (1u << id)) != 0 ? 1 : 0;
    }
    return 0;
}

static int16_t analog_state(const LibretroInputState* input, unsigned port, unsigned index, unsigned id)
{
    if ((index == RETRO_DEVICE_INDEX_ANALOG_LEFT || index == RETRO_DEVICE_INDEX_ANALOG_RIGHT) &&
        (id == RETRO_DEVICE_ID_ANALOG_X || id == RETRO_DEVICE_ID_ANALOG_Y))
    {
        return input->analog[port][index][id];
    }
    if (index == RETRO_DEVICE_INDEX_ANALOG_BUTTON && id < 16)
    {
        // Analog buttons: we only have digital ones, so it's fully pressed or not.
        return (input->joypad_buttons[port] & (1u << id)) != 0 ? 0x7fff : 0;
    }
    return 0;
}

static bool cursor_button(const LibretroCursorState* cursor, LibretroCursorButton button)
{
    return (cursor->buttons & (1u << static_cast<unsigned>(button))) != 0;
}

// The pointer: one touch, the cursor's (pressed with its left button).
static int16_t pointer_state(const LibretroInputState* input, unsigned port, unsigned index, unsigned id)
{
    const LibretroCursorState* cursor = &input->cursor[port];
    bool pressed = cursor_button(cursor, LibretroCursorButton::left) && !cursor->off_screen;
    if (id == RETRO_DEVICE_ID_POINTER_COUNT)
    {
        return pressed ? 1 : 0;
    }
    if (index != 0)
    {
        return 0;
    }
    switch (id)
    {
        case RETRO_DEVICE_ID_POINTER_X:          return cursor->off_screen ? -0x8000 : cursor->x;
        case RETRO_DEVICE_ID_POINTER_Y:          return cursor->off_screen ? -0x8000 : cursor->y;
        case RETRO_DEVICE_ID_POINTER_PRESSED:    return pressed ? 1 : 0;
        case RETRO_DEVICE_ID_POINTER_IS_OFFSCREEN: return cursor->off_screen ? 1 : 0;
        default:                                 return 0;
    }
}

static int16_t mouse_state(const LibretroInputState* input, unsigned port, unsigned id)
{
    const LibretroCursorState* cursor = &input->cursor[port];
    switch (id)
    {
        case RETRO_DEVICE_ID_MOUSE_X:         return cursor->mouse_dx;
        case RETRO_DEVICE_ID_MOUSE_Y:         return cursor->mouse_dy;
        case RETRO_DEVICE_ID_MOUSE_LEFT:      return cursor_button(cursor, LibretroCursorButton::left) ? 1 : 0;
        case RETRO_DEVICE_ID_MOUSE_RIGHT:     return cursor_button(cursor, LibretroCursorButton::right) ? 1 : 0;
        case RETRO_DEVICE_ID_MOUSE_MIDDLE:    return cursor_button(cursor, LibretroCursorButton::middle) ? 1 : 0;
        case RETRO_DEVICE_ID_MOUSE_WHEELUP:   return cursor_button(cursor, LibretroCursorButton::wheel_up) ? 1 : 0;
        case RETRO_DEVICE_ID_MOUSE_WHEELDOWN: return cursor_button(cursor, LibretroCursorButton::wheel_down) ? 1 : 0;
        default:                              return 0;
    }
}

// The lightgun: the cursor on the screen, its trigger, reload (aimed off the
// screen while reloading) and other buttons; its d-pad from the RetroPad.
static int16_t lightgun_state(const LibretroInputState* input, unsigned port, unsigned id)
{
    const LibretroCursorState* cursor = &input->cursor[port];
    bool reload = cursor_button(cursor, LibretroCursorButton::reload);
    bool off = cursor->off_screen || reload;
    uint16_t pad = input->joypad_buttons[port];
    switch (id)
    {
        case RETRO_DEVICE_ID_LIGHTGUN_SCREEN_X:     return off ? -0x8000 : cursor->x;
        case RETRO_DEVICE_ID_LIGHTGUN_SCREEN_Y:     return off ? -0x8000 : cursor->y;
        case RETRO_DEVICE_ID_LIGHTGUN_IS_OFFSCREEN: return off ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_TRIGGER:      return cursor_button(cursor, LibretroCursorButton::left) || reload ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_RELOAD:       return reload ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_AUX_A:        return cursor_button(cursor, LibretroCursorButton::gun_aux_a) ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_AUX_B:        return cursor_button(cursor, LibretroCursorButton::gun_aux_b) ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_AUX_C:        return cursor_button(cursor, LibretroCursorButton::gun_aux_c) ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_START:        return cursor_button(cursor, LibretroCursorButton::gun_start) ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_SELECT:       return cursor_button(cursor, LibretroCursorButton::gun_select) ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_DPAD_UP:      return (pad >> RETRO_DEVICE_ID_JOYPAD_UP) & 1;
        case RETRO_DEVICE_ID_LIGHTGUN_DPAD_DOWN:    return (pad >> RETRO_DEVICE_ID_JOYPAD_DOWN) & 1;
        case RETRO_DEVICE_ID_LIGHTGUN_DPAD_LEFT:    return (pad >> RETRO_DEVICE_ID_JOYPAD_LEFT) & 1;
        case RETRO_DEVICE_ID_LIGHTGUN_DPAD_RIGHT:   return (pad >> RETRO_DEVICE_ID_JOYPAD_RIGHT) & 1;
        default:                                    return 0;   // the old relative X / Y: unused by current cores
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

    // Cores may ask for subclassed devices (e.g. a specific pad type); the low bits are the base device.
    switch (device & RETRO_DEVICE_MASK)
    {
        case RETRO_DEVICE_JOYPAD:  return joypad_state(&host->input, port, id);
        case RETRO_DEVICE_ANALOG:  return analog_state(&host->input, port, index, id);
        case RETRO_DEVICE_POINTER: return pointer_state(&host->input, port, index, id);
        case RETRO_DEVICE_MOUSE:    return mouse_state(&host->input, port, id);
        case RETRO_DEVICE_LIGHTGUN: return lightgun_state(&host->input, port, id);
        // One keyboard for every port, like other frontends.
        case RETRO_DEVICE_KEYBOARD: return id < LIBRETRO_KEY_COUNT ? static_cast<int16_t>(host->input.keys[id]) : 0;
        default:                   return 0;
    }
}
