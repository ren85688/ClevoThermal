// Bounded-deadline wrapper around a real EC backend.
#pragma once

#include "ec.hpp"

#include <chrono>
#include <memory>

namespace cfc {

// Covers the longest legitimate composite WMI operation while staying clear of
// it: init runs open + two fan probes (3 x 3000 ms = 9000 ms), and a watchdog
// readback holding WmiEc::mu_ can run two fan probes plus a set_auto (9000 ms)
// before the queued caller's own 3000 ms call starts. 15000 leaves 3000 ms of
// headroom so a slow-but-bounded call never trips the outer deadline early.
inline constexpr std::chrono::milliseconds kDefaultEcTimeout{15000};

// All calls are executed by one dedicated I/O thread. A caller waits only for
// its deadline; if the native backend call hangs, the wrapper returns kEcTimeout
// and refuses further operations. The stuck state is deliberately detached so a
// UI shutdown is never made unbounded by an unreturned driver/WMI call.
std::unique_ptr<IEc> make_timed_ec(std::unique_ptr<IEc> inner,
                                   std::chrono::milliseconds timeout = kDefaultEcTimeout);

} // namespace cfc
