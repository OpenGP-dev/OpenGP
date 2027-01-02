# The renderer (SDL3 GPU) and its shaders.

include(FetchContent)

# glslang compiles the GLSL shaders to SPIR-V at build time: an installed
# glslangValidator (e.g. from the Vulkan SDK) if found, else built from the
# pinned release.
find_program(OPENGP_GLSLANG NAMES glslangValidator)
if(OPENGP_GLSLANG)
  set(glslang_command ${OPENGP_GLSLANG})
  set(glslang_depends)
else()
  set(ENABLE_OPT OFF CACHE BOOL "" FORCE)
  set(ENABLE_HLSL OFF CACHE BOOL "" FORCE)
  set(ENABLE_SPVREMAPPER OFF CACHE BOOL "" FORCE)
  set(ENABLE_GLSLANG_BINARIES ON CACHE BOOL "" FORCE)
  set(ENABLE_PCH OFF CACHE BOOL "" FORCE)
  set(GLSLANG_TESTS OFF CACHE BOOL "" FORCE)
  set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
  set(BUILD_EXTERNAL OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(glslang
    URL https://github.com/KhronosGroup/glslang/archive/refs/tags/16.6.0.tar.gz
    URL_HASH SHA256=9c09b901149c729df745057dafa815278aaa101b84d2b6e14f16a42de52f97f2
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  FetchContent_MakeAvailable(glslang)
  set(glslang_command $<TARGET_FILE:glslang-standalone>)
  set(glslang_depends glslang-standalone)
endif()

# The shaders are also converted from SPIR-V with SPIRV-Cross, for SDL's other
# backends, using the resource bindings each one expects:
#  - Metal (macOS): the Metal Shading Language, with textures, samplers and
#    buffers numbered by their binding. When Apple's Metal compiler tools
#    (metal and metallib via xcrun) are available at build time, the MSL is
#    also precompiled into binary .metallib libraries so cold launches skip
#    runtime MSL compilation, keeping MSL source as an automatic fallback.
#  - Direct3D 12 (Windows, for PCs without a Vulkan driver): HLSL, compiled to
#    DXBC (shader model 5.1) by compile_dxbc.cpp with the shader compiler that
#    comes with Windows (d3dcompiler_47.dll), so this needs a Windows build
#    machine. SDL's register spaces are the GLSL descriptor sets (textures and
#    samplers t/s in space 0 for vertex shaders and 2 for pixel shaders,
#    uniform buffers b in spaces 1 and 3) and registers are the bindings,
#    which is how SPIRV-Cross numbers them.
option(OPENGP_METAL_SHADERS "Also build the shaders as Metal Shading Language (SDL's Metal backend)" ${APPLE})
option(OPENGP_METAL_PRECOMPILE "Precompile Metal shaders to .metallib at build time (macOS; falls back to MSL if unavailable)" ${APPLE})
set(OPENGP_HAVE_METALLIB OFF)
if(OPENGP_METAL_SHADERS AND APPLE AND OPENGP_METAL_PRECOMPILE)
  if(CMAKE_OSX_DEPLOYMENT_TARGET)
    set(metal_min_version "${CMAKE_OSX_DEPLOYMENT_TARGET}")
  else()
    set(metal_min_version "13.0")
  endif()
  find_program(OPENGP_XCRUN NAMES xcrun)
  if(OPENGP_XCRUN)
    execute_process(
      COMMAND ${OPENGP_XCRUN} -sdk macosx -f metal
      OUTPUT_VARIABLE _metal_compiler
      ERROR_QUIET
      OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE _metal_find_rc)
    execute_process(
      COMMAND ${OPENGP_XCRUN} -sdk macosx -f metallib
      OUTPUT_VARIABLE _metallib_tool
      ERROR_QUIET
      OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE _metallib_find_rc)
    # Also run `metal --version`: newer Xcode versions can resolve a shim path
    # from `-f metal` even when the separate Metal Toolchain is not installed.
    if(_metal_find_rc EQUAL 0 AND _metallib_find_rc EQUAL 0
       AND EXISTS "${_metal_compiler}" AND EXISTS "${_metallib_tool}")
      execute_process(
        COMMAND ${OPENGP_XCRUN} -sdk macosx metal --version
        OUTPUT_QUIET ERROR_QUIET
        RESULT_VARIABLE _metal_run_rc)
      if(_metal_run_rc EQUAL 0)
        set(OPENGP_HAVE_METALLIB ON)
        message(STATUS "Precompiling Metal shaders to .metallib (macOS >= ${metal_min_version})")
      else()
        message(STATUS "Metal shader compiler found but not runnable; falling back to runtime MSL compilation")
      endif()
    else()
      message(STATUS "Metal shader compiler (metal/metallib) not found via xcrun; falling back to runtime MSL compilation")
    endif()
  else()
    message(STATUS "xcrun not found; falling back to runtime MSL compilation")
  endif()
endif()
set(d3d12_shaders_default OFF)
if(WIN32 AND (NOT CMAKE_CROSSCOMPILING OR CMAKE_CROSSCOMPILING_EMULATOR))
  set(d3d12_shaders_default ON)
endif()
option(OPENGP_D3D12_SHADERS "Also build the shaders as DXBC (SDL's Direct3D 12 backend; Windows)" ${d3d12_shaders_default})
if(OPENGP_D3D12_SHADERS AND NOT WIN32)
  message(FATAL_ERROR "OPENGP_D3D12_SHADERS needs a Windows build: the shaders are compiled with d3dcompiler_47.dll")
endif()
if(OPENGP_METAL_SHADERS OR OPENGP_D3D12_SHADERS)
  set(SPIRV_CROSS_CLI ON CACHE BOOL "" FORCE)
  set(SPIRV_CROSS_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
  set(SPIRV_CROSS_SKIP_INSTALL ON CACHE BOOL "" FORCE)
  set(SPIRV_CROSS_ENABLE_C_API OFF CACHE BOOL "" FORCE)  # the CLI needs the other backends
  FetchContent_Declare(spirv_cross
    URL https://github.com/KhronosGroup/SPIRV-Cross/archive/refs/tags/vulkan-sdk-1.4.357.0.tar.gz
    URL_HASH SHA256=97c910326afdd44d794ce8561326fa675fd1958b27142f03295403044d639639
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  FetchContent_MakeAvailable(spirv_cross)
endif()
if(OPENGP_D3D12_SHADERS)
  add_executable(opengp_compile_dxbc compile_dxbc.cpp)
  target_link_libraries(opengp_compile_dxbc PRIVATE opengp_warnings)
endif()

# opengp_shader(<source> <header name> <array name> [glslang args...])
#
# SPIR-V in <header name>.h as `<array name>`; with OPENGP_METAL_SHADERS also
# MSL in <header name>_msl.cpp as `<array name>Msl` (and `<array name>Msl_size`),
# and when OPENGP_HAVE_METALLIB is set also precompiled Metal libraries in
# <header name>_metallib.cpp as `<array name>Metallib` (and
# `<array name>Metallib_size`); with OPENGP_D3D12_SHADERS DXBC in
# <header name>_dxbc.cpp as `<array name>Dxbc` (and `<array name>Dxbc_size`).
set(shader_out ${CMAKE_CURRENT_BINARY_DIR}/shaders)
set(shader_headers)
set(shader_sources)
function(opengp_shader source name array)
  set(src ${CMAKE_CURRENT_SOURCE_DIR}/shaders/${source})
  set(out ${shader_out}/${name}.h)
  add_custom_command(
    OUTPUT ${out}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${shader_out}
    COMMAND ${glslang_command} -V --target-env vulkan1.0 ${ARGN} --vn ${array} -o ${out} ${src}
    DEPENDS ${src} ${glslang_depends}
    COMMENT "Compiling shader ${name}"
    VERBATIM)
  set(shader_headers ${shader_headers} ${out} PARENT_SCOPE)
  set(sources ${shader_sources})
  if(OPENGP_METAL_SHADERS OR OPENGP_D3D12_SHADERS)
    # The SPIR-V as a file too, for SPIRV-Cross.
    set(spv ${shader_out}/${name}.spv)
    add_custom_command(
      OUTPUT ${spv}
      COMMAND ${CMAKE_COMMAND} -E make_directory ${shader_out}
      COMMAND ${glslang_command} -V --target-env vulkan1.0 ${ARGN} -o ${spv} ${src}
      DEPENDS ${src} ${glslang_depends}
      COMMENT "Compiling shader ${name} for SPIRV-Cross"
      VERBATIM)
  endif()
  if(OPENGP_METAL_SHADERS)
    set(msl ${shader_out}/${name}.metal)
    set(cpp ${shader_out}/${name}_msl.cpp)
    add_custom_command(
      OUTPUT ${msl} ${cpp}
      COMMAND $<TARGET_FILE:spirv-cross> ${spv} --msl --msl-version 20100 --msl-decoration-binding
              --output ${msl}
      COMMAND ${CMAKE_COMMAND} -DINPUT=${msl} -DOUTPUT=${cpp} -DNAME=${array}Msl
              -P ${PROJECT_SOURCE_DIR}/cmake/embed.cmake
      DEPENDS ${spv} spirv-cross ${PROJECT_SOURCE_DIR}/cmake/embed.cmake
      COMMENT "Converting shader ${name} to Metal"
      VERBATIM)
    list(APPEND sources ${cpp})
    if(OPENGP_HAVE_METALLIB)
      set(air ${shader_out}/${name}.air)
      set(metallib ${shader_out}/${name}.metallib)
      set(metallib_cpp ${shader_out}/${name}_metallib.cpp)
      add_custom_command(
        OUTPUT ${metallib_cpp}
        BYPRODUCTS ${air} ${metallib}
        COMMAND ${OPENGP_XCRUN} -sdk macosx metal -O2 -std=macos-metal2.1
                -mmacosx-version-min=${metal_min_version} -Wno-unused-const-variable
                -c ${msl} -o ${air}
        COMMAND ${OPENGP_XCRUN} -sdk macosx metallib ${air} -o ${metallib}
        COMMAND ${CMAKE_COMMAND} -DINPUT=${metallib} -DOUTPUT=${metallib_cpp} -DNAME=${array}Metallib
                -P ${PROJECT_SOURCE_DIR}/cmake/embed.cmake
        DEPENDS ${msl} ${PROJECT_SOURCE_DIR}/cmake/embed.cmake
        COMMENT "Precompiling shader ${name} to Metal library"
        VERBATIM)
      list(APPEND sources ${metallib_cpp})
    endif()
  endif()
  if(OPENGP_D3D12_SHADERS)
    if(source MATCHES "\\.vert$")
      set(stage vs)
    else()
      set(stage ps)
    endif()
    set(hlsl ${shader_out}/${name}.hlsl)
    set(dxbc ${shader_out}/${name}.dxbc)
    set(cpp ${shader_out}/${name}_dxbc.cpp)
    add_custom_command(
      OUTPUT ${cpp}
      COMMAND $<TARGET_FILE:spirv-cross> ${spv} --hlsl --shader-model 51 --output ${hlsl}
      COMMAND opengp_compile_dxbc ${stage} ${hlsl} ${dxbc}
      COMMAND ${CMAKE_COMMAND} -DINPUT=${dxbc} -DOUTPUT=${cpp} -DNAME=${array}Dxbc
              -P ${PROJECT_SOURCE_DIR}/cmake/embed.cmake
      DEPENDS ${spv} spirv-cross opengp_compile_dxbc ${PROJECT_SOURCE_DIR}/cmake/embed.cmake
      COMMENT "Converting shader ${name} to Direct3D 12 (DXBC)"
      VERBATIM)
    list(APPEND sources ${cpp})
  endif()
  set(shader_sources ${sources} PARENT_SCOPE)
endfunction()

opengp_shader(tev.vert tev_vert kTevVert)
opengp_shader(tev.vert tev_vert_compact_full kTevVertCompactFull -DCOMPACT_VERTEX)
opengp_shader(tev_compact.vert tev_vert_c1 kTevVertC1 -DTEX1_ONLY)
opengp_shader(tev_compact.vert tev_vert_c2 kTevVertC2)
opengp_shader(tev.frag tev_frag kTevFrag)
opengp_shader(tev.frag tev_frag_early kTevFragEarly -DEARLY_Z)
opengp_shader(tev_fast1_mod.frag tev_1s_mod kTev1sMod -DEARLY_Z)
opengp_shader(tev_fast1_mod.frag tev_1s_mod_at kTev1sModAt -DALPHA_TEST)
opengp_shader(tev_fast1_mod.frag tev_1s_mod_fog kTev1sModFog -DEARLY_Z -DHAS_FOG)
opengp_shader(tev_fast1_mod.frag tev_1s_mod_at_fog kTev1sModAtFog -DALPHA_TEST -DHAS_FOG)
opengp_shader(tev_fast.frag tev_fast1 kTevFast1 -DSTAGES=1 -DEARLY_Z)
opengp_shader(tev_fast.frag tev_fast1_at kTevFast1At -DSTAGES=1 -DALPHA_TEST)
opengp_shader(tev_fast.frag tev_fast1_fog kTevFast1Fog -DSTAGES=1 -DEARLY_Z -DHAS_FOG)
opengp_shader(tev_fast.frag tev_fast1_at_fog kTevFast1AtFog -DSTAGES=1 -DALPHA_TEST -DHAS_FOG)
opengp_shader(tev_2s_mod.frag tev_2s_mod kTev2sMod -DEARLY_Z)
opengp_shader(tev_2s_mod.frag tev_2s_mod_at kTev2sModAt -DALPHA_TEST)
opengp_shader(tev_2s_mod.frag tev_2s_mod_fog kTev2sModFog -DEARLY_Z -DHAS_FOG)
opengp_shader(tev_2s_mod.frag tev_2s_mod_at_fog kTev2sModAtFog -DALPHA_TEST -DHAS_FOG)
opengp_shader(tev_fast.frag tev_fast2 kTevFast2 -DSTAGES=2 -DEARLY_Z)
opengp_shader(tev_fast.frag tev_fast2_at kTevFast2At -DSTAGES=2 -DALPHA_TEST)
opengp_shader(tev_fast.frag tev_fast2_fog kTevFast2Fog -DSTAGES=2 -DEARLY_Z -DHAS_FOG)
opengp_shader(tev_fast.frag tev_fast2_at_fog kTevFast2AtFog -DSTAGES=2 -DALPHA_TEST -DHAS_FOG)
opengp_shader(tev_fast.frag tev_fast3 kTevFast3 -DSTAGES=3 -DEARLY_Z)
opengp_shader(tev_fast.frag tev_fast3_at kTevFast3At -DSTAGES=3 -DALPHA_TEST)
opengp_shader(tev_fast.frag tev_fast3_fog kTevFast3Fog -DSTAGES=3 -DEARLY_Z -DHAS_FOG)
opengp_shader(tev_fast.frag tev_fast3_at_fog kTevFast3AtFog -DSTAGES=3 -DALPHA_TEST -DHAS_FOG)
opengp_shader(tev_3s_lit.frag tev_3s_lit kTev3sLit -DEARLY_Z)
opengp_shader(tev_3s_lit.frag tev_3s_lit_fog kTev3sLitFog -DEARLY_Z -DHAS_FOG)
opengp_shader(fullscreen.vert fullscreen_vert kFullscreenVert)
opengp_shader(copy.frag copy_frag kCopyFrag)
opengp_shader(color.frag color_frag kColorFrag)
opengp_shader(blit.frag blit_frag kBlitFrag)
opengp_shader(sample.frag sample_frag kSampleFrag)
opengp_shader(read_depth.frag read_depth_frag kReadDepthFrag)

add_library(opengp_video STATIC renderer.cpp png.cpp ${shader_headers} ${shader_sources})
target_include_directories(opengp_video PRIVATE ${shader_out})
if(OPENGP_METAL_SHADERS)
  target_compile_definitions(opengp_video PRIVATE OPENGP_METAL_SHADERS)
endif()
if(OPENGP_HAVE_METALLIB)
  target_compile_definitions(opengp_video PRIVATE OPENGP_HAVE_METALLIB)
endif()
if(OPENGP_D3D12_SHADERS)
  target_compile_definitions(opengp_video PRIVATE OPENGP_D3D12_SHADERS)
endif()
target_link_libraries(opengp_video
  PUBLIC opengp_machine SDL3::SDL3
  PRIVATE opengp_warnings)
