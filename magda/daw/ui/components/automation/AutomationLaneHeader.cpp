// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#include "AutomationLaneHeader.hpp"

#include <algorithm>
#include <cmath>
#include <ranges>
#include <utility>
#include <vector>

#include "../../../core/AutomationCommands.hpp"
#include "../../../core/AutomationManager.hpp"
#include "../../../core/ParameterUtils.hpp"
#include "../../../core/RangesHelpers.hpp"
#include "../../../core/TrackManager.hpp"
#include "../../../core/UndoManager.hpp"
#include "../../state/TimelineController.hpp"
#include "../../themes/ActiveTheme.hpp"
#include "../../themes/FontManager.hpp"
#include "../common/SideColumn.hpp"
#include "AutomationLaneComponent.hpp"
#include "BinaryData.h"

namespace magda {

namespace {

// Shared base for the automation-lane header buttons (snap beat grid / snap value
// / arm / bypass / delete). All five share the same rounded-rect chrome —
// same corner radius, fill, and 1px darker border as SmallButtonLookAndFeel
// — so they read as a single unified strip. Subclasses only supply the glyph.
// Off: SURFACE background with a neutral-grey glyph.
// On:  activeColour background with a white glyph (high contrast reversal).
class LaneHeaderButton : public juce::Button {
  public:
    LaneHeaderButton(const juce::String& name, juce::Colour activeColour)
        : juce::Button(name), activeColour_(activeColour) {}

    void paintButton(juce::Graphics& g, bool isMouseOver, bool isButtonDown) override {
        auto bounds = getLocalBounds().toFloat().reduced(0.5f);
        constexpr float corner = 3.0f;

        const bool on = getToggleState();
        const auto surface = ActiveTheme::getColour(ActiveTheme::SURFACE);
        // Blended scheme: the active state is a muted accent (mixed well toward
        // the panel surface) rather than a saturated fill, so the buttons sit
        // quietly in the header instead of standing out against the dark bg.
        juce::Colour bg = on ? activeColour_.interpolatedWith(surface, 0.62f) : surface;
        if (isButtonDown)
            bg = bg.darker(0.2f);
        else if (isMouseOver)
            bg = bg.brighter(0.1f);

        g.setColour(bg);
        g.fillRoundedRectangle(bounds, corner);
        g.setColour(bg.darker(0.15f));
        g.drawRoundedRectangle(bounds, corner, 1.0f);

        // Glyph: a soft accent tint when on (reads as active without a loud
        // fill), neutral grey when off.
        juce::Colour glyph =
            on ? activeColour_.brighter(0.5f) : ActiveTheme::getColour(ActiveTheme::ICON_NEUTRAL);
        paintGlyph(g, glyph);
    }

  protected:
    virtual void paintGlyph(juce::Graphics& g, juce::Colour colour) = 0;

  private:
    juce::Colour activeColour_;
};

// The glyphs are authored in #B3B3B3 and recoloured to whatever the button dictates.
void drawLaneIcon(juce::Graphics& g, const juce::Drawable& icon, juce::Rectangle<float> bounds,
                  juce::Colour colour) {
    auto copy = icon.createCopy();
    copy->replaceColour(juce::Colour(0xFFB3B3B3), colour);
    ActiveTheme::applyToSvgIcon(*copy);
    copy->drawWithin(g, bounds.reduced(bounds.getWidth() * 0.2f), juce::RectanglePlacement::centred,
                     1.0f);
}

// The on/off toggles: snap to grid, snap to value, read.
class IconLaneButton : public LaneHeaderButton {
  public:
    IconLaneButton(const juce::String& name, const void* svgData, int svgSize)
        : LaneHeaderButton(name, ActiveTheme::getColour(ActiveTheme::ACCENT_PRIMARY)),
          icon_(juce::Drawable::createFromImageData(svgData, svgSize)) {
        setClickingTogglesState(true);
    }

    void paintGlyph(juce::Graphics& g, juce::Colour colour) override {
        if (icon_ != nullptr)
            drawLaneIcon(g, *icon_, getLocalBounds().toFloat(), colour);
    }

  private:
    std::unique_ptr<juce::Drawable> icon_;
};

class LaneOptionsButton : public LaneHeaderButton {
  public:
    LaneOptionsButton()
        : LaneHeaderButton("Automation lane options",
                           ActiveTheme::getColour(ActiveTheme::ACCENT_PRIMARY)) {}

    void paintGlyph(juce::Graphics& g, juce::Colour colour) override {
        g.setColour(colour);
        const auto centre = getLocalBounds().toFloat().getCentre();
        for (const float offset : {-4.0f, 0.0f, 4.0f})
            g.fillEllipse(centre.x + offset - 1.0f, centre.y - 1.0f, 2.0f, 2.0f);
    }
};

// Lane mode toggle: a lane hosts EITHER automation clips OR a free-drawn
// curve (issue #1087). Off = curve mode (wave glyph), On = clip mode (two
// blocks glyph). Clicking converts the lane's data to the other mode
// (undoable ConvertAutomationLaneTypeCommand).
class LaneModeButton : public LaneHeaderButton {
  public:
    LaneModeButton()
        : LaneHeaderButton("Automation lane mode",
                           ActiveTheme::getColour(ActiveTheme::ACCENT_PRIMARY)) {}

    // Not an on/off toggle — both modes are first-class states with their
    // own hue: clips = blue (the arrangement-object language), free-drawn
    // curve = purple (the automation curve colour). Overrides the base's
    // on/off scheme, which left curve mode looking inactive.
    void paintButton(juce::Graphics& g, bool isMouseOver, bool isButtonDown) override {
        auto bounds = getLocalBounds().toFloat().reduced(0.5f);
        constexpr float corner = 3.0f;
        const auto surface = ActiveTheme::getColour(ActiveTheme::SURFACE);
        const auto accent = getToggleState()
                                ? ActiveTheme::getColour(ActiveTheme::ACCENT_PRIMARY)
                                : ActiveTheme::getColour(ActiveTheme::ACCENT_MODULATION);
        juce::Colour bg = accent.interpolatedWith(surface, 0.62f);
        if (isButtonDown)
            bg = bg.darker(0.2f);
        else if (isMouseOver)
            bg = bg.brighter(0.1f);

        g.setColour(bg);
        g.fillRoundedRectangle(bounds, corner);
        g.setColour(bg.darker(0.15f));
        g.drawRoundedRectangle(bounds, corner, 1.0f);
        paintGlyph(g, accent.brighter(0.5f));
    }

    void paintGlyph(juce::Graphics& g, juce::Colour colour) override {
        auto bounds = getLocalBounds().toFloat();
        auto glyph = bounds.reduced(bounds.getWidth() * 0.2f, bounds.getHeight() * 0.28f);
        g.setColour(colour);

        if (getToggleState()) {
            // Clip mode: two blocks on the lane.
            const float w = glyph.getWidth() * 0.44f;
            g.fillRoundedRectangle(glyph.getX(), glyph.getY(), w, glyph.getHeight(), 1.5f);
            g.fillRoundedRectangle(glyph.getRight() - w, glyph.getY(), w, glyph.getHeight(), 1.5f);
        } else {
            // Curve mode: a free-drawn ramp.
            juce::Path curve;
            curve.startNewSubPath(glyph.getX(), glyph.getBottom());
            curve.cubicTo(glyph.getCentreX(), glyph.getBottom(), glyph.getCentreX(), glyph.getY(),
                          glyph.getRight(), glyph.getY());
            g.strokePath(curve, juce::PathStrokeType(1.6f, juce::PathStrokeType::curved,
                                                     juce::PathStrokeType::rounded));
        }
    }
};

}  // namespace

std::unique_ptr<AutoLaneHeaderButtons> makeAutoLaneHeaderButtons(AutomationLaneId laneId,
                                                                 juce::Component& host) {
    auto entry = std::make_unique<AutoLaneHeaderButtons>();
    entry->laneId = laneId;

    entry->snapEditGridBtn = std::make_unique<IconLaneButton>(
        "Snap edits to beat grid", BinaryData::lock_time_svg, BinaryData::lock_time_svgSize);
    entry->snapEditGridBtn->setTooltip("Snap edits to beat grid");
    host.addAndMakeVisible(*entry->snapEditGridBtn);

    entry->snapValueBtn = std::make_unique<IconLaneButton>("Snap values to parameter grid",
                                                           BinaryData::lock_value_svg,
                                                           BinaryData::lock_value_svgSize);
    entry->snapValueBtn->setTooltip("Snap values to parameter grid");
    host.addAndMakeVisible(*entry->snapValueBtn);

    // Read controls the stable Reading/Disabled state. Transient
    // Touching/Writing states still show as powered because they return to
    // Reading when the gesture ends.
    entry->bypassBtn = std::make_unique<IconLaneButton>("Read automation", BinaryData::read_svg,
                                                        BinaryData::read_svgSize);
    entry->bypassBtn->setTooltip("Automation on/off");
    host.addAndMakeVisible(*entry->bypassBtn);

    // Mode toggle: clip lane vs free-drawn curve lane. Converts the lane's
    // existing data to the other representation (undoable).
    entry->modeBtn = std::make_unique<LaneModeButton>();
    entry->modeBtn->setTooltip("Lane mode: clips / free draw");
    host.addAndMakeVisible(*entry->modeBtn);

    entry->optionsBtn = std::make_unique<LaneOptionsButton>();
    host.addAndMakeVisible(*entry->optionsBtn);

    // Wire click handlers. Capture laneId by value so the lambda survives
    // rebuilds (the raw pointer would dangle if the entry is later destroyed,
    // but the laneId lookup is safe).
    AutomationLaneId id = laneId;
    entry->snapEditGridBtn->onClick = [id]() {
        auto& mgr = AutomationManager::getInstance();
        if (const auto* lane = mgr.getLane(id))
            mgr.setLaneSnapEditsToBeatGrid(id, !lane->snapEditsToBeatGrid);
    };
    entry->snapValueBtn->onClick = [id]() {
        auto& mgr = AutomationManager::getInstance();
        if (const auto* lane = mgr.getLane(id))
            mgr.setLaneSnapValue(id, !lane->snapValue);
    };
    entry->bypassBtn->onClick = [id]() {
        auto& mgr = AutomationManager::getInstance();
        if (const auto* lane = mgr.getLane(id))
            mgr.setLaneEnabled(id, isAutomationPersistentlyDisabled(lane->authorityState));
    };
    entry->modeBtn->onClick = [id]() {
        // A lane whose curve spans less than a bar (e.g. just the seed
        // point) converts into a one-bar clip, per the time signature.
        double barBeats = 4.0;
        if (auto* tc = TimelineController::getCurrent())
            barBeats = tc->getState().tempo.beatsPerBar();
        UndoManager::getInstance().executeCommand(
            std::make_unique<ConvertAutomationLaneTypeCommand>(id, barBeats));
    };
    entry->optionsBtn->onClick = [id, controls = entry.get()] {
        const auto* lane = AutomationManager::getInstance().getLane(id);
        if (lane == nullptr)
            return;

        juce::PopupMenu menu;
        menu.addSectionHeader(lane->getDisplayName());
        for (const auto* button : {controls->snapEditGridBtn.get(), controls->snapValueBtn.get(),
                                   controls->bypassBtn.get()}) {
            if (!button->isVisible())
                menu.addItem(button->getName(), true, button->getToggleState(), button->onClick);
        }
        if (!controls->modeBtn->isVisible())
            menu.addItem("Use automation clips", true, lane->isClipBased(),
                         controls->modeBtn->onClick);
        if (menu.getNumItems() > 1)
            menu.addSeparator();
        menu.addItem("Delete automation lane", [id] {
            if (AutomationManager::getInstance().getLane(id) != nullptr)
                UndoManager::getInstance().executeCommand(
                    std::make_unique<DeleteAutomationLaneCommand>(id));
        });
        menu.showMenuAsync(
            juce::PopupMenu::Options().withTargetComponent(controls->optionsBtn.get()));
    };

    return entry;
}

void syncAutoLaneHeaderButtonStates(AutoLaneHeaderButtons& buttons,
                                    const AutomationLaneInfo& lane) {
    buttons.snapEditGridBtn->setToggleState(lane.snapEditsToBeatGrid, juce::dontSendNotification);
    buttons.snapValueBtn->setToggleState(lane.snapValue, juce::dontSendNotification);
    buttons.bypassBtn->setToggleState(!isAutomationPersistentlyDisabled(lane.authorityState),
                                      juce::dontSendNotification);
    // Mode glyph: on = clip lane, off = free-drawn curve lane.
    buttons.modeBtn->setToggleState(lane.isClipBased(), juce::dontSendNotification);
    buttons.modeBtn->repaint();
}

namespace {
constexpr int kQuickButtonSize = 20;
constexpr int kQuickButtonGap = 3;
}  // namespace

AutomationLaneHeaderLayout computeAutomationLaneHeaderLayout(juce::Rectangle<int> laneBounds,
                                                             bool expanded, bool resizeHandleAtTop,
                                                             bool timelineOnLeft) {
    AutomationLaneHeaderLayout layout;
    constexpr int handleHeight = AutomationLaneComponent::RESIZE_HANDLE_HEIGHT;
    if (expanded)
        layout.resizeHandle = resizeHandleAtTop ? laneBounds.removeFromTop(handleHeight)
                                                : laneBounds.removeFromBottom(handleHeight);

    layout.title = laneBounds.removeFromTop(AutomationLaneComponent::HEADER_HEIGHT);
    auto text = layout.title.reduced(4, 2);
    const auto titleButton = [&] {
        return text.removeFromRight(20).withSizeKeepingCentre(20, text.getHeight());
    };
    if (text.getWidth() >= 20) {
        layout.options = titleButton();
        text.removeFromRight(4);
        if (text.getWidth() >= 100) {
            layout.mode = titleButton();
            text.removeFromRight(4);
        }
        if (text.getWidth() >= 154) {
            layout.trackName = text.removeFromRight(text.getWidth() / 3);
            text.removeFromRight(8);
        }
        layout.parameterName = text;
    } else {
        layout.options = layout.title;
    }

    constexpr int scaleWidth = 34;
    constexpr int quickWidth = 3 * kQuickButtonSize + 2 * kQuickButtonGap;
    const SideColumn axisSide(timelineOnLeft);
    layout.valueScale =
        axisSide.removeFrom(laneBounds, juce::jmin(scaleWidth, laneBounds.getWidth()));
    auto actionArea = laneBounds.reduced(4);
    if (actionArea.getWidth() >= quickWidth && actionArea.getHeight() >= kQuickButtonSize)
        layout.quickActions = actionArea.removeFromTop(kQuickButtonSize).removeFromLeft(quickWidth);
    return layout;
}

void layoutAutoLaneHeaderButtons(AutoLaneHeaderButtons& buttons, const AutomationLaneInfo& lane,
                                 const AutomationLaneHeaderLayout& layout) {
    const auto place = [](juce::Button& button, juce::Rectangle<int> bounds) {
        button.setBounds(bounds);
        button.setVisible(!bounds.isEmpty());
    };
    auto quickActions = layout.quickActions;
    for (auto* button :
         {buttons.snapEditGridBtn.get(), buttons.snapValueBtn.get(), buttons.bypassBtn.get()}) {
        place(*button, quickActions.removeFromLeft(kQuickButtonSize));
        quickActions.removeFromLeft(kQuickButtonGap);
    }
    place(*buttons.modeBtn, layout.mode);
    place(*buttons.optionsBtn, layout.options);

    auto tooltip = lane.getDisplayName();
    if (const auto* track = TrackManager::getInstance().getTrack(lane.target.devicePath.trackId))
        if (track->name.isNotEmpty())
            tooltip += " / " + track->name;
    buttons.optionsBtn->setTooltip(tooltip + "\nAutomation lane options");
    buttons.optionsBtn->setTitle("Automation lane options for " + tooltip);
}

std::vector<AutomationGridTick> automationGridTicks(const AutomationTarget& target,
                                                    const ParameterInfo& paramInfo) {
    const auto tickAt = [&paramInfo](double realValue) {
        return static_cast<double>(
            ParameterUtils::realToNormalized(static_cast<float>(realValue), paramInfo));
    };
    const auto asLabelledTick = [&tickAt](const auto& tick) {
        return std::pair{tickAt(tick.first), juce::String(tick.second)};
    };

    static constexpr double kQuarterNorms[] = {0.0, 0.25, 0.5, 0.75, 1.0};

    std::vector<AutomationGridTick> gridValues;
    if (paramInfo.scale == ParameterScale::FaderDB) {
        static constexpr std::pair<double, const char*> kDbTicks[] = {
            {6.0, "6"},     {3.0, "3"},     {0.0, "0"},     {-6.0, "-6"},  {-12.0, "-12"},
            {-18.0, "-18"}, {-24.0, "-24"}, {-36.0, "-36"}, {-48.0, "-48"}};
        gridValues = kDbTicks | std::views::transform(asLabelledTick) |
                     toStd<std::vector<AutomationGridTick>>();
    } else if (target.kind == ControlTarget::Kind::TrackPan) {
        static constexpr std::pair<double, const char*> kPanTicks[] = {
            {1.0, "R"}, {0.5, "50R"}, {0.0, "C"}, {-0.5, "50L"}, {-1.0, "L"}};
        gridValues = kPanTicks | std::views::transform(asLabelledTick) |
                     toStd<std::vector<AutomationGridTick>>();
    } else if (paramInfo.scale == ParameterScale::Boolean) {
        // A switch has exactly two meaningful positions. Without
        // this it falls through to the 10% grid at the bottom of
        // the chain and reads as a continuous percentage.
        gridValues.emplace_back(1.0, "On");
        gridValues.emplace_back(0.0, "Off");
    } else if (paramInfo.isBipolar()) {
        // Bipolar params (EQ gain, pitch, etc): symmetric labels
        // around zero so the 0 line lands mid-lane. Use the larger
        // |bound| so extremes land on both ends regardless of
        // asymmetry.
        const float absMax = std::max(std::abs(paramInfo.minValue), std::abs(paramInfo.maxValue));
        const double realTicks[] = {absMax, absMax * 0.5, 0.0, -absMax * 0.5, -absMax};
        const auto asSignedTick = [&](double real) {
            const int rounded = static_cast<int>(std::round(real));
            const juce::String label =
                rounded > 0 ? "+" + juce::String(rounded) : juce::String(rounded);
            return std::pair{tickAt(real), label + paramInfo.unit};
        };
        gridValues = realTicks | std::views::transform(asSignedTick) |
                     toStd<std::vector<AutomationGridTick>>();
    } else if (paramInfo.scale == ParameterScale::Discrete && !paramInfo.choices.empty()) {
        // Discrete: use the choices array as label source. Each
        // index maps to a real value (0..N-1) — sample evenly so
        // the lane shows musical labels (e.g. "1 Bar", "1/4",
        // "1/8") instead of falling through to the 10% fallback.
        // If the parameter curated a sparse labelTicks set (e.g.
        // sync division skipping the triplet/dotted entries that
        // snap on playback), use it directly so the thinner can't
        // re-introduce the labels we deliberately excluded.
        if (!paramInfo.labelTicks.empty()) {
            gridValues = paramInfo.labelTicks | std::views::transform(asLabelledTick) |
                         toStd<std::vector<AutomationGridTick>>();
        } else {
            const auto asChoiceTick = [&](int index) {
                return std::pair{tickAt(index), paramInfo.choices[static_cast<size_t>(index)]};
            };
            gridValues = std::views::iota(0, static_cast<int>(paramInfo.choices.size())) |
                         std::views::transform(asChoiceTick) |
                         toStd<std::vector<AutomationGridTick>>();
        }
    } else if (paramInfo.unit.isNotEmpty()) {
        // Unipolar with unit: evenly spaced in normalized space,
        // labelled with the real value in the parameter's own unit.
        const auto asUnitTick = [&](double norm) {
            const float real =
                ParameterUtils::normalizedToReal(static_cast<float>(norm), paramInfo);
            return std::pair{norm,
                             juce::String(static_cast<int>(std::round(real))) + paramInfo.unit};
        };
        gridValues = kQuarterNorms | std::views::transform(asUnitTick) |
                     toStd<std::vector<AutomationGridTick>>();
    } else if (paramInfo.displayText) {
        // displayText expects a
        // plugin-native value — NOT normalized [0,1]. Sample the
        // REAL value at each visual position so any scaleAnchor
        // skew is honoured, then project from info-range onto the
        // plugin-native range so the provider sees what it expects.
        const float teSpan = paramInfo.teMaxValue - paramInfo.teMinValue;
        const float infoSpan = paramInfo.maxValue - paramInfo.minValue;
        const auto asDisplayTick = [&](double norm) {
            float teRaw = NAN;
            if (infoSpan > 0.0f) {
                const float real =
                    ParameterUtils::normalizedToReal(static_cast<float>(norm), paramInfo);
                const float normInInfo = (real - paramInfo.minValue) / infoSpan;
                teRaw = paramInfo.teMinValue + normInInfo * teSpan;
            } else {
                teRaw = paramInfo.teMinValue + static_cast<float>(norm) * teSpan;
            }
            const auto text = paramInfo.displayText->format(teRaw);
            return std::pair{
                norm, text.isNotEmpty() ? text : juce::String(static_cast<int>(norm * 100)) + "%"};
        };
        gridValues = kQuarterNorms | std::views::transform(asDisplayTick) |
                     toStd<std::vector<AutomationGridTick>>();
    } else if (!paramInfo.valueTable.empty()) {
        const auto asTableTick = [&](double norm) {
            const int idx = juce::jlimit(
                0, static_cast<int>(paramInfo.valueTable.size()) - 1,
                static_cast<int>(std::round(norm * (paramInfo.valueTable.size() - 1))));
            return std::pair{norm, paramInfo.valueTable[static_cast<size_t>(idx)].trim()};
        };
        gridValues = kQuarterNorms | std::views::transform(asTableTick) |
                     toStd<std::vector<AutomationGridTick>>();
    } else {
        const auto asPercentTick = [](int step) {
            return std::pair{step / 10.0, juce::String(step * 10) + "%"};
        };
        gridValues = std::views::iota(1, 10) | std::views::transform(asPercentTick) |
                     toStd<std::vector<AutomationGridTick>>();
    }

    return gridValues;
}

std::vector<AutomationGridTick> thinAutomationGridTicks(std::vector<AutomationGridTick> ticks,
                                                        int maxLabels) {
    if (maxLabels >= static_cast<int>(ticks.size()))
        return ticks;
    if (maxLabels == 1)
        return {ticks[ticks.size() / 2]};

    const auto srcMax = static_cast<double>(ticks.size() - 1);
    const auto sampleAt = [&](int i) {
        const auto srcIdx =
            static_cast<size_t>(std::round(static_cast<double>(i) * srcMax / (maxLabels - 1)));
        return ticks[srcIdx];
    };

    return std::views::iota(0, maxLabels) | std::views::transform(sampleAt) |
           toStd<std::vector<AutomationGridTick>>();
}

void paintAutomationLaneHeader(juce::Graphics& g, const AutomationLaneInfo& lane,
                               const AutomationLaneHeaderLayout& layout, bool timelineOnLeft) {
    g.setColour(ActiveTheme::getColour(ActiveTheme::AUTOMATION_LANE_HEADER));
    g.fillRect(layout.title);
    g.setColour(ActiveTheme::getColour(ActiveTheme::AUTOMATION_DIVIDER));
    g.fillRect(layout.title.withTrimmedTop(juce::jmax(0, layout.title.getHeight() - 1)));

    g.setColour(ActiveTheme::getColour(ActiveTheme::AUTOMATION_TEXT));
    g.setFont(FontManager::getInstance().getUIFont(11.0f));
    g.drawText(lane.getDisplayName(), layout.parameterName, juce::Justification::centredLeft);
    if (!layout.trackName.isEmpty()) {
        if (const auto* track =
                TrackManager::getInstance().getTrack(lane.target.devicePath.trackId)) {
            g.setColour(
                ActiveTheme::getColour(ActiveTheme::AUTOMATION_TEXT).withMultipliedAlpha(0.7f));
            g.setFont(FontManager::getInstance().getUIFont(10.0f));
            g.drawText(track->name, layout.trackName, juce::Justification::centredRight);
        }
    }

    constexpr int curvePadding = 5;
    constexpr int tickLength = 5;
    constexpr int labelHeight = 10;
    auto scale = layout.valueScale.reduced(0, curvePadding);
    if (scale.getWidth() > tickLength + 2 && scale.getHeight() > 20) {
        const SideColumn axisSide(timelineOnLeft);
        const auto tick = axisSide.removeFrom(scale, tickLength);
        axisSide.removeSpacing(scale, 2);
        const auto paramInfo = getParameterInfoForTarget(lane.target);
        const int maxLabels = juce::jmax(1, scale.getHeight() / (labelHeight + 6));
        const auto values =
            thinAutomationGridTicks(automationGridTicks(lane.target, paramInfo), maxLabels);
        g.setFont(FontManager::getInstance().getUIFont(8.0f));
        for (const auto& [norm, label] : values) {
            const int tickY = scale.getY() + static_cast<int>((1.0 - norm) * scale.getHeight());
            g.setColour(ActiveTheme::getColour(ActiveTheme::TEXT_BRIGHT).withAlpha(0x66 / 255.0f));
            g.drawHorizontalLine(tickY, static_cast<float>(tick.getX()),
                                 static_cast<float>(tick.getRight()));
            g.setColour(ActiveTheme::getColour(ActiveTheme::AUTOMATION_SCALE_LABEL));
            const int labelTop = juce::jlimit(scale.getY(), scale.getBottom() - labelHeight,
                                              tickY - labelHeight / 2);
            const auto justification = timelineOnLeft ? juce::Justification::centredLeft
                                                      : juce::Justification::centredRight;
            g.drawText(label, scale.withY(labelTop).withHeight(labelHeight), justification);
        }
    }

    if (!layout.resizeHandle.isEmpty()) {
        g.setColour(ActiveTheme::getColour(ActiveTheme::AUTOMATION_DIVIDER));
        g.fillRect(layout.resizeHandle);
        g.setColour(ActiveTheme::getColour(ActiveTheme::AUTOMATION_DIVIDER_LIGHT));
        g.fillRect(layout.resizeHandle.withHeight(1));
    }
}

}  // namespace magda
