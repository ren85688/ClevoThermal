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

// Duty-readback verification and hand-back timing. Defaults match production;
// tests shorten them so verification scenarios complete in milliseconds.
struct WmiEcTiming {
    std::chrono::milliseconds apply_delay{450};
    std::chrono::milliseconds retry_delay{500};
    // Total budget and readback poll slice for one set_auto() call.
    std::chrono::milliseconds set_auto_budget{8000};
    std::chrono::milliseconds set_auto_poll{250};
    // Short window during which a duty write from the other fan thread joins
    // the same 0x68 whole-group write instead of issuing a second WMI call.
    std::chrono::milliseconds coalesce_window{5};
};

std::unique_ptr<IEc> make_wmi_ec_with_io(WmiEcIo io, WmiEcTiming timing = {});

} // namespace cfc