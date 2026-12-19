// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ai_listening.hpp"

#include <juce_dsp/juce_dsp.h>

#include <algorithm>
#include <cmath>
#include <numeric>

namespace magda::remote::listening {
namespace {

constexpr double kPi = 3.14159265358979323846;

/// Low-passed and linearly resampled to targetRate; a 63-tap windowed sinc keeps aliasing out.
std::vector<float> resample(const std::vector<float>& in, double rate, double targetRate) {
    if (rate <= targetRate * 1.01)
        return in;
    constexpr int taps = 63;
    const double cutoff = 0.45 * targetRate / rate;
    std::vector<double> kernel(taps);
    double sum = 0.0;
    for (int i = 0; i < taps; ++i) {
        const double x = i - (taps - 1) / 2.0;
        const double sinc = x == 0.0 ? 2.0 * cutoff : std::sin(2.0 * kPi * cutoff * x) / (kPi * x);
        const double window = 0.54 - 0.46 * std::cos(2.0 * kPi * i / (taps - 1));
        kernel[static_cast<std::size_t>(i)] = sinc * window;
        sum += kernel[static_cast<std::size_t>(i)];
    }
    for (auto& k : kernel)
        k /= sum;
    const double step = rate / targetRate;
    const auto outLength = static_cast<std::size_t>(in.size() / step);
    std::vector<float> out(outLength);
    const auto n = static_cast<long long>(in.size());
    for (std::size_t o = 0; o < outLength; ++o) {
        const double centre = o * step;
        const auto base = static_cast<long long>(centre);
        double acc = 0.0;
        for (int i = 0; i < taps; ++i) {
            const auto at = base + i - (taps - 1) / 2;
            if (at >= 0 && at < n)
                acc += kernel[static_cast<std::size_t>(i)] * in[static_cast<std::size_t>(at)];
        }
        out[o] = static_cast<float>(acc);
    }
    return out;
}

double median(std::vector<double> values) {
    if (values.empty())
        return 0.0;
    std::ranges::sort(values);
    return values[values.size() / 2];
}

int nextPow2Order(int value) {
    int order = 0;
    while ((1 << order) < value)
        ++order;
    return order;
}

}  // namespace

std::string noteName(int midi) {
    static const char* names[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    const int pc = ((midi % 12) + 12) % 12;
    return std::string(names[pc]) + std::to_string(midi / 12 - 1);
}

std::vector<PitchFrame> trackPitch(const std::vector<float>& monoIn, double rateIn, double minHz,
                                   double maxHz, double referenceHz) {
    juce::ignoreUnused(referenceHz);
    // 16 kHz is plenty for fundamentals up to ~1.5 kHz and makes long takes affordable.
    const double rate = std::min(rateIn, 16000.0);
    const auto mono = resample(monoIn, rateIn, rate);
    const int maxLag = static_cast<int>(std::ceil(rate / std::max(20.0, minHz)));
    const int minLag =
        std::max(2, static_cast<int>(std::floor(rate / std::max(minHz + 1.0, maxHz))));
    const int half = maxLag + 2;  // summation length N
    const int window = 2 * half;  // frame = N + max lag
    const int hop = std::max(1, static_cast<int>(rate * 0.005));
    const int order = nextPow2Order(window * 2);
    const int size = 1 << order;
    std::vector<PitchFrame> frames;
    if (static_cast<int>(mono.size()) < window)
        return frames;

    juce::dsp::FFT fft(order);
    std::vector<float> a(static_cast<std::size_t>(size * 2)), b(static_cast<std::size_t>(size * 2));
    std::vector<double> diff(static_cast<std::size_t>(maxLag + 1)),
        cmnd(static_cast<std::size_t>(maxLag + 1));
    std::vector<double> prefix(static_cast<std::size_t>(window + 1));
    for (std::size_t start = 0; start + static_cast<std::size_t>(window) <= mono.size();
         start += static_cast<std::size_t>(hop)) {
        const float* x = mono.data() + start;
        double energy = 0.0;
        prefix[0] = 0.0;
        for (int i = 0; i < window; ++i) {
            prefix[static_cast<std::size_t>(i + 1)] =
                prefix[static_cast<std::size_t>(i)] + static_cast<double>(x[i]) * x[i];
            if (i < half)
                energy += static_cast<double>(x[i]) * x[i];
        }
        PitchFrame frame;
        frame.seconds = (static_cast<double>(start) + half * 0.5) / rate;
        const double rms = std::sqrt(energy / half);
        if (rms < 0.003) {  // about -50 dBFS: nothing to pitch
            frames.push_back(frame);
            continue;
        }
        // Cross-correlation of the first N samples against the frame, by FFT.
        std::fill(a.begin(), a.end(), 0.0f);
        std::fill(b.begin(), b.end(), 0.0f);
        for (int i = 0; i < half; ++i)
            a[static_cast<std::size_t>(i)] = x[i];
        for (int i = 0; i < window; ++i)
            b[static_cast<std::size_t>(i)] = x[i];
        fft.performRealOnlyForwardTransform(a.data(), true);
        fft.performRealOnlyForwardTransform(b.data(), true);
        for (int k = 0; k <= size / 2; ++k) {
            const auto re = static_cast<std::size_t>(2 * k), im = re + 1;
            const float ar = a[re], ai = a[im], br = b[re], bi = b[im];
            a[re] = ar * br + ai * bi;  // conj(A) * B
            a[im] = ar * bi - ai * br;
        }
        fft.performRealOnlyInverseTransform(a.data());
        diff[0] = 0.0;
        double running = 0.0;
        for (int tau = 1; tau <= maxLag; ++tau) {
            const double shifted = prefix[static_cast<std::size_t>(tau + half)] -
                                   prefix[static_cast<std::size_t>(tau)];
            diff[static_cast<std::size_t>(tau)] =
                energy + shifted - 2.0 * a[static_cast<std::size_t>(tau)];
            running += diff[static_cast<std::size_t>(tau)];
            cmnd[static_cast<std::size_t>(tau)] =
                running > 0.0 ? diff[static_cast<std::size_t>(tau)] * tau / running : 1.0;
        }
        int best = -1;
        for (int tau = minLag; tau < maxLag; ++tau) {
            if (cmnd[static_cast<std::size_t>(tau)] < 0.15) {
                while (tau + 1 < maxLag && cmnd[static_cast<std::size_t>(tau + 1)] <
                                               cmnd[static_cast<std::size_t>(tau)])
                    ++tau;
                best = tau;
                break;
            }
        }
        if (best < 0) {
            frames.push_back(frame);
            continue;
        }
        const double y0 = cmnd[static_cast<std::size_t>(best - 1)],
                     y1 = cmnd[static_cast<std::size_t>(best)],
                     y2 = cmnd[static_cast<std::size_t>(best + 1)];
        const double denom = y0 - 2.0 * y1 + y2;
        const double shift = std::abs(denom) > 1e-12 ? 0.5 * (y0 - y2) / denom : 0.0;
        const double period = best + std::clamp(shift, -0.5, 0.5);
        frame.hz = rate / period;
        frame.clarity = std::clamp(1.0 - y1, 0.0, 1.0);
        if (frame.hz < minHz * 0.95 || frame.hz > maxHz * 1.05)
            frame.hz = 0.0;
        frames.push_back(frame);
    }
    return frames;
}

std::vector<PitchNote> segmentNotes(const std::vector<PitchFrame>& frames, double referenceHz,
                                    double minNoteSeconds) {
    std::vector<PitchNote> notes;
    const auto toMidi = [referenceHz](double hz) {
        return 69.0 + 12.0 * std::log2(hz / referenceHz);
    };
    std::vector<double> current;
    std::vector<double> clarity;
    double start = 0.0, last = 0.0;
    int gap = 0;
    const auto flush = [&] {
        if (!current.empty() && last - start >= minNoteSeconds) {
            const double centre = median(current);
            PitchNote note;
            note.start = start;
            note.end = last;
            note.midi = static_cast<int>(std::lround(centre));
            note.cents = (centre - note.midi) * 100.0;
            note.hz = referenceHz * std::pow(2.0, (centre - 69.0) / 12.0);
            double var = 0.0;
            for (double m : current)
                var += (m - centre) * (m - centre);
            note.centsSpread = std::sqrt(var / current.size()) * 100.0;
            note.clarity = std::accumulate(clarity.begin(), clarity.end(), 0.0) / clarity.size();
            notes.push_back(note);
        }
        current.clear();
        clarity.clear();
    };
    for (const auto& frame : frames) {
        if (frame.hz <= 0.0) {
            if (++gap > 3)
                flush();
            continue;
        }
        const double m = toMidi(frame.hz);
        if (!current.empty() && std::abs(m - median(current)) > 0.7)
            flush();
        if (current.empty())
            start = frame.seconds;
        current.push_back(m);
        clarity.push_back(frame.clarity);
        last = frame.seconds;
        gap = 0;
    }
    flush();
    return notes;
}

TempoEstimate estimateTempo(const std::vector<float>& monoIn, double rateIn, double minBpm,
                            double maxBpm) {
    TempoEstimate result;
    const double rate = std::min(rateIn, 22050.0);
    const auto mono = resample(monoIn, rateIn, rate);
    constexpr int order = 10;
    constexpr int size = 1 << order;
    const int hop = static_cast<int>(rate * 0.01);  // 10 ms onset-strength resolution
    if (static_cast<int>(mono.size()) < size * 4)
        return result;
    juce::dsp::FFT fft(order);
    std::vector<float> frame(size * 2), previous(size / 2 + 1, 0.0f), window(size);
    for (int i = 0; i < size; ++i)
        window[static_cast<std::size_t>(i)] =
            0.5f - 0.5f * std::cos(2.0f * static_cast<float>(kPi) * i / (size - 1));
    std::vector<double> flux;
    for (std::size_t s = 0; s + size <= mono.size(); s += static_cast<std::size_t>(hop)) {
        std::fill(frame.begin(), frame.end(), 0.0f);
        for (int i = 0; i < size; ++i)
            frame[static_cast<std::size_t>(i)] =
                mono[s + static_cast<std::size_t>(i)] * window[static_cast<std::size_t>(i)];
        fft.performFrequencyOnlyForwardTransform(frame.data(), true);
        double sum = 0.0;
        for (int k = 1; k <= size / 2; ++k) {
            const float mag = std::log1p(100.0f * frame[static_cast<std::size_t>(k)]);
            sum += std::max(0.0f, mag - previous[static_cast<std::size_t>(k)]);
            previous[static_cast<std::size_t>(k)] = mag;
        }
        flux.push_back(sum);
    }
    // Remove the slow trend so the autocorrelation sees pulses, not loudness.
    std::vector<double> onset(flux.size());
    for (std::size_t i = 0; i < flux.size(); ++i) {
        const auto from = i >= 20 ? i - 20 : 0;
        const auto to = std::min(flux.size(), i + 21);
        double mean = 0.0;
        for (auto j = from; j < to; ++j)
            mean += flux[j];
        mean /= static_cast<double>(to - from);
        onset[i] = std::max(0.0, flux[i] - mean);
    }
    const double framesPerSecond = rate / hop;
    const int minLag = static_cast<int>(std::floor(60.0 * framesPerSecond / maxBpm));
    const int maxLag = static_cast<int>(std::ceil(60.0 * framesPerSecond / minBpm));
    std::vector<double> score(static_cast<std::size_t>(maxLag + 2), 0.0);
    for (int lag = minLag; lag <= maxLag + 1 && lag < static_cast<int>(onset.size()); ++lag) {
        double acc = 0.0;
        for (std::size_t i = static_cast<std::size_t>(lag); i < onset.size(); ++i)
            acc += onset[i] * onset[i - static_cast<std::size_t>(lag)];
        // Mild preference for the 80-160 BPM region where most music is counted.
        const double bpm = 60.0 * framesPerSecond / lag;
        const double prior = std::exp(-0.5 * std::pow(std::log2(bpm / 115.0) / 0.9, 2.0));
        score[static_cast<std::size_t>(lag)] =
            acc / static_cast<double>(onset.size() - lag) * (0.6 + 0.4 * prior);
    }
    int best = minLag;
    for (int lag = minLag; lag <= maxLag; ++lag)
        if (score[static_cast<std::size_t>(lag)] > score[static_cast<std::size_t>(best)])
            best = lag;
    if (score[static_cast<std::size_t>(best)] <= 0.0)
        return result;
    double refined = best;
    if (best > minLag && best < maxLag) {
        const double y0 = score[static_cast<std::size_t>(best - 1)],
                     y1 = score[static_cast<std::size_t>(best)],
                     y2 = score[static_cast<std::size_t>(best + 1)];
        const double denom = y0 - 2.0 * y1 + y2;
        if (std::abs(denom) > 1e-12)
            refined += std::clamp(0.5 * (y0 - y2) / denom, -0.5, 0.5);
    }
    result.bpm = 60.0 * framesPerSecond / refined;
    std::vector<double> ordered(score.begin() + minLag, score.begin() + maxLag + 1);
    const double mean = std::accumulate(ordered.begin(), ordered.end(), 0.0) / ordered.size();
    result.confidence = std::clamp((score[static_cast<std::size_t>(best)] - mean) /
                                       std::max(1e-12, score[static_cast<std::size_t>(best)]),
                                   0.0, 1.0);
    // Local maxima as alternative readings (double/half time and the like).
    std::vector<std::pair<double, double>> peaks;
    for (int lag = minLag + 1; lag < maxLag; ++lag)
        if (score[static_cast<std::size_t>(lag)] > score[static_cast<std::size_t>(lag - 1)] &&
            score[static_cast<std::size_t>(lag)] >= score[static_cast<std::size_t>(lag + 1)])
            peaks.emplace_back(60.0 * framesPerSecond / lag,
                               score[static_cast<std::size_t>(lag)] /
                                   score[static_cast<std::size_t>(best)]);
    std::ranges::sort(peaks, [](const auto& x, const auto& y) { return x.second > y.second; });
    if (peaks.size() > 4)
        peaks.resize(4);
    result.candidates = peaks;
    // Phase on a 1 ms amplitude-rise curve rather than the FFT frames, whose position inside a
    // window biases where an attack seems to be by tens of milliseconds.
    const auto block = std::max<std::size_t>(1, static_cast<std::size_t>(rate / 1000.0));
    std::vector<double> envelope(mono.size() / block, 0.0);
    for (std::size_t b = 0; b < envelope.size(); ++b)
        for (std::size_t i = 0; i < block; ++i)
            envelope[b] += std::abs(mono[b * block + i]);
    std::vector<double> rise(envelope.size(), 0.0);
    for (std::size_t b = 3; b < envelope.size(); ++b) {
        const double now = envelope[b] + envelope[b - 1];
        const double before = envelope[b - 2] + envelope[b - 3];
        rise[b - 1] = std::max(0.0, now - before);  // centred on the step between the pairs
    }
    // Period and phase together: a period a fraction off drifts the comb over a long take and
    // pulls a phase-only fit tens of milliseconds away. +-1.5 % around the estimate, 0.05 % steps.
    const double blockSeconds = static_cast<double>(block) / rate;
    const double coarse = 60.0 / result.bpm / blockSeconds;
    double bestScore = -1.0, bestPeriod = coarse;
    for (int step = -30; step <= 30; ++step) {
        const double periodBlocks = coarse * (1.0 + step * 0.0005);
        for (int phase = 0; phase < static_cast<int>(periodBlocks); ++phase) {
            double acc = 0.0;
            for (double t = phase; t < rise.size(); t += periodBlocks)
                acc += rise[static_cast<std::size_t>(t)];
            if (acc > bestScore) {
                bestScore = acc;
                bestPeriod = periodBlocks;
                result.firstBeatSeconds = phase * blockSeconds;
            }
        }
    }
    result.bpm = 60.0 / (bestPeriod * blockSeconds);
    return result;
}

KeyEstimate estimateKey(const std::vector<float>& monoIn, double rateIn) {
    KeyEstimate result;
    const double rate = std::min(rateIn, 11025.0);
    const auto mono = resample(monoIn, rateIn, rate);
    constexpr int order = 13;
    constexpr int size = 1 << order;
    if (static_cast<int>(mono.size()) < size)
        return result;
    juce::dsp::FFT fft(order);
    std::vector<float> frame(size * 2), window(size);
    for (int i = 0; i < size; ++i)
        window[static_cast<std::size_t>(i)] =
            0.5f - 0.5f * std::cos(2.0f * static_cast<float>(kPi) * i / (size - 1));
    std::array<double, 12> chroma{};
    const std::size_t hop = size / 2;
    const std::size_t frames = std::min<std::size_t>((mono.size() - size) / hop + 1, 2000);
    const std::size_t stride = std::max<std::size_t>(1, ((mono.size() - size) / hop + 1) / frames);
    for (std::size_t f = 0; f < frames; ++f) {
        const std::size_t s = f * stride * hop;
        if (s + size > mono.size())
            break;
        std::fill(frame.begin(), frame.end(), 0.0f);
        for (int i = 0; i < size; ++i)
            frame[static_cast<std::size_t>(i)] =
                mono[s + static_cast<std::size_t>(i)] * window[static_cast<std::size_t>(i)];
        fft.performFrequencyOnlyForwardTransform(frame.data(), true);
        std::array<double, 12> local{};
        for (int k = 1; k <= size / 2; ++k) {
            const double hz = k * rate / size;
            if (hz < 55.0 || hz > 5000.0)
                continue;
            const double midi = 69.0 + 12.0 * std::log2(hz / 440.0);
            const int pc = ((static_cast<int>(std::lround(midi)) % 12) + 12) % 12;
            const double mag = frame[static_cast<std::size_t>(k)];
            local[static_cast<std::size_t>(pc)] += mag * mag;
        }
        // Each frame counts as much as any other, so a loud passage cannot outvote the song.
        const double total = std::accumulate(local.begin(), local.end(), 0.0);
        if (total > 0.0)
            for (int pc = 0; pc < 12; ++pc)
                chroma[static_cast<std::size_t>(pc)] +=
                    std::sqrt(local[static_cast<std::size_t>(pc)] / total);
    }
    const double top = *std::ranges::max_element(chroma);
    if (top <= 0.0)
        return result;
    for (auto& c : chroma)
        c /= top;
    result.chroma = chroma;

    static constexpr std::array<double, 12> major = {6.35, 2.23, 3.48, 2.33, 4.38, 4.09,
                                                     2.52, 5.19, 2.39, 3.66, 2.29, 2.88};
    static constexpr std::array<double, 12> minor = {6.33, 2.68, 3.52, 5.38, 2.60, 3.53,
                                                     2.54, 4.75, 3.98, 2.69, 3.34, 3.17};
    static const char* names[] = {"C", "C#", "D", "Eb", "E", "F", "F#", "G", "Ab", "A", "Bb", "B"};
    const auto correlate = [&chroma](const std::array<double, 12>& profile, int tonic) {
        double mx = 0, my = 0;
        for (int i = 0; i < 12; ++i) {
            mx += chroma[static_cast<std::size_t>((i + tonic) % 12)];
            my += profile[static_cast<std::size_t>(i)];
        }
        mx /= 12;
        my /= 12;
        double num = 0, dx = 0, dy = 0;
        for (int i = 0; i < 12; ++i) {
            const double x = chroma[static_cast<std::size_t>((i + tonic) % 12)] - mx;
            const double y = profile[static_cast<std::size_t>(i)] - my;
            num += x * y;
            dx += x * x;
            dy += y * y;
        }
        return dx > 0 && dy > 0 ? num / std::sqrt(dx * dy) : 0.0;
    };
    std::vector<std::pair<std::string, double>> all;
    for (int tonic = 0; tonic < 12; ++tonic) {
        all.emplace_back(std::string(names[tonic]) + " major", correlate(major, tonic));
        all.emplace_back(std::string(names[tonic]) + " minor", correlate(minor, tonic));
    }
    std::ranges::sort(all, [](const auto& x, const auto& y) { return x.second > y.second; });
    result.key = all.front().first;
    result.confidence = std::clamp(all.front().second - all[1].second, 0.0, 1.0) * 5.0;
    result.confidence = std::min(1.0, result.confidence);
    all.resize(5);
    result.ranking = all;
    return result;
}

}  // namespace magda::remote::listening
