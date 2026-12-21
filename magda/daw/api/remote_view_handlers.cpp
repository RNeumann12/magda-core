// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>

#include "../core/ClipInfo.hpp"
#include "../project/ProjectInfo.hpp"
#include "ai_audio_analysis.hpp"
#include "clip_api.hpp"
#include "magda_api.hpp"
#include "project_api.hpp"
#include "remote_bar_position.hpp"
#include "remote_handlers.hpp"
#include "view_api.hpp"

namespace magda::remote::handlers {

namespace {

juce::var object() {
    return juce::var(new juce::DynamicObject());
}

void put(juce::var& target, const juce::Identifier& key, const juce::var& value) {
    target.getDynamicObject()->setProperty(key, value);
}

/// Bar and beat in it from the tempo map, so meter changes count.
juce::var position(MagdaApi& api, double beat) {
    const int bar = barPosition(api, beat).bar;
    auto result = object();
    put(result, "beat", beat);
    put(result, "bar", bar + 1);
    put(result, "beatInBar", beat - startOfBar(api, bar) + 1.0);
    return result;
}

HandlerResult noUi() {
    return HandlerResult::fail(ErrorCode::Conflict, "MAGDA's window is not open, so there is "
                                                    "nothing to draw or capture");
}

/// One arrangement audio clip drawn over the beats of it in range (#3750).
HandlerResult clipImage(MagdaApi& api, const juce::var& input, ClipImageKind kind) {
    const auto clipId = static_cast<ClipId>(static_cast<int>(input["clipId"]));
    const auto* clip = api.clips().getClip(clipId);
    if (clip == nullptr)
        return HandlerResult::fail(ErrorCode::NotFound,
                                   "clip " + juce::String(clipId) + " not found");
    if (!clip->isAudio())
        return HandlerResult::fail(ErrorCode::ValidationFailed,
                                   "clip " + juce::String(clipId) + " is not an audio clip");
    if (clip->view != ClipView::Arrangement)
        return HandlerResult::fail(ErrorCode::Conflict, "only arrangement clips are drawn");
    if (kind == ClipImageKind::Spectrogram) {
        // Each stretch of the file is drawn where it plays once, forwards.
        if (clip->loopEnabled)
            return HandlerResult::fail(ErrorCode::Conflict,
                                       "clip " + juce::String(clipId) +
                                           " is looped; turn its loop off first");
        for (const auto& event : clip->events())
            if (event.reversed)
                return HandlerResult::fail(ErrorCode::Conflict,
                                           "clip " + juce::String(clipId) +
                                               " plays its audio backwards; un-reverse it first");
    }
    ClipImageRequest request{.clipId = clipId, .kind = kind};
    request.startBeat = std::max(clip->placement.startBeat,
                                 static_cast<double>(input.getProperty("startBeat", 0.0)));
    request.endBeat = clip->placement.endBeat();
    if (input.hasProperty("endBeat"))
        request.endBeat = std::min(request.endBeat, static_cast<double>(input["endBeat"]));
    if (request.endBeat <= request.startBeat)
        return HandlerResult::fail(ErrorCode::ValidationFailed,
                                   "the clip does not play in that range");
    request.width = input.getProperty("width", request.width);
    request.height = input.getProperty("height", request.height);

    const auto drawn = api.view().clipImage(request);
    if (!drawn)
        return noUi();
    if (!drawn->image.isValid())
        return HandlerResult::fail(ErrorCode::NotFound,
                                   "clip " + juce::String(clipId) + " not found");
    if (drawn->unreadable)
        return HandlerResult::fail(ErrorCode::InternalError,
                                   "clip " + juce::String(clipId) + "'s audio file cannot be read");
    auto result = object();
    put(result, "clipId", clipId);
    put(result, "start", position(api, request.startBeat));
    put(result, "end", position(api, request.endBeat));
    put(result, "pending", drawn->pending);
    put(result, "image",
        ai::imagePayload(drawn->image, kind == ClipImageKind::Waveform ? "waveform" : "spectrogram",
                         input, 0.0f));
    return HandlerResult::unchanged(result);
}

}  // namespace

HandlerResult clipsWaveformImage(MagdaApi& api, const juce::var& input, const RequestContext&) {
    return clipImage(api, input, ClipImageKind::Waveform);
}

HandlerResult clipsSpectrogramImage(MagdaApi& api, const juce::var& input, const RequestContext&) {
    return clipImage(api, input, ClipImageKind::Spectrogram);
}

HandlerResult timelineImage(MagdaApi& api, const juce::var& input, const RequestContext&) {
    TimelineImageRequest request;
    request.startBeat = input.getProperty("startBeat", 0.0);
    if (input.hasProperty("endBeat")) {
        request.endBeat = static_cast<double>(input["endBeat"]);
        if (*request.endBeat <= request.startBeat)
            return HandlerResult::fail(ErrorCode::ValidationFailed,
                                       "endBeat must be after startBeat");
    }
    request.width = input.getProperty("width", request.width);
    request.trackHeight = input.getProperty("trackHeight", request.trackHeight);

    const auto drawn = api.view().timelineImage(request);
    if (!drawn)
        return noUi();

    auto result = object();
    put(result, "start", position(api, drawn->startBeat));
    put(result, "end", position(api, drawn->endBeat));
    put(result, "trackRows", drawn->trackRows);
    put(result, "clipCount", drawn->clipCount);
    juce::Array<juce::var> pending;
    for (const auto id : drawn->clipsWithoutWaveform)
        pending.add(id);
    put(result, "clipsWithoutWaveform", pending);
    put(result, "image", ai::imagePayload(drawn->image, "timeline", input, 0.0f));
    return HandlerResult::unchanged(result);
}

HandlerResult uiScreenshot(MagdaApi& api, const juce::var& input, const RequestContext&) {
    const auto captured = api.view().captureWindows(input["windows"].toString() == "all",
                                                    input.getProperty("maxWidth", 1600));
    if (!captured)
        return noUi();
    if (captured->windows.empty())
        return HandlerResult::fail(ErrorCode::Conflict, "no MAGDA window could be captured");

    auto result = object();
    juce::Array<juce::var> names;
    juce::Array<juce::var> images;
    for (const auto& window : captured->windows) {
        names.add(window.name);
        images.add(ai::imagePayload(window.image, "screenshot", input, 0.85f));
    }
    juce::Array<juce::var> missed;
    for (const auto& name : captured->uncapturedWindowNames)
        missed.add(name);
    put(result, "windowNames", names);
    put(result, "uncapturedWindowNames", missed);
    put(result, "images", images);
    return HandlerResult::unchanged(result);
}

}  // namespace magda::remote::handlers
