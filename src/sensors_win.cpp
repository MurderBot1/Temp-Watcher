// Windows sensor backend: OpenHardwareMonitorLib (via ohm_bridge.exe) plus native Windows APIs
// (PDH counters, storage temperature IOCTL, D3DKMT GPU data) as extras / fallbacks.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <winioctl.h>
#include <shellapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "core.hpp"
#include "platform.hpp"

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
            Reading r;
            std::string tempType;
            if (!parseOhmLine(line, r, tempType)) continue;   // shared, unit-tested parser (core.hpp)
            if (!tempType.empty()) tempTypes_.insert(tempType);
            out.push_back(std::move(r));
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


// ------------------------------------------------------------------ backend glue
class WinBackend : public SensorBackend {
public:
    explicit WinBackend(const Options&) {
        std::printf("Detecting sensors...\n");
        bool haveBridge = OhmSource::available();
        if (haveBridge) {
            std::string err;
            useOhm_ = ohm_.open(err);
            if (!useOhm_) std::printf("  OpenHardwareMonitorLib unavailable: %s\n", err.c_str());
        } else {
            std::printf("  ohm_bridge.exe not found (rebuild with the .NET SDK installed) - using native Windows sensors only.\n");
        }

        pdh_.add(L"\\Thermal Zone Information(*)\\% Passive Limit", G_LIMIT, L"ACPI zone passive limit ", 1, 0, false);
        pdh_.add(L"\\Processor Information(*)\\% Performance Limit", G_LIMIT, L"CPU perf limit ", 1, 0, true);
        if (!useOhm_) {   // OpenHardwareMonitorLib already supplies these
            pdh_.add(L"\\Thermal Zone Information(*)\\High Precision Temperature", G_TEMP, L"ACPI zone ", 0.1, -273.15, false);
            pdh_.add(L"\\Processor Information(*)\\Actual Frequency", G_CLOCK, L"CPU ", 1, 0, true);
            pdh_.add(L"\\Processor Information(*)\\% Processor Utility", G_UTIL, L"CPU ", 1, 0, true);
        }
        pdh_.prime();

        std::vector<Reading> rs;
        if (useOhm_) ohm_.read(rs);
        // Native drive/GPU readers only where OpenHardwareMonitorLib found nothing, to avoid duplicates.
        nativeStorage_ = !useOhm_ || !ohm_.hasTemp("Storage");
        nativeGpu_ = !useOhm_ || !ohm_.hasAnyTemp({"GpuAmd", "GpuNvidia", "GpuIntel"});
        if (nativeStorage_) storage_.open();
        if (nativeGpu_) gpu_.open();
        if (useOhm_ && !ohm_.hasTemp("Cpu"))
            std::printf("  WARNING: no CPU temperature from OpenHardwareMonitorLib (not running as administrator, or CPU unsupported by this version).\n");
    }

    std::string describe() const override {
        std::string s = useOhm_ ? "OpenHardwareMonitorLib" : "native Windows APIs";
        if (useOhm_ && (nativeStorage_ || nativeGpu_)) s += " + native fallbacks";
        return s;
    }
    void read(std::vector<Reading>& out) override {
        if (useOhm_) ohm_.read(out);
        pdh_.read(out); storage_.read(out); gpu_.read(out);
    }
    void shutdown() override { ohm_.shutdown(); }

private:
    OhmSource ohm_;
    PdhSource pdh_;
    StorageSource storage_;
    GpuSource gpu_;
    bool useOhm_ = false, nativeStorage_ = false, nativeGpu_ = false;
};

std::unique_ptr<SensorBackend> makeSensorBackend(const Options& opt) {
    return std::make_unique<WinBackend>(opt);
}

// OpenHardwareMonitorLib needs a kernel driver, which needs administrator rights.
bool relaunchWithPrivilegesIfNeeded(const Options& opt) {
    if (opt.noElevate || !OhmSource::available() || isElevated()) return false;
    std::printf("Requesting administrator rights (OpenHardwareMonitorLib needs them to read CPU sensors)...\n");
    if (relaunchElevated()) return true;   // the elevated copy takes over in its own window
    std::printf("Elevation declined - continuing without driver access (CPU temperatures will be missing).\n");
    return false;
}

void initConsole() { SetConsoleOutputCP(CP_UTF8); }

void pinCurrentThread(int core) {
    if (core >= 0 && core < 64) SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << core);
}

int finishProcess(const Options& opt, int rc) {
    if (opt.elevated) { std::printf("\nPress Enter to exit..."); std::getchar(); }
    return rc;
}
