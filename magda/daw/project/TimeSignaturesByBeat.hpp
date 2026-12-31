// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cmath>
#include <optional>
#include <vector>

#include "ProjectInfo.hpp"

namespace magda {

/// A time signature placed by beat, as Waveform edits and this fork's projects before #3858 do.
struct TimeSignatureAtBeat {
    double startBeat = 0.0;
    int numerator = DEFAULT_TIME_SIGNATURE_NUMERATOR;
    int denominator = DEFAULT_TIME_SIGNATURE_DENOMINATOR;
};

/// @p length beats as one bar, in @p denominator's beats or the next finer ones that fit it.
inline std::optional<TimeSignatureAtBeat> signatureOfBarLength(double length, int denominator) {
    for (int d = clampTimeSignatureValue(denominator); d <= MAX_TIME_SIGNATURE_VALUE; d *= 2) {
        const double beats = length / signatureBeatLength(d);
        const double whole = std::round(beats);
        if (whole >= 1.0 && whole <= MAX_TIME_SIGNATURE_VALUE && std::abs(beats - whole) < 1.0e-6)
            return TimeSignatureAtBeat{0.0, static_cast<int>(whole), d};
    }
    return std::nullopt;
}

/// Replaces @p info's changes with @p changes, which are in beat order after beat zero. One inside
/// a bar cuts that bar short, so the bar gets a signature of its own length. False when a bar has
/// no such signature, and the change went to the nearest bar line instead.
inline bool setTimeSignaturesByBeat(ProjectInfo& info,
                                    const std::vector<TimeSignatureAtBeat>& changes) {
    bool exact = true;
    TimeSignatureAtBeat current{0.0, info.timeSignatureNumerator, info.timeSignatureDenominator};
    int bar = 1;
    info.timeSignatureChanges.clear();
    const auto place = [&info](int atBar, const TimeSignatureAtBeat& signature) {
        auto& placed = info.timeSignatureChanges;
        if (atBar <= 1) {
            info.timeSignatureNumerator = signature.numerator;
            info.timeSignatureDenominator = signature.denominator;
        } else if (!placed.empty() && placed.back().bar == atBar) {
            placed.back() = {atBar, signature.numerator, signature.denominator};
        } else {
            placed.push_back({atBar, signature.numerator, signature.denominator});
        }
    };

    for (auto next : changes) {
        const double barLength = beatsPerBar(current.numerator, current.denominator);
        const double bars = (next.startBeat - current.startBeat) / barLength;
        int whole = static_cast<int>(std::floor(bars + 1.0e-6));
        const double rest = next.startBeat - current.startBeat - whole * barLength;
        if (rest > 1.0e-6 * barLength) {
            if (const auto cut = signatureOfBarLength(rest, current.denominator)) {
                place(bar + whole, *cut);
                ++whole;
            } else {
                exact = false;
                whole = static_cast<int>(std::lround(bars));
                next.startBeat = current.startBeat + whole * barLength;
            }
        }
        // 18/8 is 9/4 long: some signatures past the largest value fit in larger beats.
        while ((next.numerator > MAX_TIME_SIGNATURE_VALUE ||
                next.denominator > MAX_TIME_SIGNATURE_VALUE) &&
               next.numerator % 2 == 0 && next.denominator % 2 == 0) {
            next.numerator /= 2;
            next.denominator /= 2;
        }
        if (next.numerator != clampTimeSignatureValue(next.numerator) ||
            next.denominator != clampTimeSignatureValue(next.denominator)) {
            exact = false;
            next.numerator = clampTimeSignatureValue(next.numerator);
            next.denominator = clampTimeSignatureValue(next.denominator);
        }
        bar += whole;
        place(bar, next);
        current = next;
    }
    return exact;
}

}  // namespace magda
