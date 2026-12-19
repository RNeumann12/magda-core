// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <juce_core/juce_core.h>

namespace magda {

/**
 * @brief On Windows, write a minidump to @p directory when the process crashes.
 *
 * Windows Error Reporting keeps only a few dumps and is often off; a hosted plug-in that
 * crashes MAGDA then leaves nothing to analyse. Elsewhere this does nothing.
 */
void installCrashDumpWriter(const juce::File& directory);

}  // namespace magda
