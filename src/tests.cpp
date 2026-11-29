// Built-in test suite: `temp_watcher --tests`. Headless, needs no sensors and no administrator rights,
// so the same binary that CI built is the one that gets tested (and later released).
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "core.hpp"
#include "hwmon.hpp"
#include "platform.hpp"

namespace {

int g_checks = 0, g_failures = 0;

#define CHECK(cond)                                                                   \
    do {                                                                              \
        ++g_checks;                                                                   \
        if (!(cond)) {                                                                \
            ++g_failures;                                                             \
            std::printf("    FAILED  %s:%d  %s\n", __FILE__, __LINE__, #cond);        \
        }                                                                             \
    } while (0)

#define CHECK_NEAR(a, b, eps) CHECK(std::fabs((double)(a) - (double)(b)) <= (eps))

namespace fs = std::filesystem;

// Writes a file (creating parent directories) for the sysfs fixtures.
void put(const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << content;
}

struct TempDir {
    fs::path path;
    TempDir() {
        path = fs::temp_directory_path() /
               ("temp_watcher_test_" + std::to_string(Clock::now().time_since_epoch().count()));
        fs::create_directories(path);
    }
    ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
};

bool contains(const std::string& hay, const std::string& needle) { return hay.find(needle) != std::string::npos; }

std::vector<Reading> poll(std::initializer_list<Reading> l) { return std::vector<Reading>(l); }

// ---------------------------------------------------------------- text
void utf8_roundtrip() {
    for (const char* s : {"plain ascii", "\xC2\xB0""C degrees", "\xC3\x9C""n\xC3\xAF""code", "\xF0\x9F\x98\x80 emoji", ""}) {
        CHECK(toUtf8(fromUtf8(s)) == s);
    }
    CHECK(toUtf8(L"°") == "\xC2\xB0");
    CHECK(fromUtf8("\xC2\xB0") == L"°");
}

void utf8_invalid_input_is_replaced_not_crashed() {
    std::wstring w = fromUtf8("a\xFF""b\xC2");   // stray byte + truncated sequence -> 2 replacement chars
    CHECK(w.size() == 4);
    CHECK(w[0] == L'a' && w[1] == 0xFFFD && w[2] == L'b' && w[3] == 0xFFFD);
}

void json_string_escaping() {
    CHECK(jsonString("a\"b\\c") == "\"a\\\"b\\\\c\"");
    CHECK(jsonString("line\nbreak") == "\"line break\"");
}

void nice_step_values() {
    CHECK_NEAR(niceStep(100, 7), 10, 1e-9);
    CHECK_NEAR(niceStep(60, 10), 5, 1e-9);
    CHECK_NEAR(niceStep(1.2, 7), 0.2, 1e-9);
    CHECK(niceStep(0, 5) > 0 && std::isfinite(niceStep(0, 5)));   // degenerate range must not blow up
}

// ---------------------------------------------------------------- recorder
void recorder_basic() {
    Recorder r;
    for (int i = 0; i < 3; ++i) {
        auto p = poll({{G_TEMP, L"CPU", 40.0 + i}, {G_CLOCK, L"CPU", 3000.0 + i}});
        r.add(i * 0.5, p);
    }
    CHECK(r.t.size() == 3);
    CHECK(r.series.size() == 2);
    CHECK(r.series[0].v.size() == 3 && r.series[1].v.size() == 3);
    CHECK_NEAR(r.series[0].v[2], 42, 1e-9);
    CHECK_NEAR(Recorder::peak(r.series[0]), 42, 1e-9);
}

void recorder_same_name_different_group_is_two_series() {
    Recorder r;
    auto p = poll({{G_TEMP, L"CPU", 50}, {G_UTIL, L"CPU", 10}});
    r.add(0, p);
    CHECK(r.series.size() == 2);
    CHECK(r.series[0].group == G_TEMP && r.series[1].group == G_UTIL);
}

void recorder_late_sensor_is_backfilled_with_nan() {
    Recorder r;
    auto a = poll({{G_TEMP, L"A", 1}});
    r.add(0, a);
    r.add(1, a);
    auto b = poll({{G_TEMP, L"A", 2}, {G_TEMP, L"B", 9}});
    r.add(2, b);
    CHECK(r.series.size() == 2);
    CHECK(std::isnan(r.series[1].v[0]) && std::isnan(r.series[1].v[1]));
    CHECK_NEAR(r.series[1].v[2], 9, 1e-9);
}

void recorder_missing_sensor_gets_nan() {
    Recorder r;
    auto a = poll({{G_TEMP, L"A", 1}, {G_TEMP, L"B", 2}});
    r.add(0, a);
    auto b = poll({{G_TEMP, L"A", 3}});
    r.add(1, b);
    CHECK_NEAR(r.series[0].v[1], 3, 1e-9);
    CHECK(std::isnan(r.series[1].v[1]));
    CHECK_NEAR(Recorder::peak(r.series[1]), 2, 1e-9);   // NaN must not poison the peak
}

void recorder_duplicate_names_are_disambiguated_consistently() {
    Recorder r;
    for (int i = 0; i < 2; ++i) {
        auto p = poll({{G_TEMP, L"Core", 10.0 + i}, {G_TEMP, L"Core", 20.0 + i}});
        r.add(i, p);
    }
    CHECK(r.series.size() == 2);
    CHECK(r.series[0].name == L"Core" && r.series[1].name == L"Core #2");
    CHECK_NEAR(r.series[1].v[1], 21, 1e-9);   // second poll lands in the same two series
}

void recorder_peak_of_empty_series() {
    Series s{G_TEMP, L"x", {kNaN, kNaN}};
    CHECK(Recorder::peak(s) < -1e200);
}

// ---------------------------------------------------------------- stop logic
void stop_threshold_is_strictly_greater_than_limit() {
    CHECK(!evaluateStop(1, poll({{G_TEMP, L"CPU", 89.9}})).stop);
    CHECK(!evaluateStop(1, poll({{G_TEMP, L"CPU", 90.0}})).stop);
    auto d = evaluateStop(1, poll({{G_TEMP, L"CPU", 90.1}}));
    CHECK(d.stop && d.hotName == "CPU" && contains(d.reason, "exceeded 90"));
    CHECK_NEAR(d.hotValue, 90.1, 1e-9);
}

void stop_reports_the_hottest_sensor() {
    auto d = evaluateStop(1, poll({{G_TEMP, L"A", 91}, {G_TEMP, L"B", 99}, {G_TEMP, L"C", 95}}));
    CHECK(d.stop && d.hotName == "B");
}

void stop_ignores_non_temperature_readings() {
    CHECK(!evaluateStop(1, poll({{G_CLOCK, L"CPU", 5000}, {G_UTIL, L"CPU", 100}, {G_POWER, L"pkg", 200}})).stop);
}

void stop_time_limit() {
    CHECK(!evaluateStop(119.9, {}).stop);
    auto d = evaluateStop(120.0, {});
    CHECK(d.stop && contains(d.reason, "120 s"));
}

void stop_temperature_wins_over_time() {
    auto d = evaluateStop(500, poll({{G_TEMP, L"CPU", 95}}));
    CHECK(d.stop && contains(d.reason, "exceeded"));
}

void stop_custom_limits() {
    CHECK(evaluateStop(0, poll({{G_TEMP, L"x", 71}}), 70.0, 10.0).stop);
    CHECK(evaluateStop(10, {}, 70.0, 10.0).stop);
}

void worker_count_leaves_one_core_free() {
    CHECK(workerCount(1) == 1);   // single core: still run one worker
    CHECK(workerCount(2) == 1);
    CHECK(workerCount(8) == 7);
    CHECK(workerCount(24) == 23);
}

// ---------------------------------------------------------------- OpenHardwareMonitorLib bridge protocol
void ohm_line_valid_sensors() {
    Reading r;
    std::string hw;
    CHECK(parseOhmLine("S\tCpu\tAMD Ryzen\tTemperature\tCore (Tctl/Tdie)\t61.5", r, hw));
    CHECK(r.group == G_TEMP && r.name == L"AMD Ryzen - Core (Tctl/Tdie)" && hw == "Cpu");
    CHECK_NEAR(r.value, 61.5, 1e-9);

    hw.clear();
    CHECK(parseOhmLine("S\tCpu\tX\tClock\tCore #1\t4200", r, hw) && r.group == G_CLOCK && hw.empty());
    CHECK(parseOhmLine("S\tCpu\tX\tLoad\tCore #1\t12.5", r, hw) && r.group == G_UTIL);
    CHECK(parseOhmLine("S\tCpu\tX\tPower\tPackage\t88", r, hw) && r.group == G_POWER);
    CHECK(parseOhmLine("S\tCpu\tX\tVoltage\tVcore\t1.25", r, hw) && r.group == G_VOLT);
    CHECK(parseOhmLine("S\tGpuAmd\tX\tFan\tGPU Fan\t1200", r, hw) && r.group == G_FAN);
}

void ohm_line_rejects_bad_input() {
    Reading r;
    std::string hw;
    CHECK(!parseOhmLine("READY", r, hw));
    CHECK(!parseOhmLine("END", r, hw));
    CHECK(!parseOhmLine("ERR\tboom", r, hw));
    CHECK(!parseOhmLine("", r, hw));
    CHECK(!parseOhmLine("S\tCpu\tX\tTemperature\tCore\t", r, hw));          // too few fields / empty value
    CHECK(!parseOhmLine("S\tCpu\tX\tTemperature\tCore\tabc", r, hw));        // not a number
    CHECK(!parseOhmLine("S\tCpu\tX\tTemperature\tCore\t50\textra", r, hw));  // too many fields
    CHECK(!parseOhmLine("S\tCpu\tX\tThroughput\tNet\t5", r, hw));            // type we don't graph
}

void ohm_line_filters_unusable_temperatures() {
    Reading r;
    std::string hw;
    CHECK(!parseOhmLine("S\tCpu\tX\tTemperature\tCore (Tctl/Tdie)\t0", r, hw));      // driver not loaded
    CHECK(!parseOhmLine("S\tCpu\tX\tTemperature\tCore\t250", r, hw));                // implausible
    CHECK(!parseOhmLine("S\tCpu\tX\tTemperature\tCore #1 Distance to TjMax\t40", r, hw));
    CHECK(!parseOhmLine("S\tCpu\tX\tTemperature\tTjMax\t100", r, hw));
    CHECK(hw.empty());   // a rejected temperature must not claim the hardware has a working sensor
}

void ohm_line_unicode_names() {
    Reading r;
    std::string hw;
    CHECK(parseOhmLine("S\tCpu\tCPU \xC2\xAE\tTemperature\tCore \xC2\xB0\t50", r, hw));
    CHECK(r.name == L"CPU ® - Core °");
}

// ---------------------------------------------------------------- report output
void csv_output() {
    Recorder r;
    auto a = poll({{G_TEMP, L"A", 40.0}, {G_CLOCK, L"A", 3000}});
    r.add(0.0, a);
    auto b = poll({{G_TEMP, L"A", 41.5}});
    r.add(0.5, b);
    std::string expect =
        "time_s,\"Temperature: A\",\"Clocks: A\"\n"
        "0.00,40.00,3000.00\n"
        "0.50,41.50,\n";
    CHECK(toCsv(r) == expect);
}

void html_report_structure() {
    Recorder r = makeDemoRecorder();
    std::string h = renderHtml(r, L"hdr °C");
    CHECK(h.rfind("<!doctype html>", 0) == 0);
    CHECK(contains(h, "</html>"));
    CHECK(contains(h, "\"limit\":90"));
    CHECK(contains(h, "Demo CPU"));
    CHECK(contains(h, "\"title\":\"Temperature\""));
    CHECK(contains(h, "hdr \xC2\xB0""C"));   // header text survives as UTF-8
    CHECK(!contains(h, ",nan") && !contains(h, ",inf") && !contains(h, "[nan"));   // NaN/inf must be JSON null
}

void html_report_missing_values_become_null() {
    Recorder r;
    auto a = poll({{G_TEMP, L"A", 1}});
    r.add(0, a);
    auto b = poll({{G_TEMP, L"B", 2}});
    r.add(1, b);
    CHECK(contains(renderHtml(r, L""), "null"));
}

void demo_recorder_shape() {
    Recorder r = makeDemoRecorder();
    CHECK(r.t.size() == 240 && r.series.size() == 4);
    CHECK(r.series[0].group == G_TEMP && r.series[2].group == G_CLOCK && r.series[3].group == G_UTIL);
}

// ---------------------------------------------------------------- Linux sensor file parsers (run on every OS)
void hwmon_tree_parsing() {
    TempDir d;
    put(d.path / "hwmon0" / "name", "k10temp\n");
    put(d.path / "hwmon0" / "temp1_input", "45250\n");
    put(d.path / "hwmon0" / "temp1_label", "Tctl\n");
    put(d.path / "hwmon0" / "temp2_input", "0\n");          // invalid -> skipped
    put(d.path / "hwmon0" / "temp3_input", "garbage\n");    // unreadable -> skipped
    put(d.path / "hwmon0" / "temp1_max", "95000\n");        // not an *_input -> ignored
    put(d.path / "hwmon1" / "name", "nvme\n");
    put(d.path / "hwmon1" / "temp1_input", "38000\n");      // no label -> "temp1"
    put(d.path / "hwmon1" / "fan1_input", "1200\n");
    put(d.path / "hwmon1" / "in0_input", "1100\n");
    put(d.path / "hwmon1" / "power1_average", "65000000\n");
    put(d.path / "not_a_dir_file", "x");

    std::vector<Reading> rs;
    hw::readHwmonTree(d.path, rs);

    std::map<std::wstring, Reading> by;
    for (auto& r : rs) by[r.name] = r;
    CHECK(rs.size() == 5);
    CHECK(by.count(L"k10temp - Tctl") && by[L"k10temp - Tctl"].group == G_TEMP);
    CHECK_NEAR(by[L"k10temp - Tctl"].value, 45.25, 1e-9);
    CHECK_NEAR(by[L"nvme - temp1"].value, 38.0, 1e-9);
    CHECK(by[L"nvme - fan1"].group == G_FAN);
    CHECK_NEAR(by[L"nvme - fan1"].value, 1200, 1e-9);
    CHECK(by[L"nvme - in0"].group == G_VOLT);
    CHECK_NEAR(by[L"nvme - in0"].value, 1.1, 1e-9);
    CHECK(by[L"nvme - power1"].group == G_POWER);
    CHECK_NEAR(by[L"nvme - power1"].value, 65.0, 1e-9);
}

void hwmon_missing_root_is_fine() {
    std::vector<Reading> rs;
    hw::readHwmonTree(fs::temp_directory_path() / "temp_watcher_does_not_exist", rs);
    CHECK(rs.empty());
}

void thermal_zone_parsing() {
    TempDir d;
    put(d.path / "thermal_zone0" / "type", "x86_pkg_temp\n");
    put(d.path / "thermal_zone0" / "temp", "52000\n");
    put(d.path / "thermal_zone1" / "temp", "0\n");           // invalid
    put(d.path / "cooling_device0" / "temp", "99000\n");     // not a thermal_zone
    std::vector<Reading> rs;
    hw::readThermalZones(d.path, rs);
    CHECK(rs.size() == 1);
    CHECK(rs[0].name == L"thermal zone - x86_pkg_temp");
    CHECK_NEAR(rs[0].value, 52.0, 1e-9);
}

void cpufreq_parsing() {
    TempDir d;
    put(d.path / "cpu0" / "cpufreq" / "scaling_cur_freq", "3500000\n");
    put(d.path / "cpu10" / "cpufreq" / "scaling_cur_freq", "2000000\n");
    put(d.path / "cpu1" / "online", "1\n");                  // no cpufreq dir -> skipped
    put(d.path / "cpufreq" / "policy0" / "x", "1");          // "cpufreq" is not "cpuN"
    put(d.path / "cpuidle" / "x", "1");
    std::vector<Reading> rs;
    hw::readCpuFreqTree(d.path, rs);
    CHECK(rs.size() == 2);
    CHECK(rs[0].name == L"CPU 0 clock" && rs[1].name == L"CPU 10 clock");   // numeric order, not lexical
    CHECK_NEAR(rs[0].value, 3500, 1e-9);
}

void proc_stat_load_math() {
    hw::ProcStatLoad l;
    std::vector<Reading> rs;
    l.update("cpu  100 0 100 800 0 0 0 0\ncpu0 100 0 100 800 0 0 0 0\nintr 12345\n", rs);
    CHECK(rs.empty());   // needs two snapshots
    l.update("cpu  200 0 200 1000 0 0 0 0\ncpu0 200 0 200 1000 0 0 0 0\nintr 12399\n", rs);
    CHECK(rs.size() == 2);
    CHECK(rs[0].name == L"CPU total load");
    CHECK_NEAR(rs[0].value, 50.0, 1e-9);   // 200 busy of 400 elapsed ticks
    CHECK(rs[1].name == L"CPU 0 load");
    // no time elapsed -> no division by zero, no reading
    rs.clear();
    l.update("cpu  200 0 200 1000 0 0 0 0\ncpu0 200 0 200 1000 0 0 0 0\n", rs);
    CHECK(rs.empty());
}

// ---------------------------------------------------------------- workload
void workload_runs_and_stops() {
    Workload w;
    std::mutex m;
    std::set<int> cores;
    w.start(2, [&](int c) { std::lock_guard<std::mutex> g(m); cores.insert(c); }, 1);
    CHECK(w.threads() == 2);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(w.batches() > 0);   // the workers really did work
    auto t0 = Clock::now();
    w.stopAndJoin();
    CHECK(std::chrono::duration<double>(Clock::now() - t0).count() < 2.0);   // stops promptly
    CHECK(w.threads() == 0);
    std::lock_guard<std::mutex> g(m);
    CHECK((cores == std::set<int>{1, 2}));   // workers are assigned cores 1..n; core 0 stays for the monitor
}

void workload_stop_is_idempotent() {
    Workload w;
    w.start(1);
    w.stopAndJoin();
    w.stopAndJoin();
    CHECK(w.threads() == 0);
}

void workload_batches_stop_growing_after_stop() {
    Workload w;
    w.start(1);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    w.stopAndJoin();
    uint64_t a = w.batches();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(w.batches() == a);
}

#ifndef _WIN32
// Not on Windows: there the backend starts the OpenHardwareMonitor driver bridge, which has no business
// running inside a unit test.
void sensor_backend_smoke() {
    Options o;
    auto b = makeSensorBackend(o);
    CHECK(b != nullptr);
    std::vector<Reading> rs;
    b->read(rs);   // must not crash, whatever the machine exposes
    for (auto& r : rs) CHECK(std::isfinite(r.value));
    CHECK(!b->describe().empty());
}
#endif

struct TestCase { const char* name; void (*fn)(); };

}  // namespace

int runTests() {
    static const TestCase tests[] = {
        {"utf8_roundtrip", utf8_roundtrip},
        {"utf8_invalid_input_is_replaced_not_crashed", utf8_invalid_input_is_replaced_not_crashed},
        {"json_string_escaping", json_string_escaping},
        {"nice_step_values", nice_step_values},
        {"recorder_basic", recorder_basic},
        {"recorder_same_name_different_group_is_two_series", recorder_same_name_different_group_is_two_series},
        {"recorder_late_sensor_is_backfilled_with_nan", recorder_late_sensor_is_backfilled_with_nan},
        {"recorder_missing_sensor_gets_nan", recorder_missing_sensor_gets_nan},
        {"recorder_duplicate_names_are_disambiguated_consistently", recorder_duplicate_names_are_disambiguated_consistently},
        {"recorder_peak_of_empty_series", recorder_peak_of_empty_series},
        {"stop_threshold_is_strictly_greater_than_limit", stop_threshold_is_strictly_greater_than_limit},
        {"stop_reports_the_hottest_sensor", stop_reports_the_hottest_sensor},
        {"stop_ignores_non_temperature_readings", stop_ignores_non_temperature_readings},
        {"stop_time_limit", stop_time_limit},
        {"stop_temperature_wins_over_time", stop_temperature_wins_over_time},
        {"stop_custom_limits", stop_custom_limits},
        {"worker_count_leaves_one_core_free", worker_count_leaves_one_core_free},
        {"ohm_line_valid_sensors", ohm_line_valid_sensors},
        {"ohm_line_rejects_bad_input", ohm_line_rejects_bad_input},
        {"ohm_line_filters_unusable_temperatures", ohm_line_filters_unusable_temperatures},
        {"ohm_line_unicode_names", ohm_line_unicode_names},
        {"csv_output", csv_output},
        {"html_report_structure", html_report_structure},
        {"html_report_missing_values_become_null", html_report_missing_values_become_null},
        {"demo_recorder_shape", demo_recorder_shape},
        {"hwmon_tree_parsing", hwmon_tree_parsing},
        {"hwmon_missing_root_is_fine", hwmon_missing_root_is_fine},
        {"thermal_zone_parsing", thermal_zone_parsing},
        {"cpufreq_parsing", cpufreq_parsing},
        {"proc_stat_load_math", proc_stat_load_math},
        {"workload_runs_and_stops", workload_runs_and_stops},
        {"workload_stop_is_idempotent", workload_stop_is_idempotent},
        {"workload_batches_stop_growing_after_stop", workload_batches_stop_growing_after_stop},
#ifndef _WIN32
        {"sensor_backend_smoke", sensor_backend_smoke},
#endif
    };

    int failedTests = 0, total = 0;
    for (auto& t : tests) {
        int before = g_failures;
        std::printf("[ RUN  ] %s\n", t.name);
        t.fn();
        ++total;
        if (g_failures == before) std::printf("[  OK  ] %s\n", t.name);
        else { ++failedTests; std::printf("[ FAIL ] %s\n", t.name); }
    }
    std::printf("\n%d tests, %d checks, %d failed\n", total, g_checks, failedTests);
    return failedTests ? 1 : 0;
}
