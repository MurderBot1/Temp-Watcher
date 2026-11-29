// Linux + macOS: the parts of the platform interface that are the same on both.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

#include "platform.hpp"

bool relaunchWithPrivilegesIfNeeded(const Options&) { return false; }

void initConsole() {}

void pinCurrentThread(int core) {
#if defined(__linux__)
    if (core < 0 || core >= CPU_SETSIZE) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    pthread_setaffinity_np(pthread_self(), sizeof set, &set);   // best effort: containers may forbid it
#else
    (void)core;   // macOS has no thread affinity API
#endif
}

void showReport(Recorder& rec, const std::wstring& header, const Options& opt) {
    namespace fs = std::filesystem;
    fs::path p = fs::absolute("thermal_report.html");
    {
        std::ofstream f(p, std::ios::binary);
        f << renderHtml(rec, header);
    }
    std::printf("Graph:  %s\n", p.string().c_str());
    if (opt.noOpen) return;
#if defined(__APPLE__)
    std::system(("open '" + p.string() + "' >/dev/null 2>&1 &").c_str());
#else
    if (std::getenv("DISPLAY") || std::getenv("WAYLAND_DISPLAY"))
        std::system(("xdg-open '" + p.string() + "' >/dev/null 2>&1 &").c_str());
#endif
}

int finishProcess(const Options&, int rc) { return rc; }
