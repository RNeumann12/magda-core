// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <juce_core/juce_core.h>

#include <algorithm>
#include <cmath>

#include "../core/TempoMap.hpp"
#include "../core/TempoUtils.hpp"
#include "../core/TimeSignatureMap.hpp"
#include "../project/ProjectInfo.hpp"
#include "magda_api.hpp"
#include "project_api.hpp"

namespace magda::remote {

/// "bar.beat.ticks", counted from 1.1.000.
inline juce::String formatBarAtBeat(const TimeSignatureMap& signatures, double beat) {
    beat = std::clamp(beat, 0.0, 1e8) + 1e-10;
    const int bar = signatures.barAt(beat);
    const double inBar = (beat - signatures.barStart(bar)) / signatures.at(beat).beatLength();
    const auto ticks =
        std::max(0, static_cast<int>(std::floor(inBar * TICKS_PER_SIGNATURE_BEAT + 1e-6)));
    return juce::String(bar + 1) + "." + juce::String(ticks / TICKS_PER_SIGNATURE_BEAT + 1) + "." +
           juce::String(ticks % TICKS_PER_SIGNATURE_BEAT).paddedLeft('0', 3);
}

// The project's positions in bars and seconds, for the AI and marker tools.
inline double beatsPerBar(MagdaApi& api) {
    const auto& info = api.project().getCurrentProjectInfo();
    return std::max(0.25, info.beatsPerBar());
}

inline juce::String barsBeats(MagdaApi& api, double beat) {
    return formatBarAtBeat(api.project().getCurrentProjectInfo().timeSignatures(), beat);
}

inline double secondsAtBeat(MagdaApi& api, double beat) {
    if (const auto* tempo = api.project().tempoMap())
        return tempo->beatToTime(beat);
    const double bpm = api.project().getCurrentProjectInfo().tempo;
    return beat * 60.0 / std::max(1.0, bpm);
}

inline double beatAtSeconds(MagdaApi& api, double seconds) {
    if (const auto* tempo = api.project().tempoMap())
        return tempo->timeToBeat(seconds);
    const double bpm = api.project().getCurrentProjectInfo().tempo;
    return seconds * std::max(1.0, bpm) / 60.0;
}

}  // namespace magda::remote
