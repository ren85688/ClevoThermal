// Intel DTS helpers shared by the sensor backend and the unit tests.
#pragma once

namespace cfc {

// The digital readout in IA32_THERM_STATUS / IA32_PACKAGE_THERM_STATUS bits
// [22:16] is the margin below TjMax, not an absolute temperature: 0 means "at
// TjMax", 20 means "20 C below TjMax". Converting to Celsius is
// TjMax - margin, the same way Intel's Linux coretemp driver does it.
inline int dts_margin_to_c(int margin, int tjmax) {
    int t = tjmax - margin;
    if (t < 0)
        t = 0;
    if (t > 127)
        t = 127;
    return t;
}

} // namespace cfc
