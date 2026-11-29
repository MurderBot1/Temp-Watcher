// Everything platform-specific, behind a small interface. One implementation per OS:
//   Windows: sensors_win.cpp + report_win.cpp      Linux: sensors_linux.cpp + platform_posix.cpp
//   macOS:   sensors_mac.cpp + platform_posix.cpp
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "core.hpp"

struct Options {
    bool demo = false;        // --demo       show the report with synthetic data
    bool tests = false;       // --tests      run the built-in test suite and exit
    bool noElevate = false;   // --no-elevate don't ask for administrator rights (Windows)
    bool elevated = false;    // --elevated   (internal) this is the relaunched, elevated copy
    bool force = false;       // --force      run even if no temperature sensor is available
    bool noOpen = false;      // --no-open    write the HTML report but don't open it (Linux/macOS)
};

class SensorBackend {
public:
    virtual ~SensorBackend() = default;
    virtual std::string describe() const = 0;               // e.g. "OpenHardwareMonitorLib + native fallbacks"
    virtual void read(std::vector<Reading>& out) = 0;       // one sample of everything available
    virtual void shutdown() {}                              // release drivers/handles early
};

// Never returns null; the backend may simply have no sensors. Prints what it found.
std::unique_ptr<SensorBackend> makeSensorBackend(const Options& opt);

// Windows: re-launch with a UAC prompt if that would unlock more sensors. Returns true if the caller
// should exit because an elevated copy took over. Other platforms: always false.
bool relaunchWithPrivilegesIfNeeded(const Options& opt);

// One-time console setup (Windows: UTF-8 output). Elsewhere: nothing.
void initConsole();

// Pin the calling thread to a core (best effort; no-op where unsupported). core < 0 = no-op.
void pinCurrentThread(int core);

// Show the finished run: a native window on Windows, a self-opening HTML file elsewhere.
void showReport(Recorder& rec, const std::wstring& header, const Options& opt);

// Called just before exit; the elevated Windows console waits for Enter so the output stays readable.
int finishProcess(const Options& opt, int rc);

// Test suite (tests.cpp). Returns the process exit code.
int runTests();
