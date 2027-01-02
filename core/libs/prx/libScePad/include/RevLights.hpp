// FEAT-RT-193: the rev lights the title shows on a wheel's rim, in its force feedback commands (report 0x30), as the
// share of them that is lit (0 to 1). Nothing for any other command. Read from GT7 1.71 with a Fanatec rim:
//   Fanatec:  f8 09 08 | high | low   nine lights from bit 8 down; 01 ff and 00 00 by turns at the rev limiter
//   Logitech: f8 12 | five bits       the same on a G29
#pragma once

#include <bit>
#include <cstdint>
#include <optional>

inline std::optional<float> RevLights(const std::uint8_t* c, bool fanatec) {
    if (c[0] != 0xf8) return std::nullopt;
    if (fanatec) {
        if (c[1] != 0x09 || c[2] != 0x08) return std::nullopt;
        return static_cast<float>(std::popcount((c[3] << 8 | c[4]) & 0x1ffu)) / 9.0f;
    }
    if (c[1] != 0x12) return std::nullopt;
    return static_cast<float>(std::popcount(c[2] & 0x1fu)) / 5.0f;
}
