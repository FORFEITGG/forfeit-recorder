cmake_minimum_required(VERSION 3.28...4.4)

project(forfeit-recorder VERSION 0.1.0 LANGUAGES CXX)

if(WIN32)
  # Built against OBS's own build tree (build.ps1 builds it first): libobs headers from the
  # source, obsconfig.h and obs.lib from the build, and the exe lands next to obs.dll.
  set(OBS_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/obs-studio")
  set(OBS_BUILD_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/obs" CACHE PATH "OBS build tree")

  add_executable(forfeit-recorder src/main.cpp src/platform.h src/platform_win.cpp)
  target_compile_features(forfeit-recorder PRIVATE cxx_std_20)
  if(MSVC)
    target_compile_options(forfeit-recorder PRIVATE /utf-8 /W3)
  endif()
  target_compile_definitions(forfeit-recorder PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_include_directories(forfeit-recorder PRIVATE "${OBS_SOURCE_DIR}/libobs" "${OBS_BUILD_DIR}/config")
  target_link_libraries(forfeit-recorder PRIVATE "${OBS_BUILD_DIR}/libobs/$<CONFIG>/obs.lib" psapi winmm ole32 dxgi gdi32)
  set_target_properties(forfeit-recorder PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                                                    "${OBS_BUILD_DIR}/rundir/$<CONFIG>/bin/64bit")
else()
  add_executable(forfeit-recorder
    src/main.cpp
    src/platform.h
    src/platform_linux.cpp
    src/pw_audio_linux.h
    src/pw_audio_linux.cpp)
  target_compile_features(forfeit-recorder PRIVATE cxx_std_20)
  target_compile_options(forfeit-recorder PRIVATE -Wall -Wextra)

  find_package(PkgConfig REQUIRED)
  # 31: obs_output_add_packet_callback and encoder_packet_time (the ring's splits and timestamps).
  pkg_check_modules(LIBOBS REQUIRED libobs>=31)
  pkg_check_modules(WAYLAND_CLIENT REQUIRED wayland-client)
  pkg_check_modules(GIO REQUIRED gio-2.0)
  pkg_check_modules(PIPEWIRE REQUIRED libpipewire-0.3)
  pkg_check_modules(PULSE_SIMPLE REQUIRED libpulse-simple)
  pkg_check_modules(X11 REQUIRED x11 xrandr)
  pkg_search_module(PC_SIMDE QUIET simde)

  find_path(OBS_INCLUDE_DIR obs.h
    HINTS ${LIBOBS_INCLUDE_DIRS}
    PATHS /usr/include/obs /usr/local/include/obs)
  if(NOT OBS_INCLUDE_DIR)
    message(FATAL_ERROR "obs.h not found (install libobs-dev / obs-studio headers)")
  endif()

  find_path(SIMDE_INCLUDE_DIR simde/simde-common.h
    HINTS ${PC_SIMDE_INCLUDE_DIRS}
    PATHS /usr/include /usr/local/include)
  if(NOT SIMDE_INCLUDE_DIR)
    # libobs's headers include SIMDe on Linux; it comes from the system, never downloaded here.
    message(FATAL_ERROR "SIMDe headers not found (install simde, libsimde-dev or simde-devel)")
  endif()

  target_include_directories(forfeit-recorder PRIVATE
    "${OBS_INCLUDE_DIR}"
    "${SIMDE_INCLUDE_DIR}"
    ${LIBOBS_INCLUDE_DIRS}
    ${WAYLAND_CLIENT_INCLUDE_DIRS}
    ${GIO_INCLUDE_DIRS}
    ${PIPEWIRE_INCLUDE_DIRS}
    ${PULSE_SIMPLE_INCLUDE_DIRS}
    ${X11_INCLUDE_DIRS})

  target_link_directories(forfeit-recorder PRIVATE
    ${LIBOBS_LIBRARY_DIRS}
    ${WAYLAND_CLIENT_LIBRARY_DIRS}
    ${GIO_LIBRARY_DIRS}
    ${PIPEWIRE_LIBRARY_DIRS}
    ${PULSE_SIMPLE_LIBRARY_DIRS}
    ${X11_LIBRARY_DIRS})

  target_link_libraries(forfeit-recorder PRIVATE
    ${LIBOBS_LIBRARIES}
    ${WAYLAND_CLIENT_LIBRARIES}
    ${GIO_LIBRARIES}
    ${PIPEWIRE_LIBRARIES}
    ${PULSE_SIMPLE_LIBRARIES}
    ${X11_LIBRARIES}
    m)

  find_program(OBS_NVENC_TEST obs-nvenc-test HINTS /usr/bin /usr/local/bin /usr/lib/obs-plugins)
  if(OBS_NVENC_TEST)
    add_custom_command(TARGET forfeit-recorder POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E create_symlink "${OBS_NVENC_TEST}"
        "$<TARGET_FILE_DIR:forfeit-recorder>/obs-nvenc-test"
      COMMENT "Linking obs-nvenc-test next to forfeit-recorder")
  endif()
endif()
