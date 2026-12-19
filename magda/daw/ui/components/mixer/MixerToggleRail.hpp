// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

#include <functional>
#include <memory>

#include "../common/SvgButton.hpp"
#include "core/MixAnalysisService.hpp"

namespace magda {

/** @brief Mixer toolbar for channel sections, analysis, and track width. */
class MixerToggleRail : public juce::Component, public MixAnalysisService::Listener {
  public:
    MixerToggleRail();
    ~MixerToggleRail() override;

    void paint(juce::Graphics& g) override;
    void resized() override;

    // MixAnalysisService::Listener -- reflect busy/capturing on the analyze button.
    void mixAnalysisChanged() override;

    static constexpr int HEIGHT = 34;
    static constexpr int WIDTH_PRESETS_AREA = 84;

    // Fired after a toggle is flipped and Config has been updated.
    std::function<void()> onToggleChanged;

  private:
    std::unique_ptr<SvgButton> analyzeButton_;  // whole-mix analysis (action, not a toggle)
    std::unique_ptr<SvgButton> sectionsButton_;

    void showSectionsMenu();

    // Analyze action: opens the measured-findings modal (offline render); the
    // button reflects the service's busy state.
    void setupAnalyzeButton();
    void openModal(MixAnalysisService::Mode mode);
    void updateAnalyzeButtonMode();

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(MixerToggleRail)
};

}  // namespace magda
