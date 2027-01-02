// SPDX-License-Identifier: GPL-2.0-or-later
// FEAT-SGT-536: the games' BMI1, LZCNT, TZCNT and MOVBE instructions on processors without them,
// and EXTRQ and INSERTQ on those without SSE4a, all of Intel's (FIX-SGT-613)
// (ryty_older_cpu.cpp says how). On a processor that has them nothing here does anything.
//
// SHADGT_OLDER_CPU=1 changes the code on any processor (to test this), =2 only EXTRQ and INSERTQ,
// =0 on none.
#pragma once

#include <cstdint>
#include <span>
#include <vector>

struct RytyOlderCpuImage;

struct RytyOlderCpuRange {
    std::uint64_t start; // offsets from the image's base
    std::uint64_t end;
};

struct RytyOlderCpuResult {
    std::uint64_t rewritten{}; // instructions replaced by a jump to an equal sequence
    std::uint64_t trapped{};   // LZCNT and TZCNT left to the exception handler
    std::uint64_t raising{};   // the others left to it, which raise the error by themselves
    std::uint64_t changed{};   // left alone: a game patch had rewritten the place meanwhile
};

/// Whether this processor lacks some of the instructions (or SHADGT_OLDER_CPU=1 says so).
bool RytyOlderCpuNeeded();

/// Finds the instructions to change in the ranges of an image, following the code from
/// `functions` (offsets, sorted). Changes nothing. The result goes to RytyOlderCpuRewrite.
RytyOlderCpuImage* RytyOlderCpuScan(std::uint8_t* base, std::span<const RytyOlderCpuRange> ranges,
                                    std::span<const std::uint64_t> functions);

/// Changes what the search found. The ranges must be writable, and none of the code may be running.
RytyOlderCpuResult RytyOlderCpuRewrite(RytyOlderCpuImage* image);

/// Carries out the instruction an illegal-instruction error is about, if it is one of these in
/// a changed image. Takes EXCEPTION_POINTERS; true if the game can go on.
bool RytyOlderCpuEmulate(void* exception_pointers);
