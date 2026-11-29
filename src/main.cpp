// Temp-Watcher: CPU thermal stress test.
//
//  * Starts (logical cores - 1) worker threads that burn CPU with pointless math.
//  * The remaining core runs the monitor: samples every sensor the platform backend offers, stops when any
//    temperature exceeds 90 C or after 120 s, then shows the results (Win32 window / HTML) and writes a CSV.
//  * `--tests` runs the built-in test suite instead.
#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>

#include "core.hpp"
#include "platform.hpp"

static void usage() {
    std::printf(
        "Temp-Watcher - CPU thermal stress test\n\n"
        "  temp_watcher            run the stress test (stops at 90 C or after 120 s)\n"
        "  --tests                 run the built-in test suite and exit\n"
        "  --demo                  show the results view with synthetic data\n"
        "  --force                 run even if no temperature sensor is available (no cutoff!)\n"
        "  --no-elevate            Windows: do not ask for administrator rights\n"
        "  --no-open               Linux/macOS: write thermal_report.html but do not open it\n"
        "  --help\n");
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    initConsole();

    Options opt;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--tests") opt.tests = true;
        else if (a == "--demo") opt.demo = true;
        else if (a == "--force") opt.force = true;
        else if (a == "--no-elevate") opt.noElevate = true;
        else if (a == "--elevated") opt.elevated = true;
        else if (a == "--no-open") opt.noOpen = true;
        else if (a == "--help" || a == "-h") { usage(); return 0; }
        else { std::fprintf(stderr, "unknown option: %s\n\n", a.c_str()); usage(); return 2; }
    }

    if (opt.tests) return runTests();
    if (opt.demo) {
        Recorder demo = makeDemoRecorder();
        showReport(demo, L"demo data", opt);
        return 0;
    }

    if (relaunchWithPrivilegesIfNeeded(opt)) return 0;   // the elevated copy takes over

    auto backend = makeSensorBackend(opt);
    std::vector<Reading> rs;
    backend->read(rs);
    size_t nTemps = 0;
    for (auto& r : rs) nTemps += r.group == G_TEMP;
    if (nTemps == 0 && !opt.force) {
        std::fprintf(stderr, "No temperature sensors available - refusing to run a stress test with no way to stop it\n"
                             "when things get hot. Re-run with --force to run for the full %.0f s anyway.\n", kMaxSeconds);
        return finishProcess(opt, 1);
    }
    if (nTemps == 0) std::printf("WARNING: --force with no temperature sensors: the %.0f C cutoff cannot trigger.\n", kLimitC);

    unsigned logical = std::thread::hardware_concurrency();
    if (logical == 0) logical = 1;
    unsigned workers = workerCount(logical);
    std::printf("Source: %s\n%zu temperature sensors, %zu sensors total.\n", backend->describe().c_str(), nTemps, rs.size());
    std::printf("%u logical cores: %u workers + 1 monitor. Limit %.0f C / %.0f s.\n\n", logical, workers, kLimitC, kMaxSeconds);

    // Monitor on core 0, workers on cores 1..N-1.
    bool pin = logical > 1;
    if (pin) pinCurrentThread(0);
    Workload load;
    load.start(workers, pin ? std::function<void(int)>(pinCurrentThread) : nullptr, 1);

    Recorder rec;
    auto start = Clock::now();
    StopDecision stop;
    for (;;) {
        double now = std::chrono::duration<double>(Clock::now() - start).count();
        rs.clear();
        backend->read(rs);
        if (!rs.empty()) {
            rec.add(now, rs);
            if (const Reading* hot = hottestTemp(rs)) {
                std::printf("\r[%6.1fs] hottest: %5.1f C  %-60.60s", now, hot->value, toUtf8(hot->name).c_str());
                std::fflush(stdout);
            }
        }
        stop = evaluateStop(now, rs);
        if (stop.stop) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(kSampleMs));
    }

    load.stopAndJoin();
    backend->shutdown();   // release any sensor driver before the results open
    std::printf("\n\n%s\n", stop.reason.c_str());
    if (!stop.hotName.empty()) std::printf("  trigger: %s = %.1f C\n", stop.hotName.c_str(), stop.hotValue);
    if (rec.t.empty()) { std::fprintf(stderr, "No samples collected.\n"); return finishProcess(opt, 1); }

    std::printf("\nPeak temperatures:\n");
    std::vector<const Series*> temps;
    for (auto& s : rec.series) if (s.group == G_TEMP) temps.push_back(&s);
    std::sort(temps.begin(), temps.end(), [](const Series* a, const Series* b) { return Recorder::peak(*a) > Recorder::peak(*b); });
    for (auto* s : temps) std::printf("  %6.1f C  %s\n", Recorder::peak(*s), toUtf8(s->name).c_str());

    std::ofstream("thermal_report.csv", std::ios::binary) << toCsv(rec);
    std::printf("\nCSV saved to thermal_report.csv.\n");

    std::wstring header = fromUtf8(stop.reason) + L"   |   " + std::to_wstring(workers) + L" worker threads   |   " +
                          std::to_wstring(rec.t.size()) + L" samples over " + std::to_wstring((int)rec.t.back()) + L" s   |   " +
                          fromUtf8(backend->describe());
    showReport(rec, header, opt);
    return finishProcess(opt, 0);
}
