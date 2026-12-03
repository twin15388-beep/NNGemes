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
# A variable-length array is not standard C++: MSVC refuses it with C2131,
# gcc accepts it as an extension. Round 25 shipped one (`char upper[strlen(k) + 1]`)
# and the owner's build was the first to complain. Every target in this tree
# compiles with the extension disabled, so the same mistake stops the build here.
# clang spells it -Wvla-cxx-extension, gcc needs -Wvla, and on gcc the extension
# can still be folded away (strlen of a literal), which is exactly how it slipped
# through - hence tools/check_msvc_like.sh as well.
function(nzl_no_vla target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /permissive-)
  elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(${target} PRIVATE -Werror=vla-cxx-extension)
  else()
    target_compile_options(${target} PRIVATE -Wvla -Werror=vla)
  endif()
endfunction()

add_library(nzl_core STATIC src/chain.cpp src/esp_pipeline.cpp src/skeleton.cpp)
target_include_directories(nzl_core PUBLIC include)
nzl_no_vla(nzl_core)

enable_testing()
add_executable(nzl_tests tests/test_chain.cpp)
target_link_libraries(nzl_tests PRIVATE nzl_core)
nzl_no_vla(nzl_tests)
add_test(NAME nzl_tests COMMAND nzl_tests)
add_executable(nzl_pipeline_tests tests/test_pipeline.cpp)
target_link_libraries(nzl_pipeline_tests PRIVATE nzl_core)
nzl_no_vla(nzl_pipeline_tests)
add_test(NAME nzl_pipeline_tests COMMAND nzl_pipeline_tests)
add_executable(nzl_profile_tests tests/test_profile.cpp)
target_link_libraries(nzl_profile_tests PRIVATE nzl_core)
nzl_no_vla(nzl_profile_tests)
add_test(NAME nzl_profile_tests COMMAND nzl_profile_tests)
add_executable(nzl_skeleton_tests tests/test_skeleton.cpp)
target_link_libraries(nzl_skeleton_tests PRIVATE nzl_core)
nzl_no_vla(nzl_skeleton_tests)
add_test(NAME nzl_skeleton_tests COMMAND nzl_skeleton_tests)

# Class discovery without a profile: the metadata/code-gen registrations (Unity 6)
# and, when those yield nothing, the metadata string table plus the driver's
# value scan. Ported from Round 28 of the parallel branch, where this is the
# mechanism that found the owner's classes on 2026-12-02 after every
# profile-driven anchor had failed. Headers only, no new runtime dependency.
add_executable(nzl_discover_tests tests/test_discover.cpp)
target_link_libraries(nzl_discover_tests PRIVATE nzl_core)
nzl_no_vla(nzl_discover_tests)
add_test(NAME nzl_discover_tests COMMAND nzl_discover_tests)

add_executable(nzl_names_tests tests/test_names.cpp)
target_link_libraries(nzl_names_tests PRIVATE nzl_core)
nzl_no_vla(nzl_names_tests)
add_test(NAME nzl_names_tests COMMAND nzl_names_tests)

# Driver wire protocol: layout ABI, address validation, batch checks, the
# kernel scan state machine and the PEB module walk. Host-side only; the
# same headers are compiled into driver.sys by MSVC+WDK.
# IL2CPP anchors: PE export parsing, stub decoding, the domain -> assemblies ->
# image -> types walk, and the klass -> slot RVA pass. Host-only, driven against
# a synthetic GameAssembly image with a real export directory.
add_executable(nzl_il2cpp_tests tests/test_il2cpp.cpp)
target_include_directories(nzl_il2cpp_tests PRIVATE include)
nzl_no_vla(nzl_il2cpp_tests)
add_test(NAME nzl_il2cpp_tests COMMAND nzl_il2cpp_tests)

# The GameAssembly build key: the fingerprint verdict (size/SHA-256) and the
# rule that a changed file is still hashed. This is the decision that made the
# measured profile cache unusable after the 2026-12-01 update.
add_executable(nzl_build_key_tests tests/test_build_key.cpp)
target_include_directories(nzl_build_key_tests PRIVATE include)
nzl_no_vla(nzl_build_key_tests)
add_test(NAME nzl_build_key_tests COMMAND nzl_build_key_tests)

add_executable(nzl_protocol_tests tests/test_protocol.cpp)
target_include_directories(nzl_protocol_tests PRIVATE include)
nzl_no_vla(nzl_protocol_tests)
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
