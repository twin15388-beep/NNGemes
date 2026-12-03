cmake_minimum_required(VERSION 3.20)
project(nzl_internal LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Reuse nzl_core (chain/esp_pipeline/skeleton/game_profile) without Windows/D3D.
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../nzl ${CMAKE_CURRENT_BINARY_DIR}/nzl)

if(NOT WIN32)
  message(STATUS "nzl_internal: Windows-only DLL, skipping on this platform")
  return()
endif()

add_library(nzl_internal SHARED
  src/dllmain.cpp
  src/memory_local.cpp
  src/present_hook.cpp
)
target_include_directories(nzl_internal PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  ${CMAKE_CURRENT_SOURCE_DIR}/../nzl/include
)
target_link_libraries(nzl_internal PRIVATE nzl_core d3d11 dxgi)
if(MSVC)
  target_compile_options(nzl_internal PRIVATE /W4 /permissive-)
  target_compile_definitions(nzl_internal PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
else()
  target_compile_options(nzl_internal PRIVATE -Wall -Wextra -Wpedantic)
endif()
set_target_properties(nzl_internal PROPERTIES OUTPUT_NAME "nzl_internal")
