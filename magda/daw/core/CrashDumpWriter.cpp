// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#include "CrashDumpWriter.hpp"

#if JUCE_WINDOWS
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
    // windows.h before dbghelp.h, which needs its types.
    #include <dbghelp.h>
    #pragma comment(lib, "dbghelp.lib")
#endif

namespace magda {

#if JUCE_WINDOWS
namespace {

/// Prepared at install: nothing may allocate once the process is crashing.
wchar_t g_dumpPath[MAX_PATH] = {};

LONG WINAPI writeDump(EXCEPTION_POINTERS* exception) {
    const HANDLE file = CreateFileW(g_dumpPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION info{};
        info.ThreadId = GetCurrentThreadId();
        info.ExceptionPointers = exception;
        info.ClientPointers = FALSE;
        const auto type = static_cast<MINIDUMP_TYPE>(MiniDumpWithIndirectlyReferencedMemory |
                                                     MiniDumpWithThreadInfo |
                                                     MiniDumpWithUnloadedModules);
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file, type,
                          exception != nullptr ? &info : nullptr, nullptr, nullptr);
        CloseHandle(file);
    }
    return EXCEPTION_CONTINUE_SEARCH;  // still crash, so Windows Error Reporting sees it too
}

}  // namespace
#endif

void installCrashDumpWriter(const juce::File& directory) {
#if JUCE_WINDOWS
    if (!directory.createDirectory())
        return;
    const auto name = "MAGDA-" + juce::Time::getCurrentTime().formatted("%Y%m%d-%H%M%S") + "-" +
                      juce::String(static_cast<int>(GetCurrentProcessId())) + ".dmp";
    const auto path = directory.getChildFile(name).getFullPathName();
    if (path.length() >= MAX_PATH)
        return;
    path.copyToUTF16(reinterpret_cast<juce::CharPointer_UTF16::CharType*>(g_dumpPath), sizeof(g_dumpPath));
    SetUnhandledExceptionFilter(writeDump);
#else
    juce::ignoreUnused(directory);
#endif
}

}  // namespace magda
