cmake_minimum_required(VERSION 3.16)
project(TempWatcher CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

add_executable(temp_watcher main.cpp)

if(MSVC)
  target_compile_options(temp_watcher PRIVATE /W4 /utf-8)
else()
  target_compile_options(temp_watcher PRIVATE -Wall -Wextra -Wno-cast-function-type -O2)
  target_link_options(temp_watcher PRIVATE -static)
endif()

target_link_libraries(temp_watcher PRIVATE pdh user32 gdi32 shell32)

# ---------------------------------------------------------------------------
# OpenHardwareMonitorLib: installed automatically.
# bridge/ is a tiny C# program that hosts the library. `dotnet publish` restores the pinned
# OpenHardwareMonitorLib package (and its dependencies) from NuGet and drops everything into
# <exe dir>/ohm_bridge/. Requires the .NET SDK (https://dotnet.microsoft.com/download).
# Without it the program still builds and falls back to native Windows sensors.
# ---------------------------------------------------------------------------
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
