// The clock a core's cartridge reads (libretro_host_calendar.h).

#include "libretro_host_calendar.h"

#include <chrono>
#include <ctime>

#include "libretro.h"
#include "libretro_calendar.h"
#include "libretro_host_internal.h"

constexpr int64_t NANOSECONDS = 1000000000;

// Days from 1970-01-01 to a date of the Gregorian calendar.
static int64_t days_to(int64_t year, int64_t month, int64_t day)
{
    // Years that begin in March, so a leap day is a year's last.
    year -= month <= 2 ? 1 : 0;
    int64_t era = (year >= 0 ? year : year - 399) / 400;
    int64_t year_of_era = year - era * 400;
    int64_t day_of_year = (153 * (month > 2 ? month - 3 : month + 9) + 2) / 5 + day - 1;
    int64_t day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    return era * 146097 + day_of_era - 719468;
}

// The device's time zone at a moment, in seconds east of UTC, daylight saving
// included. 0 if the system can't say.
static int32_t zone_offset(std::time_t now)
{
    std::tm local = {};
#if defined(_WIN32)
    bool ok = localtime_s(&local, &now) == 0;
#else
    bool ok = localtime_r(&now, &local) != nullptr;
#endif
    if (!ok)
    {
        return 0;
    }
    int64_t days = days_to(static_cast<int64_t>(local.tm_year) + 1900, static_cast<int64_t>(local.tm_mon) + 1, local.tm_mday);
    int64_t seconds = days * 86400 + static_cast<int64_t>(local.tm_hour) * 3600 + static_cast<int64_t>(local.tm_min) * 60 + local.tm_sec;
    return static_cast<int32_t>(seconds - static_cast<int64_t>(now));
}

static int64_t nanoseconds_now(const LibretroHost* host)
{
    std::chrono::nanoseconds now = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<int64_t>(now.count()) + host->calendar_ahead * NANOSECONDS;
}

static void fill_time(const LibretroHost* host, int64_t nanoseconds, retro_calendar_time* time)
{
    time->sec = nanoseconds / NANOSECONDS;
    time->nsec = static_cast<int32_t>(nanoseconds % NANOSECONDS);
    time->utc_offset = host->calendar_offset;
}

void libretro_host_calendar_start(LibretroHost* host)
{
    host->calendar_start = nanoseconds_now(host);
    host->calendar_offset = zone_offset(static_cast<std::time_t>(host->calendar_start / NANOSECONDS));
}

// From a thread of the core's own there is no telling whose clock it is: held.
static bool RETRO_CALLCONV get_start_time(retro_calendar_time* time)
{
    const LibretroHost* host = libretro_host_current();
    if (host == nullptr || time == nullptr)
    {
        return false;
    }
    fill_time(host, host->calendar_start, time);
    return true;
}

static bool RETRO_CALLCONV get_current_time(retro_calendar_time* time)
{
    const LibretroHost* host = libretro_host_current();
    if (host == nullptr || time == nullptr || host->rolls_back)
    {
        return false;
    }
    fill_time(host, nanoseconds_now(host), time);
    return true;
}

// The standard offset without daylight saving isn't known here.
static bool RETRO_CALLCONV get_zone(retro_calendar_zone*)
{
    return false;
}

bool libretro_host_calendar_environment(retro_calendar_time_interface* calendar)
{
    if (calendar->interface_version == 0)
    {
        return false;
    }
    calendar->interface_version = RETRO_CALENDAR_TIME_INTERFACE_VERSION;
    calendar->get_start_time = get_start_time;
    calendar->get_current_time = get_current_time;
    calendar->get_zone = get_zone;
    return true;
}
