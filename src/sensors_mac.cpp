// macOS sensor backend.
// macOS has no public API for CPU/GPU temperatures (they live behind the SMC / private HID services and
// powermetrics, which need root and a different data model), so this backend reports no sensors. The stress
// workload, report output and the test suite all work; pass --force to run the stress test without a
// temperature cutoff.
#include <cstdio>

#include "platform.hpp"

class MacBackend : public SensorBackend {
public:
    MacBackend() {
        std::printf("Detecting sensors...\n");
        std::printf("  macOS exposes no public temperature API - no sensors available.\n");
    }
    std::string describe() const override { return "none (macOS)"; }
    void read(std::vector<Reading>&) override {}
};

std::unique_ptr<SensorBackend> makeSensorBackend(const Options&) { return std::make_unique<MacBackend>(); }
