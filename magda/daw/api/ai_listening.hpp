// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <string>
#include <utility>
#include <vector>

namespace magda::remote::listening {

/// One analysis frame of a monophonic pitch track; hz is 0 where nothing is pitched.
struct PitchFrame {
    double seconds = 0.0;
    double hz = 0.0;
    double clarity = 0.0;  ///< 1 - YIN's normalised difference at the chosen period
};

/// A held note found in a pitch track, with how far it sits from equal temperament.
struct PitchNote {
    double start = 0.0;
    double end = 0.0;
    int midi = 0;
    double hz = 0.0;
    double cents = 0.0;        ///< median offset from the nearest note, - flat / + sharp
    double centsSpread = 0.0;  ///< standard deviation inside the note (vibrato, drift)
    double clarity = 0.0;
};

/// YIN over a mono signal, resampled internally; minHz/maxHz bound the search.
std::vector<PitchFrame> trackPitch(const std::vector<float>& mono, double rate, double minHz,
                                   double maxHz, double referenceHz);

std::vector<PitchNote> segmentNotes(const std::vector<PitchFrame>& frames, double referenceHz,
                                    double minNoteSeconds);

std::string noteName(int midi);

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
