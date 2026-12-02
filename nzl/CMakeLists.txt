cmake_minimum_required(VERSION 3.20)
project(nzl_studio LANGUAGES CXX)
# Every log starts with "build=..." and it used to say "dev" for every binary
# ever made, so a report from somebody else could not be tied to a commit. The
# tag is the short git hash plus the build date.
find_package(Git QUIET)
set(NZL_BUILD_TAG "dev")
if(Git_FOUND)
  execute_process(COMMAND ${Git_EXECUTABLE} rev-parse --short HEAD
                  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
                  OUTPUT_VARIABLE _nzl_hash OUTPUT_STRIP_TRAILING_WHITESPACE
                  ERROR_QUIET)
  if(_nzl_hash)
    string(TIMESTAMP _nzl_date "%Y%m%d" UTC)
    set(NZL_BUILD_TAG "${_nzl_hash}-${_nzl_date}")
  endif()
endif()
message(STATUS "NZL build tag: ${NZL_BUILD_TAG}")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# The one-file package has to run on a machine that has no Visual C++ runtime
# installed: with the default /MD every recipient would need vcruntime140.dll and
# msvcp140.dll next to it, and would instead see a "missing DLL" dialog. Linking
# the runtime in makes the exe self-contained.
if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
if(MINGW)
  # Same reason for a gcc/mingw build: without -static every recipient would
  # need libstdc++-6.dll, libgcc_s_seh-1.dll and libwinpthread-1.dll.
  add_link_options(-static)
endif()
add_library(nzl_core STATIC src/chain.cpp src/esp_pipeline.cpp src/skeleton.cpp)
target_include_directories(nzl_core PUBLIC include)
if(MSVC)
  target_compile_options(nzl_core PRIVATE /W4 /permissive-)
else()
  target_compile_options(nzl_core PRIVATE -Wall -Wextra -Wpedantic)
endif()
enable_testing()
add_executable(nzl_tests tests/test_chain.cpp)
target_link_libraries(nzl_tests PRIVATE nzl_core)
add_test(NAME nzl_tests COMMAND nzl_tests)
add_executable(nzl_pipeline_tests tests/test_pipeline.cpp)
target_link_libraries(nzl_pipeline_tests PRIVATE nzl_core)
add_test(NAME nzl_pipeline_tests COMMAND nzl_pipeline_tests)
add_executable(nzl_profile_tests tests/test_profile.cpp)
target_link_libraries(nzl_profile_tests PRIVATE nzl_core)
add_test(NAME nzl_profile_tests COMMAND nzl_profile_tests)
add_executable(nzl_skeleton_tests tests/test_skeleton.cpp)
target_link_libraries(nzl_skeleton_tests PRIVATE nzl_core)
add_test(NAME nzl_skeleton_tests COMMAND nzl_skeleton_tests)

# Driver wire protocol: layout ABI, address validation, batch checks, the
# kernel scan state machine and the PEB module walk. Host-side only; the
# same headers are compiled into driver.sys by MSVC+WDK.
# IL2CPP anchors: PE export parsing, stub decoding, the domain -> assemblies ->
# image -> types walk, and the klass -> slot RVA pass. Host-only, driven against
# a synthetic GameAssembly image with a real export directory.
add_executable(nzl_il2cpp_tests tests/test_il2cpp.cpp)
target_include_directories(nzl_il2cpp_tests PRIVATE include)
if(MSVC)
  target_compile_options(nzl_il2cpp_tests PRIVATE /W4 /permissive-)
else()
  target_compile_options(nzl_il2cpp_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME nzl_il2cpp_tests COMMAND nzl_il2cpp_tests)

# The GameAssembly build key: the fingerprint verdict (size/SHA-256) and the
# rule that a changed file is still hashed. This is the decision that made the
# measured profile cache unusable after the 2026-12-01 update.
add_executable(nzl_build_key_tests tests/test_build_key.cpp)
target_include_directories(nzl_build_key_tests PRIVATE include)
if(MSVC)
  target_compile_options(nzl_build_key_tests PRIVATE /W4 /permissive-)
else()
  target_compile_options(nzl_build_key_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME nzl_build_key_tests COMMAND nzl_build_key_tests)

add_executable(nzl_protocol_tests tests/test_protocol.cpp)
target_include_directories(nzl_protocol_tests PRIVATE include)
if(MSVC)
  target_compile_options(nzl_protocol_tests PRIVATE /W4 /permissive-)
else()
  target_compile_options(nzl_protocol_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME nzl_protocol_tests COMMAND nzl_protocol_tests)
if(WIN32)
  add_executable(nzl_probe src/probe_windows.cpp client/sc_client.cpp)
  target_include_directories(nzl_probe PRIVATE client)
  target_link_libraries(nzl_probe PRIVATE nzl_core winmm advapi32 bcrypt)
  add_executable(nzl_studio src/main_windows.cpp src/driver_memory_windows.cpp client/sc_client.cpp)
  target_include_directories(nzl_studio PRIVATE client)
  target_link_libraries(nzl_studio PRIVATE nzl_core winmm bcrypt)
  # Single-file launcher: NZL-Package.ps1 appends the archive to this exe.
  add_executable(nzl_launcher src/nzl_launcher.cpp)
  target_link_libraries(nzl_launcher PRIVATE shell32 advapi32)
  # Printed on the first line, so a screenshot identifies the exact build.
  # Dropping it used to say "dev" for every binary ever built.
  target_compile_definitions(nzl_launcher PRIVATE NZL_BUILD_TAG="${NZL_BUILD_TAG}")
  add_executable(nzl_overlay src/overlay_windows.cpp src/driver_memory_windows.cpp client/sc_client.cpp)
  target_include_directories(nzl_overlay PRIVATE client)
  target_link_libraries(nzl_overlay PRIVATE nzl_core winmm bcrypt)
  target_compile_definitions(nzl_overlay PRIVATE NZL_BUILD_TAG="${NZL_BUILD_TAG}")
endif()
