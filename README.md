# Temp-Watcher

A CPU thermal stress test written in C++ for **Windows, Linux and macOS**.

- Starts one busy-loop worker thread per logical core **except one** (the workers do pointless trig math).
- The remaining core runs the monitor: it samples every sensor it can find twice a second.
- Stops as soon as any **temperature exceeds 90 °C**, or after **120 seconds**.
- Then shows a graph per sensor group (Temperature, Clocks, Load, Power, Voltage, Throttle/limits, Fans)
  and writes `thermal_report.csv`.

## Platform support

| | Sensors | Results view |
|---|---|---|
| **Windows** | [OpenHardwareMonitorLib](https://www.nuget.org/packages/OpenHardwareMonitorLib) (CPU/GPU/board/drive temps, clocks, load, power, voltage, fans) + native Windows APIs (drive temps, GPU, per-core throttling) | native Win32 window |
| **Linux** | `/sys/class/hwmon` (temps, fans, voltage, power), `/sys/class/thermal`, cpufreq, `/proc/stat` | `thermal_report.html` (opens in your browser) |
| **macOS** | none — macOS has no public temperature API | `thermal_report.html` |

On macOS the stress test refuses to run without a temperature cutoff; pass `--force` to run the full 120 s anyway.

On Windows, CPU die temperatures need a kernel driver (loaded by OpenHardwareMonitorLib), so the program
**relaunches itself as administrator** (UAC prompt). Without admin the CPU temperature reads 0 and is dropped
with a warning; everything else still works. Pass `--no-elevate` to skip the prompt.

## Usage

```
temp_watcher            run the stress test (stops at 90 C or after 120 s)
temp_watcher --tests    run the built-in test suite and exit (exit code 0 = all passed)
temp_watcher --demo     show the results view with synthetic data
temp_watcher --force    run even if no temperature sensor is available (no cutoff!)
temp_watcher --no-elevate   Windows: do not ask for administrator rights
temp_watcher --no-open      Linux/macOS: write thermal_report.html but do not open it
```

Windows results window: click a legend entry to hide/show it · mouse wheel over the legend scrolls it ·
Left/Right arrows or click a tab to switch · hover a line for its exact value · Esc closes.

## Build

Requirements: CMake, Ninja, a C++17 compiler (MinGW-w64 g++ on Windows, g++/clang elsewhere). On Windows the
[.NET SDK](https://dotnet.microsoft.com/download) is also needed for OpenHardwareMonitorLib.

```
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure    # or: build/temp_watcher --tests
```

On Windows the build runs `dotnet publish` on `bridge/`, which downloads `OpenHardwareMonitorLib` (pinned to
`1.0.9513`) and its dependencies from NuGet into `build/ohm_bridge/`. Without the .NET SDK the program still
builds and uses the native Windows sensors only.

## Layout

```
src/core.hpp         portable core: recording, stop logic, CSV/HTML output, the worker threads, parsers
src/hwmon.hpp        Linux sysfs/procfs parsers (run against a fake tree in the tests, on every OS)
src/platform.hpp     the small interface each OS implements
src/sensors_*.cpp    sensor backends (win / linux / mac)      src/report_win.cpp   Win32 results window
src/tests.cpp        the --tests suite                         bridge/              C# host for OpenHardwareMonitorLib
```

## CI / releases

Three chained GitHub Actions workflows:

1. **Build** (every push / PR): builds on Windows, Linux and macOS and uploads one packaged binary per OS.
2. **Test** (when Build finishes): downloads the binaries *from that Build run* and runs `temp_watcher --tests`
   on each OS. Only runs for this repository's own commits (never for fork PRs, since it executes the binary).
3. **Release** (when Test finishes): if the tested commit was a **push to `main`**, publishes a GitHub release
   `v0.1.<build number>` containing the tested binaries and `SHA256SUMS.txt`. PRs and other branches never release.

## Notes

- `OpenHardwareMonitorLib` here is the maintained fork by Sergiy Egoshin (MPL-2.0), not the 2020
  original; it is downloaded at build time, not bundled in the repo.
- This stresses every core but one and can make a machine hot. The 90 °C cutoff only watches the
  temperature sensors it can see.
