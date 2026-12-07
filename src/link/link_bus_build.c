/* Builds link_bus.c (RetroArch pull request #20167, unchanged) against the
 * libretro.h this project already has plus the link part of the pull
 * request's libretro.h (libretro_link.h): link_bus.h includes <libretro.h>,
 * which is the older header here, so the link types are declared first. */

#include <libretro.h>

#include "libretro_link.h"

#include "link_bus.c"
