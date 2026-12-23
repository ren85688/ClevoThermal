// Bounded-deadline wrapper around a real EC backend.
#pragma once

#include "ec.hpp"

#include <chrono>
#include <memory>

namespace cfc {

// Slightly longer than the WMI layer's own 3000 ms deadline so a WMI timeout is
// reported by wmi::unresponsive() before the outer IEc call's deadline.
// Covers a full composite WMI operation (open + two fan probes, or a watchdog
// readback already holding WmiEc::mu_) while each native WMI call is <= 3000ms.
inline constexpr std::chrono::milliseconds kDefaultEcTimeout{12000};

// All calls are executed by one dedicated I/O thread. A caller waits only for
// its deadline; if the native backend call hangs, the wrapper returns kEcTimeout
// and refuses further operations. The stuck state is deliberately detached so a
// UI shutdown is never made unbounded by an unreturned driver/WMI call.
std::unique_ptr<IEc> make_timed_ec(std::unique_ptr<IEc> inner,
                                   std::chrono::milliseconds timeout = kDefaultEcTimeout);

} // namespace cfc
