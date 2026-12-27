# host-libretro

multitap's libretro host: loads a libretro core and implements the libretro
API (environment, video, audio, input, options, subsystems, save RAM, savestates) as a
static library, with no SDL and no GUI. Also here:

- the link session (`src/libretro_link_session`): several hosts in one process
  whose cores are joined by a link cable (experimental), and netpacket between
  them (`src/libretro_netpacket`) for cores that give it instead (melonDS DS)
- `src/link/`: the link bus and the link interface's header, third-party code
  from RetroArch pull request #20167, MIT (its own license notes are in the files)
- `host_libretro_linked` (`src/libretro_linked_core`): a core linked into the
  program instead of loaded from a file, for the browser build
- `libretro_core_info` (`tools/core_info.cpp`): loads a core and reports what it does
- `libretro_link_pair` (`tools/link_pair.cpp`): two to four consoles of one
  core and game joined by the link cable, with no window
- the host's tests

A library: it doesn't build on its own. A frontend (piccolo,
libretro-test-frontend, ...) adds it as a submodule, after hosts-common, and
defines `libretro_api` (libretro.h from libretro-common). With the frontend's
tests on (`MULTITAP_BUILD_TESTS`), adding test-libretro first adds the Test
libretro checks.

MIT License (see LICENSE).
