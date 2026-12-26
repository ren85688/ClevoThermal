// WMI fan backend construction seam (production uses the real wmi::* calls;
// tests inject deterministic fakes).
#pragma once

#include "ec.hpp"
#include "wmi_acpi.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace cfc {

// Native WMI operations WmiEc calls.
struct WmiEcIo {
    bool (*open)(std::string*) = nullptr;
    bool (*read_fan_info)(int, wmi::FanInfo*) = nullptr;
    bool (*read_device)(std::uint8_t*, std::size_t) = nullptr;
    bool (*set_duty)(int, int) = nullptr;
    bool (*set_auto)(unsigned) = nullptr;
    bool (*unresponsive)() = nullptr;
};

// Duty-readback verification timing. Defaults match production; tests shorten
// them so verification scenarios complete in milliseconds.
struct WmiEcTiming {
    std::chrono::milliseconds apply_delay{450};
    std::chrono::milliseconds retry_delay{500};
};

std::unique_ptr<IEc> make_wmi_ec_with_io(WmiEcIo io, WmiEcTiming timing = {});

} // namespace cfc