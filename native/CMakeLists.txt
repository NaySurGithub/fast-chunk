cmake_minimum_required(VERSION 3.24)

set(CMAKE_OSX_DEPLOYMENT_TARGET 13.3 CACHE STRING "Oldest supported macOS release")
project(FastChunk LANGUAGES C CXX)

include(FetchContent)
FetchContent_Declare(
    miniz
    URL https://codeload.github.com/richgel999/miniz/tar.gz/d10b03cc73475af673df40f06e5cefd1d5f940d9
    URL_HASH SHA256=f7a9a89e63300e66c8fa324f8e849e0f348153007a5033f53302632d229e6c80
)
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
set(BUILD_SHARED_LIBS OFF)
FetchContent_Declare(
    lz4
    URL https://codeload.github.com/lz4/lz4/tar.gz/refs/tags/v1.10.0
    URL_HASH SHA256=537512904744b35e232912055ccf8ec66d768639ff3abe5788d90d792ec5f48b
    SOURCE_SUBDIR build/cmake
)
set(LZ4_BUILD_CLI OFF)
set(ZSTD_BUILD_PROGRAMS OFF)
set(ZSTD_BUILD_TESTS OFF)
set(ZSTD_BUILD_SHARED OFF)
set(ZSTD_LEGACY_SUPPORT OFF)
FetchContent_Declare(
    zstd
    URL https://codeload.github.com/facebook/zstd/tar.gz/refs/tags/v1.5.7
    URL_HASH SHA256=37d7284556b20954e56e1ca85b80226768902e2edabd3b649e9e72c0c9012ee3
    SOURCE_SUBDIR build/cmake
)
FetchContent_Declare(
    brotli
    URL https://github.com/google/brotli/archive/refs/tags/v1.1.0.tar.gz
    URL_HASH SHA256=e720a6ca29428b803f4ad165371771f5398faba397edf6778837a18599ea13ff
)
set(BROTLI_DISABLE_TESTS ON)
set(BROTLI_BUNDLED_MODE ON)
FetchContent_MakeAvailable(miniz lz4 zstd brotli)

# Build zlib statically so the Bedrock writer is self-contained on every platform.
set(ZLIB_BUILD_TESTING OFF)
set(ZLIB_BUILD_SHARED OFF)
set(ZLIB_INSTALL OFF)
FetchContent_Declare(
    zlib
    URL https://codeload.github.com/madler/zlib/tar.gz/refs/tags/v1.3.2
    URL_HASH SHA256=b99a0b86c0ba9360ec7e78c4f1e43b1cbdf1e6936c8fa0f6835c0cd694a495a1
    OVERRIDE_FIND_PACKAGE
)
FetchContent_MakeAvailable(zlib)
set(ZLIB_INCLUDE_DIRS ${zlib_SOURCE_DIR} ${zlib_BINARY_DIR})
set(ZLIB_LIBRARIES ZLIB::ZLIBSTATIC)
set(LEVELDB_BUILD_TESTS OFF)
set(LEVELDB_BUILD_BENCHMARKS OFF)
set(LEVELDB_INSTALL OFF)
set(LEVELDB_SNAPPY OFF)
set(LEVELDB_ZLIB ON)
set(LEVELDB_ZSTD OFF)
set(LEVELDB_TCMALLOC OFF)
FetchContent_Declare(
    leveldb
    URL https://codeload.github.com/Falcon-MC/leveldb/tar.gz/836fe999d3013be3901ab9880d0b3cfb9be9ddc0
    URL_HASH SHA256=89fa0e1856cdcca796ffa08e742ef93f84b9c3b50c7ee40bda87df9b6ce93ef4
)
FetchContent_MakeAvailable(leveldb)

# Use the same raw DEFLATE codec at the fastest zlib level for Bedrock writes.
# Configure the pinned factory in the build tree so fetched sources remain intact.
set(leveldb_compressor_factory "${leveldb_SOURCE_DIR}/table/compression/compressor_factory.cc")
file(READ "${leveldb_compressor_factory}" leveldb_compressor_source)
string(REPLACE "static ZlibCompressorRaw zlibCompressorRaw;"
               "static ZlibCompressorRaw zlibCompressorRaw(1);"
               fastchunk_compressor_source "${leveldb_compressor_source}")
if(fastchunk_compressor_source STREQUAL leveldb_compressor_source)
    message(FATAL_ERROR "The pinned LevelDB raw compressor definition has changed")
endif()
set(fastchunk_compressor_factory "${CMAKE_CURRENT_BINARY_DIR}/bedrock_compressor_factory.cc")
file(CONFIGURE OUTPUT "${fastchunk_compressor_factory}" CONTENT "${fastchunk_compressor_source}" @ONLY)
set_source_files_properties("${leveldb_compressor_factory}" TARGET_DIRECTORY leveldb PROPERTIES HEADER_FILE_ONLY TRUE)
target_sources(leveldb PRIVATE "${fastchunk_compressor_factory}")

# Resolver profiles identify states by Java field, while FastUtil hashes their
# in-game names. Read those names from the same definitions used by the profiles.
set(vanilla_block_states "${CMAKE_CURRENT_SOURCE_DIR}/../cli/src/main/java/com/hivemc/chunker/conversion/intermediate/column/chunk/identifier/type/block/states/vanilla/VanillaBlockStates.java")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${vanilla_block_states}")
file(STRINGS "${vanilla_block_states}" state_definitions REGEX "public static final BlockState<")
set(state_names "")
foreach(state_definition IN LISTS state_definitions)
    if(NOT state_definition MATCHES " ([A-Z0-9_]+) = new BlockState<.*>[(]\"([a-z0-9_]+)\"")
        message(FATAL_ERROR "Cannot read canonical name from ${state_definition}")
    endif()
    list(APPEND state_names "    {\"${CMAKE_MATCH_1}\", u\"${CMAKE_MATCH_2}\"},")
endforeach()
list(SORT state_names)
list(JOIN state_names "\n" state_names)
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/vanilla_block_state_names.inc" CONTENT "${state_names}\n" @ONLY)

set(FAST_CHUNK_VERSION "dev" CACHE STRING "Fast-chunk version")
set(FAST_CHUNK_COMMIT "" CACHE STRING "Commit shown in the application, by default the current one")
if(FAST_CHUNK_COMMIT STREQUAL "")
    execute_process(COMMAND git rev-parse --short=7 HEAD WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                    OUTPUT_VARIABLE FAST_CHUNK_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    set(FAST_CHUNK_COMMIT "master-${FAST_CHUNK_COMMIT}")
endif()

add_library(fast-chunk-core STATIC anvil.cpp bedrock_database.cpp bedrock_block_states.cpp bedrock_level.cpp compression.cpp desktop/bundle.cpp java_bedrock_terrain.cpp java_chunk.cpp java_text.cpp nbt.cpp portable_cli.cpp profile_pack.cpp schematic.cpp tar.cpp world_preview.cpp world_settings.cpp world_version.cpp)
target_compile_definitions(fast-chunk-core PUBLIC FAST_CHUNK_VERSION="${FAST_CHUNK_VERSION}" FAST_CHUNK_COMMIT="${FAST_CHUNK_COMMIT}")
target_compile_features(fast-chunk-core PUBLIC cxx_std_20)
target_include_directories(fast-chunk-core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" PRIVATE "${CMAKE_CURRENT_BINARY_DIR}" "${zstd_SOURCE_DIR}/lib")
target_link_libraries(fast-chunk-core PUBLIC miniz PRIVATE lz4 leveldb ZLIB::ZLIBSTATIC libzstd_static brotlidec)

add_executable(fast-chunk-native archive.cpp)
target_link_libraries(fast-chunk-native PRIVATE fast-chunk-core)
if(MINGW)
    target_link_options(fast-chunk-native PRIVATE -municode)
endif()

# The graphical application shows the interface with the web engine of the system.
option(FAST_CHUNK_DESKTOP "Build the graphical application" ON)
if(FAST_CHUNK_DESKTOP)
    include(desktop/desktop.cmake)
endif()

install(TARGETS fast-chunk-native RUNTIME DESTINATION .)
install(FILES "${miniz_SOURCE_DIR}/LICENSE" DESTINATION . RENAME LICENSE-miniz.txt)
install(FILES "${lz4_SOURCE_DIR}/lib/LICENSE" DESTINATION . RENAME LICENSE-lz4.txt)
install(FILES "${leveldb_SOURCE_DIR}/LICENSE" DESTINATION . RENAME LICENSE-leveldb.txt)
install(FILES "${zlib_SOURCE_DIR}/LICENSE" DESTINATION . RENAME LICENSE-zlib.txt)
install(FILES "${zstd_SOURCE_DIR}/LICENSE" DESTINATION . RENAME LICENSE-zstd.txt)
install(FILES "${brotli_SOURCE_DIR}/LICENSE" DESTINATION . RENAME LICENSE-brotli.txt)
