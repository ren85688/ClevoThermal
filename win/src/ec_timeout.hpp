// Bounded-deadline wrapper around a real EC backend.
#pragma once

#include "ec.hpp"

#include <chrono>
#include <memory>

namespace cfc {

// Budget formula: the longest legitimate composite WMI operation is bounded
// inside WmiEc itself (init ~9 s: open + 2 probes of 3 s; set_auto has its own
// 8 s deadline and may overrun one 3 s native call, ~14 s hard worst case).
// 15000 ms leaves headroom over every inner operation, and set_auto receives a
// separate 25 s budget so the safety hand-back is never cut off by the ordinary
// timeout. A genuinely hung backend is still bounded by these deadlines.
inline constexpr std::chrono::milliseconds kDefaultEcTimeout{15000};
inline constexpr std::chrono::milliseconds kDefaultEcAutoTimeout{25000};

// Non-blocking RPM polling support implemented by make_timed_ec(). The RPM
// query runs on its own worker so a blocked tachometer read never occupies the
// duty-write/set_auto worker and never blocks the sampler thread. One request
// per channel may be in flight; start/poll return immediately.
enum class AsyncRpmStart { Started, Busy, Unavailable };
enum class AsyncRpmPoll { Idle, Pending, Ok, Failed, Timeout };

class IAsyncRpmEc {
public:
    virtual ~IAsyncRpmEc() = default;
    virtual AsyncRpmStart start_read_rpms() = 0;
    virtual AsyncRpmPoll poll_read_rpms(int* fan1_rpm, int* fan2_rpm) = 0;
};

// The ordinary write/auto calls are executed by one dedicated I/O thread (plus
// a separate RPM worker for non-blocking tachometer polling). A caller waits
// only for its deadline; if the native backend call hangs, the wrapper returns
// kEcTimeout and refuses further operations. The stuck state is deliberately
// detached so a UI shutdown is never made unbounded by an unreturned
// driver/WMI call.
std::unique_ptr<IEc> make_timed_ec(std::unique_ptr<IEc> inner,
                                   std::chrono::milliseconds timeout = kDefaultEcTimeout);

} // namespace cfc
