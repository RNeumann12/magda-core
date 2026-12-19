// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <vector>

#include "magda/daw/api/ai_listening.hpp"

using namespace magda::remote::listening;
using Catch::Approx;

namespace {
constexpr double kRate = 44100.0;
constexpr double kPi = 3.14159265358979323846;

void addTone(std::vector<float>& out, double start, double seconds, double hz, double amp) {
    const auto first = static_cast<std::size_t>(start * kRate);
    for (std::size_t i = 0; i < static_cast<std::size_t>(seconds * kRate) && first + i < out.size();
         ++i) {
        const double t = i / kRate;
        const double env = std::min(1.0, t / 0.01) * std::min(1.0, (seconds - t) / 0.01);
        // A few harmonics, like a real instrument, so the fundamental is not the only cue.
        out[first + i] +=
            static_cast<float>(amp * env *
                               (std::sin(2 * kPi * hz * t) + 0.5 * std::sin(4 * kPi * hz * t) +
                                0.25 * std::sin(6 * kPi * hz * t)));
    }
}
}  // namespace

TEST_CASE("Pitch tracking names notes and measures their tuning", "[ai][listening]") {
    std::vector<float> audio(static_cast<std::size_t>(3.0 * kRate), 0.0f);
    addTone(audio, 0.1, 0.8, 220.0 * std::pow(2.0, 20.0 / 1200.0), 0.3);  // A3, 20 cents sharp
    addTone(audio, 1.1, 0.8, 82.41, 0.3);                                 // E2 in tune (bass range)
    addTone(audio, 2.1, 0.8, 329.63 * std::pow(2.0, -30.0 / 1200.0), 0.3);  // E4, 30 cents flat
    const auto frames = trackPitch(audio, kRate, 40.0, 1000.0, 440.0);
    const auto notes = segmentNotes(frames, 440.0, 0.08);
    REQUIRE(notes.size() == 3);
    CHECK(noteName(notes[0].midi) == "A3");
    CHECK(notes[0].cents == Approx(20.0).margin(4.0));
    CHECK(noteName(notes[1].midi) == "E2");
    CHECK(notes[1].cents == Approx(0.0).margin(5.0));
    CHECK(noteName(notes[2].midi) == "E4");
    CHECK(notes[2].cents == Approx(-30.0).margin(4.0));
    CHECK(notes[0].start == Approx(0.1).margin(0.04));
}

TEST_CASE("Tempo is found from a click pattern, with its first beat", "[ai][listening]") {
    const double bpm = 97.0;
    std::vector<float> audio(static_cast<std::size_t>(20.0 * kRate), 0.0f);
    for (double t = 0.35; t < 19.5; t += 60.0 / bpm)
        addTone(audio, t, 0.05, 1500.0, 0.5);
    const auto tempo = estimateTempo(audio, kRate, 60.0, 200.0);
    CHECK(tempo.bpm == Approx(bpm).margin(1.0));
    const double period = 60.0 / bpm;
    const double phase = std::fmod(tempo.firstBeatSeconds - 0.35 + 10 * period, period);
    CHECK(std::min(phase, period - phase) < 0.010);  // within the 10 ms attack ramp
}

TEST_CASE("Key finding recognises a minor key from its chords", "[ai][listening]") {
    // i - iv - v - i in A minor: Am, Dm, Em, Am.
    const double chords[4][3] = {{220.0, 261.63, 329.63},
                                 {293.66, 349.23, 440.0},
                                 {329.63, 392.0, 493.88},
                                 {220.0, 261.63, 329.63}};
    std::vector<float> audio(static_cast<std::size_t>(8.0 * kRate), 0.0f);
    for (int c = 0; c < 4; ++c)
        for (double hz : chords[c])
            addTone(audio, c * 2.0, 1.9, hz, 0.15);
    const auto key = estimateKey(audio, kRate);
    CHECK(key.key == "A minor");
}
