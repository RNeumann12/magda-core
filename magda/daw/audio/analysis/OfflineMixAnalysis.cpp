// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#include "OfflineMixAnalysis.hpp"

#include <juce_audio_formats/juce_audio_formats.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <ranges>

#include "../../core/StringTable.hpp"
#include "../../core/TrackManager.hpp"
#include "../../core/UserAlert.hpp"
#include "../../engine/AudioEngine.hpp"
#include "../../project/ProjectManager.hpp"
#include "MixAnalysisInput.hpp"

namespace magda::daw::audio {

namespace {

std::atomic_bool offlineAnalysisRunning = false;
constexpr auto mixSampleBudget = static_cast<juce::int64>(128) * 1024 * 1024;

// Load a rendered WAV into an in-memory buffer. Returns false on read failure.
bool loadWav(juce::AudioFormatManager& fm, const juce::File& file, juce::AudioBuffer<float>& out,
             double& sampleRateOut, juce::int64& remainingSamples) {
    std::unique_ptr<juce::AudioFormatReader> reader(fm.createReaderFor(file.createInputStream()));
    if (reader == nullptr || reader->lengthInSamples <= 0 || reader->numChannels == 0 ||
        reader->numChannels > 2)
        return false;
    if (reader->lengthInSamples > remainingSamples / reader->numChannels) {
        remainingSamples = 0;
        return false;
    }
    sampleRateOut = reader->sampleRate;
    out.setSize(static_cast<int>(reader->numChannels), static_cast<int>(reader->lengthInSamples),
                false, true, false);
    if (!reader->read(&out, 0, static_cast<int>(reader->lengthInSamples), 0, true,
                      reader->numChannels == 2))
        return false;
    remainingSamples -= reader->lengthInSamples * reader->numChannels;
    return true;
}

// Format a duration for the "time left" readout: "Xm Ys" past a minute, else "Xs".
juce::String formatSeconds(double seconds) {
    const int s = juce::jmax(0, juce::roundToInt(seconds));
    if (s >= 60)
        return juce::String(s / 60) + "m " + juce::String(s % 60) + "s";
    return juce::String(s) + "s";
}

bool runOnMessageThreadBlocking(std::function<void()> operation) {
    auto* messageManager = juce::MessageManager::getInstanceWithoutCreating();
    if (messageManager == nullptr || messageManager->isThisTheMessageThread()) {
        operation();
        return true;
    }

    enum class State { Queued, Running, Cancelled, Finished, Failed };
    struct SharedOperation {
        explicit SharedOperation(std::function<void()> op) : operation(std::move(op)) {}
        std::function<void()> operation;
        std::atomic<State> state{State::Queued};
        juce::WaitableEvent completed;
    };

    auto shared = std::make_shared<SharedOperation>(std::move(operation));
    if (!juce::MessageManager::callAsync([shared]() {
            auto expected = State::Queued;
            if (!shared->state.compare_exchange_strong(expected, State::Running)) {
                shared->completed.signal();
                return;
            }
            // A throw here runs on the message thread and must not escape:
            // uncaught, it would propagate into JUCE's dispatch loop and
            // take the whole app down instead of just failing this render.
            try {
                shared->operation();
                shared->state.store(State::Finished);
            } catch (const std::exception& e) {
                juce::Logger::writeToLog(juce::String("[runOnMessageThreadBlocking] ") + e.what());
                shared->state.store(State::Failed);
            } catch (...) {
                juce::Logger::writeToLog("[runOnMessageThreadBlocking] unknown exception");
                shared->state.store(State::Failed);
            }
            shared->completed.signal();
        }))
        return false;

    constexpr int kMessageThreadTimeoutMs = 5000;
    if (shared->completed.wait(kMessageThreadTimeoutMs))
        return shared->state.load() == State::Finished;

    auto expected = State::Queued;
    if (shared->state.compare_exchange_strong(expected, State::Cancelled))
        return false;

    // The callback started before the queue timeout. Its operations are limited
    // to render-session/task construction or destruction, so let that bounded
    // critical section finish to keep its captured objects alive. The shutdown
    // deadlock case is the Queued state handled above.
    shared->completed.wait();
    return shared->state.load() == State::Finished;
}

class MessageThreadRenderSession {
  public:
    explicit MessageThreadRenderSession(AudioEngine& engine) : engine_(engine) {}

    ~MessageThreadRenderSession() {
        try {
            close();
        } catch (const std::exception& e) {
            juce::Logger::writeToLog(juce::String("[MessageThreadRenderSession] ") + e.what());
            juce::MessageManager::callAsync(
                [] { magda::notifyUserAlert(magda::tr("mix_analysis.cleanup_failed")); });
        } catch (...) {
            juce::Logger::writeToLog("[MessageThreadRenderSession] unknown exception");
            juce::MessageManager::callAsync(
                [] { magda::notifyUserAlert(magda::tr("mix_analysis.cleanup_failed")); });
        }
    }

    bool open() {
        return runOnMessageThreadBlocking([this] {
                   if (!engine_.hasActiveEdit() || engine_.isRecording())
                       return;
                   projectGeneration_ = ProjectManager::getInstance().getProjectGeneration();
                   resumePlayback_ = engine_.isPlaying();
                   session_ = engine_.createOfflineRenderSession(false);
               }) &&
               session_ != nullptr;
    }

    std::unique_ptr<OfflineRenderTask> createTask(const OfflineRenderRequest& request) {
        std::unique_ptr<OfflineRenderTask> task;
        if (!runOnMessageThreadBlocking(
                [this, &request, &task]() { task = session_->createTask(request); }))
            return nullptr;
        return task;
    }

    void close() {
        if (!session_)
            return;
        if (!runOnMessageThreadBlocking([this] {
                session_.reset();
                if (resumePlayback_ && engine_.hasActiveEdit() &&
                    ProjectManager::getInstance().getProjectGeneration() == projectGeneration_)
                    engine_.play();
            }))
            session_.reset();
    }

  private:
    AudioEngine& engine_;
    std::unique_ptr<OfflineRenderSession> session_;
    std::uint64_t projectGeneration_ = 0;
    bool resumePlayback_ = false;
};

// Run one offline render pass to outFile, blocking until done.
bool renderPass(MessageThreadRenderSession& session, OfflineRenderRequest request,
                const juce::File& outFile, std::optional<TrackId> trackId, bool useMasterPlugins,
                std::atomic<bool>& cancel, const std::function<void(float)>& onProgress) {
    request.destination = outFile;
    request.useMasterPlugins = useMasterPlugins;
    if (trackId)
        request.trackIds = {*trackId};

    auto task = session.createTask(request);
    if (!task)
        return false;

    return task->run([&cancel]() { return cancel.load(); }, onProgress).success;
}

// Background driver: owns itself, deletes on completion. Setup runs in the ctor
// (message thread); the render passes + measurement run in run() (background).
class AnalysisJob : public juce::Thread {
  public:
    AnalysisJob(AudioEngine& engine, OfflineMixAnalysis::Request request,
                OfflineMixAnalysis::ProgressFn onProgress,
                OfflineMixAnalysis::CompletionFn onComplete,
                OfflineMixAnalysis::MeasuredFn onMeasured, OfflineMixAnalysis::CancelToken cancel)
        : juce::Thread("OfflineMixAnalysis"),
          engine_(engine),
          request_(std::move(request)),
          onProgress_(std::move(onProgress)),
          onComplete_(std::move(onComplete)),
          onMeasured_(std::move(onMeasured)),
          cancel_(std::move(cancel)) {
        startThread();
    }

    ~AnalysisJob() override {
        cancel_->store(true);
        stopThread(8000);
    }

  private:
    void run() override {
        auto result = doWork();

        // Restore + deliver + self-destruct on the message thread.
        juce::MessageManager::callAsync([this, result = std::move(result)]() mutable {
            offlineAnalysisRunning.store(false);
            if (onComplete_)
                onComplete_(std::move(result));
            delete this;
        });
    }

    // Progress is posted with a COPY of the callback (not `this`) so a queued
    // progress message is safe even if the job has already self-destructed.
    void postProgress(const juce::String& message, double fraction = -1.0) {
        auto cb = onProgress_;
        auto progress = request_.onProgressFraction;
        juce::MessageManager::callAsync([cb, progress, message, fraction]() {
            if (cb)
                cb(message);
            if (progress && fraction >= 0.0)
                progress(fraction);
        });
    }

    OfflineMixAnalysis::Result doWork() {
        OfflineMixAnalysis::Result err;

        // Render at a reduced sample rate to speed up the N-pass deep render.
        // Mix measurements (loudness, dynamics, stereo, tonal balance) don't need
        // full bandwidth; 22.05 kHz keeps musically relevant HF (Nyquist ~11 kHz)
        // while roughly halving render + measurement cost per pass. This is the
        // cheap lever -- the structural win is a single-pass tap render.
        constexpr double kAnalysisSampleRate = 22050.0;
        const double sampleRate = kAnalysisSampleRate;

        struct Track {
            TrackId id;
            juce::String name;
            std::string role;
            std::vector<std::string> chain;
        };
        const bool deep = request_.depth == OfflineMixAnalysis::Depth::Deep;
        BeatRange musicalRange;
        std::vector<Track> tracks;
        if (!runOnMessageThreadBlocking([&] {
                if (cancel_->load())
                    return;
                musicalRange = {{0.0}, {engine_.getEditLengthBeats().value}};
                if (request_.range == OfflineMixAnalysis::RangeMode::LoopRange) {
                    const auto loop = engine_.getLoopRegionBeats();
                    if (loop.isValid())
                        musicalRange = loop;
                }
                if (!deep)
                    return;
                auto& manager = TrackManager::getInstance();
                const auto capture = [&](const TrackInfo& track) {
                    tracks.push_back({track.id, track.name,
                                      manager.getPrimaryInstrument(track.id) ? "MIDI" : "audio",
                                      manager.getChainSummary(track.id)});
                };
                if (request_.trackSet.empty()) {
                    for (const auto& track : manager.getTracks())
                        if (traitsOf(track.type).isRendered)
                            capture(track);
                } else {
                    for (const auto id : request_.trackSet)
                        if (const auto* track = manager.getTrack(id))
                            capture(*track);
                }
            }) || cancel_->load()) {
            err.hasError = true;
            err.error = cancel_->load() ? "Cancelled." : "Could not read the mix analysis range.";
            return err;
        }

        OfflineRenderRequest base;
        base.bitDepth = 24;
        base.sampleRate = sampleRate;
        base.usePlugins = true;
        base.range = musicalRange;
        base.tailSeconds = 2.0;

        MessageThreadRenderSession renderSession(engine_);
        if (!renderSession.open()) {
            err.hasError = true;
            err.error = "Could not prepare the edit for offline analysis.";
            return err;
        }

        const auto tempDir = juce::File::getSpecialLocation(juce::File::tempDirectory);

        juce::AudioFormatManager fm;
        fm.registerBasicFormats();

        const int totalPasses = 1 + static_cast<int>(tracks.size());

        // Progress + ETA across all passes. Each pass reports its own 0..1 render
        // progress; we fold that into an overall fraction and extrapolate the time
        // left from elapsed wall-clock. Throttled so the chat is not flooded.
        const auto startTime = std::chrono::steady_clock::now();
        int passesDone = 0;
        double lastPct = -1.0;
        auto lastPost = startTime;
        juce::String phaseLabel = "Rendering mix...";  // set per pass (which track / the master)
        auto reportProgress = [&](float passFraction) {
            const double overall =
                totalPasses > 0
                    ? (passesDone + juce::jlimit(0.0f, 1.0f, passFraction)) / totalPasses
                    : 0.0;
            const auto now = std::chrono::steady_clock::now();
            const double pct = overall * 100.0;
            const double sinceMs =
                std::chrono::duration<double, std::milli>(now - lastPost).count();
            if (pct - lastPct < 1.0 && sinceMs < 250.0)
                return;  // throttle
            lastPct = pct;
            lastPost = now;
            juce::String msg;
            msg << phaseLabel << "  " << juce::roundToInt(pct) << "%";
            if (overall > 0.05) {
                const double elapsed = std::chrono::duration<double>(now - startTime).count();
                msg << "  (~" << formatSeconds(elapsed * (1.0 - overall) / overall) << " left)";
            }
            postProgress(msg, overall);
        };

        // --- master / sum pass (both depths need it) ---
        phaseLabel = deep ? "Rendering mix (master)..." : "Rendering mix...";
        postProgress(phaseLabel);
        auto masterFile = tempDir.getNonexistentChildFile("magda_mix_master", ".wav");
        if (!renderPass(renderSession, base, masterFile, std::nullopt, true, *cancel_,
                        reportProgress)) {
            masterFile.deleteFile();
            err.hasError = true;
            err.error = cancel_->load() ? "Cancelled." : "Mix render failed.";
            return err;
        }
        ++passesDone;

        juce::AudioBuffer<float> masterBuf;
        double masterSr = sampleRate;
        auto remainingSamples = mixSampleBudget;
        const auto tooLarge = "The rendered mix exceeds the analysis memory limit. Use a shorter range or fewer tracks.";
        const bool masterOk = loadWav(fm, masterFile, masterBuf, masterSr, remainingSamples);
        masterFile.deleteFile();
        if (!masterOk) {
            err.hasError = true;
            err.error = remainingSamples == 0 ? tooLarge : "Could not read the rendered mix.";
            return err;
        }

        MixAnalysisData measurements;

        if (request_.depth == OfflineMixAnalysis::Depth::Shallow) {
            postProgress("Measuring mix...");
            auto mix = MixAnalysisInput::fingerprint(masterBuf, masterSr, "Mix", "master");
            measurements.master = mix;
            measurements.tracks.push_back(std::move(mix));
        } else {
            // Buffers must outlive the build() call; unique_ptr keeps Source
            // pointers stable as the vector grows.
            std::vector<std::unique_ptr<juce::AudioBuffer<float>>> stemBufs;
            std::vector<MixAnalysisInput::Source> sources;
            std::vector<const Track*> measuredTracks;
            stemBufs.reserve(tracks.size());
            sources.reserve(tracks.size());
            measuredTracks.reserve(tracks.size());

            const int total = static_cast<int>(tracks.size());
            int skipped = 0;
            for (int i = 0; i < total; ++i) {
                if (cancel_->load()) {
                    err.hasError = true;
                    err.error = "Cancelled.";
                    return err;
                }
                const auto& track = tracks[static_cast<size_t>(i)];
                passesDone = 1 + i;  // master pass + tracks finished so far

                // Name the current pass so the user sees track-by-track progress.
                // Reset lastPct so the new label posts immediately (not throttled).
                phaseLabel = "Rendering: " + track.name + "  (" + juce::String(i + 1) + "/" +
                             juce::String(total) + ")";
                lastPct = -1.0;

                auto stemFile = tempDir.getNonexistentChildFile("magda_mix_stem", ".wav");
                // Stems are pre-master (useMasterPlugins=false) so each is comparable.
                if (!renderPass(renderSession, base, stemFile, track.id, false, *cancel_,
                                reportProgress)) {
                    stemFile.deleteFile();
                    ++skipped;
                    continue;
                }

                auto buf = std::make_unique<juce::AudioBuffer<float>>();
                double stemSr = sampleRate;
                const bool ok = loadWav(fm, stemFile, *buf, stemSr, remainingSamples);
                stemFile.deleteFile();
                if (!ok) {
                    if (remainingSamples == 0) {
                        err.hasError = true;
                        err.error = tooLarge;
                        return err;
                    }
                    ++skipped;
                    continue;
                }

                MixAnalysisInput::Source src;
                src.name = track.name;
                src.audio = buf.get();
                stemBufs.push_back(std::move(buf));
                sources.push_back(std::move(src));
                measuredTracks.push_back(&track);
            }

            if (sources.empty()) {
                err.hasError = true;
                err.error = "No tracks could be rendered for analysis.";
                return err;
            }

            postProgress("Analysing tracks...");
            MixAnalysisInput::Options opts;
            opts.numSegments = request_.numSegments;
            measurements = MixAnalysisInput::build(masterSr, sources, &masterBuf, {}, opts);

            for (auto&& [measured, track] : std::views::zip(measurements.tracks, measuredTracks)) {
                measured.role = track->role;
                measured.chain = track->chain;
            }

            if (skipped > 0)
                postProgress(juce::String(skipped) + " track(s) skipped (render/read failed).");
        }

        // Song-level context.
        if (request_.bpm > 0.0f)
            measurements.bpm = request_.bpm;
        measurements.genre = request_.genre;

        // Agent interpretation is an upper-layer concern. This DAW service only
        // renders and measures, then delivers the neutral data model.
        if (onMeasured_) {
            auto cb = onMeasured_;
            juce::MessageManager::callAsync([cb, measurements = std::move(measurements)]() mutable {
                cb(std::move(measurements));
            });
        }
        return {};
    }

    AudioEngine& engine_;
    OfflineMixAnalysis::Request request_;
    OfflineMixAnalysis::ProgressFn onProgress_;
    OfflineMixAnalysis::CompletionFn onComplete_;
    OfflineMixAnalysis::MeasuredFn onMeasured_;
    OfflineMixAnalysis::CancelToken cancel_;
};

}  // namespace

OfflineMixAnalysis::CancelToken OfflineMixAnalysis::start(AudioEngine& engine, Request request,
                                                          ProgressFn onProgress,
                                                          CompletionFn onComplete,
                                                          MeasuredFn onMeasured) {
    if (!engine.hasActiveEdit()) {
        Result r;
        r.hasError = true;
        r.error = "No active edit to analyse.";
        if (onComplete)
            onComplete(std::move(r));
        return nullptr;
    }
    if (engine.isRecording()) {
        if (onComplete)
            onComplete({.hasError = true, .error = "Stop recording before running mix analysis."});
        return nullptr;
    }
    if (offlineAnalysisRunning.exchange(true)) {
        if (onComplete)
            onComplete({.hasError = true, .error = "A mix analysis is already running."});
        return nullptr;
    }

    try {
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        // Self-owning: deletes itself on the message thread when the work completes.
        [[maybe_unused]] auto* job =
            new AnalysisJob(engine, std::move(request), std::move(onProgress), std::move(onComplete),
                            std::move(onMeasured), cancel);
        return cancel;
    } catch (...) {
        offlineAnalysisRunning.store(false);
        throw;
    }
}

bool OfflineMixAnalysis::isRunning() {
    return offlineAnalysisRunning.load();
}

}  // namespace magda::daw::audio
