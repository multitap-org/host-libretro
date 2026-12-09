#pragma once

// Private to the library: what the libretro_host_*.cpp files share. Frontends
// include libretro_host.h. Each function's comment is at its definition.
//
// The host is split by topic: libretro_host.cpp (lifecycle), _callbacks.cpp,
// _files.cpp, _states.cpp, _events.cpp, _peek.cpp.

#include "libretro_host.h"

// libretro_host_callbacks.cpp
void libretro_host_enter(LibretroHost* host);
void libretro_host_leave(LibretroHost* host);
LibretroHost* libretro_host_current();
LibretroHost* libretro_host_swap_current(LibretroHost* host);   // the previous one
bool RETRO_CALLCONV libretro_host_environment_callback(unsigned command, void* data);
void RETRO_CALLCONV libretro_host_video_refresh_callback(const void* data, unsigned width, unsigned height, size_t pitch);
void RETRO_CALLCONV libretro_host_audio_sample_callback(int16_t left, int16_t right);
size_t RETRO_CALLCONV libretro_host_audio_sample_batch_callback(const int16_t* data, size_t frames);
void RETRO_CALLCONV libretro_host_input_poll_callback(void);
int16_t RETRO_CALLCONV libretro_host_input_state_callback(unsigned port, unsigned device, unsigned index, unsigned id);

// The rumble callback handed to cores (GET_RUMBLE_INTERFACE); it writes
// into the current host's `rumble`. For libretro_environment.cpp.
retro_set_rumble_state_t libretro_host_rumble_callback();

// libretro_host.cpp
bool libretro_host_copy_path(char* destination, size_t destination_size, const char* source, const char* what);

// libretro_host_files.cpp
bool libretro_host_game_file_path(const LibretroHost* host, const char* directory, const char* extension, char* out, size_t out_size);
bool libretro_host_set_game_name(LibretroHost* host);
bool libretro_host_set_special_game_name(LibretroHost* host);
void libretro_host_set_memory_files(LibretroHost* host);
void libretro_host_set_special_memory_files(LibretroHost* host, const LibretroSubsystem* subsystem);
void libretro_host_load_memory_regions(LibretroHost* host);

// libretro_host_events.cpp
void libretro_host_tell_event(LibretroHost* host, LibretroHostEvent event, const uint8_t* data, uint32_t size);

bool libretro_host_claim_library(const DynamicLibrary* library);
void libretro_host_release_library(const DynamicLibrary* library);
