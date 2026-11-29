cmake_minimum_required(VERSION 3.16)
project(TempWatcher CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Portable core + tests + orchestration, then one sensor/report implementation per OS.
set(SOURCES src/main.cpp src/tests.cpp)
if(WIN32)
  list(APPEND SOURCES src/sensors_win.cpp src/report_win.cpp)
elseif(APPLE)
  list(APPEND SOURCES src/sensors_mac.cpp src/platform_posix.cpp)
else()
  list(APPEND SOURCES src/sensors_linux.cpp src/platform_posix.cpp)
endif()

add_executable(temp_watcher ${SOURCES})

find_package(Threads REQUIRED)
target_link_libraries(temp_watcher PRIVATE Threads::Threads)

if(MSVC)
  target_compile_options(temp_watcher PRIVATE /W4 /utf-8)
else()
  target_compile_options(temp_watcher PRIVATE -Wall -Wextra)
endif()

if(WIN32)
  target_link_libraries(temp_watcher PRIVATE pdh user32 gdi32 shell32)
  if(NOT MSVC)
    target_compile_options(temp_watcher PRIVATE -Wno-cast-function-type)
    target_link_options(temp_watcher PRIVATE -static)
  endif()
elseif(NOT APPLE)
  target_link_options(temp_watcher PRIVATE -static-libstdc++ -static-libgcc)
endif()

# `ctest` runs the same suite that CI runs against the built binary.
enable_testing()
add_test(NAME unit COMMAND temp_watcher --tests)

# ---------------------------------------------------------------------------
# Windows only: OpenHardwareMonitorLib, installed automatically.
# bridge/ is a tiny C# program that hosts the library. `dotnet publish` restores the pinned
# OpenHardwareMonitorLib package (and its dependencies) from NuGet and drops everything into
# <exe dir>/ohm_bridge/. Requires the .NET SDK (https://dotnet.microsoft.com/download).
# Without it the program still builds and falls back to native Windows sensors.
# ---------------------------------------------------------------------------
if(WIN32)
  find_program(DOTNET_EXE dotnet)
  if(DOTNET_EXE)
    add_custom_target(ohm_bridge ALL
      COMMAND "${DOTNET_EXE}" publish "${CMAKE_SOURCE_DIR}/bridge/OhmBridge.csproj"
              -c Release
              -o "$<TARGET_FILE_DIR:temp_watcher>/ohm_bridge"
              --artifacts-path "${CMAKE_BINARY_DIR}/ohm_artifacts"
              --nologo -v minimal
      COMMENT "Installing OpenHardwareMonitorLib from NuGet and building ohm_bridge"
      VERBATIM)   # (depends on temp_watcher implicitly via $<TARGET_FILE_DIR:...>; built by default via ALL)
  else()
    message(WARNING "dotnet SDK not found: OpenHardwareMonitorLib will not be installed. "
                    "Install the .NET SDK and re-run CMake for full sensor coverage.")
  endif()
endif()
