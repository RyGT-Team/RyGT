#include "prx/libScePad/include/RevLights.hpp"

#include <cmath>
#include <cstdio>

namespace {
int failures = 0;

void Check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAILED: %s\n", what);
    ++failures;
}

bool Is(std::optional<float> share, float wanted) { return share && std::abs(*share - wanted) < 1e-4f; }
} // namespace

int main() {
    const std::uint8_t dark[7] = {0xf8, 0x09, 0x08, 0x00, 0x00}, one[7] = {0xf8, 0x09, 0x08, 0x01, 0x00};
    const std::uint8_t five[7] = {0xf8, 0x09, 0x08, 0x01, 0xf0}, all[7] = {0xf8, 0x09, 0x08, 0x01, 0xff};
    Check(Is(RevLights(dark, true), 0.0f), "a dark Fanatec rim");
    Check(Is(RevLights(one, true), 1.0f / 9.0f), "its first light");
    Check(Is(RevLights(five, true), 5.0f / 9.0f), "five of nine");
    Check(Is(RevLights(all, true), 1.0f), "all nine");
    const std::uint8_t high[7] = {0xf8, 0x09, 0x08, 0xff, 0xff};
    Check(Is(RevLights(high, true), 1.0f), "bits above the nine are left out");

    const std::uint8_t g29[7] = {0xf8, 0x12, 0x03}, g29All[7] = {0xf8, 0x12, 0x1f};
    Check(Is(RevLights(g29, false), 0.4f), "two of a G29's five");
    Check(Is(RevLights(g29All, false), 1.0f), "all five");

    const std::uint8_t range[7] = {0xf8, 0x81, 0x84, 0x03}, rim[7] = {0xf8, 0x09, 0x02, 0x01, 0xff}, force[7] = {0x01, 0x08, 0xff};
    Check(!RevLights(range, true) && !RevLights(range, false), "the wheel range is something else");
    Check(!RevLights(rim, true), "so is another command to the rim");
    Check(!RevLights(force, true) && !RevLights(force, false), "and a force");
    Check(!RevLights(g29, true) && !RevLights(one, false), "each wheel has its own command");
    if (failures == 0) std::printf("rev lights: ok\n");
    return failures == 0 ? 0 : 1;
}
