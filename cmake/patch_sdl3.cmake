# Patches the pinned SDL's source (sdl3.cmake runs this as its PATCH_COMMAND, in the source folder;
# a CMake script, as Windows has no `patch`). It may run again on a source it has patched already.
#
# SDL's Vulkan backend skips every GPU whose driver doesn't claim to conform to Vulkan. Mesa's RADV
# doesn't for AMD's first GCN cards (Radeon HD 7000, R7 240), though it draws on them, so OpenGP
# would have no GPU there. With this patch SDL takes such a GPU while the hint
# OPENGP_VULKAN_ALLOW_NONCONFORMANT is on; Renderer::create_device (runtime/video/renderer.cpp) turns
# it on only when no other GPU can be used. Without the hint SDL behaves as released.
if(NOT SDL_DIR)
  set(SDL_DIR ${CMAKE_CURRENT_SOURCE_DIR})
endif()
set(file ${SDL_DIR}/src/gpu/vulkan/SDL_gpu_vulkan.c)
set(hint OPENGP_VULKAN_ALLOW_NONCONFORMANT)
set(before "    if (!isConformant) {")
set(after "    // Altered by OpenGP: the hint isn't in the original SDL.
    if (!isConformant && !SDL_GetHintBoolean(\"${hint}\", false)) {")

if(NOT EXISTS "${file}")
  message(FATAL_ERROR "patch_sdl3.cmake: no ${file}")
endif()
file(READ "${file}" source)
string(FIND "${source}" "${hint}" patched)
if(NOT patched EQUAL -1)
  return()
endif()
string(FIND "${source}" "${before}" first)
string(FIND "${source}" "${before}" last REVERSE)
if(first EQUAL -1 OR NOT first EQUAL last)
  message(FATAL_ERROR "patch_sdl3.cmake: SDL's check for a conformant Vulkan driver isn't where it was in ${file}. "
                      "Has SDL's version changed? Update cmake/patch_sdl3.cmake to match.")
endif()
string(REPLACE "${before}" "${after}" source "${source}")
file(WRITE "${file}" "${source}")
message(STATUS "Patched SDL: ${hint}")
