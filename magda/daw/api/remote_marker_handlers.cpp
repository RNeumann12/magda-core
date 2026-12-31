// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

#include "../core/UndoManager.hpp"
#include "../project/MarkerEditForm.hpp"
#include "magda_api.hpp"
#include "project_api.hpp"
#include "remote_bar_position.hpp"
#include "remote_handlers.hpp"
#include "undo_api.hpp"

namespace magda::remote::handlers {

namespace {

using Markers = std::vector<ProjectTimelineMarker>;

/// Two markers never share a position, as the marker lane's own add keeps them apart.
constexpr double kSamePositionBeats = 1.0e-6;
constexpr std::uint32_t kDefaultMarkerColour = 0xFF9E9E9E;

/// A marker edit as one undo step: the whole list before and after.
class SetMarkersCommand final : public UndoableCommand {
  public:
    SetMarkersCommand(ProjectApi& project, Markers after, juce::String description)
        : project_(project),
          before_(project.getMarkers()),
          after_(std::move(after)),
          description_(std::move(description)) {}

    void execute() override {
        project_.setMarkers(after_);
    }
    void undo() override {
        project_.setMarkers(before_);
    }
    juce::String getDescription() const override {
        return description_;
    }
    std::optional<EditForm> editForm() const override {
        return markersForm(before_, after_);
    }

  private:
    ProjectApi& project_;
    Markers before_, after_;
    juce::String description_;
};

juce::var markerJson(MagdaApi& api, const ProjectTimelineMarker& marker) {
    auto* object = new juce::DynamicObject();
    object->setProperty("id", marker.id);
    object->setProperty("name", marker.name);
    object->setProperty("beat", marker.positionBeats);
    // The same spot as the user reads it, meter changes included.
    object->setProperty("bar", barsBeats(api, marker.positionBeats));
    object->setProperty("seconds",
                        std::round(secondsAtBeat(api, marker.positionBeats) * 1.0e4) / 1.0e4);
    object->setProperty("colourArgb", static_cast<juce::int64>(marker.colourArgb));
    return object;
}

std::uint32_t readColour(const juce::var& input, std::uint32_t fallback) {
    return input["colourArgb"].isVoid()
               ? fallback
               : static_cast<std::uint32_t>(static_cast<juce::int64>(input["colourArgb"]));
}

bool positionTaken(const Markers& markers, double beat, int exceptId) {
    return std::ranges::any_of(markers, [&](const ProjectTimelineMarker& marker) {
        return marker.id != exceptId && std::abs(marker.positionBeats - beat) <= kSamePositionBeats;
    });
}

HandlerResult positionConflict(double beat) {
    return HandlerResult::fail(ErrorCode::Conflict,
                               "a marker already sits at beat " + juce::String(beat));
}

/// A position given as beat, a 1-based bar (fractional for inside it) or seconds.
std::optional<double> beatFromInput(MagdaApi& api, const juce::var& input) {
    if (!input["beat"].isVoid())
        return static_cast<double>(input["beat"]);
    if (!input["bar"].isVoid()) {
        const double offset = static_cast<double>(input["bar"]) - 1.0;
        const auto whole = static_cast<int>(std::floor(offset));
        const auto signatures = api.project().getCurrentProjectInfo().timeSignatures();
        return std::lerp(signatures.barStart(whole), signatures.barStart(whole + 1),
                         offset - whole);
    }
    if (!input["seconds"].isVoid())
        return std::max(0.0, beatAtSeconds(api, static_cast<double>(input["seconds"])));
    return std::nullopt;
}

HandlerResult markerNotFound(int id) {
    return HandlerResult::fail(ErrorCode::NotFound, "marker " + juce::String(id) + " not found");
}

void commit(MagdaApi& api, Markers markers, const juce::String& description) {
    api.undo().executeCommand(
        std::make_unique<SetMarkersCommand>(api.project(), std::move(markers), description));
}

}  // namespace

HandlerResult markersList(MagdaApi& api, const juce::var&, const RequestContext&) {
    juce::Array<juce::var> items;
    for (const auto& marker : api.project().getMarkers())
        items.add(markerJson(api, marker));
    return HandlerResult::ok(items);
}

HandlerResult markersCreate(MagdaApi& api, const juce::var& input, const RequestContext&) {
    auto markers = api.project().getMarkers();
    const auto position = beatFromInput(api, input);
    if (!position)
        return HandlerResult::fail(ErrorCode::ValidationFailed, "pass beat, bar or seconds");
    const double beat = *position;
    if (positionTaken(markers, beat, 0))
        return positionConflict(beat);

    ProjectTimelineMarker marker;
    for (const auto& existing : markers)
        marker.id = std::max(marker.id, existing.id);
    ++marker.id;
    marker.positionBeats = beat;
    marker.name =
        input["name"].isVoid() ? "Marker " + juce::String(marker.id) : input["name"].toString();
    marker.colourArgb = readColour(input, kDefaultMarkerColour);
    markers.push_back(marker);
    std::ranges::sort(markers, {}, &ProjectTimelineMarker::positionBeats);
    commit(api, std::move(markers), "Add Marker");
    return HandlerResult::ok(markerJson(api, marker));
}

HandlerResult markersUpdate(MagdaApi& api, const juce::var& input, const RequestContext&) {
    auto markers = api.project().getMarkers();
    const int id = static_cast<int>(input["id"]);
    const auto it = std::ranges::find(markers, id, &ProjectTimelineMarker::id);
    if (it == markers.end())
        return markerNotFound(id);

    auto updated = *it;
    if (!input["name"].isVoid())
        updated.name = input["name"].toString();
    if (const auto beat = beatFromInput(api, input))
        updated.positionBeats = *beat;
    updated.colourArgb = readColour(input, updated.colourArgb);
    if (updated.name == it->name && updated.positionBeats == it->positionBeats &&
        updated.colourArgb == it->colourArgb)
        return HandlerResult::unchanged(markerJson(api, *it));
    if (positionTaken(markers, updated.positionBeats, id))
        return positionConflict(updated.positionBeats);

    *it = updated;
    std::ranges::sort(markers, {}, &ProjectTimelineMarker::positionBeats);
    commit(api, std::move(markers), "Update Marker");
    return HandlerResult::ok(markerJson(api, updated));
}

HandlerResult markersSetAll(MagdaApi& api, const juce::var& input, const RequestContext&) {
    Markers markers;
    for (const auto& item : *input["markers"].getArray()) {
        ProjectTimelineMarker marker;
        marker.id = static_cast<int>(item["id"]);
        marker.positionBeats = static_cast<double>(item["beat"]);
        marker.name = item["name"].toString();
        marker.colourArgb = readColour(item, kDefaultMarkerColour);
        if (std::ranges::contains(markers, marker.id, &ProjectTimelineMarker::id))
            return HandlerResult::fail(ErrorCode::ValidationFailed,
                                       "marker " + juce::String(marker.id) + " is listed twice");
        if (positionTaken(markers, marker.positionBeats, marker.id))
            return positionConflict(marker.positionBeats);
        markers.push_back(std::move(marker));
    }
    std::ranges::sort(markers, {}, &ProjectTimelineMarker::positionBeats);
    commit(api, std::move(markers), "Set Markers");
    auto* result = new juce::DynamicObject();
    result->setProperty("accepted", true);
    return HandlerResult::ok(result);
}

HandlerResult markersDelete(MagdaApi& api, const juce::var& input, const RequestContext&) {
    auto markers = api.project().getMarkers();
    const int id = static_cast<int>(input["id"]);
    if (std::erase_if(markers, [id](const auto& marker) { return marker.id == id; }) == 0)
        return markerNotFound(id);
    commit(api, std::move(markers), "Delete Marker");
    auto* result = new juce::DynamicObject();
    result->setProperty("id", id);
    return HandlerResult::ok(juce::var(result));
}

}  // namespace magda::remote::handlers
