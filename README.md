# Temp-Watcher

A Windows CPU thermal stress test written in C++.

- Starts one busy-loop worker thread per logical core **except one** (the workers do pointless trig math).
- The remaining core runs the monitor: it samples every sensor it can find twice a second.
- Stops as soon as any **temperature exceeds 90 °C**, or after **120 seconds**.
- Then opens a native Win32 window with a graph per sensor group (Temperature, Clocks, Load, Power,
  Voltage, Throttle/limits, Fans) and writes `thermal_report.csv`.

## Sensors

| Source | What it gives |
|---|---|
| [OpenHardwareMonitorLib](https://www.nuget.org/packages/OpenHardwareMonitorLib) (via `bridge/`) | CPU/GPU/motherboard/drive temperatures, clocks, load, power, voltage, fans |
| Windows APIs (fallback + extras) | Drive temperatures (`IOCTL_STORAGE_QUERY_PROPERTY`), GPU via D3DKMT, per-core performance limit / throttling (PDH) |

CPU die temperatures need a kernel driver, which OpenHardwareMonitorLib loads, so **the program
relaunches itself as administrator** (UAC prompt). Without admin the CPU temperature reads 0 and is
dropped with a warning; everything else still works. Pass `--no-elevate` to skip the prompt.

## Build

Requirements: CMake, a C++17 compiler (tested with MinGW-w64 g++ and Ninja), and the
[.NET SDK](https://dotnet.microsoft.com/download).

```
cmake -S . -B build -G Ninja
cmake --build build
build\temp_watcher.exe
```

The build runs `dotnet publish` on `bridge/`, which downloads `OpenHardwareMonitorLib` (pinned to
`1.0.9513`) and its dependencies from NuGet into `build/ohm_bridge/`. Without the .NET SDK the program
still builds and uses the native Windows sensors only.

`temp_watcher.exe --demo` opens the graph window with synthetic data (useful for testing the UI).

## Window controls

Click a legend entry to hide/show it · mouse wheel over the legend scrolls it · Left/Right arrows or
click a tab to switch · hover a line for its exact value · Esc closes.

## Notes

- `OpenHardwareMonitorLib` here is the maintained fork by Sergiy Egoshin (MPL-2.0), not the 2020
  original; it is downloaded at build time, not bundled.
- This stresses every core but one and can make a machine hot. The 90 °C cutoff only watches the
  temperature sensors it can see.
