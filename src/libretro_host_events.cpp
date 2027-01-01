// What the frontend does to a running core between frames, and the rewind / replay
// log that hears it (libretro_host_set_event_listener): reset, option change, keyboard
// event, text answer; libretro_host_replay_event gives a recorded one back. The rest of
// the host: libretro_host.cpp, libretro_host_callbacks.cpp, libretro_host_files.cpp,
// libretro_host_states.cpp, libretro_host_peek.cpp.

#include "libretro_host.h"

#include <cstring>

#include "host_log.h"
#include "host_utf8.h"
#include "libretro_host_internal.h"
#include "libretro_link_session.h"

// A rewind / replay log hears what the frontend did to the core (libretro_host_set_event_listener).
void libretro_host_tell_event(LibretroHost* host, LibretroHostEvent event, const uint8_t* data, uint32_t size)
{
    if (host->event_listener != nullptr)
    {
        host->event_listener(host->event_userdata, event, data, size);
    }
}

void libretro_host_set_event_listener(LibretroHost* host, LibretroHostEventListener listener, void* userdata)
{
    host->event_listener = listener;
    host->event_userdata = userdata;
}

void libretro_host_reset(LibretroHost* host)
{
    if (!host->game_loaded)
    {
        return;
    }
    libretro_host_enter(host);
    host->core.retro_reset();
    libretro_host_leave(host);
    if (host->link != nullptr)
    {
        libretro_link_session_renumbered(host->link, host->link_console);
    }
    if (host->rolls_back)
    {
        return;   // a frame that runs again resets again: the rollback says it once, as it takes the input
    }
    host_log(LogLevel::info, "Reset");
    libretro_host_tell_event(host, LibretroHostEvent::reset, nullptr, 0);
}

bool libretro_host_set_option(LibretroHost* host, const char* key, const char* value)
{
    if (!libretro_options_set(&host->options, key, value))
    {
        return false;
    }
    if (host->event_listener != nullptr)
    {
        uint8_t data[LIBRETRO_OPTION_EVENT_MAX] = {};
        size_t  key_size   = std::strlen(key) + 1;
        size_t  value_size = std::strlen(value) + 1;
        if (key_size + value_size <= sizeof(data))
        {
            std::memcpy(data, key, key_size);
            std::memcpy(data + key_size, value, value_size);
            libretro_host_tell_event(host, LibretroHostEvent::option, data, static_cast<uint32_t>(key_size + value_size));
        }
        else
        {
            host_log(LogLevel::warning, "Option %s: too long to log for rewind", key);
        }
    }
    return true;
}

bool libretro_host_keyboard_event(LibretroHost* host, bool down, unsigned keycode, uint32_t character, uint16_t modifiers)
{
    if (host->keyboard_callback == nullptr || !host->core_initialized || !host->game_loaded)
    {
        return false;
    }
    // A call into the core like any other: the core may call back into us from it.
    libretro_host_enter(host);
    host->keyboard_callback(down, keycode, character, modifiers);
    libretro_host_leave(host);

    uint8_t data[LIBRETRO_KEYBOARD_EVENT_SIZE] = {};
    data[0] = down ? 1 : 0;
    for (uint32_t i = 0; i < 4; i++)
    {
        data[1 + i] = static_cast<uint8_t>(keycode >> (8 * i));
        data[5 + i] = static_cast<uint8_t>(character >> (8 * i));
    }
    data[9]  = static_cast<uint8_t>(modifiers);
    data[10] = static_cast<uint8_t>(modifiers >> 8);
    libretro_host_tell_event(host, LibretroHostEvent::keyboard, data, sizeof(data));
    return true;
}

void libretro_host_text_input_answer(LibretroHost* host, const char* text)
{
    LibretroTextInput* input = &host->text_input;
    if (input->mode != RETRO_EXT_TEXT_INPUT_TEXT || input->done == nullptr)
    {
        return;
    }
    // OFF before the call: the core may ask again from inside `done`.
    retro_ext_text_input_done_t done = input->done;
    input->mode = RETRO_EXT_TEXT_INPUT_OFF;
    input->done = nullptr;
    input->serial++;
    host_log(LogLevel::info, "Text input: %s", text != nullptr ? "answered" : "cancelled");
    libretro_host_enter(host);
    done(text);
    libretro_host_leave(host);
    uint8_t  data[LIBRETRO_TEXT_ANSWER_MAX + 2] = {};
    uint32_t size = 1;
    if (text != nullptr)
    {
        // Not in the middle of a UTF-8 character: the recorded answer must
        // stay valid text.
        size_t length = host_utf8_cut(text, std::strlen(text), LIBRETRO_TEXT_ANSWER_MAX);
        data[0] = 1;
        std::memcpy(data + 1, text, length);
        size = static_cast<uint32_t>(length) + 2;   // the '\0' too
    }
    libretro_host_tell_event(host, LibretroHostEvent::text_answer, data, size);
}

bool libretro_host_replay_event(LibretroHost* host, LibretroHostEvent event, const uint8_t* data, uint32_t size)
{
    if (event == LibretroHostEvent::reset)
    {
        libretro_host_reset(host);
        return true;
    }
    if (event == LibretroHostEvent::option)
    {
        // key '\0' value '\0', both inside `size`.
        const void* key_end = size > 0 ? std::memchr(data, 0, size) : nullptr;
        if (key_end == nullptr)
        {
            return false;
        }
        uint32_t key_size = static_cast<uint32_t>(static_cast<const uint8_t*>(key_end) - data) + 1;
        if (key_size >= size || data[size - 1] != 0)
        {
            return false;
        }
        // Bytes to chars: same representation, through void* (STYLE.md: no reinterpret_cast).
        const char* key = static_cast<const char*>(static_cast<const void*>(data));
        return libretro_host_set_option(host, key, key + key_size);
    }
    if (event == LibretroHostEvent::keyboard)
    {
        if (size != LIBRETRO_KEYBOARD_EVENT_SIZE)
        {
            return false;
        }
        uint32_t keycode   = 0;
        uint32_t character = 0;
        for (uint32_t i = 0; i < 4; i++)
        {
            keycode   |= static_cast<uint32_t>(data[1 + i]) << (8 * i);
            character |= static_cast<uint32_t>(data[5 + i]) << (8 * i);
        }
        uint16_t modifiers = static_cast<uint16_t>(data[9] | (data[10] << 8));
        return libretro_host_keyboard_event(host, data[0] != 0, keycode, character, modifiers);
    }
    if (event == LibretroHostEvent::text_answer)
    {
        if (size == 0 || (data[0] != 0 && (size < 2 || data[size - 1] != 0)))
        {
            return false;
        }
        const char* text = static_cast<const char*>(static_cast<const void*>(data + 1));
        libretro_host_text_input_answer(host, data[0] != 0 ? text : nullptr);
        return true;
    }
    return event == LibretroHostEvent::state_loaded;
}
