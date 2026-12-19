// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

// Musical listening for remote clients: pitch and tuning of a line, tempo and how it sits on
// the project grid, and key. Each runs as a job: the request only gathers which audio to read,
// a worker reads and analyses it, and the result is placed on the timeline on completion.

#include <juce_audio_formats/juce_audio_formats.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "../core/ClipInfo.hpp"
#include "../core/TempoMap.hpp"
#include "../project/ProjectInfo.hpp"
#include "ai_listening.hpp"
#include "clip_api.hpp"
#include "magda_api.hpp"
#include "project_api.hpp"
#include "remote_bar_position.hpp"
#include "remote_engine_jobs.hpp"
#include "remote_handlers.hpp"
#include "remote_jobs.hpp"

namespace magda::remote::handlers {
namespace {

constexpr double kMaxSeconds = 10.0 * 60.0;
constexpr std::size_t kMaxResultBytes = 60 * 1024;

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

double rounded(double value, int places) {
    const double scale = std::pow(10.0, places);
    return std::isfinite(value) ? std::round(value * scale) / scale : 0.0;
}

/// A stretch of one audio file and where it plays, in seconds from the region's start.
struct Piece {
    juce::File file;
    double sourceStart = 0.0;
    double seconds = 0.0;
    double offset = 0.0;
};

struct Region {
    std::vector<Piece> pieces;
    bool onTimeline = false;
    double startSeconds = 0.0;  ///< timeline seconds of the region start (clip), or file seconds
    double lengthSeconds = 0.0;
    juce::var describe;
    juce::StringArray notes;  ///< what the reading leaves out
};

struct Work {
    Region region;
    std::vector<float> mono;
    double rate = 0.0;
    juce::var analysis;
    juce::String error;
    std::shared_ptr<std::atomic_bool> cancelled = std::make_shared<std::atomic_bool>(false);
};

double secondsAt(MagdaApi& api, double beat) {
    if (const auto* tempo = api.project().tempoMap())
        return tempo->beatToTime(beat);
    return beat * 60.0 / std::max(1.0, api.project().getCurrentProjectInfo().tempo);
}

double beatAt(MagdaApi& api, double seconds) {
    if (const auto* tempo = api.project().tempoMap())
        return tempo->timeToBeat(seconds);
    return seconds * std::max(1.0, api.project().getCurrentProjectInfo().tempo) / 60.0;
}

/// Seconds into the region as a timeline position (beat, bar.beat.tick, seconds), or file seconds.
juce::var placed(MagdaApi& api, const Region& region, double seconds) {
    auto result = object();
    const double absolute = region.startSeconds + seconds;
    put(result, "seconds", rounded(absolute, 3));
    if (region.onTimeline) {
        const double beat = beatAt(api, absolute);
        const auto& info = api.project().getCurrentProjectInfo();
        const auto perBar = std::max(0.25, info.beatsPerBar());
        put(result, "beat", rounded(beat, 3));
        put(result, "bar",
            formatBarAtBeat(api.project().tempoMap(), beat, perBar,
                            std::max(1, info.timeSignatureDenominator)));
    }
    return result;
}

/// What to read for a clip (source mode: the files as placed, no stretch or clip gain).
std::optional<Region> clipRegion(MagdaApi& api, const juce::var& input, juce::String& error) {
    const auto clipId = static_cast<ClipId>(static_cast<int>(input["clipId"]));
    const auto* clip = api.clips().getClip(clipId);
    if (clip == nullptr || !clip->isAudio()) {
        error = clip == nullptr
                    ? "clip " + juce::String(clipId) + " not found"
                    : "clip " + juce::String(clipId) + " is MIDI; listen to a render of it instead";
        return std::nullopt;
    }
    const double first =
        std::max(clip->placement.startBeat,
                 static_cast<double>(input.getProperty("startBeat", clip->placement.startBeat)));
    const double last =
        std::min(clip->placement.endBeat(),
                 static_cast<double>(input.getProperty("endBeat", clip->placement.endBeat())));
    if (last <= first) {
        error = "startBeat and endBeat leave nothing of the clip";
        return std::nullopt;
    }
    Region region;
    region.onTimeline = true;
    region.startSeconds = secondsAt(api, first);
    region.lengthSeconds = secondsAt(api, last) - region.startSeconds;
    for (const auto& event : clip->events()) {
        const double eventStart = clip->placement.startBeat + event.startBeat;
        const double eventEnd = clip->placement.startBeat + event.endBeat();
        const double from = std::max(first, eventStart);
        const double to = std::min(last, eventEnd);
        if (to <= from)
            continue;
        if (std::abs(event.speedRatio - 1.0) > 1e-6 || !event.warpMarkers.empty())
            region.notes.add("an event is stretched or warped; its audio is read unstretched");
        if (event.reversed)
            region.notes.add("an event is reversed; its audio is read forwards");
        Piece piece;
        piece.file = juce::File(event.sourceFilePath());
        piece.offset = secondsAt(api, from) - region.startSeconds;
        piece.seconds = secondsAt(api, to) - secondsAt(api, from);
        piece.sourceStart =
            event.anchorSeconds() + (secondsAt(api, from) - secondsAt(api, eventStart));
        region.pieces.push_back(piece);
    }
    if (clip->loopEnabled)
        region.notes.add("the clip loops; only its first pass is read");
    if (region.pieces.empty()) {
        error = "the clip plays no audio in that range";
        return std::nullopt;
    }
    auto describe = object();
    put(describe, "kind", "clip");
    put(describe, "clipId", clipId);
    put(describe, "name", clip->name);
    put(describe, "trackId", clip->trackId);
    region.describe = describe;
    return region;
}

std::optional<Region> fileRegion(const juce::var& input, juce::String& error) {
    const auto path = input["file"].toString();
    const juce::File file(path);
    if (!juce::File::isAbsolutePath(path) || !file.existsAsFile()) {
        error = "file must be an absolute path to an existing audio file";
        return std::nullopt;
    }
    Region region;
    region.startSeconds =
        std::max(0.0, static_cast<double>(input.getProperty("startSeconds", 0.0)));
    const double end = static_cast<double>(input.getProperty("endSeconds", 1.0e9));
    Piece piece;
    piece.file = file;
    piece.sourceStart = region.startSeconds;
    piece.seconds = end - region.startSeconds;  // clamped to the file when read
    region.pieces.push_back(piece);
    region.lengthSeconds = piece.seconds;
    auto describe = object();
    put(describe, "kind", "file");
    put(describe, "path", file.getFullPathName());
    region.describe = describe;
    return region;
}

/// Worker side: the region's audio as one mono buffer at the first file's rate.
void readRegion(Work& work) {
    juce::AudioFormatManager formats;
    formats.registerBasicFormats();
    auto& region = work.region;
    for (const auto& piece : region.pieces) {
        std::unique_ptr<juce::AudioFormatReader> reader(formats.createReaderFor(piece.file));
        if (reader == nullptr) {
            work.error = "cannot read " + piece.file.getFullPathName();
            return;
        }
        if (work.rate <= 0.0) {
            work.rate = reader->sampleRate;
            if (!region.onTimeline)  // a file region runs to the end of the file unless told
                region.lengthSeconds =
                    std::min(region.lengthSeconds,
                             reader->lengthInSamples / reader->sampleRate - piece.sourceStart);
            region.lengthSeconds = std::clamp(region.lengthSeconds, 0.0, kMaxSeconds);
            work.mono.assign(static_cast<std::size_t>(region.lengthSeconds * work.rate), 0.0f);
        }
        const auto first = static_cast<juce::int64>(piece.sourceStart * reader->sampleRate);
        const auto count = static_cast<int>(
            std::clamp<juce::int64>(static_cast<juce::int64>(piece.seconds * reader->sampleRate), 0,
                                    reader->lengthInSamples - first));
        if (count <= 0)
            continue;
        juce::AudioBuffer<float> buffer(static_cast<int>(std::min(2u, reader->numChannels)), count);
        reader->read(&buffer, 0, count, first, true, reader->numChannels > 1);
        const double ratio = reader->sampleRate / work.rate;
        const auto offset = static_cast<std::size_t>(piece.offset * work.rate);
        for (std::size_t i = 0; offset + i < work.mono.size(); ++i) {
            const auto at = static_cast<int>(i * ratio);
            if (at >= count)
                break;
            float sum = 0.0f;
            for (int c = 0; c < buffer.getNumChannels(); ++c)
                sum += buffer.getSample(c, at);
            work.mono[offset + i] += sum / static_cast<float>(buffer.getNumChannels());
        }
    }
    if (work.mono.empty())
        work.error = "no audio in that range";
}

using Analyse = std::function<juce::var(const std::vector<float>&, double)>;
using Finish = std::function<juce::var(MagdaApi&, const Region&, const juce::var&)>;

HandlerResult runListening(MagdaApi& api, const juce::var& input, const RequestContext& context,
                           const char* kind, Analyse analyse, Finish finish) {
    if (context.jobs == nullptr || context.engineJobs == nullptr)
        return HandlerResult::fail(ErrorCode::InternalError, "job services are unavailable");
    if (has(input, "clipId") == has(input, "file"))
        return HandlerResult::fail(ErrorCode::ValidationFailed,
                                   "pass exactly one of clipId or file");
    juce::String error;
    auto region = has(input, "clipId") ? clipRegion(api, input, error) : fileRegion(input, error);
    if (!region)
        return HandlerResult::fail(ErrorCode::ValidationFailed, error);

    auto work = std::make_shared<Work>();
    work->region = std::move(*region);
    const auto jobId =
        context.jobs->accept({.kind = kind,
                              .ownerClientId = context.clientId,
                              .requiredScope = Scope::Read,
                              .acceptedRevision = context.revision,
                              .revisionPolicy = JobRevisionPolicy::CheckAtStartOnly,
                              .projectBound = true,
                              .cancellable = true},
                             [cancelled = work->cancelled] { cancelled->store(true); });
    if (jobId.isEmpty())
        return HandlerResult::fail(ErrorCode::InternalError, "the job was not accepted");

    auto jobs = context.jobsOwner;
    auto revision = context.revisionOwner;
    auto* live = &api;
    const auto status = context.engineJobs->runFileTask(
        [work, analyse] {
            readRegion(*work);
            if (work->error.isEmpty() && !work->cancelled->load())
                work->analysis = analyse(work->mono, work->rate);
        },
        work->cancelled,
        [work, jobs, revision, jobId, live, finish] {
            if (!jobs)
                return;
            const auto now =
                revision ? revision->load(std::memory_order_acquire) : INITIAL_REVISION;
            if (work->cancelled->load())
                return void(jobs->fail(jobId, {ErrorCode::Cancelled, "cancelled", {}}, now));
            if (work->error.isNotEmpty())
                return void(jobs->fail(jobId, {ErrorCode::ValidationFailed, work->error, {}}, now));
            auto result = finish(*live, work->region, work->analysis);
            put(result, "source", work->region.describe);
            put(result, "analysedSeconds",
                rounded(work->mono.size() / std::max(1.0, work->rate), 2));
            juce::Array<juce::var> notes;
            for (const auto& note : work->region.notes)
                notes.add(note);
            put(result, "limitations", notes);
            if (juce::JSON::toString(result, true).getNumBytesAsUTF8() > kMaxResultBytes)
                return void(jobs->fail(jobId,
                                       {ErrorCode::ValidationFailed,
                                        "too much detail for one result; analyse a shorter range",
                                        {}},
                                       now));
            jobs->complete(jobId, std::move(result), now);
        });
    if (status == EngineJobStartStatus::Started)
        context.jobs->markRunning(jobId);
    else
        context.jobs->fail(jobId, {ErrorCode::Conflict, "the analysis could not start", {}},
                           context.revision);
    Error jobError;
    const auto job = context.jobs->get(jobId, context.clientId, context.scopes, jobError);
    return job ? HandlerResult::unchanged(toJson(*job)) : HandlerResult::fail(std::move(jobError));
}

std::pair<double, double> rangeFor(const juce::String& instrument) {
    if (instrument == "bass")
        return {28.0, 450.0};
    if (instrument == "voice")
        return {70.0, 1100.0};
    if (instrument == "guitar")
        return {70.0, 1400.0};
    return {40.0, 1500.0};
}

}  // namespace

HandlerResult audioPitch(MagdaApi& api, const juce::var& input, const RequestContext& context) {
    const auto [minHz, maxHz] = rangeFor(input.getProperty("instrument", "auto").toString());
    const double reference = static_cast<double>(input.getProperty("referenceHz", 440.0));
    const int limit = juce::jlimit(1, 300, static_cast<int>(input.getProperty("limit", 200)));
    return runListening(
        api, input, context, "audio.pitch",
        [=](const std::vector<float>& mono, double rate) {
            const auto frames = listening::trackPitch(mono, rate, minHz, maxHz, reference);
            const auto notes = listening::segmentNotes(frames, reference, 0.08);
            auto out = object();
            juce::Array<juce::var> list;
            for (const auto& n : notes) {
                auto e = object();
                put(e, "t", n.start);
                put(e, "len", n.end - n.start);
                put(e, "midi", n.midi);
                put(e, "hz", n.hz);
                put(e, "cents", n.cents);
                put(e, "spread", n.centsSpread);
                put(e, "clarity", n.clarity);
                list.add(e);
            }
            put(out, "notes", list);
            int voiced = 0;
            for (const auto& f : frames)
                voiced += f.hz > 0.0;
            put(out, "voicedShare",
                frames.empty() ? 0.0 : static_cast<double>(voiced) / frames.size());
            return out;
        },
        [=](MagdaApi& live, const Region& region, const juce::var& analysis) {
            auto result = object();
            juce::Array<juce::var> notes;
            std::vector<double> cents;
            std::vector<std::pair<double, juce::var>> worst;
            if (const auto* list = analysis["notes"].getArray())
                for (const auto& n : *list) {
                    const double c = static_cast<double>(n["cents"]);
                    cents.push_back(c);
                    auto e = placed(live, region, static_cast<double>(n["t"]));
                    put(e, "lengthSeconds", rounded(static_cast<double>(n["len"]), 3));
                    put(e, "note", juce::String(listening::noteName(static_cast<int>(n["midi"]))));
                    put(e, "hz", rounded(static_cast<double>(n["hz"]), 1));
                    put(e, "cents", rounded(c, 1));
                    put(e, "spreadCents", rounded(static_cast<double>(n["spread"]), 1));
                    worst.emplace_back(
                        std::abs(c) * std::min(1.0, static_cast<double>(n["len"]) / 0.3), e);
                    if (notes.size() < limit)
                        notes.add(e);
                }
            put(result, "noteCount", static_cast<int>(cents.size()));
            put(result, "notes", notes);
            put(result, "truncated", static_cast<int>(cents.size()) > limit);
            put(result, "voicedShare", rounded(static_cast<double>(analysis["voicedShare"]), 3));
            if (!cents.empty()) {
                auto summary = object();
                double mean = 0.0;
                int within10 = 0, within25 = 0;
                std::vector<double> absolute;
                for (double c : cents) {
                    mean += c;
                    absolute.push_back(std::abs(c));
                    within10 += std::abs(c) <= 10.0;
                    within25 += std::abs(c) <= 25.0;
                }
                mean /= cents.size();
                std::ranges::sort(absolute);
                put(summary, "meanCents", rounded(mean, 1));
                put(summary, "medianAbsCents", rounded(absolute[absolute.size() / 2], 1));
                put(summary, "percentWithin10Cents", rounded(100.0 * within10 / cents.size(), 1));
                put(summary, "percentWithin25Cents", rounded(100.0 * within25 / cents.size(), 1));
                put(summary, "tendency", mean > 5.0 ? "sharp" : mean < -5.0 ? "flat" : "centred");
                put(summary, "referenceHz", reference);
                std::ranges::sort(worst,
                                  [](const auto& a, const auto& b) { return a.first > b.first; });
                juce::Array<juce::var> top;
                for (std::size_t i = 0; i < worst.size() && i < 8; ++i)
                    top.add(worst[i].second);
                put(summary, "mostOutOfTune", top);
                put(result, "tuning", summary);
            }
            return result;
        });
}

HandlerResult audioTempo(MagdaApi& api, const juce::var& input, const RequestContext& context) {
    const double minBpm = static_cast<double>(input.getProperty("minBpm", 60.0));
    const double maxBpm = static_cast<double>(input.getProperty("maxBpm", 200.0));
    return runListening(
        api, input, context, "audio.tempo",
        [=](const std::vector<float>& mono, double rate) {
            const auto t = listening::estimateTempo(mono, rate, minBpm, maxBpm);
            auto out = object();
            put(out, "bpm", t.bpm);
            put(out, "confidence", t.confidence);
            put(out, "firstBeat", t.firstBeatSeconds);
            juce::Array<juce::var> candidates;
            for (const auto& [bpm, strength] : t.candidates) {
                auto c = object();
                put(c, "bpm", rounded(bpm, 2));
                put(c, "strength", rounded(strength, 3));
                candidates.add(c);
            }
            put(out, "candidates", candidates);
            return out;
        },
        [](MagdaApi& live, const Region& region, const juce::var& analysis) {
            auto result = object();
            const double bpm = static_cast<double>(analysis["bpm"]);
            put(result, "bpm", rounded(bpm, 2));
            put(result, "confidence", rounded(static_cast<double>(analysis["confidence"]), 3));
            put(result, "candidates", analysis["candidates"]);
            if (bpm <= 0.0)
                return result;
            put(result, "firstBeat",
                placed(live, region, static_cast<double>(analysis["firstBeat"])));
            if (!region.onTimeline)
                return result;
            // Against the project: same tempo (or double/half), and how far its beats sit off the
            // grid.
            const double beatTime =
                region.startSeconds + static_cast<double>(analysis["firstBeat"]);
            const double projectBpm = live.project().tempoMap() != nullptr
                                          ? live.project().tempoMap()->bpmAt(beatAt(live, beatTime))
                                          : live.project().getCurrentProjectInfo().tempo;
            auto grid = object();
            put(grid, "projectBpm", rounded(projectBpm, 2));
            double ratio = bpm / projectBpm;
            for (const double fold : {2.0, 0.5})
                if (std::abs(bpm * fold / projectBpm - 1.0) < std::abs(ratio - 1.0))
                    ratio = bpm * fold / projectBpm;
            put(grid, "tempoDifferencePercent", rounded((ratio - 1.0) * 100.0, 2));
            const double beat = beatAt(live, beatTime);
            const double nearest = std::round(beat);
            const double offsetMs = (beatTime - secondsAt(live, nearest)) * 1000.0;
            put(grid, "beatOffsetMs", rounded(offsetMs, 1));
            put(grid, "verdict",
                std::abs(ratio - 1.0) > 0.015
                    ? "the audio is at a different tempo than the project grid"
                : std::abs(offsetMs) > 25.0
                    ? juce::String("same tempo, but every beat sits about ") +
                          juce::String(std::abs(offsetMs), 0) + " ms " +
                          (offsetMs > 0 ? "late" : "early") +
                          " against the grid - move the clip by that much to line it up"
                    : "same tempo and on the grid");
            put(result, "grid", grid);
            return result;
        });
}

HandlerResult audioKey(MagdaApi& api, const juce::var& input, const RequestContext& context) {
    return runListening(
        api, input, context, "audio.key",
        [](const std::vector<float>& mono, double rate) {
            const auto k = listening::estimateKey(mono, rate);
            auto out = object();
            put(out, "key", juce::String(k.key));
            put(out, "confidence", rounded(k.confidence, 3));
            juce::Array<juce::var> ranking;
            for (const auto& [name, score] : k.ranking) {
                auto r = object();
                put(r, "key", juce::String(name));
                put(r, "correlation", rounded(score, 3));
                ranking.add(r);
            }
            put(out, "ranking", ranking);
            static const char* names[] = {"C",  "C#", "D",  "D#", "E",  "F",
                                          "F#", "G",  "G#", "A",  "A#", "B"};
            auto chroma = object();
            for (int pc = 0; pc < 12; ++pc)
                put(chroma, names[pc], rounded(k.chroma[static_cast<std::size_t>(pc)], 3));
            put(out, "pitchClassProfile", chroma);
            return out;
        },
        [](MagdaApi&, const Region&, const juce::var& analysis) { return analysis.clone(); });
}

}  // namespace magda::remote::handlers
