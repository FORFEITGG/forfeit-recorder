cmake_minimum_required(VERSION 3.28...4.4)

project(forfeit-recorder VERSION 0.1.0 LANGUAGES CXX)

# Built against OBS's own build tree (build.ps1 builds it first): libobs headers from the
# source, obsconfig.h and obs.lib from the build, and the exe lands next to obs.dll.
set(OBS_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/obs-studio")
set(OBS_BUILD_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/obs" CACHE PATH "OBS build tree")

add_executable(forfeit-recorder src/main.cpp)
target_compile_features(forfeit-recorder PRIVATE cxx_std_20)
target_compile_options(forfeit-recorder PRIVATE /utf-8 /W3)
target_compile_definitions(forfeit-recorder PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(forfeit-recorder PRIVATE "${OBS_SOURCE_DIR}/libobs" "${OBS_BUILD_DIR}/config")
target_link_libraries(forfeit-recorder PRIVATE "${OBS_BUILD_DIR}/libobs/$<CONFIG>/obs.lib" psapi winmm ole32 dxgi gdi32)
set_target_properties(forfeit-recorder PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                                                  "${OBS_BUILD_DIR}/rundir/$<CONFIG>/bin/64bit")
