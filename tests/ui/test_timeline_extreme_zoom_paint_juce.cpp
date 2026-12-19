// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#include <juce_gui_basics/juce_gui_basics.h>

#include <array>
#include <optional>
#include <utility>
#include <vector>

#include "magda/daw/ui/components/common/BarsBeatsTicksLabel.hpp"
#include "magda/daw/ui/components/timeline/TimelineComponent.hpp"
#include "magda/daw/ui/layout/LayoutConfig.hpp"
#include "magda/daw/ui/state/MixedMeterGrid.hpp"
#include "magda/engine/transport/TempoMap.hpp"

namespace {

class ArrangementTestTempoMap final : public magda::TempoMap {
  public:
    explicit ArrangementTestTempoMap(const magda::ProjectInfo& project)
        : map({{0.0, 120.0}}, [&project] {
              std::vector<magda::engine::TimeSignatureChange> changes{
                  {0.0, project.timeSignatureNumerator, project.timeSignatureDenominator}};
              for (const auto& change : project.meterChanges)
                  changes.push_back({change.startBeat, change.numerator, change.denominator});
              return changes;
          }()) {}

    double beatToTime(double beat) const override {
        return map.beatToTime(beat);
    }
    double timeToBeat(double time) const override {
        return map.timeToBeat(time);
    }
    double bpmAt(double beat) const override {
        return map.bpmAt(beat);
    }
    std::optional<BarPosition> barPositionAt(double beat) const override {
        const auto position = map.barsAndBeatsAt(beat);
        return BarPosition{position.bar, position.beat, 4.0 / position.denominator};
    }
    std::optional<double> barStartBeat(int bar) const override {
        return map.barStartBeat(bar);
    }

  private:
    magda::engine::TempoMap map;
};

int getTimelinePaintHeight() {
    const auto& layout = magda::LayoutConfig::getInstance();
    return layout.chordRowHeight + layout.arrangementBarHeight + layout.timeRulerHeight + 48;
}

constexpr int kViewportWidth = 1280;

void paintAtScroll(magda::TimelineComponent& timeline, double scrollX) {
    timeline.setScrollX(scrollX);
    juce::Image image{juce::Image::ARGB, kViewportWidth, timeline.getHeight(), true};
    juce::Graphics graphics{image};
    timeline.paint(graphics);
}

}  // namespace

class TimelineExtremeZoomPaintTest final : public juce::UnitTest {
  public:
    TimelineExtremeZoomPaintTest() : juce::UnitTest("Timeline Extreme Zoom Paint Tests", "magda") {}

    void runTest() override {
        beginTest("Paint a viewport-wide ruler scrolled deep into a zoomed timeline");

        magda::TimelineComponent timeline;
        timeline.setTempo(120.0);
        timeline.setTimelineLengthBeats(1200.0);
        timeline.setZoom(10000.0);
        timeline.setSize(kViewportWidth, getTimelinePaintHeight());
        timeline.addSectionBeats("Long section", 0.0, 1200.0, juce::Colours::blue);
        timeline.setLoopRegionBeats(0.0, 1200.0);
        timeline.setTimeSelectionBeats(120.0, 1080.0);

        // The whole timeline is 12M px; the ruler stays one viewport wide at any scroll.
        paintAtScroll(timeline, 0.0);
        paintAtScroll(timeline, 5000000.0);
        paintAtScroll(timeline, 12000000.0 - kViewportWidth);

        expectEquals(timeline.getWidth(), kViewportWidth);

        beginTest("Paint the ruler at the deepest zoom, in bars and in seconds (#3569)");

        // 1200 beats at 1e6 ppb is 1.2e9 px, past float's whole pixels and near int's range.
        timeline.setZoom(1.0e6);
        for (const auto mode :
             {magda::TimeDisplayMode::BarsBeats, magda::TimeDisplayMode::Seconds}) {
            timeline.setTimeDisplayMode(mode);
            paintAtScroll(timeline, 0.0);
            paintAtScroll(timeline, 600000000.0);
            paintAtScroll(timeline, 1200000000.0 - kViewportWidth);
        }
        expectEquals(timeline.getWidth(), kViewportWidth);

        beginTest("Arrangement bars and snap targets follow meter changes across viewports");
        magda::ProjectInfo project;
        project.meterChanges = {{4.0, 6, 8}, {10.0, 3, 4}};
        const ArrangementTestTempoMap map(project);
        magda::GridQuantize automatic;
        automatic.autoGrid = true;
        using Kind = magda::ArrangementGridTick::Kind;
        const auto barsIn = [&](const auto& info, const auto& tempoMap, double first, double last,
                                double zoom = 100.0) {
            std::vector<std::pair<double, int>> bars;
            magda::forEachMixedMeterTick(info, tempoMap, automatic, zoom, 50, first, last,
                                         [&](const auto& tick) {
                                             if (tick.kind == Kind::Bar)
                                                 bars.emplace_back(tick.beat, tick.bar);
                                         });
            return bars;
        };
        using Bars = std::vector<std::pair<double, int>>;
        expect(barsIn(project, map, 0.0, 14.0) ==
               Bars{{0.0, 0}, {4.0, 1}, {7.0, 2}, {10.0, 3}, {13.0, 4}});
        expect(barsIn(project, map, 6.75, 10.25) == Bars{{7.0, 2}, {10.0, 3}});
        expect(barsIn(project, map, 0.0, 20.0, 10.0) ==
               Bars{{0.0, 0}, {4.0, 1}, {10.0, 3}, {16.0, 5}});
        const std::array<std::pair<double, double>, 3> snapCases{
            {{7.09, 7.0}, {7.47, 7.5}, {9.92, 10.0}}};
        for (const auto& [position, expected] : snapCases) {
            expectEquals(magda::snapToMixedMeterGrid(project, map, automatic, 100.0, 50, position),
                         expected);
        }

        beginTest("A mid-bar signature change ends the preceding bar and restarts its grid");
        project.meterChanges = {{3.5, 6, 8}};
        const ArrangementTestTempoMap midBarMap(project);
        expect(barsIn(project, midBarMap, 0.0, 8.0) == Bars{{0.0, 0}, {3.5, 1}, {6.5, 2}});
        expectEquals(magda::snapToMixedMeterGrid(project, midBarMap, automatic, 100.0, 50, 3.6),
                     3.5);

        beginTest("Timeline state round-trips marker positions and resolves navigator bar starts");
        magda::TimelineState state;
        state.tempoMap = &map;
        for (const double beat : {0.0, 3.5, 4.0, 4.75, 6.75, 7.0, 9.625, 10.0, 12.5}) {
            const auto position = state.barPositionAt(beat);
            expectEquals(state.beatAtBarPosition(position.bar, position.beatInBar), beat);
        }
        expectEquals(state.beatAtBarPosition(2, 2.5), 8.25);
        expectEquals(state.beatAtBarPosition(3, 2.5), 12.5);
        expectEquals(state.barStartBeat(4), 13.0);
        expectEquals(state.barPositionAt(12.5).bar, 3);
        state.tempoMap = &midBarMap;
        expectEquals(state.barStartBeat(1), 3.5);
        expectEquals(state.beatAtBarPosition(1, 3.0), 5.0);
        state.tempoMap = nullptr;
        expectEquals(state.beatAtBarPosition(2, 2.0), 10.0);

        beginTest("Transport timecode displays mixed-meter positions and rounds at the boundary");
        magda::BarsBeatsTicksLabel position;
        position.setRange(0.0, 20.0);
        position.setBarsBeatsIsPosition(true);
        position.setTempoMap(&map);
        position.setValue(8.25);
        expectEquals(position.getDisplayText(), juce::String("3.3.240"));
        position.setValue(9.9999);
        expectEquals(position.getDisplayText(), juce::String("4.1.000"));
        position.setValue(12.5);
        expectEquals(position.getDisplayText(), juce::String("4.3.240"));
        position.setBarsBeatsIsPosition(false);
        expectEquals(position.getDisplayText(), juce::String("3.0.240"));
    }
};

static TimelineExtremeZoomPaintTest timelineExtremeZoomPaintTest;
