// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#include <juce_gui_basics/juce_gui_basics.h>

#include "magda/daw/core/DeviceInfo.hpp"
#include "magda/daw/core/RackInfo.hpp"
#include "magda/daw/core/TrackInfo.hpp"
#include "magda/daw/ui/components/common/CollapsibleSectionHeader.hpp"
#include "magda/daw/ui/layout/WorkspaceDockLayout.hpp"

using namespace magda;
using magda::daw::ui::CollapsibleSectionHeader;

namespace {

/** Mods and macros panels start hidden, and a section's starting fold never undoes the user's. */
class PanelDefaultsTest final : public juce::UnitTest {
  public:
    PanelDefaultsTest() : juce::UnitTest("Panel Defaults Tests", "magda") {}

    void runTest() override {
        testChainPanelsStartClosed();
        testSectionStartsAsAsked();
        testRebuiltSectionKeepsItsFold();
        testSectionFocusAndAccessibility();
        testDocksGiveRoomToTheWorkspace();
    }

  private:
    void testDocksGiveRoomToTheWorkspace() {
        beginTest("Open docks share the space outside the workspace");
        const auto fit = [](int width, int left, int right, bool preferLeft = true) {
            return workspace_layout::fitSideDocks(width, left, right, 200, 24, 3, 600, preferLeft);
        };
        const auto full = fit(1400, 330, 300);
        expectEquals(full.left.width, 330);
        expectEquals(full.right.width, 300);
        const auto fitted = fit(1100, 330, 300);
        expect(fitted.left.width >= 200 && fitted.right.width >= 200);
        expectEquals(fitted.left.width + fitted.right.width + 6, 500);

        beginTest("A narrow workspace keeps the other dock reachable");
        const auto left = fit(920, 330, 300);
        expect(left.right.compact && !left.left.compact);
        expectEquals(left.right.width, 24);
        const auto right = fit(920, 330, 300, false);
        expect(right.left.compact && !right.right.compact);
        expectEquals(right.left.width, 24);
        const auto manual = fit(1400, 24, 0);
        expect(manual.left.compact);
        expectEquals(manual.right.width, 0);
    }

    void testChainPanelsStartClosed() {
        beginTest("Device, rack and track mods and macros panels start closed");
        const DeviceInfo device;
        expect(!device.modPanelOpen);
        expect(!device.paramPanelOpen);
        const RackInfo rack;
        expect(!rack.modPanelOpen);
        expect(!rack.paramPanelOpen);
        const TrackInfo track;
        expect(!track.globalModsPanelOpen);
        expect(!track.globalMacrosPanelOpen);
    }

    void testSectionStartsAsAsked() {
        beginTest("A section starts folded only when asked");
        const CollapsibleSectionHeader folded{"A", "test.panelDefaults.folded", true};
        expect(folded.isCollapsed());
        const CollapsibleSectionHeader open{"B", "test.panelDefaults.open"};
        expect(!open.isCollapsed());
    }

    void testRebuiltSectionKeepsItsFold() {
        beginTest("A section built again keeps what the user chose");
        {
            CollapsibleSectionHeader header{"C", "test.panelDefaults.unfolded", true};
            header.setCollapsed(false);
        }
        const CollapsibleSectionHeader rebuilt{"C", "test.panelDefaults.unfolded", true};
        expect(!rebuilt.isCollapsed());
    }

    void testSectionFocusAndAccessibility() {
        beginTest("Section disclosure works from the keyboard and accessibility action");
        juce::Component window;
        window.setSize(160, 60);
        window.addToDesktop(0);
        CollapsibleSectionHeader header{"Devices", "test.panelDefaults.accessibility", true};
        window.addAndMakeVisible(header);
        auto* accessibility = header.getAccessibilityHandler();
        expect(accessibility != nullptr);
        if (accessibility == nullptr)
            return;

        expect(accessibility->getRole() == juce::AccessibilityRole::button);
        expect(accessibility->getCurrentState().isCollapsed());
        expect(header.keyPressed(juce::KeyPress(juce::KeyPress::returnKey)));
        expect(accessibility->getCurrentState().isExpanded());
        expect(accessibility->getActions().invoke(juce::AccessibilityActionType::press));
        expect(accessibility->getCurrentState().isCollapsed());
    }
};

PanelDefaultsTest panelDefaultsTest;

}  // namespace
