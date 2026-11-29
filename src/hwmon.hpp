// Parsers for Linux sensor files (/sys/class/hwmon, cpufreq, /proc/stat, thermal zones).
// Plain file I/O on a caller-supplied root, so the tests can run them against a fake tree on any OS.
#pragma once

#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "core.hpp"

namespace hw {
namespace fs = std::filesystem;

inline bool readFile(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) out.pop_back();
    return true;
}

inline bool readNumber(const fs::path& p, double& v) {
    std::string s;
    if (!readFile(p, s) || s.empty()) return false;
    char* end = nullptr;
    v = std::strtod(s.c_str(), &end);
    return end != s.c_str();
}

// hwmon: root/hwmonN/{name, tempK_input, tempK_label, fanK_input, inK_input, powerK_average|powerK_input}
// Units follow the kernel ABI: millidegrees C, RPM, millivolts, microwatts.
inline void readHwmonTree(const fs::path& root, std::vector<Reading>& out) {
    std::error_code ec;
    std::vector<fs::path> dirs;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) dirs.push_back(it->path());
    std::sort(dirs.begin(), dirs.end());
    for (auto& d : dirs) {
        if (!fs::is_directory(d, ec)) continue;
        std::string chip;
        if (!readFile(d / "name", chip) || chip.empty()) chip = d.filename().string();

        std::vector<fs::path> files;
        for (fs::directory_iterator it(d, ec), end; !ec && it != end; it.increment(ec)) files.push_back(it->path());
        std::sort(files.begin(), files.end());

        for (auto& f : files) {
            std::string n = f.filename().string();
            struct Kind { const char* prefix; const char* suffix; Group g; double scale; };
            static const Kind kinds[] = {
                {"temp", "_input", G_TEMP, 1e-3}, {"fan", "_input", G_FAN, 1.0}, {"in", "_input", G_VOLT, 1e-3},
                {"power", "_average", G_POWER, 1e-6}, {"power", "_input", G_POWER, 1e-6}};
            for (auto& k : kinds) {
                std::string pre = k.prefix, suf = k.suffix;
                if (n.size() <= pre.size() + suf.size() || n.compare(0, pre.size(), pre) != 0 ||
                    n.compare(n.size() - suf.size(), suf.size(), suf) != 0)
                    continue;
                std::string idx = n.substr(pre.size(), n.size() - pre.size() - suf.size());
                if (idx.empty() || idx.find_first_not_of("0123456789") != std::string::npos) continue;
                double raw;
                if (!readNumber(f, raw)) break;   // sensors that error on read are skipped
                double v = raw * k.scale;
                if (k.g == G_TEMP && !(v > 0 && v <= 200)) break;
                std::string label;
                if (!readFile(d / (pre + idx + "_label"), label) || label.empty()) label = pre + idx;
                out.push_back({k.g, fromUtf8(chip + " - " + label), v});
                break;
            }
        }
    }
}

// /sys/class/thermal/thermal_zoneN/{type,temp} (millidegrees C). Used only when hwmon has no temperatures.
inline void readThermalZones(const fs::path& root, std::vector<Reading>& out) {
    std::error_code ec;
    std::vector<fs::path> dirs;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().filename().string().rfind("thermal_zone", 0) == 0) dirs.push_back(it->path());
    std::sort(dirs.begin(), dirs.end());
    for (auto& d : dirs) {
        double raw;
        if (!readNumber(d / "temp", raw)) continue;
        double v = raw / 1000.0;
        if (!(v > 0 && v <= 200)) continue;
        std::string type;
        if (!readFile(d / "type", type) || type.empty()) type = d.filename().string();
        out.push_back({G_TEMP, fromUtf8("thermal zone - " + type), v});
    }
}

// root/cpuN/cpufreq/scaling_cur_freq (kHz) -> MHz
inline void readCpuFreqTree(const fs::path& root, std::vector<Reading>& out) {
    std::error_code ec;
    std::vector<std::pair<int, fs::path>> cpus;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        std::string n = it->path().filename().string();
        if (n.size() > 3 && n.compare(0, 3, "cpu") == 0 && n.find_first_not_of("0123456789", 3) == std::string::npos)
            cpus.push_back({std::atoi(n.c_str() + 3), it->path()});
    }
    std::sort(cpus.begin(), cpus.end());
    for (auto& [id, p] : cpus) {
        double khz;
        if (readNumber(p / "cpufreq" / "scaling_cur_freq", khz) && khz > 0)
            out.push_back({G_CLOCK, L"CPU " + std::to_wstring(id) + L" clock", khz / 1000.0});
    }
}

// Per-CPU busy % from successive /proc/stat snapshots.
class ProcStatLoad {
public:
    // Feed the text of /proc/stat; returns load readings relative to the previous call (none on the first call).
    void update(const std::string& text, std::vector<Reading>& out) {
        std::istringstream in(text);
        std::string line;
        while (std::getline(in, line)) {
            if (line.rfind("cpu", 0) != 0) continue;
            std::istringstream ls(line);
            std::string name;
            ls >> name;
            unsigned long long v[8] = {0}, total = 0;
            for (int i = 0; i < 8 && (ls >> v[i]); ++i) total += v[i];
            unsigned long long idle = v[3] + v[4];   // idle + iowait
            auto it = prev_.find(name);
            if (it != prev_.end() && total > it->second.first) {
                double dt = (double)(total - it->second.first), di = (double)(idle - it->second.second);
                double pct = 100.0 * (dt - di) / dt;
                out.push_back({G_UTIL, name == "cpu" ? L"CPU total load" : fromUtf8("CPU " + name.substr(3) + " load"), pct});
            }
            prev_[name] = {total, idle};
        }
    }
private:
    std::map<std::string, std::pair<unsigned long long, unsigned long long>> prev_;
};

}  // namespace hw
