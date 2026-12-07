cmake_minimum_required(VERSION 3.28)

project(discord_music_bot VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(MUSIC_BOT_NATIVE_ARCH "Optimize Release builds with -march=native" OFF)
option(MUSIC_BOT_STRIP_RELEASE "Strip symbols in Release builds" OFF)

include(CheckIPOSupported)
check_ipo_supported(RESULT MUSIC_BOT_IPO_SUPPORTED OUTPUT _ipo_error)

function(music_bot_apply_warnings target)
  target_compile_options(${target} PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wshadow
    -Wno-sign-conversion
  )
endfunction()

add_executable(music_bot
  src/main.cpp
  src/bot/command_parser.cpp
  src/core/config_manager.cpp
  src/audio/audio_streamer.cpp
  src/audio/audio_decoder.cpp
  src/resolver/extractor.cpp
  src/resolver/prepared_candidate_runner.cpp
  src/resolver/prepared_track_resolver.cpp
  src/bot/play_request_worker.cpp
  src/core/process_runner.cpp
  src/resolver/track_resolution_coordinator.cpp
  src/voice/voice_session_manager.cpp
)
target_include_directories(music_bot PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

music_bot_apply_warnings(music_bot)
target_compile_options(music_bot PRIVATE $<$<CONFIG:Release>:-O3>)
if(MUSIC_BOT_NATIVE_ARCH)
  target_compile_options(music_bot PRIVATE $<$<CONFIG:Release>:-march=native>)
endif()

# This project uses DPP's callback API only. DPP preserves ABI compatibility
# for non-coroutine consumers, including when linking its official package.
target_compile_definitions(music_bot PRIVATE DPP_NO_CORO)

if(MUSIC_BOT_IPO_SUPPORTED)
  set_property(TARGET music_bot PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
endif()
if(MUSIC_BOT_STRIP_RELEASE)
  target_link_options(music_bot PRIVATE $<$<CONFIG:Release>:-s>)
endif()

# DPP 10.1.6 keeps voiceconn::voiceclient in an unsynchronised unique_ptr.
# Its full-reconnect worker may reset that pointer while the audio thread is
# using it. Build the immutable release source with the small lifetime-lock
# patch below rather than silently linking an ABI-incompatible system copy.
include(FetchContent)
FetchContent_Declare(
  dpp
  GIT_REPOSITORY https://github.com/brainboxdotcc/DPP.git
  # Immutable commit for the upstream v10.1.6 release.
  GIT_TAG        fd5802b19ed221a9d326f37bd1608a8b7cf4ecf7
  PATCH_COMMAND
    ${CMAKE_COMMAND}
      -DDPP_SOURCE_DIR=<SOURCE_DIR>
      -DDPP_PATCH_FILE=${CMAKE_CURRENT_SOURCE_DIR}/cmake/dpp-voiceclient-lifetime.patch
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/apply-dpp-patch.cmake
)

# DPP as shared library — static build has a known issue where MLS
# sub-libraries (mlspp, hpke, etc.) are linked by bare filename, breaking
# the linker when consumed via FetchContent.
set(BUILD_SHARED_LIBS ON CACHE BOOL "" FORCE)
set(DPP_BUILD_TEST OFF CACHE BOOL "" FORCE)
set(RUN_LDCONFIG OFF CACHE BOOL "" FORCE)

# Voice is required, while the bot exclusively uses callback APIs.
set(BUILD_VOICE_SUPPORT ON CACHE BOOL "" FORCE)
set(DPP_INSTALL OFF CACHE BOOL "" FORCE)
set(DPP_NO_VCPKG ON CACHE BOOL "" FORCE)
set(DPP_NO_CONAN ON CACHE BOOL "" FORCE)
set(DPP_NO_CORO ON CACHE BOOL "" FORCE)
# DPP's voice-enabled PCH exceeds the practical working set of small deployment
# hosts and can spend most of the build in swap. The upstream default is OFF.
set(DPP_USE_PCH OFF CACHE BOOL "" FORCE)

# Resolve OpenSSL once so DPP compiles and links against the exact same package.
if(OPENSSL_SSL_LIBRARY STREQUAL "OpenSSL::SSL")
  unset(OPENSSL_SSL_LIBRARY CACHE)
endif()
if(OPENSSL_CRYPTO_LIBRARY STREQUAL "OpenSSL::Crypto")
  unset(OPENSSL_CRYPTO_LIBRARY CACHE)
endif()
if(OPENSSL_LIBRARIES STREQUAL "OpenSSL::SSL;OpenSSL::Crypto")
  unset(OPENSSL_LIBRARIES CACHE)
endif()
find_package(OpenSSL REQUIRED)
if(TARGET OpenSSL::SSL AND TARGET OpenSSL::Crypto)
  if(NOT OPENSSL_INCLUDE_DIR)
    get_target_property(_openssl_include_dirs OpenSSL::Crypto INTERFACE_INCLUDE_DIRECTORIES)
    if(_openssl_include_dirs)
      set(OPENSSL_INCLUDE_DIR "${_openssl_include_dirs}" CACHE PATH "" FORCE)
    endif()
    unset(_openssl_include_dirs)
  endif()
  set(OPENSSL_SSL_LIBRARY OpenSSL::SSL)
  set(OPENSSL_CRYPTO_LIBRARY OpenSSL::Crypto)
  set(OPENSSL_LIBRARIES "OpenSSL::SSL;OpenSSL::Crypto")
endif()

FetchContent_MakeAvailable(dpp)
set(MUSIC_BOT_DPP_TARGET dpp)

find_package(Opus REQUIRED)
find_package(RapidJSON REQUIRED)
find_package(ffmpeg REQUIRED)
find_package(Threads REQUIRED)

target_link_libraries(music_bot PRIVATE
  ${MUSIC_BOT_DPP_TARGET}
  Opus::opus
  rapidjson
  ffmpeg::ffmpeg
  Threads::Threads
)

# Manual network smoke
add_executable(resolver_ffmpeg_smoke EXCLUDE_FROM_ALL
  tools/resolver_ffmpeg_smoke.cpp
  src/audio/audio_decoder.cpp
  src/resolver/extractor.cpp
  src/core/process_runner.cpp
  src/core/config_manager.cpp
)
target_include_directories(resolver_ffmpeg_smoke PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(resolver_ffmpeg_smoke PRIVATE
  rapidjson
  ffmpeg::ffmpeg
  Threads::Threads
)
music_bot_apply_warnings(resolver_ffmpeg_smoke)

# Suppress warnings from DPP headers -Wshadow issues
get_target_property(DPP_INCLUDE_DIRS ${MUSIC_BOT_DPP_TARGET} INTERFACE_INCLUDE_DIRECTORIES)
if(DPP_INCLUDE_DIRS)
  target_include_directories(music_bot SYSTEM PRIVATE ${DPP_INCLUDE_DIRS})
endif()

include(CTest)
if(BUILD_TESTING)
  add_executable(music_bot_tests
    tests/core_tests.cpp
    src/bot/command_parser.cpp
    src/bot/play_request_worker.cpp
  )
  target_include_directories(music_bot_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(music_bot_tests PRIVATE ${MUSIC_BOT_DPP_TARGET})
  target_compile_definitions(music_bot_tests PRIVATE DPP_NO_CORO)
  music_bot_apply_warnings(music_bot_tests)
  if(DPP_INCLUDE_DIRS)
    target_include_directories(music_bot_tests SYSTEM PRIVATE ${DPP_INCLUDE_DIRS})
  endif()
  add_test(NAME music_bot_core COMMAND music_bot_tests)

  add_executable(config_manager_tests
    tests/config_manager_tests.cpp
    src/core/config_manager.cpp
  )
  target_include_directories(config_manager_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(config_manager_tests PRIVATE rapidjson)
  target_compile_definitions(config_manager_tests PRIVATE
    MUSIC_BOT_EXAMPLE_CONFIG="${CMAKE_CURRENT_SOURCE_DIR}/config.example.json")
  music_bot_apply_warnings(config_manager_tests)
  add_test(NAME config_manager COMMAND config_manager_tests)

  add_executable(audio_decoder_tests
    tests/audio_decoder_tests.cpp
    src/audio/audio_decoder.cpp
  )
  target_include_directories(audio_decoder_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(audio_decoder_tests PRIVATE
    ffmpeg::ffmpeg
    Threads::Threads
  )
  music_bot_apply_warnings(audio_decoder_tests)
  add_test(NAME music_bot_audio_decoder COMMAND audio_decoder_tests)

  add_executable(audio_streamer_tests
    tests/audio_streamer_tests.cpp
    src/audio/audio_streamer.cpp
    src/audio/audio_decoder.cpp
  )
  target_include_directories(audio_streamer_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(audio_streamer_tests PRIVATE
    ffmpeg::ffmpeg
    Opus::opus
    Threads::Threads
  )
  music_bot_apply_warnings(audio_streamer_tests)
  add_test(NAME music_bot_audio_streamer COMMAND audio_streamer_tests)

  add_executable(track_resolution_coordinator_tests
    tests/track_resolution_coordinator_tests.cpp
    src/resolver/track_resolution_coordinator.cpp
  )
  target_include_directories(track_resolution_coordinator_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(track_resolution_coordinator_tests PRIVATE Threads::Threads)
  music_bot_apply_warnings(track_resolution_coordinator_tests)
  add_test(NAME music_bot_track_resolution_coordinator COMMAND track_resolution_coordinator_tests)

  add_executable(latency_pipeline_tests
    tests/latency_pipeline_tests.cpp
    src/audio/audio_streamer.cpp
    src/audio/audio_decoder.cpp
    src/resolver/track_resolution_coordinator.cpp
  )
  target_include_directories(latency_pipeline_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(latency_pipeline_tests PRIVATE
    ${MUSIC_BOT_DPP_TARGET}
    ffmpeg::ffmpeg
    Opus::opus
    Threads::Threads
  )
  target_compile_definitions(latency_pipeline_tests PRIVATE DPP_NO_CORO)
  music_bot_apply_warnings(latency_pipeline_tests)
  if(DPP_INCLUDE_DIRS)
    target_include_directories(latency_pipeline_tests SYSTEM PRIVATE ${DPP_INCLUDE_DIRS})
  endif()
  add_test(NAME music_bot_latency_pipeline COMMAND latency_pipeline_tests)

  add_executable(prepared_candidate_runner_tests
    tests/prepared_candidate_runner_tests.cpp
    src/resolver/prepared_candidate_runner.cpp
  )
  target_include_directories(prepared_candidate_runner_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  music_bot_apply_warnings(prepared_candidate_runner_tests)
  add_test(NAME music_bot_prepared_candidate_runner COMMAND prepared_candidate_runner_tests)

  add_executable(resolver_tests
    tests/resolver_tests.cpp
    src/resolver/extractor.cpp
    src/resolver/prepared_track_resolver.cpp
    src/core/process_runner.cpp
    src/core/config_manager.cpp
  )
  target_include_directories(resolver_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(resolver_tests PRIVATE
    rapidjson
    Threads::Threads
  )
  music_bot_apply_warnings(resolver_tests)
  add_test(NAME music_bot_resolver COMMAND resolver_tests)
  add_test(NAME music_bot_runtime_manager COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/manage_resolver_runtime_test.sh)
endif()
