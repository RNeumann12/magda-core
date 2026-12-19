// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <juce_core/juce_core.h>

namespace magda {

inline constexpr auto kDisableExternalPluginsEnv = "MAGDA_SKIP_EXTERNAL_PLUGINS";

inline bool externalPluginsDisabled() {
    return juce::SystemStats::getEnvironmentVariable(kDisableExternalPluginsEnv, "") == "1";
}

}  // namespace magda
