#pragma once

// The clock a core's cartridge reads (RETRO_ENVIRONMENT_GET_CALENDAR_TIME_INTERFACE,
// src/link/libretro_calendar.h): the device's, except while a LibretroRollback
// plays the game (LibretroHost::rolls_back). It is held then: the core goes on
// from the time in its state by the frames it runs, so every device of a
// netplay sees the same time, and a frame run again the same second.
//
// A core that doesn't ask reads the device's clock by itself, as always.

struct LibretroHost;
struct retro_calendar_time_interface;

// Before a game loads: the time and the time zone it keeps while loaded.
void libretro_host_calendar_start(LibretroHost* host);

// Answers the environment call; false for a version 0.
bool libretro_host_calendar_environment(retro_calendar_time_interface* calendar);
