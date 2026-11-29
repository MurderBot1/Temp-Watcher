// Linux sensor backend: reads the kernel's own sysfs/procfs interfaces (no root, no extra libraries).
//   temperatures / fans / voltages / power : /sys/class/hwmon  (fallback: /sys/class/thermal)
//   per-CPU clock                          : /sys/devices/system/cpu/cpuN/cpufreq
//   per-CPU load                           : /proc/stat
#include <cstdio>

#include "hwmon.hpp"
#include "platform.hpp"

class LinuxBackend : public SensorBackend {
public:
    LinuxBackend() {
        std::printf("Detecting sensors...\n");
        std::vector<Reading> rs;
        read(rs);
        size_t temps = 0;
        for (auto& r : rs) temps += r.group == G_TEMP;
        std::printf("  hwmon/thermal: %zu temperature sensors, %zu readings total\n", temps, rs.size());
        if (temps == 0)
            std::printf("  (no temperature sensors exposed - common in containers/VMs; try on bare metal)\n");
    }
    std::string describe() const override { return "Linux sysfs (hwmon, cpufreq, /proc/stat)"; }
    void read(std::vector<Reading>& out) override {
        size_t before = out.size();
        hw::readHwmonTree("/sys/class/hwmon", out);
        bool anyTemp = false;
        for (size_t i = before; i < out.size(); ++i) anyTemp |= out[i].group == G_TEMP;
        if (!anyTemp) hw::readThermalZones("/sys/class/thermal", out);
        hw::readCpuFreqTree("/sys/devices/system/cpu", out);
        std::string stat;
        if (hw::readFile("/proc/stat", stat)) load_.update(stat, out);
    }
private:
    hw::ProcStatLoad load_;
};

std::unique_ptr<SensorBackend> makeSensorBackend(const Options&) { return std::make_unique<LinuxBackend>(); }
