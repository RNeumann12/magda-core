// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#include <juce_audio_formats/juce_audio_formats.h>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cmath>
#include <stdexcept>

#include "AudioClipTestHelpers.hpp"
#include "MockMagdaApi.hpp"
#include "magda/daw/api/ai_audio_analysis.hpp"
#include "magda/daw/api/remote_service.hpp"

using namespace magda::remote::ai;
using Catch::Approx;

namespace {
constexpr double kRate = 48000.0;

juce::AudioBuffer<float> sine(double hz, double amplitude, double seconds, int channels = 2) {
    juce::AudioBuffer<float> buffer(channels, static_cast<int>(seconds * kRate));
    for (int c = 0; c < channels; ++c)
        for (int i = 0; i < buffer.getNumSamples(); ++i)
            buffer.setSample(
                c, i,
                static_cast<float>(
                    amplitude * std::sin(2.0 * juce::MathConstants<double>::pi * hz * i / kRate)));
    return buffer;
}

TEST_CASE("Audio analysis can interrupt a running DSP pass", "[ai][audio]") {
    const auto audio = sine(1000.0, 0.1, 1.0);
    int calls = 0;
    const auto stopOnThirdBlock = [&] {
        if (++calls == 3)
            throw std::runtime_error("interrupted");
    };
    CHECK_THROWS_AS(measureLoudness(audio, kRate, 1.0, stopOnThirdBlock), std::runtime_error);
    CHECK(calls == 3);
    calls = 0;
    CHECK_THROWS_AS(detectOnsets(audio, kRate, 0.5, 0.05, stopOnThirdBlock), std::runtime_error);
    CHECK(calls == 3);
}

struct AnalysisFile {
    AnalysisFile() {
        juce::AudioBuffer<float> audio(1, static_cast<int>(2 * kRate));
        audio.clear();
        for (int i = static_cast<int>(kRate); i < audio.getNumSamples(); ++i)
            audio.setSample(0, i, 0.5f);
        std::unique_ptr<juce::OutputStream> stream = file.createOutputStream();
        REQUIRE(stream != nullptr);
        auto writer =
            juce::WavAudioFormat{}.createWriterFor(stream, juce::AudioFormatWriterOptions{}
                                                               .withSampleRate(kRate)
                                                               .withNumChannels(1)
                                                               .withBitsPerSample(16));
        REQUIRE(writer != nullptr);
        REQUIRE(writer->writeFromAudioSampleBuffer(audio, 0, audio.getNumSamples()));
    }

    ~AnalysisFile() {
        file.deleteFile();
    }

    juce::File file = juce::File::createTempFile(".wav");
};

magda::remote::Response waveform(magda::remote::RemoteApiService& service,
                                 std::initializer_list<std::pair<const char*, juce::var>> fields) {
    using namespace magda::remote;
    juce::var input(new juce::DynamicObject());
    input.getDynamicObject()->setProperty("image", false);
    for (const auto& [name, field] : fields)
        input.getDynamicObject()->setProperty(name, field);
    RequestContext context;
    context.scopes = allScopes();
    Response result;
    bool completed = false;
    service.dispatch("audio.waveform", input, context, [&](Response response) {
        result = std::move(response);
        completed = true;
    });
    REQUIRE(completed);
    return result;
}
}  // namespace

TEST_CASE("AI file waveform rejects ranges without any samples", "[ai][remote]") {
    using namespace magda::remote;
    const AnalysisFile fixture;
    magda::test::MockMagdaApi api;
    RemoteApiService service(api);
    const auto path = fixture.file.getFullPathName();
    for (const double end : {0.5, 1.0, 1.0 + 0.25 / kRate}) {
        const auto result =
            waveform(service, {{"file", path}, {"startSeconds", 1.0}, {"endSeconds", end}});
        CHECK_FALSE(result.ok);
        CHECK(result.error.code == ErrorCode::ValidationFailed);
    }
    const auto pastEnd = waveform(service, {{"file", path}, {"startSeconds", 3.0}});
    CHECK_FALSE(pastEnd.ok);
    const auto valid =
        waveform(service, {{"file", path}, {"startSeconds", 1.0}, {"endSeconds", 2.0}});
    REQUIRE(valid.ok);
    CHECK(static_cast<double>(valid.result["durationSeconds"]) == Approx(1.0));
    CHECK(static_cast<double>(valid.result["peakDb"][0]) == Approx(-6.0));
}

TEST_CASE("AI waveform reads the requested portion of a reversed clip", "[ai][remote]") {
    const AnalysisFile fixture;
    magda::test::MockMagdaApi api;
    api.project_.info.tempo = 120.0;
    auto& clip = api.clips_.clips[1];
    auto& event = magda::test::giveAudioEvent(clip, fixture.file.getFullPathName(), 2.0);
    clip.setPlacementBeats(4.0, 4.0);
    magda::remote::RemoteApiService service(api);
    const auto firstHalf = [&] {
        return waveform(service, {{"clipId", 1}, {"startBeat", 4.0}, {"endBeat", 6.0}});
    };
    const auto forward = firstHalf();
    REQUIRE(forward.ok);
    CHECK(static_cast<double>(forward.result["peakDb"][0]) < -90.0);
    event.reversed = true;
    const auto reversed = firstHalf();
    REQUIRE(reversed.ok);
    CHECK(static_cast<double>(reversed.result["peakDb"][0]) == Approx(-6.0));
    const auto source = reversed.result["source"]["sources"][0];
    CHECK(static_cast<double>(source["sourceStartSeconds"]) == Approx(1.0));
    CHECK(static_cast<double>(source["sourceEndSeconds"]) == Approx(2.0));
    const auto tail = waveform(service, {{"clipId", 1}, {"startBeat", 6.0}, {"endBeat", 8.0}});
    REQUIRE(tail.ok);
    CHECK(static_cast<double>(tail.result["peakDb"][0]) < -90.0);
}

TEST_CASE("AI loudness matches the BS.1770 reference tone", "[ai][analysis]") {
    // EBU Tech 3341: a 1 kHz stereo sine at -18 dBFS per channel reads -18 LUFS (+-0.1).
    const auto tone = sine(1000.0, std::pow(10.0, -18.0 / 20.0), 20.0);
    const auto stats = measureLoudness(tone, kRate, 1.0);
    REQUIRE(stats.integratedLufs == Approx(-18.0).margin(0.15));
    REQUIRE(stats.shortTermMaxLufs == Approx(-18.0).margin(0.15));
    REQUIRE(stats.loudnessRangeLu == Approx(0.0).margin(0.2));
}

TEST_CASE("AI loudness range sees a 20 dB step", "[ai][analysis]") {
    auto quiet = sine(1000.0, std::pow(10.0, -30.0 / 20.0), 20.0);
    const auto loud = sine(1000.0, std::pow(10.0, -10.0 / 20.0), 20.0);
    juce::AudioBuffer<float> both(2, quiet.getNumSamples() * 2);
    for (int c = 0; c < 2; ++c) {
        both.copyFrom(c, 0, quiet, c, 0, quiet.getNumSamples());
        both.copyFrom(c, quiet.getNumSamples(), loud, c, 0, loud.getNumSamples());
    }
    const auto stats = measureLoudness(both, kRate, 1.0);
    REQUIRE(stats.loudnessRangeLu == Approx(20.0).margin(1.0));
}

TEST_CASE("AI levels report peak, rms, crest and clipping", "[ai][analysis]") {
    const auto tone = sine(440.0, 0.5, 2.0);
    const auto levels = measureLevels(tone);
    REQUIRE(levels.samplePeakDb == Approx(-6.02).margin(0.05));
    REQUIRE(levels.crestDb == Approx(3.01).margin(0.05));
    REQUIRE(levels.clippedSamples == 0);
    REQUIRE(levels.correlation == Approx(1.0).margin(1e-6));
    const auto hot = sine(440.0, 1.2, 0.5);
    juce::AudioBuffer<float> clipped(hot);
    for (int c = 0; c < 2; ++c)
        for (int i = 0; i < clipped.getNumSamples(); ++i)
            clipped.setSample(c, i, juce::jlimit(-1.0f, 1.0f, clipped.getSample(c, i)));
    REQUIRE(measureLevels(clipped).clippedSamples > 0);
}

TEST_CASE("AI onsets land within a few ms of the hits", "[ai][analysis]") {
    juce::AudioBuffer<float> clicks(1, static_cast<int>(kRate * 4));
    clicks.clear();
    const double hits[] = {0.25, 0.75, 1.27, 2.0, 2.5, 3.1};
    juce::Random random(7);
    for (double hit : hits) {
        const int start = static_cast<int>(hit * kRate);
        for (int n = 0; n < static_cast<int>(0.1 * kRate); ++n)
            clicks.setSample(0, start + n,
                             static_cast<float>(0.8 * std::exp(-n / (0.01 * kRate)) *
                                                (random.nextFloat() * 2 - 1)));
    }
    const auto onsets = detectOnsets(clicks, kRate, 0.5, 0.05);
    REQUIRE(onsets.size() == std::size(hits));
    for (std::size_t i = 0; i < onsets.size(); ++i)
        REQUIRE(onsets[i].seconds == Approx(hits[i]).margin(0.004));

    juce::AudioBuffer<float> opposing(2, clicks.getNumSamples());
    opposing.copyFrom(0, 0, clicks, 0, 0, clicks.getNumSamples());
    opposing.copyFrom(1, 0, clicks.getReadPointer(0), clicks.getNumSamples(), -1.0f);
    const auto opposingOnsets = detectOnsets(opposing, kRate, 0.5, 0.05);
    REQUIRE(opposingOnsets.size() == onsets.size());
    for (std::size_t i = 0; i < onsets.size(); ++i)
        CHECK(opposingOnsets[i].seconds == Approx(onsets[i].seconds).margin(0.001));
}

TEST_CASE("AI spectrum and silences", "[ai][analysis]") {
    const auto tone = sine(1000.0, 0.5, 2.0, 1);
    const auto spectrum = thirdOctaveSpectrumDb(tone, kRate);
    const auto& centres = thirdOctaveCentres();
    const auto loudest =
        std::distance(spectrum.begin(), std::max_element(spectrum.begin(), spectrum.end()));
    REQUIRE(centres[static_cast<std::size_t>(loudest)] == 1000.0);
    REQUIRE(spectralCentroidHz(spectrum) == Approx(1000.0).margin(150.0));

    juce::AudioBuffer<float> gap(1, static_cast<int>(kRate * 3));
    gap.clear();
    for (int i = 0; i < static_cast<int>(kRate); ++i)
        gap.setSample(0, i, 0.5f);
    const auto silences = findSilences(gap, kRate, -60.0, 0.5);
    REQUIRE(silences.size() == 1);
    REQUIRE(silences[0].first == Approx(1.0).margin(0.06));
    REQUIRE(silences[0].second == Approx(3.0).margin(0.06));
}

TEST_CASE("AI spectrum and silence preserve anti-phase and single-channel energy",
          "[ai][analysis]") {
    auto opposing = sine(1000.0, 0.5, 2.0);
    opposing.applyGain(1, 0, opposing.getNumSamples(), -1.0f);
    CHECK(findSilences(opposing, kRate, -60.0, 0.5).empty());
    const auto spectrum = thirdOctaveSpectrumDb(opposing, kRate);
    const auto index =
        std::distance(spectrum.begin(), std::max_element(spectrum.begin(), spectrum.end()));
    CHECK(thirdOctaveCentres()[index] == 1000.0);

    opposing.clear(1, 0, opposing.getNumSamples());
    CHECK(findSilences(opposing, kRate, -60.0, 0.5).empty());
    CHECK(thirdOctaveSpectrumDb(opposing, kRate)[index] ==
          Approx(spectrum[index] - 3.0).margin(0.15));
}
