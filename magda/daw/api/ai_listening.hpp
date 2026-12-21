// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <string>
#include <utility>
#include <vector>

#include "../audio/analysis/PitchTracker.hpp"

namespace magda::remote::listening {

// The pitch tracker clips.analyzePitch uses.
using audio::noteName;
using audio::PitchFrame;
using audio::PitchNote;
using audio::segmentNotes;
using audio::trackPitch;

struct TempoEstimate {
    double bpm = 0.0;
    double confidence = 0.0;  ///< 0..1, how far the best period stands out
    std::vector<std::pair<double, double>> candidates;  ///< bpm, relative strength
    double firstBeatSeconds = 0.0;  ///< where the detected beat grid puts a beat first
};

/// Onset-strength autocorrelation; the strongest period between minBpm and maxBpm.
TempoEstimate estimateTempo(const std::vector<float>& mono, double rate, double minBpm,
                            double maxBpm);

struct KeyEstimate {
    std::string key;  ///< e.g. "A minor"
    double confidence = 0.0;
    std::vector<std::pair<std::string, double>> ranking;  ///< best keys with their correlation
    std::array<double, 12> chroma{};                      ///< C..B, normalised to the largest
};

/// Krumhansl-Schmuckler key finding on an averaged chromagram.
KeyEstimate estimateKey(const std::vector<float>& mono, double rate);

}  // namespace magda::remote::listening
