// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

// Keep the test binaries away from the developer's real settings file.
//
// Config::save() persists the WHOLE singleton, and no test loads it, so a
// single save from a test process replaces every preference in
// ~/Library/MAGDA/config.json with defaults -- API keys included. That is not
// hypothetical: RemoteApiHost persists client grants by calling Config::save(),
// so simply constructing one in a test wrote defaults over the real file.
//
// This also isolates scratch files. In parallel CTest runs, project tests
// otherwise choose the same unreserved filenames and run recovery cleanup in
// each other's temporary directories.
//
// This runs before main(), so the redirect is in place no matter which test
// executes first or how the binary is invoked.

#include <juce_core/juce_core.h>

#include <cstdio>
#include <cstdlib>

namespace {

void checkEnvironmentSet(const char* name, int error) {
    if (error != 0) {
        std::fprintf(stderr, "Could not set %s for the test process\n", name);
        std::abort();
    }
}

void setAppEnvironment(const char* name, const juce::String& value) {
#if JUCE_WINDOWS
    // MAGDA's AppPaths reads the narrow environment as UTF-8.
    checkEnvironmentSet(name, _putenv_s(name, value.toRawUTF8()));
#else
    checkEnvironmentSet(name, setenv(name, value.toRawUTF8(), 1));
#endif
}

struct RedirectConfigFile {
    RedirectConfigFile() {
        const auto tempOverride = juce::SystemStats::getEnvironmentVariable("TMPDIR", {});
        const auto parent = juce::File::isAbsolutePath(tempOverride)
                                ? juce::File(tempOverride)
                                : juce::File::getSpecialLocation(juce::File::tempDirectory);
        // A name per process, not a shared one: two test binaries running at
        // once (ctest does that) must never see each other's settings if a test
        // ever starts reading config back.
        const auto run = parent.getChildFile("mgdt-" + juce::Uuid().toString().substring(0, 12));
        if (const auto result = run.createDirectory(); result.failed()) {
            std::fprintf(stderr, "Could not create the test scratch directory: %s\n",
                         result.getErrorMessage().toRawUTF8());
            std::abort();
        }
        const auto scratch = run.getFullPathName();
        for (const auto* name : {"TMPDIR", "TEMP", "TMP"}) {
#if JUCE_WINDOWS
            checkEnvironmentSet(name, _wputenv_s(juce::String(name).toWideCharPointer(),
                                                scratch.toWideCharPointer()));
#else
            checkEnvironmentSet(name, setenv(name, scratch.toRawUTF8(), 1));
#endif
        }
        setAppEnvironment("MAGDA_CONFIG_FILE", run.getChildFile("config.json").getFullPathName());
        if (std::getenv("MAGDA_DATA_DIR") == nullptr) {
            const auto dataDir = run.getChildFile("MAGDA");
            if (const auto result = dataDir.createDirectory(); result.failed()) {
                std::fprintf(stderr, "Could not create the test data directory: %s\n",
                             result.getErrorMessage().toRawUTF8());
                std::abort();
            }
            setAppEnvironment("MAGDA_DATA_DIR", dataDir.getFullPathName());
        }
    }
};

// Namespace-scope, so it is constructed during static initialisation.
const RedirectConfigFile redirectConfigFile;

}  // namespace
