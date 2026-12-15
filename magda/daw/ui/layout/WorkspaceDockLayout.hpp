// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>

namespace magda::workspace_layout {

struct DockWidth {
    int width = 0;
    bool compact = false;
};

struct SideDocks {
    DockWidth left;
    DockWidth right;
};

// Requests of zero hide a dock. Positive requests at or below compactWidth keep only its tab.
inline SideDocks fitSideDocks(int width, int leftRequest, int rightRequest, int minDockWidth,
                             int compactWidth, int seamWidth, int centerTarget, bool preferLeft) {
    const auto makeDock = [compactWidth](int request) {
        return DockWidth{request, request > 0 && request <= compactWidth};
    };
    SideDocks result{makeDock(leftRequest), makeDock(rightRequest)};
    auto& primary = preferLeft ? result.left : result.right;
    auto& secondary = preferLeft ? result.right : result.left;
    const auto open = [](const DockWidth& dock) { return dock.width > 0 && !dock.compact; };

    // At very narrow widths keep room for one open dock, plus the other dock's tab.
    const int compactAllowance = leftRequest > 0 && rightRequest > 0 ? compactWidth : 0;
    const int center = std::clamp(width - minDockWidth - seamWidth - compactAllowance, 0,
                                  centerTarget);
    int budget = std::max(0, width - center);
    if (open(primary) && open(secondary) && budget < 2 * (minDockWidth + seamWidth))
        secondary = {compactWidth, true};

    for (auto* dock : {&primary, &secondary}) {
        if (dock->compact) {
            dock->width = std::min(dock->width, budget);
            budget -= dock->width;
        }
    }

    const int openCount = static_cast<int>(open(primary)) + static_cast<int>(open(secondary));
    budget = std::max(0, budget - openCount * seamWidth);
    auto keepRoom = [&](DockWidth& dock, int reserved) {
        if (!open(dock))
            return;
        dock.width = std::min(dock.width, std::max(0, budget - reserved));
        budget -= dock.width;
    };
    // Share the available width when both docks are open, giving any unused share to the other.
    const int share = openCount == 2 ? std::max(budget / 2, budget - secondary.width) : budget;
    keepRoom(primary, budget - share);
    keepRoom(secondary, 0);
    return result;
}

}  // namespace magda::workspace_layout
