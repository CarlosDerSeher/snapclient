# 3.1 is OK for most parts. However:
# 3.3 is needed in src/libFLAC
# 3.5 is needed in src/libFLAC/ia32
# 3.9 is needed in 'doc' because of doxygen_add_docs()
cmake_minimum_required(VERSION 3.5)

file(GLOB srcs "flac/src/libFLAC/*.c")
list(FILTER srcs EXCLUDE REGEX ".*ogg.*\\.c$")
list(FILTER srcs EXCLUDE REGEX "windows_unicode_filenames\\.c$")

# 1.5.0 calls lstat() there, which newlib lacks; the metadata level 1/2 API is not used.
list(FILTER srcs EXCLUDE REGEX "/metadata_iterators\\.c$")

# patches/*.patch are applied to copies in the build directory; the submodule stays unmodified.
# git apply stops the build if a patch doesn't apply, so a libFLAC update can't silently drop
# one. README.md in this directory explains them.
set(flac_dir "${CMAKE_CURRENT_LIST_DIR}/flac")
set(flac_patched "${CMAKE_CURRENT_BINARY_DIR}/patched")
file(GLOB flac_patches "${CMAKE_CURRENT_LIST_DIR}/patches/*.patch")
list(SORT flac_patches)
# all FLAC headers, so "format.h" included from another FLAC header is the patched one too;
# the stock ones are not on any include path
file(GLOB flac_headers RELATIVE "${flac_dir}" "${flac_dir}/include/FLAC/*.h")
set(flac_patched_files src/libFLAC/bitreader.c src/libFLAC/stream_decoder.c ${flac_headers})
# share/*.h, which libFLAC itself needs, go to a private directory, so flac/include (with the
# stock FLAC headers) is on no include path at all
file(GLOB flac_share_headers RELATIVE "${flac_dir}/include" "${flac_dir}/include/share/*.h")

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
  find_package(Git REQUIRED)
  set(stage "${CMAKE_CURRENT_BINARY_DIR}/patch_stage")
  file(REMOVE_RECURSE "${stage}")
  foreach(f ${flac_patched_files})
    configure_file("${flac_dir}/${f}" "${stage}/${f}" COPYONLY)
  endforeach()
  # GIT_CEILING_DIRECTORIES: the build directory may be inside the snapclient repository, and
  # git apply in a repository subdirectory would skip the patch paths instead of applying them
  execute_process(
    COMMAND ${CMAKE_COMMAND} -E env "GIT_CEILING_DIRECTORIES=${CMAKE_CURRENT_BINARY_DIR}"
            ${GIT_EXECUTABLE} apply --verbose ${flac_patches}
    WORKING_DIRECTORY "${stage}"
    RESULT_VARIABLE result OUTPUT_VARIABLE out ERROR_VARIABLE out)
  if(NOT result EQUAL 0 OR out MATCHES "Skipped patch")
    message(FATAL_ERROR "flac: a patch in components/flac/patches doesn't apply, update it:\n${out}")
  endif()
  # copy only changed files, so the rest keep their timestamps and are not rebuilt
  foreach(f ${flac_patched_files})
    configure_file("${stage}/${f}" "${flac_patched}/${f}" COPYONLY)
  endforeach()
  foreach(f ${flac_share_headers})
    configure_file("${flac_dir}/include/${f}" "${flac_patched}/private/${f}" COPYONLY)
  endforeach()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${flac_patches})
endif()
list(FILTER srcs EXCLUDE REGEX "/(bitreader|stream_decoder)\\.c$")
list(APPEND srcs "${flac_patched}/src/libFLAC/bitreader.c" "${flac_patched}/src/libFLAC/stream_decoder.c")

#project(FLAC VERSION 1.5.0) # HOMEPAGE_URL "https://www.xiph.org/flac/")
set(VERSION "1.5.0")
set(PACKAGE_VERSION "1.5.0")

idf_component_register(SRCS "${srcs}"
                       # only the patched FLAC headers are public, so users of libFLAC can't get
                       # the stock FLAC__MAX_CHANNELS
                       INCLUDE_DIRS .
                       "${flac_patched}/include"
                       # "flac/src/libFLAC": the patched copies include deduplication/*.c
                       PRIV_INCLUDE_DIRS "${flac_patched}/private" "flac/src/libFLAC/include/"
                       "flac/src/libFLAC"
		      )

#set_source_files_properties(opus/silk/quant_LTP_gains.c PROPERTIES COMPILE_FLAGS -Wno-maybe-uninitialized)
#target_compile_definitions(${COMPONENT_TARGET} PRIVATE "-DHAVE_CONFIG_H")

set_source_files_properties(flac/src/libFLAC/bitwriter.c PROPERTIES COMPILE_FLAGS -Wno-format)
set_source_files_properties(${flac_patched}/src/libFLAC/bitreader.c PROPERTIES COMPILE_FLAGS -Wno-format)
set_source_files_properties(${flac_patched}/src/libFLAC/stream_decoder.c PROPERTIES COMPILE_FLAGS -Wno-incompatible-pointer-types)
target_compile_definitions(${COMPONENT_TARGET} PRIVATE "-DHAVE_CONFIG_H")

# The project builds with -Os (smaller code, less IRAM). The decoder keeps -O2, like Opus (which
# took ~30 % more CPU with -Os; FLAC ~5 %). The later -O2 overrides the build-wide -Os.
if(CONFIG_COMPILER_OPTIMIZATION_SIZE)
  target_compile_options(${COMPONENT_LIB} PRIVATE -O2)
endif()
