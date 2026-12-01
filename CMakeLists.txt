cmake_minimum_required(VERSION 3.21)
project(aw2_coop LANGUAGES C CXX ASM_MASM)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(AW2_CORE_BUILD_TAG "v1" CACHE STRING "Build tag embedded into aw2_coop_core.dll")

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
foreach(cfg DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
  set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_${cfg} ${CMAKE_BINARY_DIR}/bin)
  set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_${cfg} ${CMAKE_BINARY_DIR}/bin)
endforeach()

# ---- coop-anything hotreload libraries ----
set(HOTRELOAD_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(HOTRELOAD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(refs/coop-anything/tools/hotreload ${CMAKE_BINARY_DIR}/hotreload EXCLUDE_FROM_ALL)
target_compile_options(hotreload_core PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/Zc:threadSafeInit->)
target_compile_options(hotreload_control PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/Zc:threadSafeInit->)

# ---- MinHook static library ----
add_library(minhook STATIC
  third_party/minhook/src/buffer.c
  third_party/minhook/src/hook.c
  third_party/minhook/src/trampoline.c
  third_party/minhook/src/hde/hde64.c
)
target_include_directories(minhook PUBLIC third_party/minhook/include)
target_compile_definitions(minhook PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)

# ---- Permanent proxy & isolation host: XInput1_4.dll ----
add_library(aw2_xinput SHARED
  src/loader/loader_main.cpp
  src/loader/xinput1_4_exports.asm
  src/loader/xinput1_4.def
)
set_target_properties(aw2_xinput PROPERTIES
  OUTPUT_NAME "XInput1_4"
  PREFIX ""
)
target_include_directories(aw2_xinput PRIVATE
  src
  third_party
  refs/coop-anything/tools/bridge/include
  refs/coop-anything/tools/hotreload/include
)
target_compile_definitions(aw2_xinput PRIVATE
  _CRT_SECURE_NO_WARNINGS
  NOMINMAX
  WIN32_LEAN_AND_MEAN
)
target_compile_options(aw2_xinput PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/EHsc /utf-8 /W3>)
target_link_libraries(aw2_xinput PRIVATE
  hotreload_host
  minhook
  ws2_32
  shell32
  ole32
)

# ---- SafetyHook + Zydis static library (for AVX2/Northlight hooks in core) ----
add_library(safetyhook_zydis STATIC
  third_party/safetyhook/safetyhook.cpp
  third_party/safetyhook/Zydis.c
)
target_include_directories(safetyhook_zydis PUBLIC third_party/safetyhook)
target_compile_features(safetyhook_zydis PUBLIC cxx_std_23)
target_compile_definitions(safetyhook_zydis PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(safetyhook_zydis PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/EHsc /utf-8 /W0 /Zc:threadSafeInit-> $<$<COMPILE_LANGUAGE:C>:/W0>)

# ---- Engine-independent Sync Core, Epoch Ownership, Flight Recorder & Transports ----
add_library(aw2_sync_core STATIC
  refs/coop-anything/tools/ownership/src/ownership.cpp
  refs/coop-anything/tools/flight/cpp/cofr.cpp
  src/sync/aw2_sync_core.cpp
  src/net/udp_transport.cpp
  src/net/steam_spacewar_transport.cpp
)
target_include_directories(aw2_sync_core PUBLIC
  src
  refs/coop-anything/tools/ownership/include
  refs/coop-anything/tools/flight/cpp
)
target_compile_definitions(aw2_sync_core PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(aw2_sync_core PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/EHsc /utf-8 /W3 /Zc:threadSafeInit->)
target_link_libraries(aw2_sync_core PUBLIC ws2_32)

# ---- Hot-reloadable core: aw2_coop_core.dll ----
add_library(aw2_coop_core SHARED
  src/core/core_main.cpp
  src/core/loose_file_hook.cpp
  src/core/northlight_lua.cpp
  src/core/network_session.cpp
  src/core/coop_debug_overlay.cpp
)
set_target_properties(aw2_coop_core PROPERTIES
  OUTPUT_NAME "aw2_coop_core"
  PREFIX ""
)
target_compile_features(aw2_coop_core PRIVATE cxx_std_23)
target_include_directories(aw2_coop_core PRIVATE
  src
  third_party
  refs/coop-anything/tools/hotreload/include
  refs/coop-anything/tools/ownership/include
  refs/coop-anything/tools/flight/cpp
)
target_compile_definitions(aw2_coop_core PRIVATE
  _CRT_SECURE_NO_WARNINGS
  NOMINMAX
  WIN32_LEAN_AND_MEAN
  AW2_CORE_BUILD_TAG="${AW2_CORE_BUILD_TAG}"
)
target_compile_options(aw2_coop_core PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/EHsc /utf-8 /W3 /Zc:threadSafeInit->)
target_link_libraries(aw2_coop_core PRIVATE
  aw2_sync_core
  hotreload_core
  hotreload_control
  user32
  gdi32
  msimg32
  safetyhook_zydis
  ws2_32
)

# ---- Mock Steamworks Flat C API DLL: steam_api64.dll (for local 1-PC multi-instance QA) ----
add_library(aw2_mock_steam SHARED
  src/net/mock_steam_api64.cpp
)
set_target_properties(aw2_mock_steam PROPERTIES
  OUTPUT_NAME "steam_api64"
  PREFIX ""
)
target_compile_definitions(aw2_mock_steam PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(aw2_mock_steam PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/EHsc /utf-8 /W3>)
target_link_libraries(aw2_mock_steam PRIVATE ws2_32)

# ---- Offline Sync Core & Transport Unit Tests: aw2_sync_tests.exe ----
add_executable(aw2_sync_tests
  src/sync/aw2_sync_tests.cpp
)
target_include_directories(aw2_sync_tests PRIVATE
  src
  refs/coop-anything/tools/ownership/include
  refs/coop-anything/tools/flight/cpp
)
target_compile_definitions(aw2_sync_tests PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(aw2_sync_tests PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/EHsc /utf-8 /W3>)
target_link_libraries(aw2_sync_tests PRIVATE aw2_sync_core ws2_32)

# ---- Seeded Multi-Player Co-op Fuzzer & Mutation Twin Verifier: aw2_coopfuzz.exe ----
add_executable(aw2_coopfuzz
  refs/coop-anything/tools/fuzz/src/net.cpp
  refs/coop-anything/tools/fuzz/src/scenario.cpp
  refs/coop-anything/tools/fuzz/src/oracles.cpp
  refs/coop-anything/tools/fuzz/src/runner.cpp
  refs/coop-anything/tools/fuzz/src/targets.cpp
  refs/coop-anything/tools/fuzz/src/main.cpp
  src/sync/aw2_fuzz_target.cpp
)
target_include_directories(aw2_coopfuzz PRIVATE
  src
  refs/coop-anything/tools/fuzz/include
  refs/coop-anything/tools/ownership/include
  refs/coop-anything/tools/flight/cpp
)
target_compile_definitions(aw2_coopfuzz PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
target_compile_options(aw2_coopfuzz PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/EHsc /utf-8 /W3>)
target_link_libraries(aw2_coopfuzz PRIVATE aw2_sync_core ws2_32)
