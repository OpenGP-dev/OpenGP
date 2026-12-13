# Paths and arguments as UTF-8 (os/utf8.h), for the runtime, the recompiler
# and the installer.
add_library(opengp_utf8 STATIC os/utf8.cpp)
target_include_directories(opengp_utf8 PUBLIC .)
target_link_libraries(opengp_utf8 PRIVATE opengp_warnings)
if(WIN32)
  target_link_libraries(opengp_utf8 PRIVATE shell32)
endif()

# Helpers for the host's side that have no part in the emulated machine, for
# the installer, the online services and Discord: running other programs
# (os/process.h), SHA-256 (os/sha256.h) and JSON (os/json.h).
add_library(opengp_host STATIC os/json.cpp os/process.cpp os/sha256.cpp)
target_include_directories(opengp_host PUBLIC .)
target_link_libraries(opengp_host PRIVATE opengp_utf8 opengp_warnings)

# The CPU core: needed by everything that runs guest code (tests included).
add_library(ppc_runtime STATIC
  ppc/dispatch.cpp
  ppc/fp.cpp
  ppc/hooks.cpp
  ppc/interpreter.cpp
  ppc/memory.cpp
  ppc/module.cpp
  ppc/ops.cpp
  ppc/trace.cpp
)
target_include_directories(ppc_runtime PUBLIC .)
target_link_libraries(ppc_runtime
  PUBLIC gekko_isa opengp_guest_flags
  PRIVATE opengp_warnings)

# The emulated machine around the CPU: hardware, OS support, boot, disc.
add_library(opengp_machine STATIC
  audio/wav.cpp
  camera/jpeg.cpp
  camera/namcam.cpp
  disc/chd.cpp
  disc/disc.cpp
  disc/sha1.cpp
  dsp/accelerator.cpp
  dsp/ax.cpp
  gx/decoder.cpp
  gx/frontend.cpp
  gx/gpu.cpp
  gx/texture.cpp
  gx/transform.cpp
  gx/vertex_loader.cpp
  hw/ai.cpp
  hw/di.cpp
  hw/dsp.cpp
  hw/exi.cpp
  hw/hardware.cpp
  hw/si.cpp
  hw/vi.cpp
  input/script.cpp
  machine.cpp
  os/atomic_file.cpp
  os/boot.cpp
  os/crash.cpp
  os/notice.cpp
  os/printf.cpp
  os/reboot.cpp
  os/thread_priority.cpp
  os/threads.cpp
  triforce/baseboard.cpp
  triforce/card_folder.cpp
  triforce/io_ports.cpp
  triforce/jvsio.cpp
  triforce/mediaboard.cpp
  triforce/magcard.cpp
  triforce/mkgp.cpp
  triforce/host_socket.cpp
  triforce/link.cpp
  triforce/network.cpp
)
target_include_directories(opengp_machine PUBLIC .)

# The boot ROM's fonts (free replacements; see thirdparty/gc-fonts), embedded.
set(font_dir ${PROJECT_SOURCE_DIR}/thirdparty/gc-fonts)
foreach(font western japanese)
  set(out ${CMAKE_CURRENT_BINARY_DIR}/ipl_font_${font}.cpp)
  add_custom_command(
    OUTPUT ${out}
    COMMAND ${CMAKE_COMMAND} -DINPUT=${font_dir}/font_${font}.bin -DOUTPUT=${out} -DNAME=kIplFont_${font}
            -P ${PROJECT_SOURCE_DIR}/cmake/embed.cmake
    DEPENDS ${font_dir}/font_${font}.bin ${PROJECT_SOURCE_DIR}/cmake/embed.cmake
    VERBATIM)
  target_sources(opengp_machine PRIVATE ${out})
endforeach()
find_package(Threads REQUIRED)
include(${PROJECT_SOURCE_DIR}/cmake/chd.cmake)
target_link_libraries(opengp_machine
  PUBLIC ppc_runtime opengp_utf8 Threads::Threads
  PRIVATE opengp_chd opengp_warnings)
if(WIN32)
  target_link_libraries(opengp_machine PRIVATE winmm dbghelp ws2_32 iphlpapi)
else()
  # Shift JIS text from the games (os/printf.h); iconv is part of glibc, and
  # its own library on macOS.
  find_package(Iconv)
  if(Iconv_FOUND)
    target_link_libraries(opengp_machine PRIVATE Iconv::Iconv)
    target_compile_definitions(opengp_machine PRIVATE OPENGP_HAVE_ICONV)
  endif()
endif()

if(OPENGP_BUILD_VIDEO OR OPENGP_BUILD_INPUT)
  include(${PROJECT_SOURCE_DIR}/cmake/sdl3.cmake)

  # The player's input devices.
  add_library(opengp_input STATIC
    input/capture.cpp
    input/controls_file.cpp
    input/force_feedback.cpp
    input/host.cpp)
  if(WIN32)
    target_sources(opengp_input PRIVATE input/system_keys_win32.cpp)
  endif()
  target_link_libraries(opengp_input
    PUBLIC opengp_machine SDL3::SDL3
    PRIVATE tomlplusplus opengp_warnings)

  # The camera's pictures from a webcam (SDL3).
  add_library(opengp_webcam STATIC camera/webcam.cpp)
  target_link_libraries(opengp_webcam
    PUBLIC opengp_machine SDL3::SDL3
    PRIVATE opengp_warnings)
endif()

if(OPENGP_BUILD_VIDEO)
  add_subdirectory(video)

  # Sound output (SDL3).
  add_library(opengp_audio STATIC audio/host.cpp)
  target_link_libraries(opengp_audio
    PUBLIC opengp_machine SDL3::SDL3
    PRIVATE opengp_warnings)

  # Dear ImGui, for the menu: the pinned release, built with its SDL3 and
  # SDL GPU backends.
  include(FetchContent)
  FetchContent_Declare(imgui
    URL https://github.com/ocornut/imgui/archive/refs/tags/v1.92.9b.tar.gz
    URL_HASH SHA256=21d8a0a565e85dce943e375db00812c2f3f0ab21f3f0f7964e364a63422d7f99
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  FetchContent_MakeAvailable(imgui)
  add_library(imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_sdlgpu3.cpp)
  target_include_directories(imgui SYSTEM PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
  target_compile_definitions(imgui PUBLIC IMGUI_DEFINE_MATH_OPERATORS)  # ImVec2 arithmetic, for the menu's widgets
  target_link_libraries(imgui PUBLIC SDL3::SDL3)
endif()

# The player's settings (user/settings.toml).
add_library(opengp_settings STATIC app/paths.cpp app/settings.cpp)
target_link_libraries(opengp_settings
  PUBLIC opengp_machine
  PRIVATE tomlplusplus opengp_warnings)
# Where user/ and the images are: the source tree, or next to the executable
# in an installed package (app/paths.h).
target_compile_definitions(opengp_settings PRIVATE OPENGP_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
if(OPENGP_PACKAGE)
  target_compile_definitions(opengp_settings PRIVATE OPENGP_PACKAGE)
endif()

# Discord Rich Presence: Discord's local connection (no SDK), and what it
# shows for the games.
add_library(opengp_discord STATIC discord/ipc.cpp discord/presence.cpp app/rich_presence.cpp)
target_include_directories(opengp_discord PUBLIC .)
target_link_libraries(opengp_discord
  PUBLIC gekko_isa Threads::Threads
  PRIVATE opengp_host opengp_warnings)

# The online services (online/client.h): signing in, and the Internet
# Ranking. Requests go through the system's curl.
add_library(opengp_online STATIC online/client.cpp online/http.cpp online/loopback.cpp)
target_include_directories(opengp_online PUBLIC .)
target_link_libraries(opengp_online
  PUBLIC opengp_host Threads::Threads
  PRIVATE opengp_machine tomlplusplus opengp_warnings)
if(WIN32)
  # online/loopback.cpp: the browser comes back to OpenGP on 127.0.0.1.
  target_link_libraries(opengp_online PRIVATE ws2_32)
endif()

# The launcher the games share: settings, window, sound, controls, menu.
add_library(opengp_app STATIC app/launcher.cpp app/hang_watch.cpp)
target_link_libraries(opengp_app
  PUBLIC opengp_machine opengp_settings opengp_discord opengp_online
  PRIVATE opengp_warnings)
target_compile_definitions(opengp_app PRIVATE OPENGP_VERSION="${PROJECT_VERSION}")
if(OPENGP_BUILD_VIDEO)
  target_sources(opengp_app PRIVATE app/menu.cpp app/menu_theme.cpp app/menu_widgets.cpp app/profiler.cpp)
  target_link_libraries(opengp_app PUBLIC opengp_video opengp_input opengp_audio opengp_webcam imgui)
  target_compile_definitions(opengp_app PRIVATE OPENGP_VIDEO)
  # The menu's typeface (thirdparty/fonts/mplus-rounded-1c), embedded.
  set(menu_font_dir ${PROJECT_SOURCE_DIR}/thirdparty/fonts/mplus-rounded-1c)
  foreach(weight Regular ExtraBold)
    set(out ${CMAKE_CURRENT_BINARY_DIR}/menu_font_${weight}.cpp)
    add_custom_command(
      OUTPUT ${out}
      COMMAND ${CMAKE_COMMAND} -DINPUT=${menu_font_dir}/MPLUSRounded1c-${weight}.ttf -DOUTPUT=${out}
              -DNAME=kMenuFont${weight} -P ${PROJECT_SOURCE_DIR}/cmake/embed.cmake
      DEPENDS ${menu_font_dir}/MPLUSRounded1c-${weight}.ttf ${PROJECT_SOURCE_DIR}/cmake/embed.cmake
      VERBATIM)
    target_sources(opengp_app PRIVATE ${out})
  endforeach()
endif()
