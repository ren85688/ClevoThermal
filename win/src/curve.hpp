// Fan curve: the temperature -> speed mapping edited by the GUI and used as
// the only fan control law. Stored in curve.toml next to config.toml.
#pragma once

#include "fan_policy.hpp"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace cfc {

struct FanCurve {
    // (temperature C, speed %), temperatures strictly ascending.
    std::vector<std::pair<int, int>> points;
    int safety_temp = 95; // at or above this the fan is forced to 100%

    // Monotone cubic (Fritsch-Carlson) interpolation through points: smooth
    // between points and never overshoots, so a curve cannot dip below its
    // neighbouring values. Below the first point the first speed applies, above
    // the last point the last speed applies.
    double speed_at_f(double temp_c) const;
    int speed_at(int temp_c) const;
    // Builds the interpolation cache explicitly. Call on the owning/UI thread
    // before sharing the curve, or after editing points. speed_at_f() itself
    // never mutates shared cache memory: if the explicit cache is stale it uses
    // a thread-local temporary instead.
    void rebuild_cache() const;

private:
    struct Segment {
        double h = 0.0;
        double m0 = 0.0;
        double m1 = 0.0;
    };

    std::vector<Segment> compute_segments_() const;
    double speed_with_segments_(double temp_c, const std::vector<Segment>& segments) const;
    mutable std::vector<std::pair<int, int>> cached_points_;
    mutable std::vector<Segment> cached_segments_;
};

// Hard point limit enforced by validate_curves()/save_curves().
inline constexpr int kMaxCurvePoints = 32;
// Fixed temperature rows shown in the curve editor's table. The editor treats
// these temperatures as persistent curve nodes: missing rows are interpolated
// for display and are inserted on save by applying the table cells. Capacity
// accounting below reserves room for them so graph editing cannot consume the
// last slots and make save fail validation afterwards.
inline constexpr int kCurveTableRows = 10;
inline constexpr int kCurveTableTemps[kCurveTableRows] = {90, 85, 80, 75, 70,
                                                          65, 60, 55, 50, 45};

// Number of fixed table temperatures not currently present as curve points.
int missing_curve_table_points(const FanCurve& curve);
// Point count the curve will have after the editor inserts every missing fixed
// table temperature (points.size() + missing_curve_table_points(curve)).
int synced_curve_point_count(const FanCurve& curve);
// Inserts or updates a point. Returns false without modifying the curve when a
// new point would make synced_curve_point_count() exceed kMaxCurvePoints.
// Updating an existing temperature always succeeds.
bool set_curve_point_checked(FanCurve& curve, int temp, int speed);

struct Curves {
    FanCurve cpu;
    FanCurve gpu;

    // Curve tuning, also stored in curve.toml.
    int interval_sec = 2;  // temperature sampling / control period, seconds
    int transition_c = 3;  // hysteresis: keep the current duty until the
                           // temperature moves by at least this many degrees
    // Upward temperature confirmation, seconds. A rise has to stay above the
    // hysteresis band this long before the curve target is allowed to increase;
    // brief spikes (opening a window, short foreground task) are ignored.
    // Downward changes still apply immediately and safety_temp never waits.
    // 0 disables the confirmation and restores the old immediate-rise behaviour.
    int up_confirm_sec = 6;
    // Fan slew rates in percent per second.
    int up_rate = 10;   // %/s while increasing
    int down_rate = 10; // %/s while decreasing
    // When false the curve target is applied on the next tick without any slew
    // limiting (safety_temp still bypasses everything anyway).
    bool rate_limit = true;

    // How often the fan loop applies the slew while ramping, in milliseconds.
    // 200 ms (5 Hz) keeps the EC traffic low enough to coexist with the ACPI EC
    // driver under load; 100 ms gives smaller steps at the cost of more writes.
    int tick_ms = 200;
    // Show RPM / power in the main window. Both default to off: reading them
    // costs EC transactions / an extra MSR, and the cards are cleaner without
    // them. Turn them on per fan in the curve editor.
    bool show_rpm = false;
    bool show_power = false;

    // Extra temperature readouts on the main window. PCH needs PawnIO; disks are
    // read through the storage stack. Each has its own refresh interval so a
    // slow sensor does not force the other one to poll at the same rate.
    bool show_pch = true;
    bool show_disk = true;
    int pch_refresh_ms = 2000;
    int disk_refresh_ms = 5000;

    // Optional policy layer applied after the curves. Both default off so
    // upgrading does not change fan behaviour. Stored in curve.toml beside the
    // curve tuning and editable as switches in the curve window.
    FanAssistConfig fan_assist;
    ForceCoolingConfig force_cooling;
};

Curves default_curves();

// Creates curve.toml with the defaults when it is missing. Returns nullopt when
// the file exists but is invalid; the engine then refuses software fan control
// and hands the fans back to EC auto rather than running a partial curve.
// When an old enabled=false curve could not be rewritten on disk, the migrated
// settings are still returned (established policy) and *migration_warning is
// filled with a user-facing explanation the UI can surface.
std::optional<Curves> load_curves(const std::string& path,
                                  std::string* migration_warning = nullptr);

bool save_curves(const std::string& path, const Curves& curves);

// Checks every user-editable range (curve points, safety temperatures, slew
// rates, refresh intervals, fan assist and force cooling). Used by save_curves
// and by Engine::update_curves so a hot update from the UI can never install a
// curve that could not have been saved.
bool validate_curves(const Curves& curves);

} // namespace cfc
