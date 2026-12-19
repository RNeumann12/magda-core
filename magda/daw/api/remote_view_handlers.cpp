// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cmath>

#include "../project/ProjectInfo.hpp"
#include "ai_audio_analysis.hpp"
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

}  // namespace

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
