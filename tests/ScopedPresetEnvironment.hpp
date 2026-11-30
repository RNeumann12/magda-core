// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <juce_core/juce_core.h>

#include <cstdlib>
#include <string>

#include "core/AppPaths.hpp"

namespace magda::test {

class ScopedPresetEnvironment {
  public:
    ScopedPresetEnvironment() {
        if (const auto* value = std::getenv("MAGDA_PRESETS_DIR"))
            previous_ = value;
        set({});
    }

    ~ScopedPresetEnvironment() {
        set(previous_);
        paths::resolve();
    }

    ScopedPresetEnvironment(const ScopedPresetEnvironment&) = delete;
    ScopedPresetEnvironment& operator=(const ScopedPresetEnvironment&) = delete;

  private:
    static void set(const std::string& value) {
#if JUCE_WINDOWS
        _putenv_s("MAGDA_PRESETS_DIR", value.c_str());
#else
        if (value.empty())
            unsetenv("MAGDA_PRESETS_DIR");
        else
            setenv("MAGDA_PRESETS_DIR", value.c_str(), 1);
#endif
    }

    std::string previous_;
};

}  // namespace magda::test
