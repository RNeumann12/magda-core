// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <juce_gui_basics/juce_gui_basics.h>

#include <functional>
#include <map>

#include "../../themes/ActiveTheme.hpp"
#include "../../themes/FontManager.hpp"
#include "core/StringTable.hpp"

namespace magda::daw::ui {

/**
 * @brief An inspector section title with a caret that folds the section.
 *
 * Collapse state is kept per @p stateKey for the session, so a section stays folded across
 * selection changes and across panels that share the key. An optional caption and accessory
 * (a switch, say) sit at the right end; clicks on the accessory do not fold.
 */
class CollapsibleSectionHeader : public juce::Component, public juce::SettableTooltipClient {
  public:
    static constexpr int kHeight = 26;

    /// @p startCollapsed applies once per session: a header built later keeps the key's state.
    CollapsibleSectionHeader(const juce::String& text, juce::String stateKey,
                             bool startCollapsed = false)
        : text_(text.toUpperCase()), stateKey_(std::move(stateKey)) {
        collapsedStates().try_emplace(stateKey_, startCollapsed);
        setTitle(text);
        setWantsKeyboardFocus(true);
        setTooltip(tr("inspector.section.tooltip"));
    }

    void setText(const juce::String& text) {
        text_ = text.toUpperCase();
        setTitle(text);
        repaint();
    }

    void setCaption(const juce::String& caption) {
        if (caption_ == caption)
            return;
        caption_ = caption;
        setDescription(caption);
        repaint();
    }

    void setAccessory(juce::Component* accessory, int width) {
        accessory_ = accessory;
        accessoryWidth_ = width;
        if (accessory_ != nullptr)
            addAndMakeVisible(*accessory_);
        resized();
    }

    bool isCollapsed() const {
        return collapsedStates()[stateKey_];
    }

    /// Fold or unfold from code; onCollapsedChanged is left to the caller.
    void setCollapsed(bool collapsed) {
        auto& current = collapsedStates()[stateKey_];
        if (current == collapsed)
            return;
        current = collapsed;
        repaint();
        if (auto* handler = getAccessibilityHandler())
            handler->notifyAccessibilityEvent(juce::AccessibilityEvent::structureChanged);
    }

    std::function<void()> onCollapsedChanged;

    void paint(juce::Graphics& g) override {
        auto bounds = getLocalBounds();
        const float cy = static_cast<float>(bounds.getCentreY());
        if (hasKeyboardFocus(false)) {
            g.setColour(ActiveTheme::getColour(ActiveTheme::ACCENT_PRIMARY));
            g.drawRoundedRectangle(bounds.toFloat().reduced(1.0f), 3.0f, 1.0f);
        }

        juce::Path caret;
        if (isCollapsed())
            caret.addTriangle(1.0f, cy - 4.0f, 1.0f, cy + 4.0f, 6.0f, cy);
        else
            caret.addTriangle(0.0f, cy - 2.5f, 8.0f, cy - 2.5f, 4.0f, cy + 2.5f);
        g.setColour(ActiveTheme::getColour(ActiveTheme::TEXT_DIM));
        g.fillPath(caret);
        bounds.removeFromLeft(14);
        if (accessory_ != nullptr)
            bounds.removeFromRight(accessoryWidth_ + 8);

        auto title = bounds;
        const auto captionFont = FontManager::getInstance().getMonoFont(10.0f);
        auto caption = title.removeFromRight(
            juce::jmin(bounds.getWidth() / 2,
                       juce::GlyphArrangement::getStringWidthInt(captionFont, caption_)));
        if (!caption.isEmpty())
            title.removeFromRight(6);

        const auto font =
            FontManager::getInstance().getMonoFont(10.0f).withExtraKerningFactor(0.12f);
        g.setFont(font);
        g.setColour(ActiveTheme::getColour(ActiveTheme::TEXT_SECONDARY));
        g.drawText(text_, title, juce::Justification::centredLeft);

        if (!caption.isEmpty()) {
            g.setFont(captionFont);
            g.setColour(ActiveTheme::getColour(ActiveTheme::TEXT_DIM));
            g.drawText(caption_, caption, juce::Justification::centredRight);
        }
    }

    void resized() override {
        if (accessory_ != nullptr)
            accessory_->setBounds(getLocalBounds().removeFromRight(accessoryWidth_));
    }

    void mouseUp(const juce::MouseEvent& e) override {
        if (e.mods.isLeftButtonDown() && getLocalBounds().contains(e.getPosition()))
            toggleCollapsed();
    }

    bool keyPressed(const juce::KeyPress& key) override {
        if (key != juce::KeyPress::returnKey && key != juce::KeyPress::spaceKey)
            return false;
        toggleCollapsed();
        return true;
    }

    void focusGained(FocusChangeType) override {
        repaint();
    }

    void focusLost(FocusChangeType) override {
        repaint();
    }

  private:
    class SectionAccessibilityHandler : public juce::AccessibilityHandler {
      public:
        explicit SectionAccessibilityHandler(CollapsibleSectionHeader& header)
            : juce::AccessibilityHandler(
                  header, juce::AccessibilityRole::button,
                  juce::AccessibilityActions().addAction(juce::AccessibilityActionType::press,
                                                         [&header] { header.toggleCollapsed(); })),
              header_(header) {}

        juce::AccessibleState getCurrentState() const override {
            const auto state = AccessibilityHandler::getCurrentState().withExpandable();
            return header_.isCollapsed() ? state.withCollapsed() : state.withExpanded();
        }

      private:
        CollapsibleSectionHeader& header_;
    };

    std::unique_ptr<juce::AccessibilityHandler> createAccessibilityHandler() override {
        return std::make_unique<SectionAccessibilityHandler>(*this);
    }

    void toggleCollapsed() {
        setCollapsed(!isCollapsed());
        if (onCollapsedChanged)
            onCollapsedChanged();
    }

    static std::map<juce::String, bool>& collapsedStates() {
        static std::map<juce::String, bool> states;
        return states;
    }

    juce::String text_;
    juce::String stateKey_;
    juce::String caption_;
    juce::Component* accessory_ = nullptr;
    int accessoryWidth_ = 0;
};

}  // namespace magda::daw::ui
