// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

// What analysing the mix does to a transport that is recording or playing (#3781).
#include <juce_events/juce_events.h>

#include <catch2/catch_test_macros.hpp>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

#include "../TestAudioEngine.hpp"
#include "magda/daw/audio/analysis/OfflineMixAnalysis.hpp"
#include "magda/daw/core/ClipManager.hpp"
#include "magda/daw/core/MixAnalysisService.hpp"
#include "magda/daw/core/TrackManager.hpp"
#include "magda/daw/project/ProjectManager.hpp"

using magda::daw::audio::OfflineMixAnalysis;

namespace {

/** @brief Counts its render sessions, which stop playback as the real ones do and render nothing.
 */
class SessionNotingEngine final : public magda::test::TestAudioEngine {
  public:
    std::unique_ptr<magda::OfflineRenderSession> createOfflineRenderSession(bool resume) override {
        ++sessions;
        playing = false;
        return std::make_unique<Session>(*this, resume);
    }

    int sessions = 0;
    std::function<void()> duringRender;

  private:
    struct Session final : magda::OfflineRenderSession {
        Session(SessionNotingEngine& e, bool r) : engine(e), resume(r) {}
        ~Session() override {
            if (resume)
                engine.play();
        }
        std::unique_ptr<magda::OfflineRenderTask> createTask(
            const magda::OfflineRenderRequest&) override {
            if (auto during = std::exchange(engine.duringRender, {}))
                during();
            return nullptr;
        }
        SessionNotingEngine& engine;
        bool resume;
    };
};

/** @brief Runs an analysis to its end, with @p afterStart between its start and its render. */
OfflineMixAnalysis::Result analyse(SessionNotingEngine& engine,
                                   const std::function<void()>& afterStart = {}) {
    std::optional<OfflineMixAnalysis::Result> result;
    OfflineMixAnalysis::start(engine, {.depth = OfflineMixAnalysis::Depth::Shallow}, {},
                              [&result](OfflineMixAnalysis::Result r) { result = std::move(r); });
    if (afterStart)
        afterStart();

    const auto deadline = juce::Time::getMillisecondCounter() + 10000;
    while (!result && juce::Time::getMillisecondCounter() < deadline)
        juce::MessageManager::getInstance()->runDispatchLoopUntil(5);
    REQUIRE(result.has_value());
    // The job deletes itself in the message that delivered the result.
    return *result;
}

}  // namespace

TEST_CASE("Analysing the mix leaves a recording running", "[mix-analysis][3781]") {
    juce::ScopedJuceInitialiser_GUI gui;
    SessionNotingEngine engine;
    engine.playing = true;

    SECTION("already recording") {
        engine.recording = true;
        const auto result = analyse(engine);
        CHECK(result.hasError);
        CHECK(result.error == "Stop recording before analysing the mix.");
    }

    SECTION("recording starts before the render does") {
        engine.recording = false;
        const auto result = analyse(engine, [&engine] { engine.recording = true; });
        CHECK(result.hasError);
        CHECK(result.error == "Stop recording before analysing the mix.");
    }

    CHECK(engine.sessions == 0);
    CHECK(engine.playing);
}

TEST_CASE("Analysing the mix resumes playback only if it was playing", "[mix-analysis][3781]") {
    juce::ScopedJuceInitialiser_GUI gui;
    SessionNotingEngine engine;
    engine.recording = false;

    for (const bool playing : {true, false}) {
        engine.playing = playing;
        engine.sessions = 0;
        analyse(engine);
        CHECK(engine.sessions == 1);
        CHECK(engine.playing == playing);
    }
}

TEST_CASE("Analysing the mix does not start a project opened meanwhile", "[mix-analysis]") {
    juce::ScopedJuceInitialiser_GUI gui;
    SessionNotingEngine engine;
    engine.recording = false;
    engine.playing = true;

    bool opened = false;
    engine.duringRender = [&opened] {
        using magda::ProjectManager;
        opened =
            ProjectManager::getInstance().newProject(ProjectManager::UnsavedChangesPolicy::Discard);
    };
    analyse(engine);
    REQUIRE(opened);
    CHECK_FALSE(engine.playing);
}

TEST_CASE("Analysing a project with no clips is not an error", "[mix-analysis]") {
    juce::ScopedJuceInitialiser_GUI gui;
    auto& tracks = magda::TrackManager::getInstance();
    auto& clips = magda::ClipManager::getInstance();
    auto& service = magda::MixAnalysisService::getInstance();
    clips.clearAllClips();
    tracks.clearAllTracks();
    const auto track = tracks.createTrack("A", magda::TrackType::Media);

    service.runOffline();
    CHECK_FALSE(magda::MixAnalysisService::hasClipsToAnalyze());
    CHECK_FALSE(service.isBusy());
    CHECK(service.lastError().isEmpty());

    // With a clip it goes on to the engine, and here there is none.
    clips.createMidiClipBeats(track, 0.0, 4.0);
    service.runOffline();
    CHECK(magda::MixAnalysisService::hasClipsToAnalyze());
    CHECK(service.lastError().isNotEmpty());

    service.clearLastError();
    clips.clearAllClips();
    tracks.clearAllTracks();
}
