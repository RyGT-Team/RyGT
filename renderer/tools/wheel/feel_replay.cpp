// SPDX-License-Identifier: GPL-2.0-or-later
// feel_replay <RYGT_RIG_TRACE file> <RYGT_WHEEL_TRACE file> <out.f32> [amount 0-1]: a recorded drive through CarFeel (FEAT-GT7-1102).
// Out, for each packet: time, push, weight, rear and front slip angle, ratio, how sure of it, hand (8 floats).
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "ryty_gpu/ryty_wheel_feel.h"
struct Record { long long time; unsigned kind, thread; unsigned char b[16]; };
template <class T> std::vector<T> All(const char* name) {
    std::vector<T> all; T one; std::FILE* f = std::fopen(name, "rb");
    if (!f) return all;
    while (std::fread(&one, sizeof(one), 1, f) == 1) all.push_back(one);
    std::fclose(f);
    return all;
}
struct Step { unsigned char b[380]; };
int main(int argc, char** argv) {
    if (argc < 4) return 2;
    const auto steps = All<Step>(argv[1]); const auto wheel = All<Record>(argv[2]);
    if (steps.empty() || wheel.empty()) return 1;
    long long hz; std::memcpy(&hz, wheel[0].b, 8);
    RytyWheel::CarFeel feel; feel.amount = argc > 4 ? float(std::atof(argv[4])) : .5f;
    std::FILE* out = std::fopen(argv[3], "wb"); size_t w = 1; float hand = 0;
    for (const Step& s : steps) {
        double time; std::memcpy(&time, s.b, 8);
        for (; w < wheel.size() && wheel[w].time / double(hz) <= time; ++w)
            if (wheel[w].kind == 3) hand = (float(wheel[w].b[0] | wheel[w].b[1] << 8) - 32768.0f) / 65536.0f * 900.0f;
        RytyRig::Car car;
        if (!RytyRig::Decode(s.b + 12, car)) continue;
        const auto r = feel.Step(time, car, hand);
        const float row[8]{float(time - *reinterpret_cast<const double*>(steps[0].b)), r.push, r.weight, r.rear, r.front, feel.Ratio(), feel.Known(), hand};
        std::fwrite(row, 4, 8, out);
    }
    std::fclose(out);
}
