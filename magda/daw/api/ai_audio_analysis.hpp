// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_graphics/juce_graphics.h>

#include <functional>
#include <utility>
#include <vector>

namespace magda::remote::ai {

/// Floor used for every dB figure the AI tools report, so silence is a number, not -inf.
inline constexpr double kFloorDb = -120.0;

// Called at block boundaries by long-running analysis. May throw to interrupt it.
using AnalysisCheckpoint = std::function<void()>;

double gainToDb(double gain);

/// ITU-R BS.1770-4 / EBU R128 loudness of a mono or stereo buffer.
struct LoudnessStats {
    double integratedLufs = kFloorDb;
    double momentaryMaxLufs = kFloorDb;
    double shortTermMaxLufs = kFloorDb;
    double loudnessRangeLu = 0.0;
    std::vector<double> shortTermSeries;  ///< one 3 s short-term value per seriesStepSeconds
    double seriesStepSeconds = 1.0;
};
LoudnessStats measureLoudness(const juce::AudioBuffer<float>& audio, double sampleRate,
                              double seriesStepSeconds, const AnalysisCheckpoint& checkpoint = {});

struct LevelStats {
    double samplePeakDb = kFloorDb;
    double rmsDb = kFloorDb;
    double crestDb = 0.0;
    std::vector<double> dcOffset;    ///< per channel, linear
    juce::int64 clippedSamples = 0;  ///< |x| >= 0.999 (0 dBFS within ~0.01 dB)
    double correlation = 1.0;        ///< -1..1, 1 for mono
};
LevelStats measureLevels(const juce::AudioBuffer<float>& audio,
                         const AnalysisCheckpoint& checkpoint = {});

/// Stretches quieter than thresholdDb (50 ms RMS) for at least minSeconds, in buffer seconds.
std::vector<std::pair<double, double>> findSilences(const juce::AudioBuffer<float>& audio,
                                                    double sampleRate, double thresholdDb,
                                                    double minSeconds,
                                                    const AnalysisCheckpoint& checkpoint = {});

struct Onset {
    double seconds = 0.0;      ///< buffer seconds
    double strength = 0.0;     ///< 0..1 relative to the strongest onset
    double peakDb = kFloorDb;  ///< peak level in the 50 ms after the onset
};
/// Spectral-flux onsets refined to the attack in the time domain. sensitivity 0..1.
std::vector<Onset> detectOnsets(const juce::AudioBuffer<float>& audio, double sampleRate,
                                double sensitivity, double minIntervalSeconds,
                                const AnalysisCheckpoint& checkpoint = {});

/// ISO 1/3-octave centre frequencies 20 Hz .. 20 kHz.
const std::vector<double>& thirdOctaveCentres();
/// Average power per 1/3-octave band, in dB (a full-scale sine reads about 0 dB in its band).
std::vector<double> thirdOctaveSpectrumDb(const juce::AudioBuffer<float>& audio, double sampleRate,
                                          const AnalysisCheckpoint& checkpoint = {});

/// Spectral centroid of the average spectrum in Hz.
double spectralCentroidHz(const std::vector<double>& thirdOctaveDb);

/// How x positions map to musical time on images; empty functions = plain seconds axis.
struct TimeAxis {
    double startSeconds = 0.0;  ///< time of the first sample, on the axis' own clock
    double durationSeconds = 0.0;
    std::function<double(double seconds)> secondsToBeat;  ///< for bar lines; may be empty
    std::function<int(double)> barNumberAtBeat;
    std::function<double(int)> barStartBeat;
};

struct ImageOptions {
    int width = 1200;
    int height = 360;
    juce::String title;
    std::vector<std::pair<double, juce::String>> markers;  ///< axis seconds -> label
};

juce::Image renderWaveform(const juce::AudioBuffer<float>& audio, double sampleRate,
                           const TimeAxis& axis, const ImageOptions& options,
                           const AnalysisCheckpoint& checkpoint = {});
juce::Image renderSpectrogram(const juce::AudioBuffer<float>& audio, double sampleRate,
                              const TimeAxis& axis, const ImageOptions& options,
                              const AnalysisCheckpoint& checkpoint = {});

/// Per-bucket peak and RMS (dB) for numeric waveform data.
struct WaveformBuckets {
    std::vector<double> peakDb;
    std::vector<double> rmsDb;
};
WaveformBuckets waveformBuckets(const juce::AudioBuffer<float>& audio, int buckets,
                                const AnalysisCheckpoint& checkpoint = {});

/// Encodes an image (PNG, or JPEG when jpegQuality > 0), writes it to @p file when it is not
/// a default File, and returns {"mimeType","data"(base64),"path","width","height"}.
juce::var encodeImage(const juce::Image& image, const juce::File& file, float jpegQuality,
                      bool includeData);

/// Where the AI tools write the images they render, so a client can also open them.
juce::File snapshotDirectory();

/// An image result: inline data unless `includeImageData` is false, and with `persist` also saved
/// to the snapshot folder (the newest 128 kept) with its path.
juce::var imagePayload(const juce::Image& image, const juce::String& stem, const juce::var& input,
                       float jpegQuality);

double rounded(double value, int places);

}  // namespace magda::remote::ai
