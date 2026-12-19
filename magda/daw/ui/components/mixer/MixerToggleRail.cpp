// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#include "MixerToggleRail.hpp"

#include <BinaryData.h>

#include "../../themes/ActiveTheme.hpp"
#include "MixAnalysisModal.hpp"
#include "core/Config.hpp"

namespace magda {

MixerToggleRail::MixerToggleRail() {
    setupAnalyzeButton();
    MixAnalysisService::getInstance().addListener(this);

    sectionsButton_ = std::make_unique<SvgButton>(
        "Channel sections", BinaryData::iconinsertsboldm_svg, BinaryData::iconinsertsboldm_svgSize);
    sectionsButton_->setTooltip("Show or hide mixer channel sections");
    sectionsButton_->setWantsKeyboardFocus(true);
    sectionsButton_->setBorderColor(ActiveTheme::BORDER);
    sectionsButton_->setIconPadding(4.0f);
    sectionsButton_->onClick = [this] { showSectionsMenu(); };
    addAndMakeVisible(*sectionsButton_);
}

void MixerToggleRail::paint(juce::Graphics& g) {
    g.fillAll(ActiveTheme::getColour(ActiveTheme::PANEL_BACKGROUND));
    g.setColour(ActiveTheme::getColour(ActiveTheme::BORDER));
    g.fillRect(getLocalBounds().removeFromBottom(1));
}

void MixerToggleRail::resized() {
    constexpr int buttonHeight = 24;
    auto row = getLocalBounds().reduced(6, 0).withSizeKeepingCentre(juce::jmax(0, getWidth() - 12),
                                                                    buttonHeight);
    row.removeFromRight(WIDTH_PRESETS_AREA);

    for (auto* button : {sectionsButton_.get(), analyzeButton_.get()}) {
        const int room = row.getWidth() - (button == sectionsButton_.get() ? 28 : 0);
        const bool showLabel = room >= button->getLabelledWidth();
        button->setLabelVisible(showLabel);
        button->setBounds(
            row.removeFromLeft(showLabel ? button->getLabelledWidth() : buttonHeight));
        row.removeFromLeft(4);
    }
}

void MixerToggleRail::showSectionsMenu() {
    using Getter = bool (Config::*)() const;
    using Setter = void (Config::*)(bool);
    juce::Component::SafePointer<MixerToggleRail> self(this);
    auto& config = Config::getInstance();
    juce::PopupMenu menu;
    const auto section = [&](const char* title, Getter get, Setter set) {
        menu.addItem(title, true, (config.*get)(), [self, get, set] {
            if (self == nullptr)
                return;
            auto& preferences = Config::getInstance();
            (preferences.*set)(!(preferences.*get)());
            preferences.save();
            if (self->onToggleChanged)
                self->onToggleChanged();
        });
    };
    menu.addSectionHeader("Signal");
    section("I/O routing", &Config::getMixerShowRouting, &Config::setMixerShowRouting);
    section("Record and monitor", &Config::getMixerShowMonitor, &Config::setMixerShowMonitor);
    section("Inserts", &Config::getMixerShowFxChain, &Config::setMixerShowFxChain);
    section("Sends", &Config::getMixerShowSends, &Config::setMixerShowSends);
    menu.addSeparator();
    menu.addSectionHeader("Meters");
    section("Oscilloscope", &Config::getMixerShowOscilloscope, &Config::setMixerShowOscilloscope);
    section("Spectrum", &Config::getMixerShowSpectrum, &Config::setMixerShowSpectrum);
    menu.showMenuAsync(juce::PopupMenu::Options().withTargetComponent(sectionsButton_.get()));
}

MixerToggleRail::~MixerToggleRail() {
    MixAnalysisService::getInstance().removeListener(this);
}

void MixerToggleRail::setupAnalyzeButton() {
    analyzeButton_ = std::make_unique<SvgButton>("Analyze mix", BinaryData::iconcheckmixboldm_svg,
                                                 BinaryData::iconcheckmixboldm_svgSize);
    analyzeButton_->setIconPadding(4.0f);
    analyzeButton_->setOriginalColor(juce::Colour(0xFFB3B3B3));
    analyzeButton_->setNormalColor(ActiveTheme::getColour(ActiveTheme::TEXT_SECONDARY));
    analyzeButton_->setHoverColor(ActiveTheme::getColour(ActiveTheme::TEXT_PRIMARY));
    analyzeButton_->setActiveColor(ActiveTheme::getColour(ActiveTheme::ACCENT_INFO));
    analyzeButton_->setActiveBackgroundColor(
        ActiveTheme::getColour(ActiveTheme::ACCENT_INFO).withAlpha(0.25f));
    analyzeButton_->setBorderColor(ActiveTheme::getColour(ActiveTheme::BORDER));
    analyzeButton_->setBorderThickness(1.0f);
    analyzeButton_->setTooltip("Analyze the mix");
    analyzeButton_->setWantsKeyboardFocus(true);
    // One action: analyse the selection via an offline render. (Live capture is
    // implemented in MixAnalysisService/MixAnalysisModal but deliberately not
    // exposed yet -- postponed to keep the first ship's test surface small;
    // re-enable by offering a Live/Offline menu here.)
    analyzeButton_->onClick = [this]() { openModal(MixAnalysisService::Mode::Offline); };
    addAndMakeVisible(*analyzeButton_);
    updateAnalyzeButtonMode();
}

void MixerToggleRail::openModal(MixAnalysisService::Mode mode) {
    auto content = std::make_unique<MixAnalysisModal>(mode);
    juce::CallOutBox::launchAsynchronously(std::move(content), analyzeButton_->getScreenBounds(),
                                           nullptr);
}

void MixerToggleRail::updateAnalyzeButtonMode() {
    if (!analyzeButton_)
        return;
    auto& svc = MixAnalysisService::getInstance();
    if (svc.isBusy()) {
        // Analyzing: a stop glyph (clicking reopens the modal to stop there).
        analyzeButton_->updateSvgData(BinaryData::server_stop_svg, BinaryData::server_stop_svgSize);
        analyzeButton_->setActive(true);
        analyzeButton_->setTooltip("Analyzing... (click to view / stop)");
    } else if (svc.isCapturing()) {
        analyzeButton_->updateSvgData(BinaryData::analysis2_svg, BinaryData::analysis2_svgSize);
        analyzeButton_->setActive(true);
        analyzeButton_->setTooltip("Listening... (click to view / stop)");
    } else {
        analyzeButton_->updateSvgData(BinaryData::iconcheckmixboldm_svg,
                                      BinaryData::iconcheckmixboldm_svgSize);
        analyzeButton_->setActive(false);
        analyzeButton_->setTooltip("Analyze the mix");
        // Dim to the disengaged-toggle look until there's an analysis to show;
        // brighten once data exists (matches the other rail buttons' on/off weight).
        const auto base = ActiveTheme::getColour(ActiveTheme::TEXT_SECONDARY);
        const bool hasData = svc.latest().has_value();
        analyzeButton_->setNormalColor(hasData ? base : base.withAlpha(0.3f));
    }
    analyzeButton_->repaint();
}

void MixerToggleRail::mixAnalysisChanged() {
    updateAnalyzeButtonMode();
}

}  // namespace magda
