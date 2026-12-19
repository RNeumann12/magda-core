// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#include "TabbedPanel.hpp"

#include <BinaryData.h>

#include "../themes/ActiveTheme.hpp"
#include "../themes/FontManager.hpp"
#include "content/MediaExplorerContent.hpp"
#include "content/inspector/InspectorContainer.hpp"

namespace magda::daw::ui {

namespace {
// Message-thread only. Lets a tab moved to the other side panel keep its content.
std::vector<TabbedPanel*>& livePanels() {
    static std::vector<TabbedPanel*> panels;
    return panels;
}
}  // namespace

TabbedPanel::TabbedPanel(PanelLocation location) : location_(location), tabBar_(location) {
    setName("Tabbed Panel");

    // Setup tab bar with callbacks
    tabBar_.onTabClicked = [this](int index) {
        PanelController::getInstance().setActiveTab(location_, index);
    };
    tabBar_.onCollapseClicked = [this]() {
        PanelController::getInstance().toggleCollapsed(location_);
    };
    addAndMakeVisible(tabBar_);

    // Setup expand button for collapsed thin-bar state (side panels only)
    setupExpandButton();

    // Register as listener
    PanelController::getInstance().addListener(this);
    livePanels().push_back(this);
}

void TabbedPanel::completeConstruction() {
    // Deferred from the constructor: resized()/getContentBounds()/onContentWillSwitch()
    // are virtual, and subclasses (BottomPanel) override them (#2391).
    updateFromState();
}

TabbedPanel::~TabbedPanel() {
    PanelController::getInstance().removeListener(this);
    std::erase(livePanels(), this);

    // Remove cached content components from child list before unique_ptrs destroy them,
    // to avoid corrupting the parent's child array during destruction.
    for (auto& [type, content] : contentCache_) {
        if (content)
            removeChildComponent(content.get());
    }
    contentCache_.clear();
}

void TabbedPanel::setupExpandButton() {
    // Only side panels need an expand button for the collapsed thin-bar state.
    // Bottom panel collapse is handled by FooterBar.
    if (location_ == PanelLocation::Bottom)
        return;

    // Expand button shown when collapsed → show "open" icon
    const char* svgData = (location_ == PanelLocation::Right)
                              ? BinaryData::iconpanelleftopenboldm_svg
                              : BinaryData::iconpanelrightopenboldm_svg;
    size_t svgSize = (location_ == PanelLocation::Right)
                         ? BinaryData::iconpanelleftopenboldm_svgSize
                         : BinaryData::iconpanelrightopenboldm_svgSize;

    expandButton_ = std::make_unique<magda::SvgButton>("Expand", svgData, svgSize);
    expandButton_->setWantsKeyboardFocus(true);
    expandButton_->setNormalColor(ActiveTheme::DEVICE_ICON);
    expandButton_->setHoverColor(ActiveTheme::DEVICE_ICON_HOVER);
    expandButton_->onClick = [this]() { requestExpand(); };
    expandButton_->setVisible(false);
    addAndMakeVisible(*expandButton_);
}

void TabbedPanel::requestExpand() {
    if (onCompactExpandRequested)
        onCompactExpandRequested();
    PanelController::getInstance().setCollapsed(location_, false);
}

void TabbedPanel::setCompactForWidth(bool compact) {
    if (compactForWidth_ == compact)
        return;
    const bool wasCollapsed = isCollapsed();
    compactForWidth_ = compact;
    resized();
    repaint();
    if (wasCollapsed && !isCollapsed() && activeContent_)
        activeContent_->onPanelExpanded();
}

void TabbedPanel::paint(juce::Graphics& g) {
    paintBackground(g);
    paintBorder(g);
    if (isCollapsed() && expandButton_ && activeContent_) {
        const auto text = getContentTypeName(activeContent_->getContentType());
        const int room = expandButton_->getY() - 12;
        if (room > 0) {
            juce::Graphics::ScopedSaveState saved(g);
            g.addTransform(juce::AffineTransform::rotation(juce::MathConstants<float>::halfPi)
                               .translated(static_cast<float>(getWidth()), 6.0f));
            g.setFont(FontManager::getInstance().getUIFont(11.0f));
            g.setColour(ActiveTheme::getSecondaryTextColour());
            g.drawText(text, 0, 0, room, getWidth(), juce::Justification::centredRight);
        }
    }
}

void TabbedPanel::paintBackground(juce::Graphics& g) {
    auto bg = ActiveTheme::getPanelBackgroundColour();
    g.fillAll(bg);

    // Subtle gradient on collapsed side panels for depth
    if (isCollapsed() && (location_ == PanelLocation::Left || location_ == PanelLocation::Right)) {
        auto bounds = getLocalBounds().toFloat();
        auto brighter = bg.brighter(0.06f);

        if (location_ == PanelLocation::Left) {
            g.setGradientFill(juce::ColourGradient(brighter, bounds.getRight(), 0.0f, bg,
                                                   bounds.getX(), 0.0f, false));
        } else {
            g.setGradientFill(juce::ColourGradient(brighter, bounds.getX(), 0.0f, bg,
                                                   bounds.getRight(), 0.0f, false));
        }
        g.fillRect(bounds);
    }
}

void TabbedPanel::paintBorder(juce::Graphics& g) {
    g.setColour(ActiveTheme::getBorderColour());

    // Draw borders based on panel location
    switch (location_) {
        case PanelLocation::Left:
            g.fillRect(0, 0, getWidth(), 1);                // Top
            g.fillRect(getWidth() - 1, 0, 1, getHeight());  // Right
            break;
        case PanelLocation::Right:
            g.fillRect(0, 0, getWidth(), 1);   // Top
            g.fillRect(0, 0, 1, getHeight());  // Left
            break;
        case PanelLocation::Bottom:
            g.fillRect(0, 0, getWidth(), 1);  // Top
            break;
    }
}

void TabbedPanel::resized() {
    if (isCollapsed()) {
        // In collapsed state, show expand button at the footer position (side panels only)
        if (expandButton_) {
            constexpr int btnSize = 20;
            int btnY =
                getHeight() - PanelTabBar::BAR_HEIGHT + (PanelTabBar::BAR_HEIGHT - btnSize) / 2;
            expandButton_->setBounds(2, btnY, btnSize, btnSize);
            const auto title = activeContent_ ? getContentTypeName(activeContent_->getContentType())
                                              : juce::String{};
            const auto label = title.isEmpty() ? juce::String("Expand panel") : "Show " + title;
            expandButton_->setTitle(label);
            expandButton_->setTooltip(label);
            expandButton_->setVisible(true);
            expandButton_->toFront(false);
        }
        tabBar_.setVisible(false);
        if (activeContent_)
            activeContent_->setVisible(false);
    } else {
        // Hide expand button in normal state
        if (expandButton_)
            expandButton_->setVisible(false);

        // Normal state: tab bar (footer) + content
        auto tabBarBounds = getTabBarBounds();
        tabBar_.setBounds(tabBarBounds);
        tabBar_.setVisible(true);

        auto contentBounds = getContentBounds();
        if (activeContent_) {
            if (contentBounds.getWidth() > 0 && contentBounds.getHeight() > 0) {
                activeContent_->setBounds(contentBounds);
                activeContent_->setVisible(true);
            } else {
                activeContent_->setVisible(false);
            }
        }
    }
}

juce::Rectangle<int> TabbedPanel::getContentBounds() {
    auto bounds = getLocalBounds();
    int tabBarHeight = PanelTabBar::BAR_HEIGHT;

    // Content above tab bar (footer)
    return bounds.withTrimmedBottom(tabBarHeight);
}

juce::Rectangle<int> TabbedPanel::getTabBarBounds() {
    auto bounds = getLocalBounds();
    int tabBarHeight = PanelTabBar::BAR_HEIGHT;

    return bounds.removeFromBottom(tabBarHeight);
}

void TabbedPanel::panelStateChanged(PanelLocation location, const PanelState& /*state*/) {
    if (location == location_) {
        updateFromState();
    }
}

void TabbedPanel::activeTabChanged(PanelLocation location, int /*tabIndex*/,
                                   PanelContentType contentType) {
    if (location == location_) {
        switchToContent(contentType);
    }
}

void TabbedPanel::mouseDoubleClick(const juce::MouseEvent& /*event*/) {
    if (isCollapsed() && location_ != PanelLocation::Bottom)
        requestExpand();
}

void TabbedPanel::panelCollapsedChanged(PanelLocation location, bool collapsed) {
    if (location == location_) {
        const bool wasCollapsed = isCollapsed();
        collapsed_ = collapsed;
        tabBar_.setCollapseState(collapsed);

        if (onCollapseChanged) {
            onCollapseChanged(collapsed);
        }

        resized();
        repaint();

        // Notify active content when panel expands from collapsed state
        if (wasCollapsed && !isCollapsed() && activeContent_) {
            activeContent_->onPanelExpanded();
        }
    }
}

void TabbedPanel::updateFromState() {
    const auto& state = PanelController::getInstance().getPanelState(location_);

    // Update tabs
    tabBar_.setTabs(state.tabs);
    tabBar_.setActiveTab(state.activeTabIndex);

    // Update collapsed state
    if (collapsed_ != state.collapsed) {
        collapsed_ = state.collapsed;
        tabBar_.setCollapseState(collapsed_);

        if (onCollapseChanged) {
            onCollapseChanged(collapsed_);
        }
    }

    // Switch to active content
    if (!state.tabs.empty()) {
        switchToContent(state.getActiveContentType());
    }

    resized();
    repaint();
}

HeightRange TabbedPanel::getPanelHeightRange() const {
    if (activeContent_ == nullptr || !activeContent_->isVisible() ||
        activeContent_->getHeight() <= 0)
        return {};
    return activeContent_->getHeightRange().plus(getHeight() - activeContent_->getHeight());
}

void TabbedPanel::switchToContent(PanelContentType type) {
    // Get or create new content before deactivating old
    auto* incoming = getOrCreateContent(type);

    // Notify subclass (e.g. BottomPanel header population)
    onContentWillSwitch(activeContent_, incoming);

    // Deactivate old content
    if (activeContent_) {
        activeContent_->onDeactivated();
        activeContent_->setVisible(false);
    }

    activeContent_ = incoming;

    // Activate new content
    if (activeContent_) {
        activeContent_->onActivated();
        if (!isCollapsed()) {
            activeContent_->setBounds(getContentBounds());
            activeContent_->setVisible(true);
        }
    }

    repaint();
    if (onActiveContentChanged)
        onActiveContentChanged();
}

PanelContent* TabbedPanel::getOrCreateContent(PanelContentType type) {
    // Check cache
    auto it = contentCache_.find(type);
    if (it != contentCache_.end()) {
        return it->second.get();
    }

    // A tab moved here from the other side panel brings its content along
    auto content = takeContentFromOtherPanel(type);
    if (!content)
        content = PanelContentFactory::getInstance().createContent(type);
    if (content) {
        addAndMakeVisible(*content);
        auto* ptr = content.get();

        // Initialize content with engine/controller references if it supports them
        // (using dynamic_cast to check if content has these methods)
        if (auto* inspectorContent = dynamic_cast<InspectorContainer*>(ptr)) {
            if (audioEngine_) {
                inspectorContent->setAudioEngine(audioEngine_);
            }
            if (timelineController_) {
                inspectorContent->setTimelineController(timelineController_);
            }
        }

        if (auto* mediaExplorerContent = dynamic_cast<MediaExplorerContent*>(ptr)) {
            if (audioEngine_) {
                mediaExplorerContent->setAudioEngine(audioEngine_);
            }
        }

        contentCache_[type] = std::move(content);
        return ptr;
    }

    return nullptr;
}

std::unique_ptr<PanelContent> TabbedPanel::takeContentFromOtherPanel(PanelContentType type) {
    const auto& controller = PanelController::getInstance();
    for (auto* other : livePanels()) {
        if (other == this || controller.getPanelState(other->location_).hasContentType(type))
            continue;

        auto it = other->contentCache_.find(type);
        // Still in front over there only mid-notification (a reset); leave it alone.
        if (it == other->contentCache_.end() || it->second.get() == other->activeContent_)
            continue;

        auto content = std::move(it->second);
        other->contentCache_.erase(it);
        other->removeChildComponent(content.get());
        return content;
    }
    return nullptr;
}

void TabbedPanel::setAudioEngine(magda::AudioEngine* engine) {
    audioEngine_ = engine;

    // Update any existing content
    for (auto& [type, content] : contentCache_) {
        if (auto* inspectorContent = dynamic_cast<InspectorContainer*>(content.get())) {
            inspectorContent->setAudioEngine(engine);
        }
        if (auto* mediaExplorerContent = dynamic_cast<MediaExplorerContent*>(content.get())) {
            mediaExplorerContent->setAudioEngine(engine);
        }
    }
}

void TabbedPanel::setTimelineController(magda::TimelineController* controller) {
    timelineController_ = controller;

    // Update any existing content
    for (auto& [type, content] : contentCache_) {
        if (auto* inspectorContent = dynamic_cast<InspectorContainer*>(content.get())) {
            inspectorContent->setTimelineController(controller);
        }
    }
}

}  // namespace magda::daw::ui
