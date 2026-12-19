// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

// The AI "eyes and ears": operations that let a client see what is in the project the way an
// engineer does - where every clip and its source sit, what the audio looks and measures like,
// what a parameter value means - plus song-section markers.

#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_gui_basics/juce_gui_basics.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <vector>

#include "../audio/DeviceParameterList.hpp"
#include "../audio/DeviceParameterDisplayTextProvider.hpp"
#include "../audio/CompService.hpp"
#include "../audio/AudioThumbnailManager.hpp"
#include "../audio/WaveformPeakCache.hpp"
#include "../audio/analysis/MixAnalysisInput.hpp"
#include "../audio/analysis/OfflineMixAnalysis.hpp"
#include "../core/ClipInfo.hpp"
#include "../core/ClipManager.hpp"
#include "../core/DeviceInfo.hpp"
#include "../core/MixAnalysisService.hpp"
#include "../core/ParameterUtils.hpp"
#include "../core/TempoMap.hpp"
#include "../core/TrackInfo.hpp"
#include "../core/TrackManager.hpp"
#include "../core/WarpMarkerCommands.hpp"
#include "../engine/AudioEngine.hpp"
#include "../project/ProjectInfo.hpp"
#include "../project/ProjectManager.hpp"
#include "../project/serialization/ProjectSerializer.hpp"
#include "../ui/state/TimelineController.hpp"
#include "../ui/windows/MainWindow.hpp"
#include "ai_audio_analysis.hpp"
#include "automation_api.hpp"
#include "clip_api.hpp"
#include "device_api.hpp"
#include "magda_api.hpp"
#include "plugin_api.hpp"
#include "project_api.hpp"
#include "remote_engine_jobs.hpp"
#include "remote_handlers.hpp"
#include "remote_bar_position.hpp"
#include "remote_jobs.hpp"
#include "track_api.hpp"
#include "undo_api.hpp"

// Last, so its macros cannot reach the headers above.
#if JUCE_WINDOWS
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
#endif

namespace magda::remote::handlers {
namespace {

using ai::rounded;

constexpr double kMaxAnalysisSeconds = 15.0 * 60.0;
constexpr int kMaxAnalysisFrames = 16 * 1024 * 1024;
ai::AnalysisCheckpoint analysisCheckpoint(const RequestContext& context) {
    if (!context.cancellation.stop_possible() && !context.deadline)
        return {};
    return [cancellation = context.cancellation, deadline = context.deadline] {
        if (cancellation.stop_requested() || (deadline && std::chrono::steady_clock::now() > *deadline))
            throw std::runtime_error("audio analysis interrupted");
    };
}

juce::var object() {
    return {new juce::DynamicObject()};
}

void put(juce::var& target, const char* name, const juce::var& value) {
    if (auto* dynamic = target.getDynamicObject())
        dynamic->setProperty(juce::Identifier(name), value);
}

bool has(const juce::var& input, const char* name) {
    return input.getDynamicObject() != nullptr && input.getDynamicObject()->hasProperty(name);
}

juce::var numbers(const std::vector<double>& values, int places) {
    juce::Array<juce::var> array;
    for (double value : values)
        array.add(rounded(value, places));
    return array;
}

double beatsPerBar(MagdaApi& api) {
    const auto& info = api.project().getCurrentProjectInfo();
    return std::max(0.25, info.beatsPerBar());
}

TempoMap::BarPosition barPosition(MagdaApi& api, double beat) {
    const int denominator = std::max(1, api.project().getCurrentProjectInfo().timeSignatureDenominator);
    return barAtBeat(api.project().tempoMap(), beat, beatsPerBar(api), denominator);
}

double startOfBar(MagdaApi& api, int bar) {
    if (const auto* map = api.project().tempoMap())
        if (const auto beat = map->barStartBeat(bar))
            return *beat;
    return bar * beatsPerBar(api);
}

juce::String barsBeats(MagdaApi& api, double beat) {
    const int denominator = std::max(1, api.project().getCurrentProjectInfo().timeSignatureDenominator);
    return formatBarAtBeat(api.project().tempoMap(), beat, beatsPerBar(api), denominator);
}

double secondsAtBeat(MagdaApi& api, double beat) {
    if (const auto* tempo = api.project().tempoMap())
        return tempo->beatToTime(beat);
    const double bpm = api.project().getCurrentProjectInfo().tempo;
    return beat * 60.0 / std::max(1.0, bpm);
}

double beatAtSeconds(MagdaApi& api, double seconds) {
    if (const auto* tempo = api.project().tempoMap())
        return tempo->timeToBeat(seconds);
    const double bpm = api.project().getCurrentProjectInfo().tempo;
    return seconds * std::max(1.0, bpm) / 60.0;
}

/// The same position in every unit a client might think in.
juce::var position(MagdaApi& api, double beat) {
    auto result = object();
    put(result, "beat", rounded(beat, 4));
    put(result, "bar", barsBeats(api, beat));
    put(result, "seconds", rounded(secondsAtBeat(api, beat), 4));
    return result;
}

juce::String trackTypeName(TrackType type) {
    switch (type) {
        case TrackType::Media: return "media";
        case TrackType::Group: return "group";
        case TrackType::Aux: return "aux";
        case TrackType::Master: return "master";
        case TrackType::MultiOut: return "multi_out";
        case TrackType::Chord: return "chord";
        case TrackType::Pad: return "pad";
        case TrackType::Separator: return "separator";
    }
    return "media";
}

// ---------------------------------------------------------------------------
// Clip -> audio, the way the clip plays it
// ---------------------------------------------------------------------------

/// The timeline beat that plays @p seconds of @p event (unlooped), as the speech analysis maps it.
double beatOf(const ClipInfo& clip, const AudioEvent& event, double seconds, double bpm) {
    return clip.placement.startBeat + event.startBeat +
           event.sourceInstantToTimelineBeats(seconds, bpm) -
           event.sourceInstantToTimelineBeats(event.anchorSeconds(), bpm);
}

double sourceSecondsAt(const ClipInfo& clip, const AudioEvent& event, double beat, double bpm,
                       double duration) {
    double low = 0.0, high = duration;
    if (beatOf(clip, event, low, bpm) >= beat)
        return low;
    if (beatOf(clip, event, high, bpm) <= beat)
        return high;
    for (int i = 0; i < 60; ++i) {
        const double middle = 0.5 * (low + high);
        (beatOf(clip, event, middle, bpm) < beat ? low : high) = middle;
    }
    return 0.5 * (low + high);
}

struct AnalysisTimeline {
    std::shared_ptr<const TempoMap> map;
    double bpm = 120.0;
    double barLength = 4.0;
    int denominator = 4;

    double secondsAt(double beat) const {
        return map ? map->beatToTime(beat) : beat * 60.0 / bpm;
    }
    double beatAt(double seconds) const {
        return map ? map->timeToBeat(seconds) : seconds * bpm / 60.0;
    }
    TempoMap::BarPosition barAt(double beat) const {
        return barAtBeat(map.get(), beat, barLength, denominator);
    }
    double barStart(int bar) const {
        if (map)
            if (const auto beat = map->barStartBeat(bar))
                return *beat;
        return bar * barLength;
    }
    juce::String barText(double beat) const {
        return formatBarAtBeat(map.get(), beat, barLength, denominator);
    }
    juce::var positionAt(double beat) const {
        auto result = object();
        put(result, "beat", rounded(beat, 4));
        put(result, "bar", barText(beat));
        put(result, "seconds", rounded(secondsAt(beat), 4));
        return result;
    }
};

AnalysisTimeline captureAnalysisTimeline(MagdaApi& api) {
    const auto& info = api.project().getCurrentProjectInfo();
    AnalysisTimeline timeline;
    if (const auto* map = api.project().tempoMap())
        timeline.map = map->snapshot();
    timeline.bpm = std::max(1.0, info.tempo);
    timeline.barLength = std::max(0.25, info.beatsPerBar());
    timeline.denominator = std::max(1, info.timeSignatureDenominator);
    return timeline;
}

struct ClipAlignment {
    ClipId id;
    double anchorBeat;
    double anchorSeconds;
    double beatsPerSecond;
    double duration;

    double sourceAt(double beat) const {
        return std::clamp(anchorSeconds + (beat - anchorBeat) / beatsPerSecond, 0.0, duration);
    }
};

struct LoadedAudio {
    ai::AnalysisCheckpoint checkpoint;
    juce::AudioBuffer<float> audio;
    double sampleRate = 0.0;
    std::shared_ptr<const AnalysisTimeline> timeline;
    std::optional<ClipAlignment> alignment;
    std::vector<std::pair<double, juce::String>> markers;
    double startSeconds = 0.0;  ///< timeline seconds (clip) or file seconds (file)
    double startBeat = 0.0;
    double endBeat = 0.0;
    juce::String label;
    juce::var describe;  ///< what was loaded, echoed back to the client
};

juce::AudioFormatManager& formats() {
    static juce::AudioFormatManager manager;
    static const bool registered = (manager.registerBasicFormats(), true);
    juce::ignoreUnused(registered);
    return manager;
}

/// Reads [from, to) seconds of @p file, resampled to @p length samples at its own channel count.
bool readStretch(juce::AudioFormatReader& reader, double from, double to, int length,
                 juce::AudioBuffer<float>& out, const ai::AnalysisCheckpoint& checkpoint) {
    const auto sampleAt = [&](double seconds) {
        return std::clamp<juce::int64>(std::llround(seconds * reader.sampleRate), 0,
                                      reader.lengthInSamples);
    };
    const auto first = sampleAt(from);
    const auto frames = sampleAt(to) - first;
    if (frames > kMaxAnalysisFrames)
        return false;
    const auto count = static_cast<int>(frames);
    const int channels = std::min(2, static_cast<int>(reader.numChannels));
    out.setSize(std::max(1, channels), length);
    out.clear();
    if (count <= 0 || length <= 0)
        return true;
    const auto read = [&](juce::AudioBuffer<float>& destination) {
        constexpr int chunk = 65536;
        for (int offset = 0; offset < count; offset += chunk) {
            if (checkpoint)
                checkpoint();
            if (!reader.read(&destination, offset, std::min(chunk, count - offset),
                             first + offset, true, channels > 1))
                return false;
        }
        return true;
    };
    if (count == length)
        return read(out);
    juce::AudioBuffer<float> raw(std::max(1, channels), std::max(1, count));
    raw.clear();
    if (!read(raw))
        return false;
    const double step = static_cast<double>(count - 1) / std::max(1, length - 1);
    for (int c = 0; c < out.getNumChannels(); ++c) {
        const float* in = raw.getReadPointer(c);
        float* dst = out.getWritePointer(c);
        for (int i = 0; i < length; ++i) {
            if (checkpoint && (i & 4095) == 0)
                checkpoint();
            const double at = i * step;
            const auto index = static_cast<int>(at);
            const double frac = at - index;
            const float a = in[index];
            const float b = in[std::min(count - 1, index + 1)];
            dst[i] = static_cast<float>(a + (b - a) * frac);
        }
    }
    return true;
}

struct ClipPlan {
    struct Piece {
        juce::File file;
        juce::var source;
        double sourceStart, sourceEnd;
        double placedStart, placedEnd;
        double eventStart, eventEnd;
        double fadeInSeconds, fadeOutSeconds;
        bool reversed, leftChannelActive, rightChannelActive;
    };

    LoadedAudio result;
    std::vector<Piece> pieces;
    double duration = 0.0;
    float gain = 1.0f;
    bool applyGainAndFades = true;
};

std::optional<ClipPlan> prepareClip(MagdaApi& api, const juce::var& input, juce::String& error) {
    const auto clipId = static_cast<ClipId>(static_cast<int>(input["clipId"]));
    const auto* clip = api.clips().getClip(clipId);
    if (clip == nullptr) {
        error = "clip " + juce::String(clipId) + " not found";
        return std::nullopt;
    }
    if (!clip->isAudio()) {
        error = "clip " + juce::String(clipId) + " is a MIDI clip; render it with "
                "engine.renderRange and analyse the file";
        return std::nullopt;
    }
    const double rangeStart = std::max(
        clip->placement.startBeat,
        static_cast<double>(input.getProperty("startBeat", clip->placement.startBeat)));
    const double rangeEnd = std::min(
        clip->placement.endBeat(),
        static_cast<double>(input.getProperty("endBeat", clip->placement.endBeat())));
    if (rangeEnd <= rangeStart) {
        error = "startBeat and endBeat leave nothing of the clip";
        return std::nullopt;
    }
    const double t0 = secondsAtBeat(api, rangeStart);
    const double t1 = secondsAtBeat(api, rangeEnd);
    if (t1 - t0 > kMaxAnalysisSeconds) {
        error = "the range is longer than 15 minutes; pass startBeat and endBeat";
        return std::nullopt;
    }
    const double bpm = api.project().tempoMap() != nullptr
                           ? api.project().tempoMap()->bpmAt(clip->placement.startBeat)
                           : api.project().getCurrentProjectInfo().tempo;
    const bool raw = static_cast<bool>(input.getProperty("raw", false));

    ClipPlan plan;
    auto& loaded = plan.result;
    loaded.timeline = std::make_shared<AnalysisTimeline>(captureAnalysisTimeline(api));
    if (auto* controller = TimelineController::getCurrent()) {
        for (const auto& marker : controller->getState().markers) {
            if (marker.positionBeats >= rangeStart && marker.positionBeats <= rangeEnd)
                loaded.markers.emplace_back(secondsAtBeat(api, marker.positionBeats), marker.name);
        }
    }
    plan.duration = t1 - t0;
    plan.applyGainAndFades = !raw;
    plan.gain = juce::Decibels::decibelsToGain(clip->volumeDB + clip->gainDB);
    loaded.startSeconds = t0;
    loaded.startBeat = rangeStart;
    loaded.endBeat = rangeEnd;
    loaded.label = clip->name.isNotEmpty() ? clip->name : "clip " + juce::String(clipId);

    for (const auto& event : clip->events()) {
        const double duration = event.sourceDurationSeconds();
        const double eventStart = clip->placement.startBeat + event.startBeat;
        const double eventEnd = clip->placement.startBeat + event.endBeat();
        const double availableEnd = std::min(eventEnd, beatOf(*clip, event, duration, bpm));
        const double mirror = eventStart + eventEnd;
        const double firstBeat = std::max(rangeStart, event.reversed ? mirror - availableEnd : eventStart);
        const double lastBeat = std::min(rangeEnd, event.reversed ? eventEnd : availableEnd);
        if (duration <= 0.0 || availableEnd <= eventStart || lastBeat <= firstBeat)
            continue;
        const double sourceStart = sourceSecondsAt(
            *clip, event, event.reversed ? mirror - lastBeat : firstBeat, bpm, duration);
        const double sourceEnd = sourceSecondsAt(
            *clip, event, event.reversed ? mirror - firstBeat : lastBeat, bpm, duration);
        if (plan.pieces.size() == 4096) {
            error = "the selected clip has too many audio events; choose a shorter range";
            return std::nullopt;
        }
        const juce::File file(event.sourceFilePath());
        auto source = object();
        put(source, "file", file.getFileName());
        put(source, "path", file.getFullPathName());
        put(source, "sourceStartSeconds", rounded(sourceStart, 4));
        put(source, "sourceEndSeconds", rounded(sourceEnd, 4));
        put(source, "timelineStart", position(api, firstBeat));
        put(source, "timelineEnd", position(api, lastBeat));
        plan.pieces.push_back({file, source, sourceStart, sourceEnd,
                               secondsAtBeat(api, firstBeat) - t0, secondsAtBeat(api, lastBeat) - t0,
                               secondsAtBeat(api, eventStart) - t0, secondsAtBeat(api, eventEnd) - t0,
                               event.fadeInSeconds, event.fadeOutSeconds, event.reversed,
                               event.leftChannelActive, event.rightChannelActive});
        if (clip->view == ClipView::Arrangement && clip->events().size() == 1 &&
            !clip->loopEnabled && !event.reversed && !event.warpEnabled && event.warpMarkers.empty()) {
            const double rate = event.sourceInstantToTimelineBeats(1.0, bpm) -
                                event.sourceInstantToTimelineBeats(0.0, bpm);
            if (rate > 0.0)
                loaded.alignment = ClipAlignment{clipId, eventStart, event.anchorSeconds(), rate, duration};
        }
    }
    auto describe = object();
    put(describe, "kind", "clip");
    put(describe, "clipId", clipId);
    put(describe, "trackId", clip->trackId);
    put(describe, "name", clip->name);
    put(describe, "start", position(api, rangeStart));
    put(describe, "end", position(api, rangeEnd));
    put(describe, "looped", clip->loopEnabled);
    put(describe, "clipGainAndFadesApplied", !raw);
    put(describe, "measurementMode", "clip-sources");
    put(describe, "playbackEquivalent", false);
    juce::Array<juce::var> omitted;
    for (const auto* processing : {"engine time stretching", "pitch processing", "gain envelopes",
                                   "nonlinear fade curves", "track and master processing"})
        omitted.add(processing);
    if (clip->loopEnabled)
        omitted.add("loop repetitions");
    put(describe, "omittedProcessing", omitted);
    loaded.describe = describe;
    return plan;
}

std::optional<LoadedAudio> loadClip(const ClipPlan& plan, const ai::AnalysisCheckpoint& checkpoint,
                                    juce::String& error) {
    auto loaded = plan.result;
    loaded.checkpoint = checkpoint;
    loaded.describe = plan.result.describe.clone();
    juce::Array<juce::var> sources;
    int bufferedFrames = 0;
    for (const auto& event : plan.pieces) {
        if (checkpoint)
            checkpoint();
        const auto& file = event.file;
        std::unique_ptr<juce::AudioFormatReader> reader(formats().createReaderFor(file));
        if (reader == nullptr || !(reader->sampleRate > 0.0)) {
            error = "cannot read audio file " + file.getFullPathName();
            return std::nullopt;
        }
        if (reader->numChannels > 2 || reader->numChannels == 0) {
            error = "clip analysis supports mono and stereo sources; render to stereo first";
            return std::nullopt;
        }
        // The output rate is the first source's; every later piece is stretched onto it.
        if (loaded.sampleRate <= 0.0)
            loaded.sampleRate = reader->sampleRate;
        if (plan.duration * loaded.sampleRate > kMaxAnalysisFrames) {
            error = "the selected clip range contains too many audio samples; choose a shorter range";
            return std::nullopt;
        }
        const double placedStart = event.placedStart;
        const double placedEnd = event.placedEnd;
        const int length = static_cast<int>(std::round((placedEnd - placedStart) * loaded.sampleRate));
        if (length <= 0)
            continue;
        if (length > kMaxAnalysisFrames - bufferedFrames) {
            error = "the selected clip has too much overlapping audio; choose a shorter range";
            return std::nullopt;
        }
        bufferedFrames += length;
        juce::AudioBuffer<float> audio;
        if (!readStretch(*reader, event.sourceStart, event.sourceEnd, length, audio, checkpoint)) {
            error = "cannot read the requested samples from " + file.getFullPathName();
            return std::nullopt;
        }
        if (event.reversed)
            audio.reverse(0, length);
        if (audio.getNumChannels() > 1) {
            if (!event.leftChannelActive && event.rightChannelActive)
                audio.copyFrom(0, 0, audio, 1, 0, length);
            else if (event.leftChannelActive && !event.rightChannelActive)
                audio.copyFrom(1, 0, audio, 0, 0, length);
        }
        if (plan.applyGainAndFades) {
            audio.applyGain(plan.gain);
            // Fades are measured from the event's own edges, so a range that starts mid-fade
            // still hears the part of the fade it covers.
            const double eventStartSec = event.eventStart;
            const double eventEndSec = event.eventEnd;
            for (int i = 0; i < length; ++i) {
                if (checkpoint && (i & 4095) == 0)
                    checkpoint();
                const double t = placedStart + i / loaded.sampleRate;
                float g = 1.0f;
                if (event.fadeInSeconds > 0.0 && t - eventStartSec < event.fadeInSeconds)
                    g *= static_cast<float>(juce::jlimit(0.0, 1.0, (t - eventStartSec) / event.fadeInSeconds));
                if (event.fadeOutSeconds > 0.0 && eventEndSec - t < event.fadeOutSeconds)
                    g *= static_cast<float>(juce::jlimit(0.0, 1.0, (eventEndSec - t) / event.fadeOutSeconds));
                if (g < 1.0f)
                    for (int c = 0; c < audio.getNumChannels(); ++c)
                        audio.getWritePointer(c)[i] *= g;
            }
        }
        const int total = std::max(1, static_cast<int>(std::round(plan.duration * loaded.sampleRate)));
        const int channels = audio.getNumChannels();
        if (loaded.audio.getNumSamples() == 0) {
            loaded.audio.setSize(channels, total);
            loaded.audio.clear();
        } else if (channels > loaded.audio.getNumChannels()) {
            loaded.audio.setSize(channels, total, true);
            loaded.audio.copyFrom(1, 0, loaded.audio, 0, 0, total);
        }
        const int offset = static_cast<int>(std::round(placedStart * loaded.sampleRate));
        const int frames = std::min(length, total - offset);
        if (frames > 0 && offset >= 0)
            for (int c = 0; c < loaded.audio.getNumChannels(); ++c)
                loaded.audio.addFrom(c, offset, audio, std::min(c, channels - 1), 0, frames);
        auto source = event.source.clone();
        put(source, "fileSampleRate", reader->sampleRate);
        sources.add(source);
    }
    if (sources.isEmpty()) {
        error = "the clip plays no audio in that range";
        return std::nullopt;
    }
    put(loaded.describe, "sources", sources);
    return loaded;
}

std::optional<LoadedAudio> loadFile(const juce::var& input, juce::String& error,
                                    const ai::AnalysisCheckpoint& checkpoint) {
    if (checkpoint)
        checkpoint();
    const juce::File file(input["file"].toString());
    if (!juce::File::isAbsolutePath(input["file"].toString()) || !file.existsAsFile()) {
        error = "file must be an absolute path to an existing audio file";
        return std::nullopt;
    }
    std::unique_ptr<juce::AudioFormatReader> reader(formats().createReaderFor(file));
    if (reader == nullptr || !(reader->sampleRate > 0.0)) {
        error = "cannot read audio file " + file.getFullPathName();
        return std::nullopt;
    }
    if (reader->numChannels > 2 || reader->numChannels == 0) {
        error = "file analysis supports mono and stereo sources; supply a mono or stereo render";
        return std::nullopt;
    }
    const double length = static_cast<double>(reader->lengthInSamples) / reader->sampleRate;
    const double from = juce::jlimit(0.0, length, static_cast<double>(input.getProperty("startSeconds", 0.0)));
    const double to = juce::jlimit(0.0, length, static_cast<double>(input.getProperty("endSeconds", length)));
    if (to <= from) {
        error = "startSeconds and endSeconds leave nothing of the file";
        return std::nullopt;
    }
    if (to - from > kMaxAnalysisSeconds) {
        error = "the range is longer than 15 minutes; pass startSeconds and endSeconds";
        return std::nullopt;
    }
    LoadedAudio loaded;
    loaded.checkpoint = checkpoint;
    loaded.sampleRate = reader->sampleRate;
    loaded.startSeconds = from;
    loaded.label = file.getFileName();
    const auto samples = std::llround(to * loaded.sampleRate) - std::llround(from * loaded.sampleRate);
    if (samples <= 0 || samples > kMaxAnalysisFrames) {
        error = "the requested range must contain a supported number of audio samples";
        return std::nullopt;
    }
    if (!readStretch(*reader, from, to, static_cast<int>(samples), loaded.audio, checkpoint)) {
        error = "cannot read the requested samples from " + file.getFullPathName();
        return std::nullopt;
    }
    auto describe = object();
    put(describe, "kind", "file");
    put(describe, "measurementMode", "file");
    put(describe, "path", file.getFullPathName());
    put(describe, "startSeconds", rounded(from, 4));
    put(describe, "endSeconds", rounded(to, 4));
    put(describe, "fileLengthSeconds", rounded(length, 4));
    put(describe, "sampleRate", loaded.sampleRate);
    loaded.describe = describe;
    return loaded;
}

using AudioLoader = std::function<std::optional<LoadedAudio>(juce::String&)>;

AudioLoader prepareSource(MagdaApi& api, const juce::var& input, const RequestContext& context) {
    const bool clip = has(input, "clipId");
    const bool file = has(input, "file");
    const bool render = has(input, "renderJobId");
    juce::String error;
    if (static_cast<int>(clip) + static_cast<int>(file) + static_cast<int>(render) != 1)
        error = "pass exactly one of clipId, file, or renderJobId";
    else if (file)
        return [input, checkpoint = analysisCheckpoint(context)](juce::String& failure) {
            return loadFile(input, failure, checkpoint);
        };
    else if (clip) {
        if (auto plan = prepareClip(api, input, error))
            return [plan = std::move(*plan), checkpoint = analysisCheckpoint(context)](juce::String& failure) {
                return loadClip(plan, checkpoint, failure);
            };
    } else {
        Error lookupError;
        const auto id = input["renderJobId"].toString();
        const auto job = context.jobs ? context.jobs->get(id, context.clientId, context.scopes, lookupError)
                                      : std::nullopt;
        if (job && job->renderMeasurement) {
            return [id, input, source = *job->renderMeasurement,
                    checkpoint = analysisCheckpoint(context)](juce::String& failure)
                       -> std::optional<LoadedAudio> {
                const auto matches = [&source] {
                    return source.file.existsAsFile() && source.file.getSize() == source.size &&
                           source.file.getLastModificationTime() == source.modified;
                };
                if (!matches()) {
                    failure = "the completed render file changed or was removed";
                    return std::nullopt;
                }
                auto range = input.clone();
                put(range, "file", source.file.getFullPathName());
                auto loaded = loadFile(range, failure, checkpoint);
                if (!loaded || !matches()) {
                    failure = "the completed render could not be read";
                    return std::nullopt;
                }
                auto& describe = loaded->describe;
                describe.getDynamicObject()->removeProperty("path");
                put(describe, "kind", "render");
                put(describe, "measurementMode", "rendered-playback");
                put(describe, "playbackEquivalent",
                    source.trackEffects && source.masterEffects && !source.normalised);
                put(describe, "renderJobId", id);
                put(describe, "startBeat", source.startBeat);
                put(describe, "endBeat", source.endBeat);
                put(describe, "tailSeconds", source.tailSeconds);
                put(describe, "includeTrackEffects", source.trackEffects);
                put(describe, "includeMasterEffects", source.masterEffects);
                put(describe, "normalised", source.normalised);
                return loaded;
            };
        }
        error = "renderJobId must refer to a completed engine.renderRange job owned by this session";
    }

    return [error](juce::String& failure) -> std::optional<LoadedAudio> {
        failure = error;
        return std::nullopt;
    };
}

ai::TimeAxis axisFor(const LoadedAudio& loaded) {
    ai::TimeAxis axis;
    axis.startSeconds = loaded.startSeconds;
    axis.durationSeconds = loaded.audio.getNumSamples() / std::max(1.0, loaded.sampleRate);
    if (const auto& timeline = loaded.timeline) {
        axis.secondsToBeat = [timeline](double seconds) { return timeline->beatAt(seconds); };
        axis.barNumberAtBeat = [timeline](double beat) { return timeline->barAt(beat).bar; };
        axis.barStartBeat = [timeline](int bar) { return timeline->barStart(bar); };
    }
    return axis;
}

/// A buffer position as a clip or file position, depending on where the audio came from.
juce::var placeOf(const LoadedAudio& loaded, double bufferSeconds) {
    const double seconds = loaded.startSeconds + bufferSeconds;
    if (loaded.timeline)
        return loaded.timeline->positionAt(loaded.timeline->beatAt(seconds));
    auto result = object();
    put(result, "seconds", rounded(seconds, 4));
    return result;
}

juce::var analysisOf(const LoadedAudio& loaded, const juce::var& input) {
    const auto& audio = loaded.audio;
    const double rate = loaded.sampleRate;
    const double duration = audio.getNumSamples() / rate;
    const double step = duration > 600 ? 5.0 : duration > 120 ? 2.0 : 1.0;
    const auto loudness = ai::measureLoudness(audio, rate, step, loaded.checkpoint);
    const auto levels = ai::measureLevels(audio, loaded.checkpoint);
    const auto fingerprint = daw::audio::MixAnalysisInput::fingerprint(audio, rate, loaded.label, {}, loaded.checkpoint);
    const auto spectrum = ai::thirdOctaveSpectrumDb(audio, rate, loaded.checkpoint);

    auto result = object();
    put(result, "source", loaded.describe);
    put(result, "durationSeconds", rounded(duration, 3));
    put(result, "sampleRate", rate);
    put(result, "channels", audio.getNumChannels());

    auto loud = object();
    put(loud, "integratedLufs", rounded(loudness.integratedLufs, 1));
    put(loud, "shortTermMaxLufs", rounded(loudness.shortTermMaxLufs, 1));
    put(loud, "momentaryMaxLufs", rounded(loudness.momentaryMaxLufs, 1));
    put(loud, "loudnessRangeLu", rounded(loudness.loudnessRangeLu, 1));
    put(loud, "integratedValid", duration >= 0.4 && loudness.integratedLufs > ai::kFloorDb);
    put(loud, "momentaryValid", duration >= 0.4);
    put(loud, "shortTermValid", duration >= 3.0);
    put(loud, "loudnessRangeValid", duration >= 3.1 && loudness.shortTermMaxLufs > -70.0);
    put(loud, "seriesStepSeconds", step);
    put(loud, "shortTermSeriesLufs", numbers(loudness.shortTermSeries, 1));
    put(result, "loudness", loud);

    auto lvl = object();
    put(lvl, "samplePeakDbfs", rounded(levels.samplePeakDb, 2));
    put(lvl, "truePeakDbtp", fingerprint.truePeakValid ? juce::var(rounded(fingerprint.truePeakDb, 2))
                                                       : juce::var());
    put(lvl, "truePeakValid", fingerprint.truePeakValid);
    put(lvl, "rmsDbfs", rounded(levels.rmsDb, 2));
    put(lvl, "crestFactorDb", rounded(levels.crestDb, 2));
    put(lvl, "plrDb", rounded(fingerprint.plr, 1));
    put(lvl, "clippedSamples", levels.clippedSamples);
    put(lvl, "dcOffset", numbers(levels.dcOffset, 5));
    put(result, "levels", lvl);

    auto stereo = object();
    put(stereo, "correlation", rounded(levels.correlation, 3));
    put(stereo, "width", rounded(fingerprint.width, 3));
    put(result, "stereo", stereo);

    auto tonal = object();
    put(tonal, "spectralCentroidHz", rounded(fingerprint.spectralCentroidHz, 0));
    put(tonal, "spectralFlatness", rounded(fingerprint.spectralFlatness, 3));
    put(tonal, "spectralRolloffHz", rounded(fingerprint.spectralRolloffHz, 0));
    auto bands = object();
    for (std::size_t i = 0; i < fingerprint.tonalDb.size() &&
                            i < MixAnalysisData::Track::tonalBandLabels.size();
         ++i) {
        const auto& label = MixAnalysisData::Track::tonalBandLabels[i];
        put(bands, juce::String(label.data(), label.size()).toRawUTF8(),
            rounded(fingerprint.tonalDb[i], 1));
    }
    put(tonal, "bandsDb", bands);
    put(tonal, "thirdOctaveHz", numbers(ai::thirdOctaveCentres(), 1));
    put(tonal, "thirdOctaveDb", numbers(spectrum, 1));
    put(result, "tonal", tonal);

    const double silenceDb = static_cast<double>(input.getProperty("silenceThresholdDb", -60.0));
    const double silenceMin = static_cast<double>(input.getProperty("minSilenceSeconds", 0.5));
    juce::Array<juce::var> silences;
    for (const auto& [from, to] : ai::findSilences(audio, rate, silenceDb, silenceMin, loaded.checkpoint)) {
        if (silences.size() >= 200)
            break;
        auto region = object();
        put(region, "start", placeOf(loaded, from));
        put(region, "end", placeOf(loaded, to));
        put(region, "seconds", rounded(to - from, 3));
        silences.add(region);
    }
    put(result, "silences", silences);
    const auto onsets = ai::detectOnsets(audio, rate, 0.5, 0.05, loaded.checkpoint);
    put(result, "transientCount", static_cast<int>(onsets.size()));
    put(result, "transientsPerSecond", rounded(onsets.size() / std::max(0.001, duration), 2));
    return result;
}

/// Streaming / broadcast loudness norms a master is judged against.
juce::var platformTargets(double integratedLufs, double truePeakDb) {
    struct Target {
        const char* name;
        double lufs;
        double peak;
        bool turnsUp;
    };
    static constexpr Target targets[] = {
        {"Spotify", -14.0, -1.0, true},       {"Apple Music", -16.0, -1.0, true},
        {"YouTube", -14.0, -1.0, false},      {"Amazon Music", -14.0, -2.0, true},
        {"Tidal", -14.0, -1.0, false},        {"Deezer", -15.0, -1.0, false},
        {"Podcast (AES)", -16.0, -1.0, true}, {"EBU R128 broadcast", -23.0, -1.0, true},
        {"ATSC A/85 broadcast", -24.0, -2.0, true}};
    juce::Array<juce::var> list;
    for (const auto& target : targets) {
        auto entry = object();
        const double change = target.lufs - integratedLufs;
        put(entry, "platform", target.name);
        put(entry, "targetLufs", target.lufs);
        put(entry, "maxTruePeakDbtp", target.peak);
        put(entry, "playbackGainDb", rounded(change > 0 && !target.turnsUp ? 0.0 : change, 1));
        put(entry, "truePeakAfterGainDbtp",
            rounded(truePeakDb + (change > 0 && !target.turnsUp ? 0.0 : change), 1));
        put(entry, "truePeakOk", truePeakDb <= target.peak + 1e-6);
        list.add(entry);
    }
    return list;
}

juce::var trackDataJson(const MixAnalysisData::Track& track) {
    auto result = object();
    put(result, "name", juce::String(track.name));
    put(result, "integratedLufs", rounded(track.integratedLufs, 1));
    put(result, "shortTermLufs", rounded(track.shortTermLufs, 1));
    put(result, "samplePeakDbfs", rounded(track.samplePeakDb, 2));
    put(result, "truePeakValid", track.truePeakValid);
    put(result, "truePeakDbtp", track.truePeakValid ? juce::var(rounded(track.truePeakDb, 2)) : juce::var());
    put(result, "plrDb", rounded(track.plr, 1));
    put(result, "psrDb", rounded(track.psr, 1));
    put(result, "correlation", rounded(track.correlation, 3));
    put(result, "width", rounded(track.width, 3));
    put(result, "spectralCentroidHz", rounded(track.spectralCentroidHz, 0));
    auto bands = object();
    for (std::size_t i = 0; i < track.tonalDb.size() && i < MixAnalysisData::Track::tonalBandLabels.size(); ++i) {
        const auto& label = MixAnalysisData::Track::tonalBandLabels[i];
        put(bands, juce::String(label.data(), label.size()).toRawUTF8(), rounded(track.tonalDb[i], 1));
    }
    put(result, "bandsDb", bands);
    juce::Array<juce::var> chain;
    for (const auto& device : track.chain)
        chain.add(juce::String(device));
    put(result, "chain", chain);
    return result;
}

juce::var mixDataJson(const AnalysisTimeline& clock, const MixAnalysisData& data) {
    auto result = object();
    juce::Array<juce::var> tracks;
    for (const auto& track : data.tracks)
        tracks.add(trackDataJson(track));
    put(result, "tracks", tracks);
    if (data.master) {
        put(result, "master", trackDataJson(*data.master));
        put(result, "platformTargets",
            data.master->truePeakValid
                ? platformTargets(data.master->integratedLufs, data.master->truePeakDb)
                : juce::var(juce::Array<juce::var>{}));
    }
    juce::Array<juce::var> masking;
    for (const auto& pair : data.masking) {
        auto entry = object();
        put(entry, "a", juce::String(pair.a));
        put(entry, "b", juce::String(pair.b));
        put(entry, "loHz", rounded(pair.loHz, 0));
        put(entry, "hiHz", rounded(pair.hiHz, 0));
        put(entry, "severity", rounded(pair.severity, 2));
        masking.add(entry);
    }
    put(result, "masking", masking);
    juce::Array<juce::var> timeline;
    for (const auto& segment : data.timeline) {
        auto entry = object();
        put(entry, "start", clock.positionAt(clock.beatAt(segment.startSec)));
        put(entry, "end", clock.positionAt(clock.beatAt(segment.endSec)));
        put(entry, "integratedLufs", rounded(segment.integratedLufs, 1));
        put(entry, "spectralCentroidHz", rounded(segment.spectralCentroidHz, 0));
        put(entry, "width", rounded(segment.width, 3));
        timeline.add(entry);
    }
    put(result, "timeline", timeline);
    return result;
}

juce::var imagePayload(const juce::Image& image, const juce::String& stem,
                       const juce::var& input, float jpegQuality) {
    const bool includeData = static_cast<bool>(input.getProperty("includeImageData", true));
    if (static_cast<bool>(input.getProperty("persist", false))) {
        static std::mutex snapshotMutex;
        const std::scoped_lock lock(snapshotMutex);
        const auto directory = ai::snapshotDirectory();
        std::vector<juce::File> snapshots;
        for (const auto& candidate : directory.findChildFiles(juce::File::findFiles, false, "magda-ai-*"))
            if (candidate.hasFileExtension(".png;.jpg"))
                snapshots.push_back(candidate);
        constexpr std::size_t limit = 128;
        if (snapshots.size() >= limit) {
            std::ranges::sort(snapshots, {}, &juce::File::getLastModificationTime);
            for (std::size_t i = 0; i <= snapshots.size() - limit; ++i)
                snapshots[i].deleteFile();
        }
        const auto file = directory.getChildFile("magda-ai-" + stem + "-" + juce::Uuid().toString() +
                                                 (jpegQuality > 0.0f ? ".jpg" : ".png"));
        return ai::encodeImage(image, file, jpegQuality, includeData);
    }
    return ai::encodeImage(image, juce::File(), jpegQuality, includeData);
}

HandlerResult imageResult(juce::var result, const juce::Image& image, const juce::String& stem,
                          const juce::var& input, float jpegQuality) {
    put(result, "image", imagePayload(image, stem, input, jpegQuality));
    return HandlerResult::unchanged(result);
}

/// The same parameter formatted from its range and unit alone, without asking the plugin.
ParameterInfo withoutPluginText(const ParameterInfo& info) {
    auto plain = info;
    plain.displayText.reset();
    plain.valueTable.clear();
    return plain;
}

struct DisplayNumber {
    double value = 0.0;
    juce::String unit;
};

std::optional<DisplayNumber> numberIn(const juce::String& raw) {
    const auto text = raw.trim().toLowerCase();
    int i = 0;
    const int n = text.length();
    const bool infinity = text.startsWith("-inf") || text.startsWith(juce::String::fromUTF8("-\xe2\x88\x9e"));
    juce::String number;
    if (infinity) {
        i = text.startsWith("-infinity") ? 9 : text.startsWith("-inf") ? 4 : 2;
    } else {
        if (n > 0 && (text[i] == '-' || text[i] == '+'))
            number << text[i++];
        bool point = false;
        bool digit = false;
        for (; i < n; ++i) {
            const auto c = text[i];
            if (juce::CharacterFunctions::isDigit(c)) {
                number << c;
                digit = true;
            } else if ((c == '.' || c == ',') && !point) {
                number << '.';
                point = true;
            } else {
                break;
            }
        }
        if (!digit)
            return std::nullopt;
    }
    DisplayNumber result{infinity ? -1.0e9 : number.getDoubleValue(), text.substring(i).trim()};
    if (result.unit == "khz" || result.unit == "mhz") {
        result.value *= result.unit == "khz" ? 1000.0 : 1.0e6;
        result.unit = "hz";
    } else if (result.unit == "ms") {
        result.value /= 1000.0;
        result.unit = "s";
    }
    if (result.unit.containsAnyOf("0123456789/"))
        return std::nullopt;
    return result;
}

/// Some plugins answer "text for value x" with the text of their *current* value, whatever x
/// is; their texts then cannot say what a value means. Sampled over the range to find out.
bool pluginTextVaries(const ParameterInfo& info) {
    if (!info.displayText || info.scale == ParameterScale::Boolean)
        return true;
    juce::StringArray seen;
    for (int i = 0; i <= 8; ++i) {
        seen.addIfNotAlreadyThere(ParameterUtils::formatValue(
            ParameterUtils::normalizedToReal(static_cast<float>(i) / 8.0f, info), info));
        if (seen.size() > 1)
            return true;
    }
    return false;
}

const ParameterInfo* findParameter(const std::vector<ParameterInfo>& parameters, int index) {
    for (std::size_t i = 0; i < parameters.size(); ++i) {
        const auto& info = parameters[i];
        if ((info.paramIndex >= 0 ? info.paramIndex : static_cast<int>(i)) == index)
            return &info;
    }
    return nullptr;
}

}  // namespace

// ---------------------------------------------------------------------------
// ai.overview
// ---------------------------------------------------------------------------

WaveformImportOptions waveformImportOptions(MagdaApi& api, const juce::var& input) {
    WaveformImportOptions options;
    options.skipMuted = input["waveformMuted"].toString() == "skip";
    options.knownPlugins = api.plugins().getAllExternalPlugins();
    return options;
}

HandlerResult projectPreviewWaveform(MagdaApi& api, const juce::var& input, const RequestContext&) {
    const auto path = input["path"].toString();
    if (!juce::File::isAbsolutePath(path))
        return HandlerResult::fail(ErrorCode::ValidationFailed, "path must be an absolute .tracktionedit path");
    StagedProjectData staged;
    if (!ProjectSerializer::loadWaveformAndStage(juce::File(path), staged,
                                                ProjectManager::captureCreationSettingsFromConfig(),
                                                waveformImportOptions(api, input)))
        return HandlerResult::fail(ErrorCode::ValidationFailed, ProjectSerializer::getLastError());
    int devices = 0;
    int sends = 0;
    const auto count = [&](const TrackInfo& track) {
        devices += static_cast<int>(track.chain.fxChainElements.size() + track.chain.postFxChainElements.size());
        sends += static_cast<int>(track.sends.size());
    };
    std::ranges::for_each(staged.tracks, count);
    if (staged.masterTrack)
        count(*staged.masterTrack);
    auto result = object();
    put(result, "name", staged.info.name);
    put(result, "tempo", staged.info.tempo);
    put(result, "trackCount", static_cast<int>(staged.tracks.size()));
    put(result, "clipCount", static_cast<int>(staged.clips.size()));
    put(result, "deviceCount", devices);
    put(result, "sendCount", sends);
    put(result, "markerCount", static_cast<int>(staged.info.markers.size()));
    put(result, "automationLaneCount", static_cast<int>(staged.automationLanes.size()));
    put(result, "unavailablePluginCount", staged.unavailableImportedPlugins);
    put(result, "missingOrUnreadableSourceCount", static_cast<int>(std::ranges::count_if(
        staged.sources, [](const auto& source) { return !source.isResolved(); })));
    juce::Array<juce::var> warnings;
    for (const auto& warning : staged.importWarnings) {
        if (warnings.size() == 256)
            break;
        warnings.add(warning);
    }
    put(result, "warnings", warnings);
    put(result, "warningsTruncated", staged.importWarnings.size() > warnings.size());
    return HandlerResult::unchanged(result);
}

HandlerResult aiOverview(MagdaApi& api, const juce::var& input, const RequestContext& context) {
    constexpr int sectionLimit = 256;
    const auto& info = api.project().getCurrentProjectInfo();
    const double perBar = beatsPerBar(api);
    const bool includeNotes = static_cast<bool>(input.getProperty("includeMidiNotes", false));
    const auto view = input.getProperty("view", "arrangement").toString();
    const auto* trackFilter = input["trackIds"].getArray();
    const int trackOffset = static_cast<int>(input.getProperty("trackOffset", 0));
    const int trackLimit = static_cast<int>(input.getProperty("trackLimit", 64));
    const int clipOffset = static_cast<int>(input.getProperty("clipOffset", 0));
    const int clipLimit = static_cast<int>(input.getProperty("clipLimit", 128));
    int notesRemaining = static_cast<int>(input.getProperty("noteLimit", 512));
    const double start = static_cast<double>(input.getProperty("startBeat", 0.0));
    const double end = static_cast<double>(input.getProperty("endBeat", 1e12));
    if (end <= start)
        return HandlerResult::fail(ErrorCode::ValidationFailed, "endBeat must follow startBeat");
    auto wanted = [&](TrackId id) { return trackFilter == nullptr || trackFilter->contains(juce::var(id)); };
    std::vector<TrackId> selected;
    int matchingTracks = 0;
    for (const auto& track : api.tracks().getTracks())
        if (wanted(track.id) && matchingTracks++ >= trackOffset &&
            static_cast<int>(selected.size()) < trackLimit)
            selected.push_back(track.id);
    const auto selectedTrack = [&](TrackId id) { return std::ranges::contains(selected, id); };
    auto result = object();

    auto project = object();
    const auto projectJson = projectGet(api, juce::var(new juce::DynamicObject()), context).value;
    put(project, "name", info.name);
    put(project, "path", api.project().getCurrentProjectPath());
    put(project, "tempoBpm", info.tempo);
    put(project, "timeSignature",
        juce::String(info.timeSignatureNumerator) + "/" + juce::String(info.timeSignatureDenominator));
    put(project, "beatsPerBar", perBar);
    put(project, "sampleRate", projectJson["sampleRate"]);
    put(project, "lengthBars", projectJson["timelineLengthBars"]);
    put(project, "key", projectJson["keyRoot"].toString() + " " + projectJson["keyQuality"].toString());
    auto loop = object();
    put(loop, "enabled", projectJson["loopEnabled"]);
    put(loop, "start", position(api, static_cast<double>(projectJson["loopStartBeats"])));
    put(loop, "end", position(api, static_cast<double>(projectJson["loopEndBeats"])));
    put(project, "loop", loop);
    put(project, "unsavedChanges", projectJson["dirty"]);
    put(result, "project", project);
    put(result, "transport", transportGet(api, juce::var(new juce::DynamicObject()), context).value);

    juce::Array<juce::var> markers;
    bool markersTruncated = false;
    if (auto* timeline = TimelineController::getCurrent())
        for (const auto& marker : timeline->getState().markers) {
            if (marker.positionBeats < start || marker.positionBeats >= end)
                continue;
            if (markers.size() == sectionLimit) {
                markersTruncated = true;
                break;
            }
            auto entry = position(api, marker.positionBeats);
            put(entry, "id", marker.id);
            put(entry, "name", marker.name);
            markers.add(entry);
        }
    put(result, "markers", markers);

    // Devices come back as one graph; group them by track so each track carries its chain.
    std::map<int, juce::Array<juce::var>> devicesByTrack;
    int deviceCount = 0;
    bool devicesTruncated = false;
    const auto graph = devicesList(api, juce::var(new juce::DynamicObject()), context).value;
    if (const auto* devices = graph["devices"].getArray())
        for (const auto& device : *devices) {
            const auto trackId = static_cast<TrackId>(static_cast<int>(device["trackId"]));
            if (trackId != MASTER_TRACK_ID && !selectedTrack(trackId))
                continue;
            if (deviceCount == sectionLimit) {
                devicesTruncated = true;
                break;
            }
            auto entry = object();
            put(entry, "id", device["id"]);
            put(entry, "name", device["name"]);
            put(entry, "type", device["type"]);
            put(entry, "format", device["format"]);
            put(entry, "instrument", device["instrument"]);
            put(entry, "bypassed", device["bypassed"]);
            put(entry, "inRack", !device["rackId"].isVoid() && !device["rackId"].isUndefined() &&
                                     static_cast<int>(device["rackId"]) >= 0);
            put(entry, "devicePath", device["devicePath"]);
            devicesByTrack[trackId].add(entry);
            ++deviceCount;
        }

    std::map<int, juce::Array<juce::var>> lanesByTrack;
    juce::Array<juce::var> otherLanes;
    int laneCount = 0;
    bool automationTruncated = false;
    for (const auto& lane : api.automation().getLanes()) {
        const bool editScoped = lane.target.isEditScoped();
        const auto trackId = lane.target.devicePath.trackId;
        if (!editScoped && trackId != MASTER_TRACK_ID && !selectedTrack(trackId))
            continue;
        if (laneCount == sectionLimit) {
            automationTruncated = true;
            break;
        }
        AutomationTargetDto target;
        target.kind = toString(lane.target.kind);
        if (!editScoped && lane.target.devicePath.isValid())
            target.devicePath = makeDevicePathDto(lane.target.devicePath);
        target.parameterIndex = lane.target.paramIndex;
        target.modId = lane.target.modId;
        target.modParameterIndex = lane.target.modParamIndex;
        target.sendBusIndex = lane.target.sendBusIndex;
        auto entry = object();
        put(entry, "laneId", lane.id);
        put(entry, "name", lane.getDisplayName());
        put(entry, "type", lane.type == AutomationLaneType::Absolute ? "absolute" : "clip_based");
        put(entry, "target", toJson(target));
        put(entry, "pointCount", static_cast<int>(lane.absolutePoints.size()));
        put(entry, "clipCount", static_cast<int>(lane.clipIds.size()));
        if (editScoped)
            otherLanes.add(entry);
        else
            lanesByTrack[trackId].add(entry);
        ++laneCount;
    }

    std::map<int, juce::Array<juce::var>> clipsByTrack;
    int matchingClips = 0;
    bool notesTruncated = false;
    int eventsRemaining = sectionLimit;
    bool audioEventsTruncated = false;
    const auto addClip = [&](const ClipInfo& clip) {
        if (!selectedTrack(clip.trackId) ||
            (clip.view == ClipView::Arrangement &&
             (clip.placement.endBeat() <= start || clip.placement.startBeat >= end)))
            return;
        const int index = matchingClips++;
        if (index < clipOffset || index - clipOffset >= clipLimit)
            return;
        auto entry = object();
        put(entry, "id", clip.id);
        put(entry, "name", clip.name);
        put(entry, "type", clip.isAudio() ? "audio" : "midi");
        put(entry, "enabled", clip.enabled);
        put(entry, "view", clip.view == ClipView::Session ? "session" : "arrangement");
        if (clip.view == ClipView::Arrangement) {
            put(entry, "start", position(api, clip.placement.startBeat));
            put(entry, "end", position(api, clip.placement.endBeat()));
        } else {
            put(entry, "sceneIndex", clip.sceneIndex);
        }
        put(entry, "lengthBeats", rounded(clip.placement.lengthBeats, 4));
        put(entry, "looped", clip.loopEnabled);
        if (clip.isAudio()) {
            juce::Array<juce::var> events;
            for (const auto& event : clip.events()) {
                if (eventsRemaining == 0) {
                    audioEventsTruncated = true;
                    break;
                }
                --eventsRemaining;
                auto e = object();
                const juce::File file(event.sourceFilePath());
                put(e, "file", file.getFileName());
                put(e, "path", file.getFullPathName());
                put(e, "sourceLengthSeconds", rounded(event.sourceDurationSeconds(), 3));
                put(e, "sourceOffsetSeconds", rounded(event.anchorSeconds(), 4));
                put(e, "start", position(api, clip.placement.startBeat + event.startBeat));
                put(e, "end", position(api, clip.placement.startBeat + event.endBeat()));
                put(e, "fadeInSeconds", rounded(event.fadeInSeconds, 4));
                put(e, "fadeOutSeconds", rounded(event.fadeOutSeconds, 4));
                put(e, "reversed", event.reversed);
                put(e, "speedRatio", rounded(event.speedRatio, 4));
                put(e, "warpMarkers", static_cast<int>(event.warpMarkers.size()));
                put(e, "pitchSemitones", rounded(event.pitchChange + event.transpose, 2));
                put(e, "gainEnvelopePoints", static_cast<int>(event.gainEnvelope.points.size()));
                events.add(e);
            }
            put(entry, "volumeDb", rounded(clip.volumeDB, 2));
            put(entry, "gainDb", rounded(clip.gainDB, 2));
            put(entry, "audioEventCount", static_cast<int>(clip.events().size()));
            put(entry, "audio", events);
        } else {
            put(entry, "noteCount", static_cast<int>(clip.midiNotes.size()));
            if (!clip.midiNotes.empty()) {
                int lo = 127, hi = 0;
                for (const auto& note : clip.midiNotes) {
                    lo = std::min(lo, note.noteNumber);
                    hi = std::max(hi, note.noteNumber);
                }
                put(entry, "pitchRange", juce::MidiMessage::getMidiNoteName(lo, true, true, 4) + " - " +
                                             juce::MidiMessage::getMidiNoteName(hi, true, true, 4));
            }
            if (includeNotes) {
                juce::Array<juce::var> notes;
                for (const auto& note : clip.midiNotes) {
                    if (notesRemaining <= 0) {
                        notesTruncated = true;
                        break;
                    }
                    --notesRemaining;
                    auto n = object();
                    put(n, "pitch", note.noteNumber);
                    put(n, "name", juce::MidiMessage::getMidiNoteName(note.noteNumber, true, true, 4));
                    put(n, "velocity", note.velocity);
                    put(n, "startBeat", rounded(note.startBeat, 4));
                    put(n, "lengthBeats", rounded(note.lengthBeats, 4));
                    notes.add(n);
                }
                put(entry, "notes", notes);
            }
        }
        clipsByTrack[clip.trackId].add(entry);
    };
    for (const auto trackId : selected) {
        for (const auto clipId : api.clips().getClipsOnTrack(trackId)) {
            const auto* clip = api.clips().getClip(clipId);
            if (clip != nullptr &&
                (view == "both" || (clip->view == ClipView::Session ? view == "session" :
                                                                        view == "arrangement")))
                addClip(*clip);
        }
    }

    juce::Array<juce::var> tracks;
    for (const auto& track : api.tracks().getTracks()) {
        if (!selectedTrack(track.id))
            continue;
        auto entry = object();
        put(entry, "id", track.id);
        put(entry, "name", track.name);
        put(entry, "type", trackTypeName(track.type));
        if (track.parentId != INVALID_TRACK_ID)
            put(entry, "parentId", track.parentId);
        put(entry, "volumeDb", rounded(ai::gainToDb(track.volume), 2));
        put(entry, "pan", rounded(track.pan, 3));
        put(entry, "muted", track.muted);
        put(entry, "soloed", track.soloed);
        put(entry, "recordArmed", track.recordArmed);
        put(entry, "frozen", track.frozen);
        put(entry, "audioInput", track.audioInputDevice);
        put(entry, "midiInput", track.midiInputDevice);
        put(entry, "output", track.audioOutputDevice);
        put(entry, "devices", devicesByTrack[track.id]);
        if (track.type != TrackType::Master && track.type != TrackType::Separator) {
            juce::var sendInput(new juce::DynamicObject());
            put(sendInput, "trackId", track.id);
            const auto sendJson = sendsList(api, sendInput, context);
            if (!sendJson.failed())
                put(entry, "sends", sendJson.value);
        }
        put(entry, "automation", lanesByTrack[track.id]);
        put(entry, "clips", clipsByTrack[track.id]);
        tracks.add(entry);
    }
    put(result, "tracks", tracks);
    auto page = object();
    put(page, "view", view);
    put(page, "matchingTracks", matchingTracks);
    put(page, "matchingClipsOnTrackPage", matchingClips);
    put(page, "notesTruncated", notesTruncated);
    put(page, "markersTruncated", markersTruncated);
    put(page, "devicesTruncated", devicesTruncated);
    put(page, "automationTruncated", automationTruncated);
    put(page, "audioEventsTruncated", audioEventsTruncated);
    const int nextTrack = trackOffset + trackLimit;
    const int nextClip = clipOffset + clipLimit;
    put(page, "nextTrackOffset", nextTrack < matchingTracks ? juce::var(nextTrack) : juce::var());
    put(page, "nextClipOffset", nextClip < matchingClips ? juce::var(nextClip) : juce::var());
    put(result, "page", page);
    if (devicesByTrack.contains(MASTER_TRACK_ID) || lanesByTrack.contains(MASTER_TRACK_ID)) {
        auto master = object();
        put(master, "devices", devicesByTrack[MASTER_TRACK_ID]);
        put(master, "automation", lanesByTrack[MASTER_TRACK_ID]);
        put(result, "master", master);
    }
    put(result, "otherAutomation", otherLanes);
    put(result, "conventions",
        "Positions are given as beat (quarter notes from the project start), bar "
        "(bar.beat.tick, 1-based, 480 ticks per beat) and seconds. Volumes are dB. Use "
        "audio.analyze / audio.waveform / timeline.image to see audio content.");
    if (juce::JSON::toString(result, true).getNumBytesAsUTF8() > 512 * 1024)
        return HandlerResult::fail(ErrorCode::ValidationFailed,
                                   "overview exceeds 512 KiB; use smaller track, clip and note limits");
    return HandlerResult::unchanged(result);
}

// ---------------------------------------------------------------------------
// markers
// ---------------------------------------------------------------------------

namespace {
juce::var markerJson(MagdaApi& api, const TimelineMarker& marker) {
    auto entry = position(api, marker.positionBeats);
    put(entry, "id", marker.id);
    put(entry, "name", marker.name);
    put(entry, "colourArgb", static_cast<juce::int64>(marker.colour.getARGB()));
    return entry;
}

const TimelineMarker* findMarker(TimelineController& timeline, int id) {
    for (const auto& marker : timeline.getState().markers)
        if (marker.id == id)
            return &marker;
    return nullptr;
}

double beatFromInput(MagdaApi& api, const juce::var& input, bool& ok) {
    ok = true;
    if (has(input, "beat"))
        return static_cast<double>(input["beat"]);
    if (has(input, "bar"))
    {
        const double offset = static_cast<double>(input["bar"]) - 1.0;
        const auto whole = static_cast<int>(std::floor(offset));
        return std::lerp(startOfBar(api, whole), startOfBar(api, whole + 1), offset - whole);
    }
    if (has(input, "seconds"))
        return beatAtSeconds(api, static_cast<double>(input["seconds"]));
    ok = false;
    return 0.0;
}
}  // namespace

HandlerResult markersList(MagdaApi& api, const juce::var&, const RequestContext&) {
    juce::Array<juce::var> list;
    if (auto* timeline = TimelineController::getCurrent())
        for (const auto& marker : timeline->getState().markers)
            list.add(markerJson(api, marker));
    return HandlerResult::unchanged(list);
}

HandlerResult markersAdd(MagdaApi& api, const juce::var& input, const RequestContext&) {
    auto* timeline = TimelineController::getCurrent();
    if (timeline == nullptr)
        return HandlerResult::fail(ErrorCode::Conflict, "no arrangement timeline is open");
    bool ok = false;
    const double beat = beatFromInput(api, input, ok);
    if (!ok)
        return HandlerResult::fail(ErrorCode::ValidationFailed, "pass beat, bar or seconds");
    const auto colour = has(input, "colourArgb")
                            ? juce::Colour(static_cast<juce::uint32>(static_cast<juce::int64>(input["colourArgb"])))
                            : juce::Colour(0xFFFFC857);
    std::vector<int> before;
    for (const auto& marker : timeline->getState().markers)
        before.push_back(marker.id);
    timeline->dispatch(AddMarkerBeatsEvent{std::max(0.0, beat), input["name"].toString(), colour});
    for (const auto& marker : timeline->getState().markers)
        if (!std::ranges::contains(before, marker.id))
            return HandlerResult::ok(markerJson(api, marker));
    // An add at an existing marker's position selects it instead of duplicating it.
    if (const auto* selected = findMarker(*timeline, timeline->getState().selectedMarkerId))
        return HandlerResult::unchanged(markerJson(api, *selected));
    return HandlerResult::fail(ErrorCode::InternalError, "the marker was not added");
}

HandlerResult markersUpdate(MagdaApi& api, const juce::var& input, const RequestContext&) {
    auto* timeline = TimelineController::getCurrent();
    if (timeline == nullptr)
        return HandlerResult::fail(ErrorCode::Conflict, "no arrangement timeline is open");
    const int id = static_cast<int>(input["id"]);
    const auto* marker = findMarker(*timeline, id);
    if (marker == nullptr)
        return HandlerResult::fail(ErrorCode::NotFound, "marker " + juce::String(id) + " not found");
    bool ok = false;
    double beat = beatFromInput(api, input, ok);
    if (!ok)
        beat = marker->positionBeats;
    const auto name = has(input, "name") ? input["name"].toString() : marker->name;
    const auto colour = has(input, "colourArgb")
                            ? juce::Colour(static_cast<juce::uint32>(static_cast<juce::int64>(input["colourArgb"])))
                            : marker->colour;
    timeline->dispatch(UpdateMarkerEvent{id, beat, name, colour});
    if (const auto* updated = findMarker(*timeline, id))
        return HandlerResult::ok(markerJson(api, *updated));
    return HandlerResult::fail(ErrorCode::InternalError, "the marker vanished while updating");
}

HandlerResult markersRemove(MagdaApi& api, const juce::var& input, const RequestContext&) {
    auto* timeline = TimelineController::getCurrent();
    if (timeline == nullptr)
        return HandlerResult::fail(ErrorCode::Conflict, "no arrangement timeline is open");
    const int id = static_cast<int>(input["id"]);
    const auto* marker = findMarker(*timeline, id);
    if (marker == nullptr)
        return HandlerResult::fail(ErrorCode::NotFound, "marker " + juce::String(id) + " not found");
    auto removed = markerJson(api, *marker);
    timeline->dispatch(RemoveMarkerEvent{id});
    return HandlerResult::ok(removed);
}

// ---------------------------------------------------------------------------
// parameters: what a value means
// ---------------------------------------------------------------------------

HandlerResult clipsEditingState(MagdaApi& api, const juce::var& input, const RequestContext&) {
    const auto id = static_cast<ClipId>(static_cast<int>(input["clipId"]));
    const auto* clip = api.clips().getClip(id);
    if (clip == nullptr)
        return HandlerResult::fail(ErrorCode::NotFound, "no clip at clipId");
    auto result = object();
    put(result, "clipId", id);
    put(result, "timeUnit", clip->isAudio() ? "seconds" : "beats");
    juce::Array<juce::var> takes, sections;
    const auto addSection = [&](double start, double end, int take) {
        auto item = object();
        put(item, "start", start);
        put(item, "end", end);
        put(item, "takeIndex", take);
        sections.add(item);
    };
    if (clip->isAudio()) {
        const auto& audio = clip->audio();
        put(result, "activeTakeIndex", audio.currentTakeIndex);
        put(result, "compActive", audio.compActive);
        for (const auto& take : audio.takes) {
            auto item = object();
            put(item, "path", take.filePath);
            put(item, "durationSeconds", take.durationSeconds);
            takes.add(item);
        }
        for (const auto& section : audio.comp)
            addSection(section.startSeconds, section.endSeconds, section.takeIndex);
        if (const auto* event = clip->primaryEvent()) {
            juce::Array<juce::var> warp;
            for (const auto& marker : event->warpMarkers) {
                auto item = object();
                put(item, "sourceSeconds", marker.sourceTime);
                put(item, "warpSeconds", marker.warpTime);
                warp.add(item);
            }
            put(result, "warpEnabled", event->warpEnabled);
            put(result, "warpMarkers", warp);
        }
    } else {
        const auto& midi = clip->midi();
        put(result, "activeTakeIndex", midi.currentTakeIndex);
        put(result, "compActive", midi.compActive);
        for (const auto& take : midi.takes) {
            auto item = object();
            put(item, "noteCount", static_cast<int>(take.notes.size()));
            takes.add(item);
        }
        for (const auto& section : midi.comp)
            addSection(section.startBeat, section.endBeat, section.takeIndex);
    }
    put(result, "takes", takes);
    put(result, "compSections", sections);
    return HandlerResult::unchanged(result);
}

HandlerResult clipsReplaceWarp(MagdaApi& api, const juce::var& input, const RequestContext& context) {
    const auto id = static_cast<ClipId>(static_cast<int>(input["clipId"]));
    const auto* event = primaryEventOf(api.clips().getClip(id));
    if (event == nullptr)
        return HandlerResult::fail(ErrorCode::NotFound, "no audio event at clipId");
    const auto duration = event->sourceDurationSeconds();
    std::vector<WarpMarker> markers;
    if (const auto* requested = input["markers"].getArray())
        for (const auto& item : *requested) {
            const WarpMarker marker{static_cast<double>(item["sourceSeconds"]),
                                    static_cast<double>(item["warpSeconds"])};
            if (marker.sourceTime > duration)
                return HandlerResult::fail(ErrorCode::ValidationFailed, "a warp marker exceeds the source duration");
            if (!markers.empty()) {
                const double sourceSpan = marker.sourceTime - markers.back().sourceTime;
                const double warpSpan = marker.warpTime - markers.back().warpTime;
                if (sourceSpan <= 0.0 || warpSpan < sourceSpan * 0.10001 || warpSpan > sourceSpan * 19.9999)
                    return HandlerResult::fail(ErrorCode::ValidationFailed, "warp positions must rise within the native stretch range");
            }
            markers.push_back(marker);
        }
    if (markers.size() == 1)
        return HandlerResult::fail(ErrorCode::ValidationFailed, "provide at least two warp markers or an empty list");
    const bool enabled = static_cast<bool>(input.getProperty("enabled", event->warpEnabled));
    if (event->warpMarkers == markers && event->warpEnabled == enabled)
        return clipsEditingState(api, input, context);
    api.undo().executeCommand(std::make_unique<ReplaceWarpMarkersCommand>(id, std::move(markers), enabled));
    return HandlerResult::ok(clipsEditingState(api, input, context).value);
}

HandlerResult clipsSetTake(MagdaApi& api, const juce::var& input, const RequestContext& context) {
    const auto id = static_cast<ClipId>(static_cast<int>(input["clipId"]));
    const auto* clip = api.clips().getClip(id);
    if (clip == nullptr)
        return HandlerResult::fail(ErrorCode::NotFound, "no clip at clipId");
    const int index = static_cast<int>(input["takeIndex"]);
    const auto count = clip->isAudio() ? clip->audio().takes.size() : clip->midi().takes.size();
    if (index < 0 || static_cast<std::size_t>(index) >= count)
        return HandlerResult::fail(ErrorCode::ValidationFailed, "takeIndex is outside the take list");
    const auto before = clipsEditingState(api, input, context).value;
    auto& clips = ClipManager::getInstance();
    if (clip->isAudio())
        clips.setAudioClipCurrentTake(id, index);
    else
        clips.setMidiClipCurrentTake(id, index);
    auto state = clipsEditingState(api, input, context);
    return juce::JSON::toString(before) == juce::JSON::toString(state.value)
               ? state : HandlerResult::ok(state.value);
}

HandlerResult clipsSetComp(MagdaApi& api, const juce::var& input, const RequestContext& context) {
    const auto id = static_cast<ClipId>(static_cast<int>(input["clipId"]));
    const auto* clip = api.clips().getClip(id);
    if (clip == nullptr)
        return HandlerResult::fail(ErrorCode::NotFound, "no clip at clipId");
    auto& clips = ClipManager::getInstance();
    const auto before = clipsEditingState(api, input, context).value;
    if (static_cast<bool>(input["clear"])) {
        if (has(input, "start") || has(input, "end") || has(input, "takeIndex"))
            return HandlerResult::fail(ErrorCode::ValidationFailed, "clear cannot be combined with a comp range");
        if (clip->isAudio())
            CompService::clearComp(id);
        else
            clips.clearMidiComp(id);
    } else {
        const int index = static_cast<int>(input["takeIndex"]);
        const auto count = clip->isAudio() ? clip->audio().takes.size() : clip->midi().takes.size();
        if (!has(input, "takeIndex") || count < 2 || index < 0 || static_cast<std::size_t>(index) >= count)
            return HandlerResult::fail(ErrorCode::ValidationFailed, "comping requires two takes and a valid takeIndex");
        const double start = static_cast<double>(input["start"]);
        const double end = static_cast<double>(input["end"]);
        const double limit = clip->isAudio() ? clip->audio().takes[index].durationSeconds : clip->placement.lengthBeats;
        if (end <= start || end > limit)
            return HandlerResult::fail(ErrorCode::ValidationFailed, "comp range is empty or extends past the take");
        if (clip->isAudio())
            CompService::getInstance().setSection(id, start, end, index);
        else
            clips.setMidiCompSection(id, start, end, index);
    }
    auto state = clipsEditingState(api, input, context);
    return juce::JSON::toString(before) == juce::JSON::toString(state.value)
               ? state : HandlerResult::ok(state.value);
}

HandlerResult devicesProbeParameter(MagdaApi& api, const juce::var& input, const RequestContext&) {
    const auto path = toChainNodePath(devicePathFromJson(input["devicePath"]));
    if (!path)
        return HandlerResult::fail(ErrorCode::ValidationFailed, "devicePath does not resolve");
    const auto* device = api.devices().getDevice(*path);
    if (device == nullptr)
        return HandlerResult::fail(ErrorCode::NotFound, "no device at devicePath");
    const auto parameters = deviceParameterList(*device, *path);
    const int index = static_cast<int>(input["parameterIndex"]);
    const auto* info = findParameter(parameters, index);
    if (info == nullptr)
        return HandlerResult::fail(ErrorCode::NotFound, "no parameter " + juce::String(index));

    int points = static_cast<int>(input.getProperty("points", 11));
    if (info->scale == ParameterScale::Boolean)
        points = 2;
    else if (info->scale == ParameterScale::Discrete && !info->choices.empty())
        points = static_cast<int>(info->choices.size());
    points = juce::jlimit(2, 201, points);

    const bool reliable = pluginTextVaries(*info);
    const auto textSource = reliable ? *info : withoutPluginText(*info);
    juce::Array<juce::var> samples;
    juce::String previous;
    int distinct = 0;
    for (int i = 0; i < points; ++i) {
        const float normalized = static_cast<float>(i) / static_cast<float>(points - 1);
        const float real = ParameterUtils::normalizedToReal(normalized, *info);
        const auto text = ParameterUtils::formatValue(real, textSource);
        if (text != previous)
            ++distinct;
        previous = text;
        auto sample = object();
        put(sample, "normalized", rounded(normalized, 4));
        put(sample, "value", rounded(real, 4));
        put(sample, "text", text);
        samples.add(sample);
    }
    const auto normalizedNow = ParameterUtils::modelToNormalizedValue({info->currentValue}, *info);
    const auto realNow = ParameterUtils::normalizedToReal(normalizedNow.value, *info);
    auto result = object();
    put(result, "deviceName", device->name);
    put(result, "parameterIndex", index);
    put(result, "name", info->name);
    put(result, "unit", info->unit);
    put(result, "group", info->group);
    put(result, "minValue", info->minValue);
    put(result, "maxValue", info->maxValue);
    put(result, "currentValue", rounded(realNow, 4));
    put(result, "currentText", ParameterUtils::formatValue(realNow, *info));
    juce::Array<juce::var> choices;
    for (const auto& choice : info->choices)
        choices.add(choice);
    put(result, "choices", choices);
    put(result, "distinctTexts", distinct);
    put(result, "textReliable", reliable);
    if (!reliable)
        put(result, "note", "this plugin reports the same text for every value, so the sample texts are "
                            "MAGDA's own range formatting; set it with devices.setParameter (value) and "
                            "read the result back");
    put(result, "samples", samples);
    return HandlerResult::unchanged(result);
}

HandlerResult devicesSetParameterText(MagdaApi& api, const juce::var& input,
                                      const RequestContext& context) {
    const auto path = toChainNodePath(devicePathFromJson(input["devicePath"]));
    if (!path)
        return HandlerResult::fail(ErrorCode::ValidationFailed, "devicePath does not resolve");
    const auto* device = api.devices().getDevice(*path);
    if (device == nullptr)
        return HandlerResult::fail(ErrorCode::NotFound, "no device at devicePath");
    const auto parameters = deviceParameterList(*device, *path);
    const int index = static_cast<int>(input["parameterIndex"]);
    const auto* info = findParameter(parameters, index);
    if (info == nullptr)
        return HandlerResult::fail(ErrorCode::NotFound, "no parameter " + juce::String(index));
    const auto text = input["text"].toString().trim();

    std::optional<float> real;
    if (pluginTextVaries(*info)) {
        const auto target = numberIn(text);
        std::optional<float> nativeValue;
        if (info->displayText) {
            const auto parsed = parseDeviceParameterText(*path, index, text);
            if (parsed && std::isfinite(*parsed) && *parsed >= 0.0f && *parsed <= 1.0f) {
                const auto candidate = ParameterUtils::normalizedToReal(*parsed, *info);
                const auto displayed = ParameterUtils::formatValue(candidate, *info).trim();
                const auto number = numberIn(displayed);
                // Some plug-ins return a default for all unrecognised text. Verify the inverse.
                if (displayed.equalsIgnoreCase(text) ||
                    (number && target && number->unit == target->unit && number->value == target->value))
                    nativeValue = candidate;
            }
        }
        // The device's own strings win: "Hall" or "1/8 D" only mean something to the plugin.
        // A text can cover a stretch of the range ("-inf", a quantized step): aim at its middle.
        int first = -1, last = -1;
        for (int i = 0; i <= 400; ++i) {
            const float normalized = static_cast<float>(i) / 400.0f;
            const auto shown =
                ParameterUtils::formatValue(ParameterUtils::normalizedToReal(normalized, *info), *info);
            const bool match = shown.trim().equalsIgnoreCase(text);
            if (match && last >= 0 && i > last + 1)
                return HandlerResult::fail(ErrorCode::ValidationFailed,
                                           "display text occurs in separated value ranges; use a numeric parameter value");
            if (match && first < 0)
                first = i;
            if (match)
                last = i;
        }
        if (first >= 0) {
            real = nativeValue.value_or(
                ParameterUtils::normalizedToReal(static_cast<float>(first + last) / 800.0f, *info));
        } else if (target) {
            // Not a text the plugin shows exactly: find where the numbers in its own texts pass
            // the target and narrow down there, so "508 Hz" lands between "500 Hz" and "520 Hz".
            const auto numberAt = [&](float normalized) -> std::optional<double> {
                const auto displayed = numberIn(ParameterUtils::formatValue(
                    ParameterUtils::normalizedToReal(normalized, *info), *info));
                if (!displayed || (!target->unit.isEmpty() && displayed->unit != target->unit))
                    return std::nullopt;
                return displayed->value;
            };
            constexpr int kSteps = 200;
            std::vector<std::optional<double>> numbers;
            int parsed = 0;
            for (int k = 0; k <= kSteps; ++k) {
                numbers.push_back(numberAt(static_cast<float>(k) / kSteps));
                parsed += numbers.back().has_value();
            }
            std::optional<double> low, high;
            for (const auto& value : numbers)
                if (value) {
                    low = low ? std::min(*low, *value) : *value;
                    high = high ? std::max(*high, *value) : *value;
                }
            if (parsed == 0 || !low)
                return HandlerResult::fail(ErrorCode::ValidationFailed,
                                           info->name + " does not show values with that unit; see devices.probeParameter");
            if (target->value < *low - 1e-9 || target->value > *high + 1e-9)
                return HandlerResult::fail(
                    ErrorCode::ValidationFailed,
                    "\"" + text + "\" is outside what " + info->name + " can do: it goes from " +
                        ParameterUtils::formatValue(ParameterUtils::normalizedToReal(0.0f, *info), *info) +
                        " to " +
                        ParameterUtils::formatValue(ParameterUtils::normalizedToReal(1.0f, *info), *info));
            int firstCrossing = -1, lastCrossing = -1;
            for (int k = 0; k < kSteps; ++k) {
                if (!numbers[k] || !numbers[k + 1])
                    continue;
                const double a = *numbers[k], b = *numbers[k + 1];
                if ((a - target->value) * (b - target->value) > 0.0)
                    continue;
                if (lastCrossing >= 0 && k > lastCrossing + 1)
                    return HandlerResult::fail(ErrorCode::ValidationFailed,
                                               "the requested value has multiple matches; use a numeric parameter value");
                if (firstCrossing < 0)
                    firstCrossing = k;
                lastCrossing = k;
            }
            if (firstCrossing >= 0 && nativeValue) {
                real = nativeValue;
            } else if (firstCrossing >= 0) {
                const float first = static_cast<float>(firstCrossing) / kSteps;
                const float last = static_cast<float>(lastCrossing + 1) / kSteps;
                const bool rising = *numbers[lastCrossing + 1] >= *numbers[firstCrossing];
                const auto findBoundary = [&](bool afterTarget) -> std::optional<float> {
                    float lo = first, hi = last;
                    for (int iteration = 0; iteration < 18; ++iteration) {
                        const float mid = std::midpoint(lo, hi);
                        const auto value = numberAt(mid);
                        if (!value)
                            return std::nullopt;
                        const bool before = *value == target->value
                                                ? afterTarget
                                                : (*value < target->value) == rising;
                        (before ? lo : hi) = mid;
                    }
                    return afterTarget ? lo : hi;
                };
                const auto start = findBoundary(false);
                const auto end = findBoundary(true);
                if (start && end) {
                    // Aim inside an exact display plateau, away from the rounding boundary.
                    // At a display jump with no exact value, use the closer observed side.
                    auto nearest = std::midpoint(*start, *end);
                    if (*start > *end) {
                        const auto startValue = numberAt(*start);
                        const auto endValue = numberAt(*end);
                        if (startValue && endValue)
                            nearest = std::abs(*startValue - target->value) <
                                              std::abs(*endValue - target->value) ? *start : *end;
                    }
                    real = ParameterUtils::normalizedToReal(nearest, *info);
                }
            }
            if (!real)
                return HandlerResult::fail(ErrorCode::ValidationFailed,
                                           "no continuous range displays the requested value; use devices.probeParameter");
        } else if (nativeValue) {
            real = nativeValue;
        }
        if (!real)
            real = ParameterUtils::parseValue(text, *info);
    } else {
        const auto supplied = numberIn(text);
        const auto expected = numberIn("1 " + info->unit);
        if (supplied && expected && supplied->unit.isNotEmpty() && supplied->unit != expected->unit)
            return HandlerResult::fail(ErrorCode::ValidationFailed, "the supplied unit does not match the parameter");
        real = ParameterUtils::parseValue(text, withoutPluginText(*info));
        if (!real)
            return HandlerResult::fail(ErrorCode::ValidationFailed,
                                       info->name + " reports the same text for every value, so \"" +
                                           text + "\" cannot be located by its text; set a number with "
                                                  "devices.setParameter and read the result back");
    }
    if (!real) {
        juce::StringArray examples;
        for (int i = 0; i <= 4; ++i)
            examples.add(ParameterUtils::formatValue(
                ParameterUtils::normalizedToReal(static_cast<float>(i) / 4.0f, *info), *info));
        return HandlerResult::fail(ErrorCode::ValidationFailed,
                                   "\"" + text + "\" is not a value of " + info->name +
                                       "; it shows values like " + examples.joinIntoString(", "));
    }
    juce::var forward(new juce::DynamicObject());
    put(forward, "devicePath", input["devicePath"]);
    put(forward, "parameterIndex", index);
    put(forward, "value", static_cast<double>(*real));
    const auto targetText = ParameterUtils::formatValue(*real, *info);
    auto result = devicesSetParameter(api, forward, context);
    if (!result.failed()) {
        put(result.value, "targetValueText", targetText);
        put(result.value, "writePending", result.value["valueText"].toString() != targetText);
    }
    return result;
}

// ---------------------------------------------------------------------------
// audio content
// ---------------------------------------------------------------------------

namespace {

HandlerResult analyzeAudio(const AudioLoader& load, const juce::var& input) {
    juce::String error;
    const auto loaded = load(error);
    if (!loaded)
        return HandlerResult::fail(ErrorCode::ValidationFailed, error);
    auto result = analysisOf(*loaded, input);
    const auto& loudness = result["loudness"];
    if (static_cast<bool>(loudness["integratedValid"]) &&
        static_cast<bool>(result["levels"]["truePeakValid"]))
        put(result, "platformTargets",
            platformTargets(static_cast<double>(loudness["integratedLufs"]),
                            static_cast<double>(result["levels"]["truePeakDbtp"])));
    else
        put(result, "platformTargets", juce::Array<juce::var>{});
    return HandlerResult::unchanged(result);
}

HandlerResult waveformAudio(const AudioLoader& load, const juce::var& input) {
    juce::String error;
    const auto loaded = load(error);
    if (!loaded)
        return HandlerResult::fail(ErrorCode::ValidationFailed, error);
    const int buckets = juce::jlimit(8, 2000, static_cast<int>(input.getProperty("buckets", 120)));
    const auto data = ai::waveformBuckets(loaded->audio, buckets, loaded->checkpoint);
    auto result = object();
    put(result, "source", loaded->describe);
    put(result, "durationSeconds", rounded(loaded->audio.getNumSamples() / loaded->sampleRate, 3));
    put(result, "buckets", buckets);
    put(result, "bucketSeconds", rounded(loaded->audio.getNumSamples() / loaded->sampleRate / buckets, 4));
    put(result, "start", placeOf(*loaded, 0.0));
    put(result, "end", placeOf(*loaded, loaded->audio.getNumSamples() / loaded->sampleRate));
    put(result, "peakDb", numbers(data.peakDb, 1));
    put(result, "rmsDb", numbers(data.rmsDb, 1));
    if (!static_cast<bool>(input.getProperty("image", true)))
        return HandlerResult::unchanged(result);
    ai::ImageOptions options;
    options.width = static_cast<int>(input.getProperty("width", 1200));
    options.height = static_cast<int>(input.getProperty("height", 360));
    options.title = "Waveform - " + loaded->label + " (red = clipping, light = RMS, -6/-12/-24 dB lines)";
    options.markers = loaded->markers;
    const auto image = ai::renderWaveform(loaded->audio, loaded->sampleRate, axisFor(*loaded), options, loaded->checkpoint);
    return imageResult(result, image, "waveform", input, 0.0f);
}

HandlerResult spectrogramAudio(const AudioLoader& load, const juce::var& input) {
    juce::String error;
    const auto loaded = load(error);
    if (!loaded)
        return HandlerResult::fail(ErrorCode::ValidationFailed, error);
    auto result = object();
    put(result, "source", loaded->describe);
    put(result, "durationSeconds", rounded(loaded->audio.getNumSamples() / loaded->sampleRate, 3));
    const auto spectrum = ai::thirdOctaveSpectrumDb(loaded->audio, loaded->sampleRate, loaded->checkpoint);
    put(result, "thirdOctaveHz", numbers(ai::thirdOctaveCentres(), 1));
    put(result, "thirdOctaveDb", numbers(spectrum, 1));
    put(result, "spectralCentroidHz", rounded(ai::spectralCentroidHz(spectrum), 0));
    ai::ImageOptions options;
    options.width = static_cast<int>(input.getProperty("width", 1200));
    options.height = static_cast<int>(input.getProperty("height", 420));
    options.title = "Spectrogram - " + loaded->label + " (log frequency, 90 dB range, bright = loud)";
    options.markers = loaded->markers;
    const auto image = ai::renderSpectrogram(loaded->audio, loaded->sampleRate, axisFor(*loaded), options, loaded->checkpoint);
    return imageResult(result, image, "spectrogram", input, 0.0f);
}

juce::var alignmentPreview(const juce::var& input, const LoadedAudio& loaded,
                           const std::vector<ai::Onset>& onsets, double grid) {
    auto result = object();
    put(result, "applicable", false);
    if (!loaded.timeline || grid <= 0.0) {
        put(result, "reason", "Alignment requires an arrangement clip and a positive grid.");
        return result;
    }
    if (!loaded.alignment || loaded.describe["sources"].size() != 1) {
        put(result, "reason", "Preview supports a single, unlooped, forward event without an authored warp map.");
        return result;
    }
    const auto& alignment = *loaded.alignment;
    const auto& timeline = *loaded.timeline;
    const auto sourceAt = [&](double beat) { return alignment.sourceAt(beat); };
    const double start = sourceAt(loaded.startBeat);
    const double end = sourceAt(loaded.endBeat);
    if (!(end > start))
        return result;

    constexpr std::size_t markerLimit = 256;
    struct AlignmentAnchor {
        WarpMarker marker;
        double snappedTime;
    };
    std::vector<AlignmentAnchor> anchors{{{start, start}, start}};
    const double maxMoveMs = static_cast<double>(input.getProperty("maxAlignmentMs", 50.0));
    const auto validSpan = [](const WarpMarker& a, const WarpMarker& b) {
        const double source = b.sourceTime - a.sourceTime;
        const double warp = b.warpTime - a.warpTime;
        return source > 0.0 && warp >= source * 0.10001 && warp <= source * 19.9999;
    };
    for (const auto& onset : onsets) {
        const double at = loaded.startSeconds + onset.seconds;
        const double beat = timeline.beatAt(at);
        const double source = sourceAt(beat);
        if (source <= anchors.back().marker.sourceTime || source >= end)
            continue;
        if (anchors.size() == markerLimit - 1) {
            put(result, "reason", "Too many attacks to preserve in one warp map. Choose a shorter range.");
            return result;
        }
        const double targetBeat = std::round(beat / grid) * grid;
        const double moveMs = std::abs(timeline.secondsAt(targetBeat) - at) * 1000.0;
        const bool eligible = moveMs >= 2.0 && moveMs <= maxMoveMs &&
                              targetBeat > loaded.startBeat && targetBeat < loaded.endBeat;
        anchors.push_back({{source, source}, eligible ? sourceAt(targetBeat) : source});
    }
    anchors.push_back({{end, end}, end});

    // Unchanged attacks are identity anchors. Without them, sections between two
    // corrected hits drag everything between those hits towards the grid as well.
    int adjusted = 0;
    for (std::size_t i = 1; i + 1 < anchors.size(); ++i) {
        auto& [marker, snappedTime] = anchors[i];
        const WarpMarker snapped{marker.sourceTime, snappedTime};
        if (snappedTime != marker.warpTime && validSpan(anchors[i - 1].marker, snapped) &&
            validSpan(snapped, anchors[i + 1].marker)) {
            marker = snapped;
            ++adjusted;
        }
    }
    if (adjusted == 0) {
        put(result, "reason", "No eligible off-grid attacks were found in this range.");
        return result;
    }
    juce::Array<juce::var> markers;
    for (const auto& anchor : anchors) {
        const auto& marker = anchor.marker;
        auto entry = object();
        put(entry, "sourceSeconds", marker.sourceTime);
        put(entry, "warpSeconds", marker.warpTime);
        markers.add(entry);
    }
    auto apply = object();
    put(apply, "clipId", alignment.id);
    put(apply, "enabled", true);
    put(apply, "markers", markers);
    put(result, "applicable", true);
    put(result, "adjustedAttackCount", adjusted);
    put(result, "replaceWarpMarkersArguments", apply);
    return result;
}

HandlerResult transientsAudio(const AudioLoader& load, const juce::var& input) {
    juce::String error;
    const auto loaded = load(error);
    if (!loaded)
        return HandlerResult::fail(ErrorCode::ValidationFailed, error);
    const double sensitivity = static_cast<double>(input.getProperty("sensitivity", 0.5));
    const double minInterval = static_cast<double>(input.getProperty("minIntervalSeconds", 0.06));
    const double grid = static_cast<double>(input.getProperty("gridBeats", 0.25));
    const int limit = juce::jlimit(1, 2000, static_cast<int>(input.getProperty("limit", 400)));
    const auto onsets = ai::detectOnsets(loaded->audio, loaded->sampleRate, sensitivity, minInterval, loaded->checkpoint);

    auto result = object();
    put(result, "source", loaded->describe);
    put(result, "count", static_cast<int>(onsets.size()));
    if (static_cast<bool>(input["alignmentPreview"]))
        put(result, "alignmentPreview", alignmentPreview(input, *loaded, onsets, grid));
    juce::Array<juce::var> list;
    std::vector<double> deviations;
    for (const auto& onset : onsets) {
        auto entry = placeOf(*loaded, onset.seconds);
        put(entry, "strength", rounded(onset.strength, 3));
        put(entry, "peakDb", rounded(onset.peakDb, 1));
        if (loaded->timeline && grid > 0.0) {
            const auto& timeline = *loaded->timeline;
            const double beat = timeline.beatAt(loaded->startSeconds + onset.seconds);
            const double nearest = std::round(beat / grid) * grid;
            const double ms = (timeline.secondsAt(beat) - timeline.secondsAt(nearest)) * 1000.0;
            put(entry, "nearestGridBeat", rounded(nearest, 4));
            put(entry, "nearestGridBar", timeline.barText(nearest));
            put(entry, "offsetMs", rounded(ms, 1));
            deviations.push_back(ms);
        }
        if (list.size() < limit)
            list.add(entry);
    }
    put(result, "onsets", list);
    put(result, "truncated", static_cast<int>(onsets.size()) > limit);
    if (!deviations.empty()) {
        auto timing = object();
        std::vector<double> absolute;
        for (double d : deviations)
            absolute.push_back(std::abs(d));
        std::ranges::sort(absolute);
        double mean = 0.0;
        for (double d : deviations)
            mean += d;
        mean /= deviations.size();
        int within5 = 0, within10 = 0, within20 = 0;
        for (double d : absolute) {
            within5 += d <= 5.0;
            within10 += d <= 10.0;
            within20 += d <= 20.0;
        }
        const double n = static_cast<double>(absolute.size());
        put(timing, "gridBeats", grid);
        put(timing, "meanOffsetMs", rounded(mean, 1));
        put(timing, "medianAbsOffsetMs", rounded(absolute[absolute.size() / 2], 1));
        put(timing, "maxAbsOffsetMs", rounded(absolute.back(), 1));
        put(timing, "percentWithin5ms", rounded(100.0 * within5 / n, 1));
        put(timing, "percentWithin10ms", rounded(100.0 * within10 / n, 1));
        put(timing, "percentWithin20ms", rounded(100.0 * within20 / n, 1));
        put(timing, "tendency", mean > 3.0 ? "late (behind the grid)"
                                           : mean < -3.0 ? "early (ahead of the grid)" : "centred on the grid");
        put(result, "timing", timing);
    }
    return HandlerResult::unchanged(result);
}

HandlerResult compareAudio(const AudioLoader& loadA, const AudioLoader& loadB, const juce::var& input) {
    juce::String error;
    juce::var analysisA, analysisB;
    {
        const auto a = loadA(error);
        if (!a)
            return HandlerResult::fail(ErrorCode::ValidationFailed, "a: " + error);
        analysisA = analysisOf(*a, input);
    }
    {
        const auto b = loadB(error);
        if (!b)
            return HandlerResult::fail(ErrorCode::ValidationFailed, "b: " + error);
        analysisB = analysisOf(*b, input);
    }
    const auto diff = [](const juce::var& x, const juce::var& y) -> juce::var {
        if (x.isVoid() || y.isVoid())
            return {};
        return rounded(static_cast<double>(x) - static_cast<double>(y), 2);
    };
    auto delta = object();
    put(delta, "integratedLufs", diff(analysisA["loudness"]["integratedLufs"], analysisB["loudness"]["integratedLufs"]));
    put(delta, "shortTermMaxLufs", diff(analysisA["loudness"]["shortTermMaxLufs"], analysisB["loudness"]["shortTermMaxLufs"]));
    put(delta, "loudnessRangeLu", diff(analysisA["loudness"]["loudnessRangeLu"], analysisB["loudness"]["loudnessRangeLu"]));
    put(delta, "truePeakDbtp", diff(analysisA["levels"]["truePeakDbtp"], analysisB["levels"]["truePeakDbtp"]));
    put(delta, "crestFactorDb", diff(analysisA["levels"]["crestFactorDb"], analysisB["levels"]["crestFactorDb"]));
    put(delta, "width", diff(analysisA["stereo"]["width"], analysisB["stereo"]["width"]));
    put(delta, "spectralCentroidHz", diff(analysisA["tonal"]["spectralCentroidHz"], analysisB["tonal"]["spectralCentroidHz"]));
    // Tonal shape compared after matching loudness, so a louder file does not read as
    // "more of every band".
    const double offset = static_cast<double>(analysisA["loudness"]["integratedLufs"]) -
                          static_cast<double>(analysisB["loudness"]["integratedLufs"]);
    juce::Array<juce::var> bands;
    const auto* bandsA = analysisA["tonal"]["thirdOctaveDb"].getArray();
    const auto* bandsB = analysisB["tonal"]["thirdOctaveDb"].getArray();
    const auto& centres = ai::thirdOctaveCentres();
    const bool loudnessMatched = static_cast<bool>(analysisA["loudness"]["integratedValid"]) &&
                                 static_cast<bool>(analysisB["loudness"]["integratedValid"]);
    if (loudnessMatched && bandsA != nullptr && bandsB != nullptr)
        for (int i = 0; i < std::min(bandsA->size(), bandsB->size()); ++i) {
            auto band = object();
            put(band, "hz", centres[static_cast<std::size_t>(i)]);
            put(band, "deltaDbLoudnessMatched",
                rounded(static_cast<double>((*bandsA)[i]) - static_cast<double>((*bandsB)[i]) - offset, 1));
            bands.add(band);
        }
    put(delta, "thirdOctaveLoudnessMatched", bands);
    put(delta, "loudnessMatchValid", loudnessMatched);
    auto result = object();
    put(result, "a", analysisA);
    put(result, "b", analysisB);
    put(result, "aMinusB", delta);
    return HandlerResult::unchanged(result);
}

}  // namespace

HandlerResult audioAnalyze(MagdaApi& api, const juce::var& input, const RequestContext& context) {
    return analyzeAudio(prepareSource(api, input, context), input);
}
HandlerResult audioWaveform(MagdaApi& api, const juce::var& input, const RequestContext& context) {
    return waveformAudio(prepareSource(api, input, context), input);
}
HandlerResult audioSpectrogram(MagdaApi& api, const juce::var& input, const RequestContext& context) {
    return spectrogramAudio(prepareSource(api, input, context), input);
}
HandlerResult audioTransients(MagdaApi& api, const juce::var& input, const RequestContext& context) {
    return transientsAudio(prepareSource(api, input, context), input);
}
HandlerResult audioCompare(MagdaApi& api, const juce::var& input, const RequestContext& context) {
    return compareAudio(prepareSource(api, input["a"], context),
                        prepareSource(api, input["b"], context), input);
}

std::function<HandlerResult()> prepareAudioWork(MagdaApi& api, const juce::String& operation,
                                                const juce::var& input, const RequestContext& context) {
    if (operation == "audio.compare") {
        auto a = prepareSource(api, input["a"], context);
        auto b = prepareSource(api, input["b"], context);
        return [a = std::move(a), b = std::move(b), input] { return compareAudio(a, b, input); };
    }

    using Analyze = HandlerResult (*)(const AudioLoader&, const juce::var&);
    Analyze analyze = nullptr;
    if (operation == "audio.analyze")
        analyze = analyzeAudio;
    else if (operation == "audio.waveform")
        analyze = waveformAudio;
    else if (operation == "audio.spectrogram")
        analyze = spectrogramAudio;
    else if (operation == "audio.transients")
        analyze = transientsAudio;
    if (analyze == nullptr)
        return {};
    auto source = prepareSource(api, input, context);
    return [source = std::move(source), analyze, input] { return analyze(source, input); };
}

// ---------------------------------------------------------------------------
// mix.analyze (job)
// ---------------------------------------------------------------------------

HandlerResult mixAnalyze(MagdaApi& api, const juce::var& input, const RequestContext& context) {
    if (context.jobs == nullptr)
        return HandlerResult::fail(ErrorCode::InternalError, "job services are unavailable");
    auto* engine = TrackManager::getInstance().getAudioEngine();
    if (engine == nullptr || !engine->hasActiveEdit())
        return HandlerResult::fail(ErrorCode::Conflict, "no active edit to analyse");
    if (engine->isRecording())
        return HandlerResult::fail(ErrorCode::Conflict, "stop recording before running mix analysis");
    const auto& mixService = MixAnalysisService::getInstance();
    if (mixService.isBusy() || mixService.isCapturing() || daw::audio::OfflineMixAnalysis::isRunning())
        return HandlerResult::fail(ErrorCode::Conflict, "a mix analysis is already running");

    namespace mix = daw::audio;
    mix::OfflineMixAnalysis::Request request;
    request.depth = input["depth"].toString() == "shallow" ? mix::OfflineMixAnalysis::Depth::Shallow
                                                           : mix::OfflineMixAnalysis::Depth::Deep;
    request.range = input["range"].toString() == "loop" ? mix::OfflineMixAnalysis::RangeMode::LoopRange
                                                        : mix::OfflineMixAnalysis::RangeMode::WholeEdit;
    if (const auto* ids = input["trackIds"].getArray())
        for (const auto& id : *ids)
            request.trackSet.push_back(static_cast<TrackId>(static_cast<int>(id)));
    request.numSegments = juce::jlimit(1, 64, static_cast<int>(input.getProperty("segments", 16)));
    request.bpm = static_cast<float>(api.project().getCurrentProjectInfo().tempo);
    request.genre = input["genre"].toString().toStdString();

    auto cancel = std::make_shared<mix::OfflineMixAnalysis::CancelToken>();
    const auto jobId = context.jobs->accept(
        {.kind = "mix.analyze",
         .ownerClientId = context.clientId,
         .requiredScope = Scope::Edit,
         .acceptedRevision = context.revision,
         .revisionPolicy = JobRevisionPolicy::StableUntilCompletion,
         .projectBound = true,
         .cancellable = true},
        [cancel] {
            if (*cancel)
                (*cancel)->store(true);
        });
    if (jobId.isEmpty())
        return HandlerResult::fail(ErrorCode::InternalError, "analysis job was not accepted");

    auto jobs = context.jobsOwner;
    request.onProgressFraction = [jobs, jobId](double fraction) {
        if (jobs)
            jobs->reportProgress(jobId, fraction);
    };
    auto revision = context.revisionOwner;
    auto measured = std::make_shared<std::optional<MixAnalysisData>>();
    const auto clock = captureAnalysisTimeline(api);
    const auto now = [revision] {
        return revision ? revision->load(std::memory_order_acquire) : INITIAL_REVISION;
    };
    *cancel = mix::OfflineMixAnalysis::start(
        *engine, std::move(request), [](const juce::String&) {},
        [jobs, jobId, measured, clock, now](mix::OfflineMixAnalysis::Result outcome) {
            if (!jobs)
                return;
            if (outcome.hasError)
                return void(jobs->fail(jobId, {ErrorCode::InternalError,
                                               outcome.error.empty() ? juce::String("mix analysis failed")
                                                                     : juce::String(outcome.error),
                                               {}},
                                       now()));
            if (!measured->has_value())
                return void(jobs->fail(jobId, {ErrorCode::Cancelled, "mix analysis was cancelled", {}}, now()));
            jobs->complete(jobId, mixDataJson(clock, **measured), now());
        },
        [measured](MixAnalysisData data) { *measured = std::move(data); });
    if (*cancel)
        context.jobs->markRunning(jobId);
    Error error;
    const auto job = context.jobs->get(jobId, context.clientId, context.scopes, error);
    return job ? HandlerResult::unchanged(toJson(*job)) : HandlerResult::fail(std::move(error));
}

// ---------------------------------------------------------------------------
// timeline.image
// ---------------------------------------------------------------------------

HandlerResult timelineImage(MagdaApi& api, const juce::var& input, const RequestContext&) {
    const auto& info = api.project().getCurrentProjectInfo();
    const double perBar = beatsPerBar(api);
    const auto clips = api.clips().getArrangementClips();
    double lastBeat = perBar * 8;
    for (const auto& clip : clips)
        lastBeat = std::max(lastBeat, clip.placement.endBeat());
    const double startBeat = std::max(0.0, static_cast<double>(input.getProperty("startBeat", 0.0)));
    const double endBeat = std::max(startBeat + 1.0, static_cast<double>(input.getProperty("endBeat", lastBeat + perBar)));

    std::vector<const TrackInfo*> rows;
    std::vector<int> depth;
    std::map<int, int> depthOf;
    for (const auto& track : api.tracks().getTracks()) {
        if (track.type == TrackType::Master || track.type == TrackType::Chord)
            continue;
        const int d = track.parentId != INVALID_TRACK_ID ? depthOf[track.parentId] + 1 : 0;
        depthOf[track.id] = d;
        rows.push_back(&track);
        depth.push_back(d);
    }
    const int width = juce::jlimit(400, 4000, static_cast<int>(input.getProperty("width", 1600)));
    const int rowHeight = juce::jlimit(24, 200, static_cast<int>(input.getProperty("trackHeight", 56)));
    constexpr int headerWidth = 190;
    constexpr int ruler = 36;
    const int height = std::min(8000, ruler + rowHeight * std::max<int>(1, static_cast<int>(rows.size())) + 4);
    juce::Image image(juce::Image::RGB, width, height, true, juce::SoftwareImageType());
    auto graphics = std::make_unique<juce::Graphics>(image);
    auto& g = *graphics;
    g.fillAll(juce::Colour(0xff15171c));
    const auto lane = juce::Rectangle<int>(headerWidth, ruler, width - headerWidth - 4, height - ruler);
    const auto xOf = [&](double beat) {
        return lane.getX() + static_cast<float>((beat - startBeat) / (endBeat - startBeat) * lane.getWidth());
    };

    // Ruler: bar numbers, loop range, markers.
    g.setColour(juce::Colour(0xff1f232b));
    g.fillRect(0, 0, width, ruler);
    g.setColour(juce::Colour(0xffd8dee9));
    g.setFont(juce::FontOptions(12.0f, juce::Font::bold));
    g.drawText(info.name + "  |  " + juce::String(info.tempo, 1) + " BPM  " +
                   juce::String(info.timeSignatureNumerator) + "/" + juce::String(info.timeSignatureDenominator),
               6, 2, headerWidth + 300, 14, juce::Justification::left);
    const auto projectJson = projectGet(api, juce::var(new juce::DynamicObject()), {}).value;
    if (static_cast<bool>(projectJson["loopEnabled"])) {
        const float x0 = xOf(static_cast<double>(projectJson["loopStartBeats"]));
        const float x1 = xOf(static_cast<double>(projectJson["loopEndBeats"]));
        g.setColour(juce::Colour(0x3366bb6a));
        g.fillRect(juce::Rectangle<float>(x0, 18.0f, x1 - x0, static_cast<float>(height - 18)));
    }
    const int firstBar = barPosition(api, startBeat).bar;
    const int lastBar = barPosition(api, endBeat).bar;
    const int labelEvery = std::max(1, (lastBar - firstBar + 31) / 32);
    g.setFont(juce::FontOptions(11.0f));
    for (int bar = firstBar; bar <= lastBar; bar += labelEvery) {
        const double beat = startOfBar(api, bar);
        if (beat < startBeat || beat > endBeat)
            continue;
        const float x = xOf(beat);
        g.setColour(juce::Colour(0xff2c313a));
        g.drawVerticalLine(static_cast<int>(x), 18.0f, static_cast<float>(height));
        g.setColour(juce::Colour(0xffd8dee9).withAlpha(0.8f));
        g.drawText(juce::String(bar + 1), static_cast<int>(x) + 2, 19, 40, 14, juce::Justification::left);
    }
    if (auto* timeline = TimelineController::getCurrent())
        for (const auto& marker : timeline->getState().markers) {
            if (marker.positionBeats < startBeat || marker.positionBeats > endBeat)
                continue;
            const float x = xOf(marker.positionBeats);
            g.setColour(marker.colour.withAlpha(1.0f));
            g.drawVerticalLine(static_cast<int>(x), 18.0f, static_cast<float>(height));
            g.setFont(juce::FontOptions(11.0f, juce::Font::bold));
            g.drawText(marker.name, static_cast<int>(x) + 3, 2, 160, 14, juce::Justification::left);
        }

    // One reader and one peak load per file for the whole image: this runs on the message
    // thread, and opening them per event held the UI ~0.7 s on a 102-track project.
    struct SourcePeaks {
        std::unique_ptr<juce::AudioFormatReader> reader;
        std::shared_ptr<const WaveformPeakCache> peaks;
    };
    std::map<juce::String, SourcePeaks> sources;
    const auto sourceFor = [&sources](const juce::File& file) -> SourcePeaks& {
        auto [it, inserted] = sources.try_emplace(file.getFullPathName());
        if (inserted) {
            it->second.reader.reset(formats().createReaderFor(file));
            if (it->second.reader != nullptr) {
                it->second.peaks =
                    AudioThumbnailManager::getInstance().loadedPeakCache(file.getFullPathName());
                if (it->second.peaks == nullptr)
                    it->second.peaks = WaveformPeakCache::loadFromDisk(file);
            }
        }
        return it->second;
    };

    std::map<int, int> rowOf;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto* track = rows[i];
        rowOf[track->id] = static_cast<int>(i);
        const int y = ruler + static_cast<int>(i) * rowHeight;
        g.setColour(i % 2 == 0 ? juce::Colour(0xff1a1d23) : juce::Colour(0xff181b20));
        g.fillRect(0, y, width, rowHeight);
        g.setColour(track->colour.withAlpha(1.0f));
        g.fillRect(0, y + 1, 4, rowHeight - 2);
        g.setColour(juce::Colour(0xffd8dee9));
        g.setFont(juce::FontOptions(12.0f, juce::Font::bold));
        const int indent = 8 + depth[i] * 12;
        g.drawText(juce::String(track->id) + "  " + track->name, indent, y + 3, headerWidth - indent - 4, 14,
                   juce::Justification::left, true);
        juce::String flags = juce::String(ai::gainToDb(track->volume), 1) + " dB";
        if (track->muted)
            flags << "  M";
        if (track->soloed)
            flags << "  S";
        if (track->recordArmed)
            flags << "  REC";
        if (track->frozen)
            flags << "  FRZ";
        g.setFont(juce::FontOptions(10.5f));
        g.setColour(track->muted ? juce::Colour(0xffff8a65) : juce::Colour(0xff9aa5b1));
        g.drawText(flags, indent, y + 18, headerWidth - indent - 4, 12, juce::Justification::left);
        g.setColour(juce::Colour(0xff2c313a));
        g.drawHorizontalLine(y + rowHeight - 1, 0.0f, static_cast<float>(width));
    }

    // Clips, with what they contain: a waveform for audio, a note roll for MIDI, fade ramps.
    const double tempoBpm = std::max(1.0, info.tempo);
    for (const auto& clip : clips) {
        const auto found = rowOf.find(clip.trackId);
        if (found == rowOf.end() || clip.placement.endBeat() < startBeat || clip.placement.startBeat > endBeat)
            continue;
        const int y = ruler + found->second * rowHeight;
        const float x0 = std::max(static_cast<float>(lane.getX()), xOf(clip.placement.startBeat));
        const float x1 = std::min(static_cast<float>(lane.getRight()), xOf(clip.placement.endBeat()));
        const auto box = juce::Rectangle<float>(x0, static_cast<float>(y + 2), std::max(1.0f, x1 - x0),
                                                static_cast<float>(rowHeight - 5));
        const auto colour = clip.colour.isTransparent() ? juce::Colour(0xff5c6bc0) : clip.colour;
        g.setColour(colour.withAlpha(clip.enabled ? 0.35f : 0.12f));
        g.fillRoundedRectangle(box, 3.0f);
        g.setColour(colour.withAlpha(0.9f));
        g.drawRoundedRectangle(box, 3.0f, 1.0f);
        const auto body = box.reduced(1.0f, 12.0f).withY(box.getY() + 12.0f);
        if (clip.isAudio()) {
            for (const auto& event : clip.events()) {
                const juce::File file(event.sourceFilePath());
                auto& source = sourceFor(file);
                auto* reader = source.reader.get();
                if (reader == nullptr)
                    continue;
                const double duration = event.sourceDurationSeconds();
                const double eventFirst = std::max(startBeat, clip.placement.startBeat + event.startBeat);
                const double eventLast = std::min({endBeat, clip.placement.startBeat + event.endBeat(),
                                                   beatOf(clip, event, duration, tempoBpm)});
                if (eventLast <= eventFirst)
                    continue;
                const auto& peaks = source.peaks;
                const int px0 = static_cast<int>(xOf(eventFirst));
                const int px1 = static_cast<int>(xOf(eventLast));
                const double s0 = sourceSecondsAt(clip, event, eventFirst, tempoBpm, duration);
                const double s1 = sourceSecondsAt(clip, event, eventLast, tempoBpm, duration);
                const float mid = body.getCentreY();
                const float half = body.getHeight() * 0.5f;
                g.setColour(colour.brighter(0.6f).withAlpha(clip.enabled ? 0.95f : 0.4f));
                for (int px = px0; px < px1; ++px) {
                    const double a = s0 + (s1 - s0) * (px - px0) / std::max(1, px1 - px0);
                    const double b = s0 + (s1 - s0) * (px + 1 - px0) / std::max(1, px1 - px0);
                    const auto from = static_cast<juce::int64>(a * reader->sampleRate);
                    const auto to = std::max(from + 1, static_cast<juce::int64>(b * reader->sampleRate));
                    float level = 0.0f;
                    if (peaks != nullptr) {
                        for (int c = 0; c < peaks->getNumChannels(); ++c) {
                            const auto mm = peaks->getMinMaxForRange(c, from, to);
                            level = std::max({level, std::abs(mm.min), std::abs(mm.max)});
                        }
                    } else {
                        juce::Range<float> ranges[2];
                        reader->readMaxLevels(from, static_cast<juce::int64>(to - from), ranges,
                                              std::min(2, static_cast<int>(reader->numChannels)));
                        for (int c = 0; c < std::min(2, static_cast<int>(reader->numChannels)); ++c)
                            level = std::max({level, std::abs(ranges[c].getStart()), std::abs(ranges[c].getEnd())});
                    }
                    level *= juce::Decibels::decibelsToGain(clip.volumeDB + clip.gainDB);
                    level = std::min(level, 1.0f);
                    g.drawVerticalLine(px, mid - level * half, mid + level * half + 1.0f);
                }
                // Fade ramps as lines from the corners.
                g.setColour(juce::Colours::white.withAlpha(0.8f));
                if (event.fadeInSeconds > 0.0) {
                    const double fadeEndBeat = beatAtSeconds(api, secondsAtBeat(api, clip.placement.startBeat + event.startBeat) + event.fadeInSeconds);
                    g.drawLine(xOf(clip.placement.startBeat + event.startBeat), body.getBottom(), xOf(fadeEndBeat), body.getY(), 1.2f);
                }
                if (event.fadeOutSeconds > 0.0) {
                    const double eventEnd = clip.placement.startBeat + event.endBeat();
                    const double fadeStartBeat = beatAtSeconds(api, secondsAtBeat(api, eventEnd) - event.fadeOutSeconds);
                    g.drawLine(xOf(fadeStartBeat), body.getY(), xOf(eventEnd), body.getBottom(), 1.2f);
                }
            }
        } else if (!clip.midiNotes.empty()) {
            int lo = 127, hi = 0;
            for (const auto& note : clip.midiNotes) {
                lo = std::min(lo, note.noteNumber);
                hi = std::max(hi, note.noteNumber);
            }
            const int span = std::max(12, hi - lo + 1);
            g.setColour(colour.brighter(0.7f));
            for (const auto& note : clip.midiNotes) {
                const double noteStart = clip.placement.startBeat + note.startBeat;
                if (noteStart > clip.placement.endBeat() || noteStart > endBeat)
                    continue;
                const float nx0 = std::max(box.getX(), xOf(noteStart));
                const float nx1 = std::min(box.getRight(), xOf(noteStart + note.lengthBeats));
                const float ny = body.getBottom() - (note.noteNumber - lo + 1) * body.getHeight() / span;
                g.fillRect(juce::Rectangle<float>(nx0, ny, std::max(1.5f, nx1 - nx0), std::max(1.5f, body.getHeight() / span)));
            }
        }
        g.setColour(juce::Colours::white.withAlpha(clip.enabled ? 0.95f : 0.5f));
        g.setFont(juce::FontOptions(10.5f, juce::Font::bold));
        g.drawText(juce::String(clip.id) + " " + clip.name, box.reduced(3.0f, 1.0f).withHeight(12.0f).toNearestInt(),
                   juce::Justification::left, true);
    }

    graphics.reset();
    auto result = object();
    put(result, "start", position(api, startBeat));
    put(result, "end", position(api, endBeat));
    put(result, "trackRows", static_cast<int>(rows.size()));
    put(result, "clipCount", static_cast<int>(clips.size()));
    put(result, "legend", "Rows are tracks (id, name, volume, M=muted, S=solo, REC=armed). Boxes are "
                          "clips labelled 'id name'; audio clips show their waveform scaled by clip "
                          "gain, MIDI clips their notes; white diagonals are fades; green shading is "
                          "the loop; vertical coloured lines are markers. Numbers on the ruler are bars.");
    return imageResult(result, image, "timeline", input, 0.0f);
}

// ---------------------------------------------------------------------------
// ui.screenshot
// ---------------------------------------------------------------------------

namespace {
juce::Image captureWindow(juce::Component& window, bool allowComponentSnapshot) {
#if JUCE_WINDOWS
    // PrintWindow sees the plugin editors and GPU-drawn content a JUCE snapshot misses.
    if (auto* peer = window.getPeer()) {
        auto* hwnd = static_cast<HWND>(peer->getNativeHandle());
        RECT rect{};
        if (hwnd != nullptr && !IsIconic(hwnd) && GetWindowRect(hwnd, &rect)) {
            const int w = rect.right - rect.left;
            const int h = rect.bottom - rect.top;
            if (w > 0 && h > 0 && static_cast<std::int64_t>(w) * h <= 32'000'000) {
                HDC screen = GetDC(nullptr);
                HDC memory = CreateCompatibleDC(screen);
                BITMAPINFO bmi{};
                bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bmi.bmiHeader.biWidth = w;
                bmi.bmiHeader.biHeight = -h;
                bmi.bmiHeader.biPlanes = 1;
                bmi.bmiHeader.biBitCount = 32;
                bmi.bmiHeader.biCompression = BI_RGB;
                void* bits = nullptr;
                HBITMAP bitmap = CreateDIBSection(memory, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
                juce::Image image;
                if (bitmap != nullptr && bits != nullptr) {
                    auto* old = SelectObject(memory, bitmap);
                    constexpr UINT renderFullContent = 2;
                    if (PrintWindow(hwnd, memory, renderFullContent)) {
                        image = juce::Image(juce::Image::RGB, w, h, false, juce::SoftwareImageType());
                        juce::Image::BitmapData data(image, juce::Image::BitmapData::writeOnly);
                        const auto* source = static_cast<const juce::uint8*>(bits);
                        for (int y = 0; y < h; ++y)
                            for (int x = 0; x < w; ++x) {
                                const auto* p = source + (static_cast<std::size_t>(y) * w + x) * 4;
                                data.setPixelColour(x, y, juce::Colour(p[2], p[1], p[0]));
                            }
                    }
                    SelectObject(memory, old);
                    DeleteObject(bitmap);
                }
                DeleteDC(memory);
                ReleaseDC(nullptr, screen);
                if (image.isValid())
                    return image;
            }
        }
        if (hwnd != nullptr && IsIconic(hwnd))
            return {};
    }
    if (!allowComponentSnapshot)
        return {};
#else
    juce::ignoreUnused(allowComponentSnapshot);
#endif
    if (static_cast<std::int64_t>(window.getWidth()) * window.getHeight() > 32'000'000)
        return {};
    return window.createComponentSnapshot(window.getLocalBounds(), true, 1.0f);
}
}  // namespace

HandlerResult uiScreenshot(MagdaApi&, const juce::var& input, const RequestContext&) {
    const bool all = input["windows"].toString() == "all";
    const int maxWidth = juce::jlimit(320, 3840, static_cast<int>(input.getProperty("maxWidth", 1600)));
    std::vector<juce::Component*> windows;
    auto& desktop = juce::Desktop::getInstance();
    juce::Component* main = nullptr;
    for (int i = 0; i < desktop.getNumComponents(); ++i) {
        auto* component = desktop.getComponent(i);
        if (component == nullptr || !component->isShowing() || component->getWidth() < 50 ||
            component->getHeight() < 50)
            continue;
        if (dynamic_cast<MainWindow*>(component) != nullptr)
            main = component;
        else if (all)
            windows.push_back(component);
    }
    if (main != nullptr)
        windows.insert(windows.begin(), main);
    if (windows.empty())
        return HandlerResult::fail(ErrorCode::Conflict, "no matching MAGDA window is showing");

    auto result = object();
    juce::Array<juce::var> images;
    juce::Array<juce::var> titles;
    juce::Array<juce::var> missed;
    for (auto* window : windows) {
        auto image = images.size() < 8 ? captureWindow(*window, window == main) : juce::Image();
        if (!image.isValid()) {
            missed.add(window->getName());
            continue;
        }
        const double scale = std::min({1.0, static_cast<double>(maxWidth) / image.getWidth(),
                                       2160.0 / image.getHeight()});
        if (scale < 1.0)
            image = image.rescaled(std::max(1, juce::roundToInt(scale * image.getWidth())),
                                   std::max(1, juce::roundToInt(scale * image.getHeight())),
                                   juce::Graphics::highResamplingQuality);
        images.add(imagePayload(image, "screenshot", input, 0.85f));
        titles.add(window->getName());
    }
    if (images.isEmpty())
        return HandlerResult::fail(ErrorCode::InternalError, "the window could not be captured");
    put(result, "windowNames", titles);
    put(result, "uncapturedWindowNames", missed);
    put(result, "image", images[0]);
    if (images.size() > 1)
        put(result, "images", images);
    return HandlerResult::unchanged(result);
}

}  // namespace magda::remote::handlers
