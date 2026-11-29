// CPU thermal stress test (Windows, no third-party tools).
//
//  * Spawns (logical cores - 1) worker threads that burn CPU with pointless math.
//  * The remaining core runs the monitor: it samples every sensor Windows itself exposes,
//    stops when any temperature exceeds 90 C or after 120 s, then shows a Win32 window
//    with a graph per sensor group and writes thermal_report.csv.
//
// Sources (all native Windows APIs):
//  - PDH "Thermal Zone Information"  : ACPI thermal zone temps + % passive (throttle) limit
//  - IOCTL_STORAGE_QUERY_PROPERTY    : NVMe/SATA drive temperatures (all drive sensors)
//  - D3DKMTQueryAdapterInfo          : GPU temperature / fan / memory clock (same as Task Manager)
//  - PDH "Processor Information"     : per-logical-CPU actual clock, utility, performance limit
// Windows does not expose per-core CPU die temperatures without a kernel driver, so the
// clock / performance-limit graphs are the evidence of thermal throttling per core.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <winioctl.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <limits>
#include <initializer_list>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

using Clock = std::chrono::steady_clock;

constexpr double kLimitC     = 90.0;
constexpr double kMaxSeconds = 120.0;
constexpr int    kSampleMs   = 500;
constexpr double kNaN        = std::numeric_limits<double>::quiet_NaN();

enum Group { G_TEMP, G_CLOCK, G_UTIL, G_POWER, G_VOLT, G_LIMIT, G_FAN, G_COUNT };
struct GroupInfo { const wchar_t* title; const wchar_t* unit; };
static const GroupInfo kGroups[G_COUNT] = {
    {L"Temperature", L"°C"}, {L"Clocks", L" MHz"}, {L"Load", L"%"}, {L"Power", L" W"},
    {L"Voltage", L" V"}, {L"Throttle / limits", L"%"}, {L"Fans", L" RPM"}};

struct Reading { Group group; std::wstring name; double value; };

static std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
static std::wstring widen(const char* s) {
    int n = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, 0);
    if (n > 1) MultiByteToWideChar(CP_ACP, 0, s, -1, w.data(), n);
    return w;
}
static std::wstring trim(std::wstring s) {
    while (!s.empty() && (s.back() == L' ' || s.back() == 0)) s.pop_back();
    size_t i = 0;
    while (i < s.size() && s[i] == L' ') ++i;
    return s.substr(i);
}

// ------------------------------------------------------------------ PDH counters
class PdhSource {
public:
    ~PdhSource() { if (q_) PdhCloseQuery(q_); }
    void add(const wchar_t* pattern, Group g, const wchar_t* prefix, double scale, double offset,
             bool skipTotals) {
        if (!q_ && PdhOpenQueryW(nullptr, 0, &q_) != ERROR_SUCCESS) return;
        DWORD len = 0;
        if (PdhExpandWildCardPathW(nullptr, pattern, nullptr, &len, 0) != (PDH_STATUS)PDH_MORE_DATA) return;
        std::vector<wchar_t> buf(len);
        if (PdhExpandWildCardPathW(nullptr, pattern, buf.data(), &len, 0) != ERROR_SUCCESS) return;
        for (const wchar_t* p = buf.data(); *p; p += wcslen(p) + 1) {
            std::wstring path(p);
            auto a = path.find(L'('), b = path.rfind(L')');
            std::wstring inst = (a != std::wstring::npos && b != std::wstring::npos && b > a)
                                    ? path.substr(a + 1, b - a - 1) : path;
            if (skipTotals && inst.find(L"_Total") != std::wstring::npos && inst != L"_Total") continue;
            PDH_HCOUNTER c;
            if (PdhAddEnglishCounterW(q_, p, 0, &c) != ERROR_SUCCESS) continue;
            items_.push_back({c, g, std::wstring(prefix) + (inst == L"_Total" ? L"total" : inst), scale, offset});
        }
    }
    void prime() { if (q_) PdhCollectQueryData(q_); }
    void read(std::vector<Reading>& out) {
        if (!q_ || PdhCollectQueryData(q_) != ERROR_SUCCESS) return;
        for (auto& it : items_) {
            PDH_FMT_COUNTERVALUE v;
            if (PdhGetFormattedCounterValue(it.c, PDH_FMT_DOUBLE, nullptr, &v) == ERROR_SUCCESS &&
                v.CStatus == ERROR_SUCCESS) {
                double x = v.doubleValue * it.scale + it.offset;
                if (it.g == G_TEMP && !(x > 0 && x < 200)) continue;
                out.push_back({it.g, it.name, x});
            }
        }
    }
    size_t count() const { return items_.size(); }
private:
    struct Item { PDH_HCOUNTER c; Group g; std::wstring name; double scale, offset; };
    PDH_HQUERY q_ = nullptr;
    std::vector<Item> items_;
};

// ------------------------------------------------------------------ storage temperatures
struct StorTempInfo {
    USHORT Index; SHORT Temperature, OverThreshold, UnderThreshold;
    BOOLEAN OverChangable, UnderChangable, EventGenerated; BYTE Reserved0; DWORD Reserved1;
};
struct StorTempDesc {
    DWORD Version, Size; SHORT Critical, Warning; USHORT InfoCount; BYTE Reserved0[2]; DWORD Reserved1[2];
    StorTempInfo Info[1];
};

class StorageSource {
public:
    ~StorageSource() { for (auto& d : drives_) CloseHandle(d.h); }
    void open() {
        for (int i = 0; i < 32; ++i) {
            wchar_t path[64];
            swprintf(path, 64, L"\\\\.\\PhysicalDrive%d", i);
            HANDLE h = CreateFileW(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) continue;
            std::wstring model = model_(h);
            if (model.empty()) model = L"Drive " + std::to_wstring(i);
            std::vector<StorTempInfo> infos; SHORT crit = 0, warn = 0;
            if (!query(h, infos, crit, warn) || infos.empty()) { CloseHandle(h); continue; }
            // Hide sensors that report nothing (0 = unpopulated) so they don't clutter the graph.
            std::printf("  drive %d: %s  (warn %d C, critical %d C, %zu sensor%s)\n", i, narrow(model).c_str(),
                        warn, crit, infos.size(), infos.size() == 1 ? "" : "s");
            drives_.push_back({h, model});
        }
    }
    void read(std::vector<Reading>& out) {
        for (auto& d : drives_) {
            std::vector<StorTempInfo> infos; SHORT c, w;
            if (!query(d.h, infos, c, w)) continue;
            for (auto& t : infos) {
                if (t.Temperature <= 0 || t.Temperature > 200) continue;
                out.push_back({G_TEMP, d.model + (t.Index == 0 ? L" (composite)" : L" sensor " + std::to_wstring(t.Index)),
                               (double)t.Temperature});
            }
        }
    }
    size_t count() const { return drives_.size(); }
private:
    struct Drive { HANDLE h; std::wstring model; };
    std::vector<Drive> drives_;
    static bool query(HANDLE h, std::vector<StorTempInfo>& infos, SHORT& crit, SHORT& warn) {
        STORAGE_PROPERTY_QUERY q{};
        q.PropertyId = (STORAGE_PROPERTY_ID)52;  // StorageDeviceTemperatureProperty
        q.QueryType = PropertyStandardQuery;
        alignas(8) BYTE buf[1024] = {};
        DWORD got = 0;
        if (!DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, buf, sizeof buf, &got, nullptr) ||
            got < 16)
            return false;
        auto* d = reinterpret_cast<StorTempDesc*>(buf);
        crit = d->Critical; warn = d->Warning;
        infos.clear();
        // Drives may return truncated entries (NVMe: just Index + Temperature), so copy what fits.
        for (USHORT i = 0; i < d->InfoCount; ++i) {
            size_t off = offsetof(StorTempDesc, Info) + i * sizeof(StorTempInfo);
            if (off + 4 > got) break;
            StorTempInfo t{};
            std::memcpy(&t, buf + off, std::min<size_t>(sizeof t, got - off));
            infos.push_back(t);
        }
        return true;
    }
    static std::wstring model_(HANDLE h) {
        STORAGE_PROPERTY_QUERY q{};
        q.PropertyId = StorageDeviceProperty;
        q.QueryType = PropertyStandardQuery;
        alignas(8) BYTE buf[1024] = {};
        DWORD got = 0;
        if (!DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, buf, sizeof buf, &got, nullptr)) return {};
        DWORD off = *reinterpret_cast<DWORD*>(buf + 16);  // ProductIdOffset
        if (off == 0 || off >= got) return {};
        return trim(widen(reinterpret_cast<const char*>(buf + off)));
    }
};

// ------------------------------------------------------------------ GPU via D3DKMT (gdi32)
struct KmtAdapterInfo { UINT hAdapter; LUID luid; ULONG numSources; BOOL presentMove; };
struct KmtEnum2 { ULONG num; KmtAdapterInfo* adapters; };
struct KmtQuery { UINT hAdapter; UINT type; void* data; UINT size; };
struct KmtClose { UINT hAdapter; };
struct KmtPerf {
    UINT physIdx; ULONGLONG memFreq, maxMemFreq, maxMemFreqOC, memBandwidth, pcieBandwidth;
    ULONG fanRPM, power, temperature; UCHAR powerStateOverride;
};
constexpr UINT kKmtAdapterRegistryInfo = 8, kKmtAdapterPerfData = 62;

class GpuSource {
public:
    ~GpuSource() {
        if (close_) for (auto& a : adapters_) { KmtClose c{a.h}; close_(&c); }
    }
    void open() {
        HMODULE g = LoadLibraryW(L"gdi32.dll");
        if (!g) return;
        auto enumFn = (LONG(WINAPI*)(KmtEnum2*))GetProcAddress(g, "D3DKMTEnumAdapters2");
        query_ = (LONG(WINAPI*)(KmtQuery*))GetProcAddress(g, "D3DKMTQueryAdapterInfo");
        close_ = (LONG(WINAPI*)(KmtClose*))GetProcAddress(g, "D3DKMTCloseAdapter");
        if (!enumFn || !query_ || !close_) return;
        KmtEnum2 e{0, nullptr};
        if (enumFn(&e) < 0 || e.num == 0) return;
        std::vector<KmtAdapterInfo> list(e.num);
        e.adapters = list.data();
        if (enumFn(&e) < 0) return;
        for (ULONG i = 0; i < e.num; ++i) {
            UINT h = list[i].hAdapter;
            KmtPerf p{};
            KmtQuery q{h, kKmtAdapterPerfData, &p, sizeof p};
            if (query_(&q) < 0 || p.temperature == 0) { KmtClose c{h}; close_(&c); continue; }
            std::vector<wchar_t> reg(4 * MAX_PATH, 0);
            KmtQuery rq{h, kKmtAdapterRegistryInfo, reg.data(), (UINT)(reg.size() * sizeof(wchar_t))};
            std::wstring name = query_(&rq) >= 0 ? trim(reg.data()) : L"";
            if (name.empty()) name = L"GPU " + std::to_wstring(adapters_.size());
            std::printf("  gpu: %s\n", narrow(name).c_str());
            adapters_.push_back({h, name});
        }
    }
    void read(std::vector<Reading>& out) {
        for (auto& a : adapters_) {
            KmtPerf p{};
            KmtQuery q{a.h, kKmtAdapterPerfData, &p, sizeof p};
            if (query_(&q) < 0) continue;
            if (p.temperature > 0) out.push_back({G_TEMP, a.name + L" temperature", p.temperature / 10.0});
            if (p.fanRPM > 0) out.push_back({G_FAN, a.name + L" fan", (double)p.fanRPM});
            double mhz = p.memFreq / 1e6;
            if (mhz > 1 && mhz < 100000) out.push_back({G_CLOCK, a.name + L" memory clock", mhz});
        }
    }
    size_t count() const { return adapters_.size(); }
private:
    struct Adapter { UINT h; std::wstring name; };
    std::vector<Adapter> adapters_;
    LONG(WINAPI* query_)(KmtQuery*) = nullptr;
    LONG(WINAPI* close_)(KmtClose*) = nullptr;
};

// ------------------------------------------------------------------ OpenHardwareMonitorLib (via bridge)
// ohm_bridge.exe (built from bridge/, see CMakeLists.txt) hosts OpenHardwareMonitorLib and prints
// every sensor on request. Needs administrator rights: the library loads a kernel driver to read
// CPU/motherboard sensors.
static std::wstring widenUtf8(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

static std::wstring exeDir() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s(p);
    return s.substr(0, s.find_last_of(L"\\/"));
}

class OhmSource {
public:
    ~OhmSource() { close(); }

    static std::wstring bridgePath() { return exeDir() + L"\\ohm_bridge\\ohm_bridge.exe"; }
    static bool available() { return GetFileAttributesW(bridgePath().c_str()) != INVALID_FILE_ATTRIBUTES; }

    bool open(std::string& err) {
        SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
        HANDLE inR, inW, outR, outW;
        if (!CreatePipe(&inR, &inW, &sa, 0) || !CreatePipe(&outR, &outW, &sa, 0)) { err = "CreatePipe failed"; return false; }
        SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0);   // our ends are not inherited
        SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);

        STARTUPINFOW si{};
        si.cb = sizeof si;
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = inR; si.hStdOutput = outW; si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"\"" + bridgePath() + L"\"";
        BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        CloseHandle(inR); CloseHandle(outW);
        if (!ok) { CloseHandle(inW); CloseHandle(outR); err = "could not start ohm_bridge.exe"; return false; }
        CloseHandle(pi.hThread);
        proc_ = pi.hProcess; in_ = inW; out_ = outR;

        std::string line;
        for (;;) {   // first start loads the driver and enumerates hardware, which can take a while
            if (!readLine(line, 90000)) { err = "ohm_bridge did not become ready (timeout or crashed)"; close(); return false; }
            if (line == "READY") return true;
            if (line.rfind("ERR\t", 0) == 0) { err = line.substr(4); close(); return false; }
        }
    }

    bool read(std::vector<Reading>& out) {
        if (!proc_) return false;
        const char* req = "r\n";
        DWORD w;
        if (!WriteFile(in_, req, 2, &w, nullptr)) return false;
        std::string line;
        for (;;) {
            if (!readLine(line, 10000)) return false;
            if (line == "END") break;
            if (line.rfind("S\t", 0) != 0) continue;
            std::vector<std::string> f;
            size_t a = 0;
            for (;;) {
                size_t b = line.find('\t', a);
                f.push_back(line.substr(a, b == std::string::npos ? b : b - a));
                if (b == std::string::npos) break;
                a = b + 1;
            }
            if (f.size() < 6) continue;
            const std::string &hwType = f[1], &sType = f[3];
            double v = std::atof(f[5].c_str());
            std::wstring name = widenUtf8(f[2]) + L" - " + widenUtf8(f[4]);
            Group g;
            if (sType == "Temperature") {
                if (f[4].find("Distance") != std::string::npos || f[4].find("TjMax") != std::string::npos) continue;
                if (!(v > 0 && v <= 200)) continue;
                g = G_TEMP;
                tempTypes_.insert(hwType);
            } else if (sType == "Clock")   g = G_CLOCK;
            else if (sType == "Load")      g = G_UTIL;
            else if (sType == "Power")     g = G_POWER;
            else if (sType == "Voltage")   g = G_VOLT;
            else if (sType == "Fan")       g = G_FAN;
            else continue;
            out.push_back({g, name, v});
        }
        return true;
    }

    // Did any temperature sensor of this OpenHardwareMonitor hardware type show up?
    void shutdown() { close(); }
    bool hasTemp(const std::string& hwType) const { return tempTypes_.count(hwType) != 0; }
    bool hasAnyTemp(std::initializer_list<const char*> types) const {
        for (auto t : types) if (hasTemp(t)) return true;
        return false;
    }

private:
    HANDLE proc_ = nullptr, in_ = nullptr, out_ = nullptr;
    std::string buf_;
    std::set<std::string> tempTypes_;

    bool readLine(std::string& line, DWORD timeoutMs) {
        auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            size_t nl = buf_.find('\n');
            if (nl != std::string::npos) {
                line = buf_.substr(0, nl);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                buf_.erase(0, nl + 1);
                return true;
            }
            DWORD avail = 0;
            if (!PeekNamedPipe(out_, nullptr, 0, nullptr, &avail, nullptr)) return false;   // bridge exited
            if (avail) {
                char tmp[4096];
                DWORD got = 0;
                if (!ReadFile(out_, tmp, std::min<DWORD>(avail, sizeof tmp), &got, nullptr) || got == 0) return false;
                buf_.append(tmp, got);
            } else {
                if (Clock::now() > deadline) return false;
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
    }
    void close() {
        if (in_) { DWORD w; WriteFile(in_, "q\n", 2, &w, nullptr); CloseHandle(in_); in_ = nullptr; }
        if (proc_) {
            if (WaitForSingleObject(proc_, 3000) != WAIT_OBJECT_0) TerminateProcess(proc_, 0);
            CloseHandle(proc_); proc_ = nullptr;
        }
        if (out_) { CloseHandle(out_); out_ = nullptr; }
    }
};

// ------------------------------------------------------------------ elevation
static bool isElevated() {
    HANDLE t;
    TOKEN_ELEVATION e{};
    DWORD n = 0;
    bool r = false;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) {
        if (GetTokenInformation(t, TokenElevation, &e, sizeof e, &n)) r = e.TokenIsElevated != 0;
        CloseHandle(t);
    }
    return r;
}

// Re-launch this exe with a UAC prompt. Returns false if the user declined / it failed.
static bool relaunchElevated() {
    wchar_t exe[MAX_PATH], cwd[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    GetCurrentDirectoryW(MAX_PATH, cwd);
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.lpVerb = L"runas";
    sei.lpFile = exe;
    sei.lpParameters = L"--elevated";
    sei.lpDirectory = cwd;
    sei.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&sei) != FALSE;
}

// ------------------------------------------------------------------ workload
std::atomic<bool>   g_stop{false};
std::atomic<double> g_sink{0.0};

void burn(unsigned id, int core) {
    if (core >= 0) SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << core);
    double x = 0.1 + id;
    while (!g_stop.load(std::memory_order_relaxed)) {
        for (int i = 0; i < 200000; ++i) {
            x = std::sin(x) * std::cos(x) + std::sqrt(x * x + 1.0) + std::atan(x);
            x = std::fmod(x, 1000.0);
        }
        g_sink.store(x, std::memory_order_relaxed);
    }
}

// ------------------------------------------------------------------ recording
struct Series { Group group; std::wstring name; std::vector<double> v; };
struct Recorder {
    std::vector<double> t;
    std::vector<Series> series;
    std::map<std::wstring, size_t> index;

    void add(double time, std::vector<Reading>& rs) {
        std::map<std::wstring, int> seen;
        for (auto& r : rs) {
            int n = ++seen[std::to_wstring(r.group) + L"|" + r.name];
            if (n > 1) r.name += L" #" + std::to_wstring(n);
        }
        t.push_back(time);
        for (auto& s : series) s.v.push_back(kNaN);
        for (auto& r : rs) {
            std::wstring key = std::to_wstring(r.group) + L"|" + r.name;
            auto it = index.find(key);
            if (it == index.end()) {
                it = index.emplace(key, series.size()).first;
                series.push_back({r.group, r.name, std::vector<double>(t.size(), kNaN)});
            }
            series[it->second].v.back() = r.value;
        }
    }
    double peak(const Series& s) const {
        double m = -1e300;
        for (double v : s.v) if (std::isfinite(v)) m = std::max(m, v);
        return m;
    }
};

// ------------------------------------------------------------------ Win32 graph window
struct App {
    Recorder* rec = nullptr;
    std::wstring header;
    std::vector<int> tabs;       // groups that have data
    int cur = 0;                 // index into tabs
    std::vector<char> vis;       // per series
    POINT mouse{-1, -1};
    double scale = 1.0;
    HFONT fSmall = nullptr, fMed = nullptr, fBold = nullptr;
    // layout cache (set during paint, used for hit-testing)
    RECT plot{}, legend{};
    std::vector<RECT> tabRects;
    std::vector<int> legendSeries;
    int legendScroll = 0;
} g_app;

static int S(int x) { return (int)std::lround(x * g_app.scale); }

static COLORREF hsv(double h, double s, double v) {
    h = std::fmod(h, 360.0) / 60.0;
    int i = (int)h; double f = h - i, p = v * (1 - s), q = v * (1 - s * f), t = v * (1 - s * (1 - f));
    double r, g, b;
    switch (i) { case 0: r = v; g = t; b = p; break; case 1: r = q; g = v; b = p; break;
                 case 2: r = p; g = v; b = t; break; case 3: r = p; g = q; b = v; break;
                 case 4: r = t; g = p; b = v; break; default: r = v; g = p; b = q; }
    return RGB((int)(r * 255), (int)(g * 255), (int)(b * 255));
}
static COLORREF seriesColor(size_t k) { return hsv(k * 137.508, 0.62, 0.97); }

static double niceStep(double range, int target) {
    double raw = std::max(range, 1e-9) / target, p = std::pow(10.0, std::floor(std::log10(raw))), f = raw / p;
    return (f < 1.5 ? 1 : f < 3.5 ? 2 : f < 7.5 ? 5 : 10) * p;
}

static void text(HDC dc, HFONT f, COLORREF c, int x, int y, const std::wstring& s, UINT fmt = DT_LEFT) {
    SelectObject(dc, f); SetTextColor(dc, c);
    RECT r{x, y, x + S(2000), y + S(40)};
    if (fmt & DT_RIGHT) { r.right = x; r.left = x - S(2000); }
    if (fmt & DT_CENTER) { r.left = x - S(1000); r.right = x + S(1000); }
    DrawTextW(dc, s.c_str(), -1, &r, fmt | DT_NOPREFIX | DT_SINGLELINE | DT_NOCLIP);
}

static void paint(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC wdc = BeginPaint(hwnd, &ps);
    RECT rc; GetClientRect(hwnd, &rc);
    HDC dc = CreateCompatibleDC(wdc);
    HBITMAP bmp = CreateCompatibleBitmap(wdc, rc.right, rc.bottom);
    HGDIOBJ oldBmp = SelectObject(dc, bmp);

    const COLORREF BG = RGB(24, 26, 31), PANEL = RGB(32, 35, 42), GRID = RGB(55, 60, 70), FG = RGB(230, 232, 236),
                   MUT = RGB(150, 157, 170), WARN = RGB(248, 113, 113);
    HBRUSH bg = CreateSolidBrush(BG); FillRect(dc, &rc, bg); DeleteObject(bg);
    SetBkMode(dc, TRANSPARENT);

    Recorder& rec = *g_app.rec;
    int gid = g_app.tabs[g_app.cur];

    // tabs
    g_app.tabRects.clear();
    int tx = S(10);
    for (size_t i = 0; i < g_app.tabs.size(); ++i) {
        std::wstring label = kGroups[g_app.tabs[i]].title;
        RECT r{tx, S(8), tx + S(150), S(38)};
        g_app.tabRects.push_back(r);
        HBRUSH b = CreateSolidBrush((int)i == g_app.cur ? RGB(70, 110, 200) : PANEL);
        FillRect(dc, &r, b); DeleteObject(b);
        SelectObject(dc, g_app.fMed); SetTextColor(dc, FG);
        DrawTextW(dc, label.c_str(), -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        tx += S(156);
    }
    text(dc, g_app.fSmall, MUT, S(14), S(46), g_app.header);

    // geometry
    g_app.plot = {S(70), S(78), std::max<int>(S(300), rc.right - S(440)), rc.bottom - S(44)};
    g_app.legend = {g_app.plot.right + S(20), S(78), rc.right - S(10), rc.bottom - S(10)};
    RECT P = g_app.plot;
    HBRUSH pb = CreateSolidBrush(PANEL); FillRect(dc, &P, pb); DeleteObject(pb);

    // series of this group
    std::vector<int> idx;
    for (size_t i = 0; i < rec.series.size(); ++i) if ((int)rec.series[i].group == gid) idx.push_back((int)i);
    g_app.legendSeries = idx;

    double lo = 1e300, hi = -1e300;
    for (int i : idx) if (g_app.vis[i]) for (double v : rec.series[i].v) if (std::isfinite(v)) { lo = std::min(lo, v); hi = std::max(hi, v); }
    if (lo > hi) { lo = 0; hi = 100; }
    if (gid == G_TEMP) hi = std::max(hi, kLimitC + 2);
    if (hi - lo < 4) { hi += 2; lo -= 2; }
    double step = niceStep(hi - lo, 7);
    double y0 = std::floor((lo - (hi - lo) * 0.05) / step) * step;
    if (gid != G_TEMP && lo >= 0 && y0 < 0) y0 = 0;
    double y1 = std::ceil((hi + (hi - lo) * 0.05) / step) * step;
    double x1 = std::max(rec.t.back(), 1.0);
    auto X = [&](double t) { return P.left + (int)((t / x1) * (P.right - P.left)); };
    auto Y = [&](double v) { return P.bottom - (int)((v - y0) / (y1 - y0) * (P.bottom - P.top)); };

    HPEN grid = CreatePen(PS_SOLID, 1, GRID);
    SelectObject(dc, grid);
    for (double v = y0; v <= y1 + 1e-9; v += step) {
        int y = Y(v);
        MoveToEx(dc, P.left, y, nullptr); LineTo(dc, P.right, y);
        wchar_t b[32]; swprintf(b, 32, step < 0.1 ? L"%.2f" : step < 1 ? L"%.1f" : L"%.0f", v);
        text(dc, g_app.fSmall, MUT, P.left - S(8), y - S(8), b, DT_RIGHT);
    }
    double xs = niceStep(x1, 10);
    for (double t = 0; t <= x1 + 1e-9; t += xs) {
        int x = X(t);
        MoveToEx(dc, x, P.top, nullptr); LineTo(dc, x, P.bottom);
        wchar_t b[32]; swprintf(b, 32, L"%.0fs", t);
        text(dc, g_app.fSmall, MUT, x, P.bottom + S(6), b, DT_CENTER);
    }
    DeleteObject(grid);
    text(dc, g_app.fSmall, MUT, P.left - S(60), P.top - S(20), std::wstring(kGroups[gid].title) + L" (" + (kGroups[gid].unit[0] == L' ' ? kGroups[gid].unit + 1 : kGroups[gid].unit) + L")");

    if (gid == G_TEMP) {
        HPEN lim = CreatePen(PS_DASH, 1, WARN);
        SelectObject(dc, lim);
        MoveToEx(dc, P.left, Y(kLimitC), nullptr); LineTo(dc, P.right, Y(kLimitC));
        DeleteObject(lim);
        text(dc, g_app.fSmall, WARN, P.left + S(6), Y(kLimitC) - S(18), L"90°C limit");
    }

    // hover target
    int hoverSeries = -1, hoverK = -1;
    bool inPlot = g_app.mouse.x >= P.left && g_app.mouse.x <= P.right && g_app.mouse.y >= P.top && g_app.mouse.y <= P.bottom;
    if (inPlot) {
        double tm = (double)(g_app.mouse.x - P.left) / (P.right - P.left) * x1;
        double bd = 1e300;
        for (size_t k = 0; k < rec.t.size(); ++k) if (std::fabs(rec.t[k] - tm) < bd) { bd = std::fabs(rec.t[k] - tm); hoverK = (int)k; }
        int bdist = S(24);
        for (int i : idx) {
            if (!g_app.vis[i] || !std::isfinite(rec.series[i].v[hoverK])) continue;
            int d = std::abs(Y(rec.series[i].v[hoverK]) - g_app.mouse.y);
            if (d < bdist) { bdist = d; hoverSeries = i; }
        }
    }

    // lines
    IntersectClipRect(dc, P.left, P.top - 2, P.right + 1, P.bottom + 2);
    for (int i : idx) {
        if (!g_app.vis[i]) continue;
        HPEN pen = CreatePen(PS_SOLID, i == hoverSeries ? S(4) : S(2), seriesColor(i));
        HGDIOBJ old = SelectObject(dc, pen);
        bool down = false;
        for (size_t k = 0; k < rec.t.size(); ++k) {
            double v = rec.series[i].v[k];
            if (!std::isfinite(v)) { down = false; continue; }
            if (down) LineTo(dc, X(rec.t[k]), Y(v)); else MoveToEx(dc, X(rec.t[k]), Y(v), nullptr);
            down = true;
            if (rec.t.size() == 1) LineTo(dc, X(rec.t[k]) + 1, Y(v));
        }
        SelectObject(dc, old); DeleteObject(pen);
    }
    SelectClipRgn(dc, nullptr);

    // legend (click to toggle)
    int ly = g_app.legend.top, rowH = S(19);
    static int lastGid = -1;
    if (gid != lastGid) { g_app.legendScroll = 0; lastGid = gid; }
    int visibleRows = std::max<int>(1, (g_app.legend.bottom - g_app.legend.top) / rowH);
    g_app.legendScroll = std::max(0, std::min(g_app.legendScroll, (int)idx.size() - visibleRows));
    for (size_t li = g_app.legendScroll; li < idx.size(); ++li) {
        int i = idx[li];
        if (ly + rowH > g_app.legend.bottom) break;
        bool on = g_app.vis[i];
        RECT sw{g_app.legend.left, ly + S(4), g_app.legend.left + S(12), ly + S(16)};
        HBRUSH b = CreateSolidBrush(on ? seriesColor(i) : GRID); FillRect(dc, &sw, b); DeleteObject(b);
        wchar_t pk[48]; swprintf(pk, 48, L"  %.1f%ls", rec.peak(rec.series[i]), kGroups[gid].unit);
        std::wstring label = rec.series[i].name + pk;
        COLORREF c = !on ? MUT : (gid == G_TEMP && rec.peak(rec.series[i]) > kLimitC) ? WARN : FG;
        SelectObject(dc, g_app.fSmall); SetTextColor(dc, c);
        RECT tr{g_app.legend.left + S(20), ly, g_app.legend.right, ly + rowH};
        DrawTextW(dc, label.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        // store rows implicitly via index order
        ly += rowH;
    }
    text(dc, g_app.fSmall, MUT, S(14), rc.bottom - S(24),
         L"Click a legend entry to hide/show it  |  Mouse wheel over the legend scrolls it  |  Left/Right arrows or click a tab to switch  |  Esc closes");

    // tooltip
    if (hoverSeries >= 0) {
        int x = X(rec.t[hoverK]);
        HPEN cp = CreatePen(PS_DOT, 1, MUT); HGDIOBJ old = SelectObject(dc, cp);
        MoveToEx(dc, x, P.top, nullptr); LineTo(dc, x, P.bottom);
        SelectObject(dc, old); DeleteObject(cp);
        wchar_t b[256];
        swprintf(b, 256, L"%ls\n%.1f%ls at %.1f s", rec.series[hoverSeries].name.c_str(), rec.series[hoverSeries].v[hoverK],
                 kGroups[gid].unit, rec.t[hoverK]);
        SelectObject(dc, g_app.fSmall);
        RECT tr{0, 0, S(400), S(100)};
        DrawTextW(dc, b, -1, &tr, DT_CALCRECT | DT_NOPREFIX);
        int w = tr.right + S(16), h = tr.bottom + S(12);
        int bx = std::min<int>(g_app.mouse.x + S(14), rc.right - w - S(4)), by = std::max<int>(g_app.mouse.y - h - S(8), S(4));
        RECT box{bx, by, bx + w, by + h};
        HBRUSH tb = CreateSolidBrush(RGB(14, 15, 18)); FillRect(dc, &box, tb); DeleteObject(tb);
        HBRUSH fb = CreateSolidBrush(seriesColor(hoverSeries)); FrameRect(dc, &box, fb); DeleteObject(fb);
        SetTextColor(dc, FG);
        RECT tr2{bx + S(8), by + S(6), bx + w, by + h};
        DrawTextW(dc, b, -1, &tr2, DT_LEFT | DT_NOPREFIX);
    }

    BitBlt(wdc, 0, 0, rc.right, rc.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldBmp); DeleteObject(bmp); DeleteDC(dc);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_PAINT: paint(h); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: InvalidateRect(h, nullptr, FALSE); return 0;
    case WM_MOUSEMOVE:
        g_app.mouse = {(short)LOWORD(l), (short)HIWORD(l)};
        {   // ask for one WM_MOUSELEAVE once the cursor actually leaves (must be armed from a mouse move,
            // otherwise it fires immediately and floods the queue, starving WM_PAINT)
            TRACKMOUSEEVENT tme{sizeof tme, TME_LEAVE, h, 0};
            TrackMouseEvent(&tme);
        }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_MOUSELEAVE: g_app.mouse = {-1, -1}; InvalidateRect(h, nullptr, FALSE); return 0;
    case WM_LBUTTONDOWN: {
        POINT p{(short)LOWORD(l), (short)HIWORD(l)};
        for (size_t i = 0; i < g_app.tabRects.size(); ++i)
            if (PtInRect(&g_app.tabRects[i], p)) { g_app.cur = (int)i; InvalidateRect(h, nullptr, FALSE); return 0; }
        RECT lg = g_app.legend;
        if (PtInRect(&lg, p)) {
            size_t row = (size_t)((p.y - lg.top) / S(19)) + (size_t)g_app.legendScroll;
            if (row < g_app.legendSeries.size()) {
                int s = g_app.legendSeries[row];
                g_app.vis[s] = !g_app.vis[s];
                InvalidateRect(h, nullptr, FALSE);
            }
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {   // scroll the legend when the cursor is over it
        POINT p{(short)LOWORD(l), (short)HIWORD(l)};
        ScreenToClient(h, &p);
        RECT lg = g_app.legend;
        if (PtInRect(&lg, p)) {
            g_app.legendScroll -= (GET_WHEEL_DELTA_WPARAM(w) / WHEEL_DELTA) * 3;
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_KEYDOWN:
        if (w == VK_ESCAPE) DestroyWindow(h);
        else if (w == VK_RIGHT) { g_app.cur = (g_app.cur + 1) % (int)g_app.tabs.size(); InvalidateRect(h, nullptr, FALSE); }
        else if (w == VK_LEFT) { g_app.cur = (g_app.cur + (int)g_app.tabs.size() - 1) % (int)g_app.tabs.size(); InvalidateRect(h, nullptr, FALSE); }
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static void showWindow(Recorder& rec, const std::wstring& header) {
    SetProcessDPIAware();
    HDC sdc = GetDC(nullptr);
    g_app.scale = GetDeviceCaps(sdc, LOGPIXELSY) / 96.0;
    ReleaseDC(nullptr, sdc);

    g_app.rec = &rec;
    g_app.header = header;
    g_app.vis.assign(rec.series.size(), 1);
    for (int g = 0; g < G_COUNT; ++g)
        for (auto& s : rec.series) if ((int)s.group == g) { g_app.tabs.push_back(g); break; }
    if (g_app.tabs.empty()) { std::fprintf(stderr, "Nothing to graph.\n"); return; }

    auto mk = [](int px, int weight) {
        return CreateFontW(-S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    };
    g_app.fSmall = mk(13, FW_NORMAL); g_app.fMed = mk(15, FW_SEMIBOLD); g_app.fBold = mk(18, FW_BOLD);

    WNDCLASSEXW wc{}; wc.cbSize = sizeof wc;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.lpszClassName = L"ThermalGraphWnd";
    if (!RegisterClassExW(&wc)) std::fprintf(stderr, "RegisterClass failed, error %lu\n", GetLastError());
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"CPU Thermal Test - results", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                CW_USEDEFAULT, CW_USEDEFAULT, S(1360), S(800), nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        std::fprintf(stderr, "CreateWindow failed, error %lu\n", GetLastError());
        MessageBoxA(nullptr, "Could not create the graph window.", "CPU Thermal Test", MB_ICONERROR);
        return;
    }
    // Force to the front: a console-launched process is often denied foreground activation.
    ShowWindow(hwnd, SW_SHOWNORMAL);
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
    FlashWindow(hwnd, TRUE);
    SetForegroundWindow(hwnd);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

// ------------------------------------------------------------------ main
static bool g_pauseOnExit = false;   // set in the elevated console, which closes as soon as we exit
static int finish(int rc) {
    if (g_pauseOnExit) { std::printf("\nPress Enter to exit..."); std::getchar(); }
    return rc;
}

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);

    bool demo = false, noElevate = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--demo") demo = true;
        else if (a == "--no-elevate") noElevate = true;
        else if (a == "--elevated") g_pauseOnExit = true;
    }

    if (demo) {  // synthetic data, just to test the window
        Recorder demo;
        for (int k = 0; k < 240; ++k) {
            std::vector<Reading> r;
            r.push_back({G_TEMP, L"Demo CPU", 40 + k * 0.2 + std::sin(k / 9.0) * 3});
            r.push_back({G_TEMP, L"Demo GPU", 45 + std::sin(k / 20.0) * 8});
            r.push_back({G_CLOCK, L"Demo core 0", 4200 + std::sin(k / 5.0) * 300});
            r.push_back({G_UTIL, L"Demo core 0", 100});
            demo.add(k * 0.5, r);
        }
        showWindow(demo, L"demo data");
        return 0;
    }

    unsigned logical = std::thread::hardware_concurrency();
    if (logical == 0) logical = 1;
    unsigned workers = logical > 1 ? logical - 1 : 1;

    // OpenHardwareMonitorLib needs a kernel driver, which needs administrator rights.
    bool haveBridge = OhmSource::available();
    if (haveBridge && !isElevated() && !noElevate) {
        std::printf("Requesting administrator rights (OpenHardwareMonitorLib needs them to read CPU sensors)...\n");
        if (relaunchElevated()) return 0;   // the elevated copy takes over in its own window
        std::printf("Elevation declined - continuing without driver access (CPU temperatures will be missing).\n");
    }

    std::printf("Detecting sensors...\n");
    OhmSource ohm;
    bool useOhm = false;
    if (haveBridge) {
        std::string err;
        useOhm = ohm.open(err);
        if (!useOhm) std::printf("  OpenHardwareMonitorLib unavailable: %s\n", err.c_str());
    } else {
        std::printf("  ohm_bridge.exe not found (rebuild with the .NET SDK installed) - using native Windows sensors only.\n");
    }

    PdhSource pdh;
    pdh.add(L"\\Thermal Zone Information(*)\\% Passive Limit", G_LIMIT, L"ACPI zone passive limit ", 1, 0, false);
    pdh.add(L"\\Processor Information(*)\\% Performance Limit", G_LIMIT, L"CPU perf limit ", 1, 0, true);
    if (!useOhm) {   // OpenHardwareMonitorLib already supplies these
        pdh.add(L"\\Thermal Zone Information(*)\\High Precision Temperature", G_TEMP, L"ACPI zone ", 0.1, -273.15, false);
        pdh.add(L"\\Processor Information(*)\\Actual Frequency", G_CLOCK, L"CPU ", 1, 0, true);
        pdh.add(L"\\Processor Information(*)\\% Processor Utility", G_UTIL, L"CPU ", 1, 0, true);
    }
    pdh.prime();

    std::vector<Reading> rs;
    if (useOhm) ohm.read(rs);
    // Native drive/GPU readers only where OpenHardwareMonitorLib found nothing, to avoid duplicates.
    StorageSource storage; GpuSource gpu;
    bool nativeStorage = !useOhm || !ohm.hasTemp("Storage");
    bool nativeGpu = !useOhm || !ohm.hasAnyTemp({"GpuAmd", "GpuNvidia", "GpuIntel"});
    if (nativeStorage) storage.open();
    if (nativeGpu) gpu.open();
    if (useOhm && !ohm.hasTemp("Cpu"))
        std::printf("  WARNING: no CPU temperature from OpenHardwareMonitorLib (not running as administrator, or CPU unsupported by this version).\n");

    std::string source = useOhm ? "OpenHardwareMonitorLib" : "native Windows APIs";
    if (useOhm && (nativeStorage || nativeGpu)) source += " + native fallbacks";
    rs.clear();
    if (useOhm) ohm.read(rs);
    pdh.read(rs); storage.read(rs); gpu.read(rs);
    size_t nTemps = std::count_if(rs.begin(), rs.end(), [](const Reading& r) { return r.group == G_TEMP; });
    if (nTemps == 0) { std::fprintf(stderr, "No temperature sensors available.\n"); return finish(1); }
    std::printf("Source: %s\n%zu temperature sensors, %zu sensors total.\n", source.c_str(), nTemps, rs.size());
    std::printf("%u logical cores: %u workers + 1 monitor. Limit %.0f C / %.0f s.\n\n", logical, workers, kLimitC, kMaxSeconds);

    bool pin = logical <= 64 && logical > 1;
    if (pin) SetThreadAffinityMask(GetCurrentThread(), 1);
    std::vector<std::thread> pool;
    for (unsigned i = 0; i < workers; ++i) pool.emplace_back(burn, i, pin ? int(i + 1) : -1);

    Recorder rec;
    auto start = Clock::now();
    std::string reason, hotName;
    double hotVal = 0;

    for (;;) {
        double now = std::chrono::duration<double>(Clock::now() - start).count();
        rs.clear();
        if (useOhm) ohm.read(rs);
        pdh.read(rs); storage.read(rs); gpu.read(rs);
        if (!rs.empty()) {
            rec.add(now, rs);
            const Reading* hot = nullptr;
            for (auto& r : rs) if (r.group == G_TEMP && (!hot || r.value > hot->value)) hot = &r;
            if (hot) {
                std::printf("\r[%6.1fs] hottest: %5.1f C  %-60.60s", now, hot->value, narrow(hot->name).c_str());
                std::fflush(stdout);
                if (hot->value > kLimitC) {
                    reason = "stopped: a sensor exceeded 90 C";
                    hotName = narrow(hot->name); hotVal = hot->value;
                    break;
                }
            }
        }
        if (now >= kMaxSeconds) { reason = "stopped: reached 120 s"; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(kSampleMs));
    }

    g_stop = true;
    for (auto& t : pool) t.join();
    ohm.shutdown();   // release the sensor driver before the results window opens
    std::printf("\n\n%s\n", reason.c_str());
    if (!hotName.empty()) std::printf("  trigger: %s = %.1f C\n", hotName.c_str(), hotVal);
    if (rec.t.empty()) { std::fprintf(stderr, "No samples collected.\n"); return finish(1); }

    std::printf("\nPeak temperatures:\n");
    std::vector<const Series*> temps;
    for (auto& s : rec.series) if (s.group == G_TEMP) temps.push_back(&s);
    std::sort(temps.begin(), temps.end(), [&](auto* a, auto* b) { return rec.peak(*a) > rec.peak(*b); });
    for (auto* s : temps) std::printf("  %6.1f C  %s\n", rec.peak(*s), narrow(s->name).c_str());

    {
        std::ofstream f("thermal_report.csv", std::ios::binary);
        f << "time_s";
        for (auto& s : rec.series) f << ",\"" << narrow(kGroups[s.group].title) << ": " << narrow(s.name) << "\"";
        f << "\n";
        char b[32];
        for (size_t i = 0; i < rec.t.size(); ++i) {
            std::snprintf(b, sizeof b, "%.2f", rec.t[i]); f << b;
            for (auto& s : rec.series) {
                f << ",";
                if (std::isfinite(s.v[i])) { std::snprintf(b, sizeof b, "%.2f", s.v[i]); f << b; }
            }
            f << "\n";
        }
    }
    std::printf("\nCSV saved to thermal_report.csv. Opening graph window (close it to exit)...\n");

    std::wstring header = widen(reason.c_str()) + L"   |   " + std::to_wstring(workers) + L" worker threads   |   " +
                          std::to_wstring(rec.t.size()) + L" samples over " + std::to_wstring((int)rec.t.back()) + L" s   |   " +
                          widen(source.c_str());
    showWindow(rec, header);
    return finish(0);
}
