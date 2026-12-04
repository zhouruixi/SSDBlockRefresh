cmake_minimum_required(VERSION 3.20)
project(ssd_block_refresh LANGUAGES CXX)

if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

add_executable(ssd-refresh src/main.cpp)
target_compile_features(ssd-refresh PRIVATE cxx_std_17)
if(MSVC)
  target_compile_options(ssd-refresh PRIVATE /W4 /permissive-)
else()
  target_compile_options(ssd-refresh PRIVATE -Wall -Wextra -Wpedantic)
endif()
