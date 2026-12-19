// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ai_audio_analysis.hpp"

#include <juce_dsp/juce_dsp.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include <numeric>
#include <vector>

#include "../core/AppPaths.hpp"

namespace magda::remote::ai {
namespace {

constexpr double kPi = 3.14159265358979323846;

struct Biquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    double z1 = 0, z2 = 0;
    double process(double x) {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

/// BS.1770 K-weighting at any rate, derived as libebur128 does; at 48 kHz this reproduces
/// the ITU coefficient table exactly (the audio-cookbook shelf is 0.25 dB off at 1 kHz).
std::array<Biquad, 2> kWeighting(double fs) {
    std::array<Biquad, 2> stages;
    {
        const double f0 = 1681.974450955533, gainDb = 3.999843853973347, q = 0.7071752369554196;
        const double k = std::tan(kPi * f0 / fs);
        const double vh = std::pow(10.0, gainDb / 20.0);
        const double vb = std::pow(vh, 0.4996667741545416);
        const double a0 = 1.0 + k / q + k * k;
        auto& s = stages[0];
        s.b0 = (vh + vb * k / q + k * k) / a0;
        s.b1 = 2.0 * (k * k - vh) / a0;
        s.b2 = (vh - vb * k / q + k * k) / a0;
        s.a1 = 2.0 * (k * k - 1.0) / a0;
        s.a2 = (1.0 - k / q + k * k) / a0;
    }
    {
        const double f0 = 38.13547087602444, q = 0.5003270373238773;
        const double k = std::tan(kPi * f0 / fs);
        const double a0 = 1.0 + k / q + k * k;
        auto& s = stages[1];
        s.b0 = 1.0;
        s.b1 = -2.0;
        s.b2 = 1.0;
        s.a1 = 2.0 * (k * k - 1.0) / a0;
        s.a2 = (1.0 - k / q + k * k) / a0;
    }
    return stages;
}

double lufsOf(double meanSquare) {
    return meanSquare > 0.0 ? std::max(kFloorDb, -0.691 + 10.0 * std::log10(meanSquare)) : kFloorDb;
}

double percentile(std::vector<double> values, double p) {
    if (values.empty())
        return 0.0;
    std::ranges::sort(values);
    const double position = p * static_cast<double>(values.size() - 1);
    const auto low = static_cast<std::size_t>(std::floor(position));
    const auto high = std::min(values.size() - 1, low + 1);
    return values[low] + (values[high] - values[low]) * (position - static_cast<double>(low));
}

double channelMeanSquare(const juce::AudioBuffer<float>& audio, int sample) {
    double squares = 0.0;
    for (int channel = 0; channel < audio.getNumChannels(); ++channel) {
        const double value = audio.getSample(channel, sample);
        squares += value * value;
    }
    return squares / audio.getNumChannels();
}

void channelSpectrumPower(const juce::AudioBuffer<float>& audio, juce::int64 start,
                          const juce::dsp::FFT& fft, const std::vector<float>& window,
                          std::vector<float>& frame, std::vector<float>& power) {
    std::fill(power.begin(), power.end(), 0.0f);
    const auto size = static_cast<int>(window.size());
    const auto from = std::max<juce::int64>(0, -start);
    const auto to = std::min<juce::int64>(size, audio.getNumSamples() - start);
    for (int channel = 0; channel < audio.getNumChannels(); ++channel) {
        std::fill(frame.begin(), frame.end(), 0.0f);
        const auto* samples = audio.getReadPointer(channel);
        for (auto index = from; index < to; ++index)
            frame[static_cast<std::size_t>(index)] = samples[start + index] * window[index];
        fft.performFrequencyOnlyForwardTransform(frame.data(), true);
        for (std::size_t bin = 0; bin < power.size(); ++bin)
            power[bin] += frame[bin] * frame[bin];
    }
    for (auto& value : power)
        value /= static_cast<float>(audio.getNumChannels());
}

const std::array<juce::Colour, 5>& heatStops() {
    static const std::array<juce::Colour, 5> stops = {
        juce::Colour(0xff000004), juce::Colour(0xff3b0f70), juce::Colour(0xff8c2981),
        juce::Colour(0xffde4968), juce::Colour(0xfffcfdbf)};
    return stops;
}

juce::Colour heat(float t) {
    t = juce::jlimit(0.0f, 1.0f, t);
    const auto& stops = heatStops();
    const float scaled = t * static_cast<float>(stops.size() - 1);
    const int index = std::min(static_cast<int>(scaled), static_cast<int>(stops.size()) - 2);
    return stops[static_cast<std::size_t>(index)].interpolatedWith(
        stops[static_cast<std::size_t>(index + 1)], scaled - static_cast<float>(index));
}

const juce::Colour kBackground(0xff15171c);
const juce::Colour kGrid(0xff2c313a);
const juce::Colour kText(0xffd8dee9);

juce::String timeLabel(double seconds) {
    const int minutes = static_cast<int>(seconds / 60.0);
    return juce::String(minutes) + ":" +
           juce::String(seconds - minutes * 60.0, 1).paddedLeft('0', 4);
}

/// Bar lines (with numbers) when a musical axis exists, else second ticks.
void drawTimeGrid(juce::Graphics& g, const TimeAxis& axis, juce::Rectangle<int> area,
                  int labelTop) {
    if (axis.durationSeconds <= 0.0)
        return;
    const auto xOf = [&](double seconds) {
        return static_cast<float>(area.getX() + (seconds - axis.startSeconds) /
                                                    axis.durationSeconds * area.getWidth());
    };
    g.setFont(juce::FontOptions(11.0f));
    if (axis.secondsToBeat && axis.barNumberAtBeat && axis.barStartBeat) {
        const double firstBeat = axis.secondsToBeat(axis.startSeconds);
        const double lastBeat = axis.secondsToBeat(axis.startSeconds + axis.durationSeconds);
        const int firstBar = axis.barNumberAtBeat(firstBeat);
        const int lastBar = axis.barNumberAtBeat(lastBeat);
        const int labelEvery = std::max(1, (lastBar - firstBar + 23) / 24);
        // Beat positions are found by bisection on secondsToBeat, which rises with time.
        const auto secondsOfBeat = [&](double beat) {
            double lo = axis.startSeconds, hi = axis.startSeconds + axis.durationSeconds;
            for (int i = 0; i < 50; ++i) {
                const double mid = 0.5 * (lo + hi);
                (axis.secondsToBeat(mid) < beat ? lo : hi) = mid;
            }
            return 0.5 * (lo + hi);
        };
        for (int bar = firstBar; bar <= lastBar; bar += labelEvery) {
            const double beat = axis.barStartBeat(bar);
            if (beat < firstBeat || beat > lastBeat)
                continue;
            const float x = xOf(secondsOfBeat(beat));
            g.setColour(kGrid);
            g.drawVerticalLine(static_cast<int>(x), static_cast<float>(area.getY()),
                               static_cast<float>(area.getBottom()));
            g.setColour(kText.withAlpha(0.8f));
            g.drawText(juce::String(bar + 1), static_cast<int>(x) + 2, labelTop, 40, 14,
                       juce::Justification::left);
        }
        return;
    }
    const double step = axis.durationSeconds > 120 ? 10.0 : axis.durationSeconds > 30 ? 5.0 : 1.0;
    for (double t = std::ceil(axis.startSeconds / step) * step;
         t <= axis.startSeconds + axis.durationSeconds; t += step) {
        const float x = xOf(t);
        g.setColour(kGrid);
        g.drawVerticalLine(static_cast<int>(x), static_cast<float>(area.getY()),
                           static_cast<float>(area.getBottom()));
        g.setColour(kText.withAlpha(0.8f));
        g.drawText(timeLabel(t), static_cast<int>(x) + 2, labelTop, 50, 14,
                   juce::Justification::left);
    }
}

void drawMarkers(juce::Graphics& g, const TimeAxis& axis, const ImageOptions& options,
                 juce::Rectangle<int> area) {
    if (axis.durationSeconds <= 0.0)
        return;
    g.setFont(juce::FontOptions(11.0f, juce::Font::bold));
    for (const auto& [seconds, label] : options.markers) {
        const double rel = (seconds - axis.startSeconds) / axis.durationSeconds;
        if (rel < 0.0 || rel > 1.0)
            continue;
        const int x = area.getX() + static_cast<int>(rel * area.getWidth());
        g.setColour(juce::Colour(0xffffc857));
        g.drawVerticalLine(x, static_cast<float>(area.getY()),
                           static_cast<float>(area.getBottom()));
        g.drawText(label, x + 3, area.getY() + 2, 140, 14, juce::Justification::left);
    }
}

}  // namespace

double gainToDb(double gain) {
    return gain > 0.0 ? std::max(kFloorDb, 20.0 * std::log10(gain)) : kFloorDb;
}

double rounded(double value, int places) {
    if (!std::isfinite(value))
        return 0.0;
    const double scale = std::pow(10.0, places);
    return std::round(value * scale) / scale;
}

LoudnessStats measureLoudness(const juce::AudioBuffer<float>& audio, double sampleRate,
                              double seriesStepSeconds, const AnalysisCheckpoint& checkpoint) {
    LoudnessStats stats;
    stats.seriesStepSeconds = seriesStepSeconds;
    const int n = audio.getNumSamples();
    const int channels = std::min(2, audio.getNumChannels());
    if (n <= 0 || channels == 0 || sampleRate <= 0.0)
        return stats;

    // 100 ms blocks of K-weighted energy summed over channels; every window is built from them.
    const int block = std::max(1, static_cast<int>(std::round(sampleRate * 0.1)));
    const int numBlocks = n / block + (n % block != 0 ? 1 : 0);
    std::vector<double> blockEnergy(static_cast<std::size_t>(numBlocks), 0.0);
    for (int c = 0; c < channels; ++c) {
        auto filters = kWeighting(sampleRate);
        const float* data = audio.getReadPointer(c);
        for (int i = 0; i < n; ++i) {
            if (checkpoint && (i & 4095) == 0)
                checkpoint();
            const double y = filters[1].process(filters[0].process(data[i]));
            blockEnergy[static_cast<std::size_t>(i / block)] += y * y;
        }
    }
    // A mono file is reproduced on both speakers in BS.1770 practice only when told; keep
    // its single channel weight at 1, matching how meters read a mono track.
    const auto windowMeanSquare = [&](int firstBlock, int count) {
        double sum = 0.0;
        int samples = 0;
        for (int b = firstBlock; b < firstBlock + count && b < numBlocks; ++b) {
            sum += blockEnergy[static_cast<std::size_t>(b)];
            samples += (b == numBlocks - 1 && n % block != 0) ? n % block : block;
        }
        return samples > 0 ? sum / samples : 0.0;
    };

    std::vector<double> momentary;
    for (int b = 0; b + 4 <= std::max(numBlocks, 4); ++b)
        momentary.push_back(lufsOf(windowMeanSquare(b, 4)));
    std::vector<double> shortTerm;
    for (int b = 0; b + 30 <= std::max(numBlocks, 30); ++b)
        shortTerm.push_back(lufsOf(windowMeanSquare(b, 30)));

    for (double value : momentary)
        stats.momentaryMaxLufs = std::max(stats.momentaryMaxLufs, value);
    for (double value : shortTerm)
        stats.shortTermMaxLufs = std::max(stats.shortTermMaxLufs, value);

    // Integrated: 400 ms gating blocks at 75 % overlap, absolute gate -70, relative -10 LU.
    std::vector<double> gated;
    for (int b = 0; b + 4 <= std::max(numBlocks, 4); ++b) {
        const double ms = windowMeanSquare(b, 4);
        if (lufsOf(ms) > -70.0)
            gated.push_back(ms);
    }
    if (!gated.empty()) {
        const double ungated = std::accumulate(gated.begin(), gated.end(), 0.0) / gated.size();
        const double threshold = lufsOf(ungated) - 10.0;
        double sum = 0.0;
        int count = 0;
        for (double ms : gated)
            if (lufsOf(ms) > threshold) {
                sum += ms;
                ++count;
            }
        stats.integratedLufs = count > 0 ? lufsOf(sum / count) : kFloorDb;
    }

    // LRA (EBU Tech 3342): short-term values, absolute -70, relative -20 LU, P95 - P10.
    std::vector<double> lraPool;
    for (double value : shortTerm)
        if (value > -70.0)
            lraPool.push_back(value);
    if (!lraPool.empty()) {
        double energy = 0.0;
        for (double value : lraPool)
            energy += std::pow(10.0, (value + 0.691) / 10.0);
        const double relative = lufsOf(energy / lraPool.size()) - 20.0;
        std::vector<double> kept;
        for (double value : lraPool)
            if (value > relative)
                kept.push_back(value);
        if (kept.size() > 1)
            stats.loudnessRangeLu = percentile(kept, 0.95) - percentile(kept, 0.10);
    }

    const int stepBlocks = std::max(1, static_cast<int>(std::round(seriesStepSeconds * 10.0)));
    for (int b = 0; b < numBlocks; b += stepBlocks) {
        const int first = std::max(0, b - 29);
        stats.shortTermSeries.push_back(rounded(lufsOf(windowMeanSquare(first, b - first + 1)), 1));
    }
    return stats;
}

LevelStats measureLevels(const juce::AudioBuffer<float>& audio,
                         const AnalysisCheckpoint& checkpoint) {
    LevelStats stats;
    const int n = audio.getNumSamples();
    const int channels = audio.getNumChannels();
    if (n <= 0 || channels == 0)
        return stats;
    double peak = 0.0, sumSquares = 0.0;
    for (int c = 0; c < channels; ++c) {
        const float* data = audio.getReadPointer(c);
        double sum = 0.0;
        for (int i = 0; i < n; ++i) {
            if (checkpoint && (i & 4095) == 0)
                checkpoint();
            const double x = data[i];
            const double magnitude = std::abs(x);
            peak = std::max(peak, magnitude);
            sumSquares += x * x;
            sum += x;
            if (magnitude >= 0.999)
                ++stats.clippedSamples;
        }
        stats.dcOffset.push_back(sum / n);
    }
    stats.samplePeakDb = gainToDb(peak);
    stats.rmsDb = gainToDb(std::sqrt(sumSquares / (static_cast<double>(n) * channels)));
    stats.crestDb = stats.samplePeakDb - stats.rmsDb;
    if (channels >= 2) {
        const float* l = audio.getReadPointer(0);
        const float* r = audio.getReadPointer(1);
        double lr = 0, ll = 0, rr = 0;
        for (int i = 0; i < n; ++i) {
            if (checkpoint && (i & 4095) == 0)
                checkpoint();
            lr += static_cast<double>(l[i]) * r[i];
            ll += static_cast<double>(l[i]) * l[i];
            rr += static_cast<double>(r[i]) * r[i];
        }
        stats.correlation = (ll > 0 && rr > 0) ? lr / std::sqrt(ll * rr) : 1.0;
    }
    return stats;
}

std::vector<std::pair<double, double>> findSilences(const juce::AudioBuffer<float>& audio,
                                                    double sampleRate, double thresholdDb,
                                                    double minSeconds,
                                                    const AnalysisCheckpoint& checkpoint) {
    std::vector<std::pair<double, double>> regions;
    if (audio.getNumChannels() == 0 || sampleRate <= 0.0)
        return regions;
    const int samples = audio.getNumSamples();
    const int window = std::max(1, static_cast<int>(sampleRate * 0.05));
    const double threshold = std::pow(10.0, thresholdDb / 20.0);
    double start = -1.0;
    for (int i = 0; i < samples;) {
        if (checkpoint)
            checkpoint();
        const int end = i + std::min(window, samples - i);
        double sum = 0.0;
        for (auto j = i; j < end; ++j)
            sum += channelMeanSquare(audio, j);
        const bool quiet = std::sqrt(sum / static_cast<double>(end - i)) < threshold;
        const double t = static_cast<double>(i) / sampleRate;
        if (quiet && start < 0.0)
            start = t;
        if (!quiet && start >= 0.0) {
            if (t - start >= minSeconds)
                regions.emplace_back(start, t);
            start = -1.0;
        }
        i = end;
    }
    const double total = static_cast<double>(samples) / sampleRate;
    if (start >= 0.0 && total - start >= minSeconds)
        regions.emplace_back(start, total);
    return regions;
}

std::vector<Onset> detectOnsets(const juce::AudioBuffer<float>& audio, double sampleRate,
                                double sensitivity, double minIntervalSeconds,
                                const AnalysisCheckpoint& checkpoint) {
    std::vector<Onset> onsets;
    if (audio.getNumChannels() == 0 || sampleRate <= 0.0)
        return onsets;
    constexpr int order = 10;
    constexpr int size = 1 << order;
    const int hop = std::max(32, static_cast<int>(std::round(sampleRate * 0.0029)));
    const auto n = static_cast<juce::int64>(audio.getNumSamples());
    if (n < hop * 4)
        return onsets;

    // A 0.5 ms centred envelope from prefix sums: where an attack actually starts is found on
    // it, because the flux only says which analysis frame the attack fell into.
    std::vector<double> prefix(static_cast<std::size_t>(n) + 1, 0.0);
    for (int i = 0; i < n; ++i)
        prefix[static_cast<std::size_t>(i) + 1] =
            prefix[i] + std::sqrt(channelMeanSquare(audio, i));
    const auto halfWindow =
        std::max<juce::int64>(1, static_cast<juce::int64>(0.00025 * sampleRate));
    const auto envelope = [&](juce::int64 s) {
        const auto a = std::clamp<juce::int64>(s - halfWindow, 0, n);
        const auto b = std::clamp<juce::int64>(s + halfWindow, 0, n);
        return b > a ? (prefix[static_cast<std::size_t>(b)] - prefix[static_cast<std::size_t>(a)]) /
                           (b - a)
                     : 0.0;
    };

    juce::dsp::FFT fft(order);
    std::vector<float> window(size);
    for (int i = 0; i < size; ++i)
        window[static_cast<std::size_t>(i)] =
            0.5f - 0.5f * std::cos(2.0f * static_cast<float>(kPi) * i / (size - 1));
    std::vector<float> frame(size * 2);
    std::vector<float> power(size / 2 + 1);
    std::vector<float> previous(size / 2 + 1, 0.0f);
    std::vector<double> flux;
    std::vector<juce::int64> frameStart;
    // Frames start a whole window before the material so an attack at sample 0 has a quiet
    // frame before it to stand out against.
    for (juce::int64 start = -size; start + size / 2 < n; start += hop) {
        if (checkpoint)
            checkpoint();
        channelSpectrumPower(audio, start, fft, window, frame, power);
        double sum = 0.0;
        for (int k = 1; k <= size / 2; ++k) {
            const float magnitude =
                std::log1p(100.0f * std::sqrt(power[static_cast<std::size_t>(k)]));
            sum += std::max(0.0f, magnitude - previous[static_cast<std::size_t>(k)]);
            previous[static_cast<std::size_t>(k)] = magnitude;
        }
        flux.push_back(sum);
        frameStart.push_back(start);
    }
    if (flux.size() < 3)
        return onsets;

    const double maxFlux = *std::ranges::max_element(flux);
    if (maxFlux <= 0.0)
        return onsets;
    const double delta = (0.02 + 0.3 * (1.0 - juce::jlimit(0.0, 1.0, sensitivity))) * maxFlux;
    const int half = std::max(3, static_cast<int>(0.05 * sampleRate / hop));
    const auto minGap = static_cast<juce::int64>(minIntervalSeconds * sampleRate);
    juce::int64 lastOnset = -minGap - 1;
    std::vector<double> local;
    for (int i = 1; i + 1 < static_cast<int>(flux.size()); ++i) {
        if (checkpoint)
            checkpoint();
        const double value = flux[static_cast<std::size_t>(i)];
        if (value < flux[static_cast<std::size_t>(i - 1)] ||
            value < flux[static_cast<std::size_t>(i + 1)])
            continue;
        local.clear();
        for (int j = std::max(0, i - half);
             j <= std::min<int>(static_cast<int>(flux.size()) - 1, i + half); ++j)
            local.push_back(flux[static_cast<std::size_t>(j)]);
        if (value < percentile(local, 0.5) + delta)
            continue;

        // The attack is somewhere in this frame: take the envelope peak there and walk back to
        // where the rise began (20 % of the way up from the floor before it).
        const auto from = std::max<juce::int64>(0, frameStart[static_cast<std::size_t>(i)] - hop);
        const auto to =
            std::min<juce::int64>(n - 1, frameStart[static_cast<std::size_t>(i)] + size +
                                             static_cast<juce::int64>(0.01 * sampleRate));
        if (to <= from)
            continue;
        juce::int64 peakAt = from;
        double peak = -1.0;
        for (auto s = from; s <= to; ++s)
            if (const double e = envelope(s); e > peak) {
                peak = e;
                peakAt = s;
            }
        const auto floorFrom =
            std::max<juce::int64>(lastOnset > 0 ? lastOnset + halfWindow : 0,
                                  peakAt - static_cast<juce::int64>(0.03 * sampleRate));
        double floorLevel = peak;
        for (auto s = floorFrom; s <= peakAt; ++s)
            floorLevel = std::min(floorLevel, envelope(s));
        const double threshold = floorLevel + 0.2 * (peak - floorLevel);
        auto onset = peakAt;
        while (onset > floorFrom && envelope(onset - 1) > threshold)
            --onset;
        if (onset - lastOnset < minGap)
            continue;
        lastOnset = onset;

        double peakSample = 0.0;
        const auto peakEnd =
            std::min<juce::int64>(n, onset + static_cast<juce::int64>(0.05 * sampleRate));
        for (int channel = 0; channel < audio.getNumChannels(); ++channel)
            peakSample =
                std::max(peakSample,
                         static_cast<double>(audio.getMagnitude(
                             channel, static_cast<int>(onset), static_cast<int>(peakEnd - onset))));
        onsets.push_back(
            {static_cast<double>(onset) / sampleRate, value / maxFlux, gainToDb(peakSample)});
    }
    return onsets;
}

const std::vector<double>& thirdOctaveCentres() {
    static const std::vector<double> centres = {20,   25,   31.5, 40,    50,    63,    80,   100,
                                                125,  160,  200,  250,   315,   400,   500,  630,
                                                800,  1000, 1250, 1600,  2000,  2500,  3150, 4000,
                                                5000, 6300, 8000, 10000, 12500, 16000, 20000};
    return centres;
}

std::vector<double> thirdOctaveSpectrumDb(const juce::AudioBuffer<float>& audio, double sampleRate,
                                          const AnalysisCheckpoint& checkpoint) {
    const auto& centres = thirdOctaveCentres();
    std::vector<double> bandPower(centres.size(), 0.0);
    constexpr int order = 13;
    constexpr int size = 1 << order;
    if (audio.getNumSamples() == 0 || audio.getNumChannels() == 0 || sampleRate <= 0.0)
        return std::vector<double>(centres.size(), kFloorDb);

    juce::dsp::FFT fft(order);
    std::vector<float> window(size);
    double windowPower = 0.0;
    for (int i = 0; i < size; ++i) {
        window[static_cast<std::size_t>(i)] =
            0.5f - 0.5f * std::cos(2.0f * static_cast<float>(kPi) * i / (size - 1));
        windowPower += window[static_cast<std::size_t>(i)];
    }
    // At most ~1500 frames spread over the material keeps a long file inside the budget.
    const auto available = static_cast<std::size_t>(std::max(0, audio.getNumSamples() - size));
    const std::size_t frames = std::clamp<std::size_t>(available / (size / 2) + 1, 1, 1500);
    std::vector<float> frame(size * 2);
    std::vector<float> power(size / 2 + 1);
    for (std::size_t f = 0; f < frames; ++f) {
        if (checkpoint)
            checkpoint();
        const std::size_t start = frames > 1 ? available * f / (frames - 1) : 0;
        channelSpectrumPower(audio, static_cast<juce::int64>(start), fft, window, frame, power);
        for (int k = 1; k <= size / 2; ++k) {
            const double hz = k * sampleRate / size;
            for (std::size_t b = 0; b < centres.size(); ++b) {
                const double lo = centres[b] / std::pow(2.0, 1.0 / 6.0);
                const double hi = centres[b] * std::pow(2.0, 1.0 / 6.0);
                if (hz >= lo && hz < hi) {
                    bandPower[b] +=
                        2.0 * power[static_cast<std::size_t>(k)] / (windowPower * windowPower);
                    break;
                }
            }
        }
    }
    std::vector<double> db;
    for (double power : bandPower)
        db.push_back(rounded(
            power > 0.0 ? std::max(kFloorDb, 10.0 * std::log10(power / frames) + 3.01) : kFloorDb,
            1));
    return db;
}

double spectralCentroidHz(const std::vector<double>& thirdOctaveDb) {
    const auto& centres = thirdOctaveCentres();
    double weighted = 0.0, total = 0.0;
    for (std::size_t b = 0; b < centres.size() && b < thirdOctaveDb.size(); ++b) {
        const double power = std::pow(10.0, thirdOctaveDb[b] / 10.0);
        weighted += power * centres[b];
        total += power;
    }
    return total > 0.0 ? weighted / total : 0.0;
}

WaveformBuckets waveformBuckets(const juce::AudioBuffer<float>& audio, int buckets,
                                const AnalysisCheckpoint& checkpoint) {
    WaveformBuckets result;
    const int n = audio.getNumSamples();
    if (n <= 0 || buckets <= 0)
        return result;
    for (int b = 0; b < buckets; ++b) {
        if (checkpoint)
            checkpoint();
        const int from = static_cast<int>(static_cast<juce::int64>(n) * b / buckets);
        const int to =
            std::max(from + 1, static_cast<int>(static_cast<juce::int64>(n) * (b + 1) / buckets));
        double peak = 0.0, sum = 0.0;
        int count = 0;
        for (int c = 0; c < audio.getNumChannels(); ++c) {
            const float* data = audio.getReadPointer(c);
            for (int i = from; i < to && i < n; ++i) {
                peak = std::max(peak, static_cast<double>(std::abs(data[i])));
                sum += static_cast<double>(data[i]) * data[i];
                ++count;
            }
        }
        result.peakDb.push_back(rounded(gainToDb(peak), 1));
        result.rmsDb.push_back(rounded(gainToDb(count > 0 ? std::sqrt(sum / count) : 0.0), 1));
    }
    return result;
}

juce::Image renderWaveform(const juce::AudioBuffer<float>& audio, double sampleRate,
                           const TimeAxis& axis, const ImageOptions& options,
                           const AnalysisCheckpoint& checkpoint) {
    const int width = juce::jlimit(200, 4000, options.width);
    const int height = juce::jlimit(120, 2000, options.height);
    juce::Image image(juce::Image::RGB, width, height, true, juce::SoftwareImageType());
    juce::Graphics g(image);
    g.fillAll(kBackground);

    constexpr int header = 34;
    const auto plot = juce::Rectangle<int>(48, header, width - 56, height - header - 6);
    g.setColour(kText);
    g.setFont(juce::FontOptions(13.0f, juce::Font::bold));
    g.drawText(options.title, 8, 2, width - 16, 16, juce::Justification::left);
    drawTimeGrid(g, axis, plot, 18);

    const int channels = std::max(1, std::min(2, audio.getNumChannels()));
    const int n = audio.getNumSamples();
    const char* names[] = {"L", "R"};
    for (int c = 0; c < channels; ++c) {
        const auto lane = plot.withHeight(plot.getHeight() / channels)
                              .withY(plot.getY() + c * plot.getHeight() / channels)
                              .reduced(0, 3);
        const float mid = static_cast<float>(lane.getCentreY());
        const float halfHeight = lane.getHeight() * 0.5f;
        g.setColour(kGrid);
        g.drawHorizontalLine(static_cast<int>(mid), static_cast<float>(lane.getX()),
                             static_cast<float>(lane.getRight()));
        g.setFont(juce::FontOptions(10.0f));
        for (double db : {-6.0, -12.0, -24.0}) {
            const float offset = static_cast<float>(std::pow(10.0, db / 20.0)) * halfHeight;
            g.setColour(kGrid.withAlpha(0.6f));
            g.drawHorizontalLine(static_cast<int>(mid - offset), static_cast<float>(lane.getX()),
                                 static_cast<float>(lane.getRight()));
            g.setColour(kText.withAlpha(0.5f));
            g.drawText(juce::String(static_cast<int>(db)), 4, static_cast<int>(mid - offset) - 6,
                       40, 12, juce::Justification::right);
        }
        g.setColour(kText.withAlpha(0.6f));
        g.drawText(channels > 1 ? names[c] : "M", 4, lane.getY(), 20, 12,
                   juce::Justification::left);
        if (n <= 0)
            continue;
        const float* data = audio.getReadPointer(std::min(c, audio.getNumChannels() - 1));
        for (int x = 0; x < lane.getWidth(); ++x) {
            if (checkpoint)
                checkpoint();
            const int from = static_cast<int>(static_cast<juce::int64>(n) * x / lane.getWidth());
            const int to = std::max(from + 1, static_cast<int>(static_cast<juce::int64>(n) *
                                                               (x + 1) / lane.getWidth()));
            float lo = 0.0f, hi = 0.0f;
            double sum = 0.0;
            for (int i = from; i < to && i < n; ++i) {
                lo = std::min(lo, data[i]);
                hi = std::max(hi, data[i]);
                sum += static_cast<double>(data[i]) * data[i];
            }
            const auto rms = static_cast<float>(std::sqrt(sum / std::max(1, to - from)));
            const bool clipped = hi >= 0.999f || lo <= -0.999f;
            g.setColour(clipped ? juce::Colour(0xffff5252) : juce::Colour(0xff4fc3f7));
            g.drawVerticalLine(lane.getX() + x, mid - hi * halfHeight,
                               mid - lo * halfHeight + 1.0f);
            g.setColour(juce::Colour(0xffb3e5fc));
            g.drawVerticalLine(lane.getX() + x, mid - rms * halfHeight,
                               mid + rms * halfHeight + 1.0f);
        }
    }
    drawMarkers(g, axis, options, plot);
    juce::ignoreUnused(sampleRate);
    return image;
}

juce::Image renderSpectrogram(const juce::AudioBuffer<float>& audio, double sampleRate,
                              const TimeAxis& axis, const ImageOptions& options,
                              const AnalysisCheckpoint& checkpoint) {
    const int width = juce::jlimit(200, 4000, options.width);
    const int height = juce::jlimit(120, 2000, options.height);
    juce::Image image(juce::Image::RGB, width, height, true, juce::SoftwareImageType());
    juce::Graphics g(image);
    g.fillAll(kBackground);
    constexpr int header = 34;
    const auto plot = juce::Rectangle<int>(48, header, width - 56, height - header - 6);
    g.setColour(kText);
    g.setFont(juce::FontOptions(13.0f, juce::Font::bold));
    g.drawText(options.title, 8, 2, width - 16, 16, juce::Justification::left);

    constexpr int order = 12;
    constexpr int size = 1 << order;
    const double maxHz = std::min(20000.0, sampleRate / 2.0);
    const double minHz = 20.0;
    std::vector<std::vector<float>> columns(static_cast<std::size_t>(plot.getWidth()));
    float loudest = -200.0f;
    if (audio.getNumSamples() > 0 && audio.getNumChannels() > 0 && maxHz > minHz) {
        juce::dsp::FFT fft(order);
        std::vector<float> window(size), frame(size * 2);
        std::vector<float> power(size / 2 + 1);
        double windowSum = 0.0;
        for (int i = 0; i < size; ++i) {
            window[static_cast<std::size_t>(i)] =
                0.5f - 0.5f * std::cos(2.0f * static_cast<float>(kPi) * i / (size - 1));
            windowSum += window[static_cast<std::size_t>(i)];
        }
        for (int x = 0; x < plot.getWidth(); ++x) {
            if (checkpoint)
                checkpoint();
            const auto centre =
                static_cast<juce::int64>((x + 0.5) / plot.getWidth() * audio.getNumSamples());
            const auto start = centre - size / 2;
            channelSpectrumPower(audio, start, fft, window, frame, power);
            auto& column = columns[static_cast<std::size_t>(x)];
            column.resize(static_cast<std::size_t>(plot.getHeight()));
            for (int y = 0; y < plot.getHeight(); ++y) {
                const double top = 1.0 - static_cast<double>(y) / plot.getHeight();
                const double bottom = 1.0 - static_cast<double>(y + 1) / plot.getHeight();
                const double hzHi = minHz * std::pow(maxHz / minHz, top);
                const double hzLo = minHz * std::pow(maxHz / minHz, bottom);
                const int kLo = std::max(1, static_cast<int>(hzLo * size / sampleRate));
                const int kHi =
                    std::max(kLo, std::min(size / 2, static_cast<int>(hzHi * size / sampleRate)));
                float peakPower = 0.0f;
                for (int k = kLo; k <= kHi; ++k)
                    peakPower = std::max(peakPower, power[static_cast<std::size_t>(k)]);
                const auto db =
                    static_cast<float>(gainToDb(2.0 * std::sqrt(peakPower) / windowSum));
                column[static_cast<std::size_t>(y)] = db;
                loudest = std::max(loudest, db);
            }
        }
    }
    constexpr float range = 90.0f;
    for (int x = 0; x < plot.getWidth(); ++x) {
        if (checkpoint)
            checkpoint();
        const auto& column = columns[static_cast<std::size_t>(x)];
        for (int y = 0; y < static_cast<int>(column.size()); ++y)
            image.setPixelAt(
                plot.getX() + x, plot.getY() + y,
                heat((column[static_cast<std::size_t>(y)] - (loudest - range)) / range));
    }
    g.setFont(juce::FontOptions(10.0f));
    for (double hz : {50.0, 100.0, 200.0, 500.0, 1000.0, 2000.0, 5000.0, 10000.0}) {
        if (hz > maxHz)
            continue;
        const double rel = std::log(hz / minHz) / std::log(maxHz / minHz);
        const int y = plot.getBottom() - static_cast<int>(rel * plot.getHeight());
        g.setColour(juce::Colours::white.withAlpha(0.15f));
        g.drawHorizontalLine(y, static_cast<float>(plot.getX()),
                             static_cast<float>(plot.getRight()));
        g.setColour(kText.withAlpha(0.7f));
        g.drawText(hz >= 1000 ? juce::String(hz / 1000, 0) + "k"
                              : juce::String(static_cast<int>(hz)),
                   2, y - 6, 42, 12, juce::Justification::right);
    }
    drawTimeGrid(g, axis, plot, 18);
    drawMarkers(g, axis, options, plot);
    return image;
}

juce::var encodeImage(const juce::Image& image, const juce::File& file, float jpegQuality,
                      bool includeData) {
    juce::MemoryOutputStream bytes;
    const bool jpeg = jpegQuality > 0.0f;
    if (includeData || file != juce::File()) {
        if (jpeg) {
            juce::JPEGImageFormat format;
            format.setQuality(jpegQuality);
            format.writeImageToStream(image, bytes);
        } else {
            juce::PNGImageFormat format;
            format.writeImageToStream(image, bytes);
        }
    }
    auto* object = new juce::DynamicObject();
    object->setProperty("mimeType", jpeg ? "image/jpeg" : "image/png");
    object->setProperty("width", image.getWidth());
    object->setProperty("height", image.getHeight());
    object->setProperty("data", includeData
                                    ? juce::Base64::toBase64(bytes.getData(), bytes.getDataSize())
                                    : juce::String());
    juce::String path;
    if (file != juce::File()) {
        file.getParentDirectory().createDirectory();
        if (file.replaceWithData(bytes.getData(), bytes.getDataSize()))
            path = file.getFullPathName();
    }
    object->setProperty("path", path);
    return object;
}

juce::File snapshotDirectory() {
    auto directory = paths::dataDir().getChildFile("AI Snapshots");
    directory.createDirectory();
    return directory;
}

juce::var imagePayload(const juce::Image& image, const juce::String& stem, const juce::var& input,
                       float jpegQuality) {
    const bool includeData = static_cast<bool>(input.getProperty("includeImageData", true));
    if (static_cast<bool>(input.getProperty("persist", false))) {
        static std::mutex snapshotMutex;
        const std::scoped_lock lock(snapshotMutex);
        const auto directory = snapshotDirectory();
        std::vector<juce::File> snapshots;
        for (const auto& candidate :
             directory.findChildFiles(juce::File::findFiles, false, "magda-ai-*"))
            if (candidate.hasFileExtension(".png;.jpg"))
                snapshots.push_back(candidate);
        constexpr std::size_t limit = 128;
        if (snapshots.size() >= limit) {
            std::ranges::sort(snapshots, {}, &juce::File::getLastModificationTime);
            for (std::size_t i = 0; i <= snapshots.size() - limit; ++i)
                snapshots[i].deleteFile();
        }
        const auto file =
            directory.getChildFile("magda-ai-" + stem + "-" + juce::Uuid().toString() +
                                   (jpegQuality > 0.0f ? ".jpg" : ".png"));
        return encodeImage(image, file, jpegQuality, includeData);
    }
    return encodeImage(image, juce::File(), jpegQuality, includeData);
}

}  // namespace magda::remote::ai
