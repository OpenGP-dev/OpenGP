# libchdr, for disc images in MAME's CHD format (runtime/disc/chd.h): the
# pinned commit, built from its single-file build (unity.c) into one static
# library with its decompressors (LZMA, miniz's Deflate, Zstandard, dr_flac).
# Its own CMakeLists isn't used: the installer package ships the runtime's
# libraries, and one library is simpler to ship than five.
include(FetchContent)
FetchContent_Declare(libchdr
  URL https://github.com/rtissera/libchdr/archive/47d794151b2b64f6aba60304e6480f4f5a2bc24b.tar.gz
  URL_HASH SHA256=ee1131e748a2c7d7559b7054540ebe49637433901f92071560df52e369f7c7af
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
  # Fetched, not added: no add_subdirectory() of its CMakeLists.
  SOURCE_SUBDIR do-not-add)
FetchContent_MakeAvailable(libchdr)

# unity.c leaves out the A/V codec at this commit (added there later).
add_library(opengp_chd STATIC ${libchdr_SOURCE_DIR}/unity.c ${libchdr_SOURCE_DIR}/src/libchdr_codec_avhuff.c)
target_include_directories(opengp_chd SYSTEM PUBLIC ${libchdr_SOURCE_DIR}/include)
set_target_properties(opengp_chd PROPERTIES C_STANDARD 99 POSITION_INDEPENDENT_CODE ON)
# Third-party code: its warnings are its own.
if(CMAKE_C_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
  target_compile_options(opengp_chd PRIVATE /w)
else()
  target_compile_options(opengp_chd PRIVATE -w)
endif()
