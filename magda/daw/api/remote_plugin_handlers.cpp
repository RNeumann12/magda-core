// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

// Plugin import for remote clients: which folders are searched, start a scan (all or only new
// plugins), and follow it. The scan itself is the same out-of-process scan Settings > Plugins
// runs, so a plugin that crashes while scanning lands on the exclusion list, not in MAGDA.

#include <juce_audio_processors/juce_audio_processors.h>

#include <algorithm>
#include <mutex>

#include "../audio/io/AudioIOControl.hpp"
#include "../core/Config.hpp"
#include "../core/PluginHostingMode.hpp"
#include "../core/TrackManager.hpp"
#include "../core/UndoManager.hpp"
#include "../engine/AudioEngine.hpp"
#include "../engine/PluginService.hpp"
#include "magda_api.hpp"
#include "remote_handlers.hpp"
#include "transport_api.hpp"

namespace magda::remote::handlers {
namespace {

struct ScanState {
    std::mutex mutex;
    bool started = false;
    juce::String mode;
    float progress = 0.0f;
    juce::String current;
    bool finished = false;
    bool success = false;
    int found = 0;
    int newPlugins = -1;
    juce::StringArray failed;
    juce::int64 startedMs = 0;
    juce::int64 finishedMs = 0;
};

ScanState& scanState() {
    static ScanState state;
    return state;
}

juce::var object() {
    return {new juce::DynamicObject()};
}

void put(juce::var& target, const char* name, const juce::var& value) {
    if (auto* dynamic = target.getDynamicObject())
        dynamic->setProperty(juce::Identifier(name), value);
}

juce::var strings(const std::vector<std::string>& values) {
    juce::Array<juce::var> array;
    for (const auto& value : values)
        array.add(juce::String(value));
    return array;
}

juce::var statusJson() {
    auto& service = PluginService::getInstance();
    auto& state = scanState();
    auto result = object();
    {
        const std::scoped_lock lock(state.mutex);
        put(result, "running", service.isScanRunning());
        put(result, "mode", state.mode);
        put(result, "progress", static_cast<double>(state.progress));
        put(result, "currentPlugin", state.current);
        auto last = object();
        put(last, "started", state.started);
        put(last, "finished", state.finished);
        put(last, "success", state.success);
        put(last, "pluginsKnownAfterScan", state.found);
        if (state.newPlugins >= 0)
            put(last, "newPlugins", state.newPlugins);
        juce::Array<juce::var> failed;
        for (const auto& path : state.failed)
            failed.add(path);
        put(last, "failedPlugins", failed);
        put(last, "startedAtMs", state.startedMs);
        put(last, "finishedAtMs", state.finishedMs);
        put(result, "lastScan", last);
    }
    put(result, "knownPluginCount", service.knownTypes().size());
    juce::Array<juce::var> formats;
    if (auto* manager = service.formats())
        for (int i = 0; i < manager->getNumFormats(); ++i)
            if (auto* format = manager->getFormat(i))
                formats.add(format->getName());
    put(result, "hostedFormats", formats);
    put(result, "hostingSafeMode", externalPluginsDisabled());
    juce::Array<juce::var> excluded;
    for (const auto& entry : service.excludedPlugins()) {
        auto item = object();
        put(item, "path", entry.path);
        put(item, "reason", entry.reason);
        excluded.add(item);
    }
    put(result, "excluded", excluded);
    put(result, "customPaths", strings(Config::getInstance().getCustomPluginPaths()));
    put(result, "systemPaths", strings(service.systemSearchPaths()));
    return result;
}

}  // namespace

HandlerResult pluginsScanStatus(MagdaApi&, const juce::var&, const RequestContext&) {
    return HandlerResult::unchanged(statusJson());
}

HandlerResult pluginsSetSearchPaths(MagdaApi&, const juce::var& input, const RequestContext&) {
    std::vector<std::string> paths;
    if (const auto* array = input["customPaths"].getArray())
        for (const auto& item : *array) {
            const auto path = item.toString().trim();
            if (!juce::File::isAbsolutePath(path) || !juce::File(path).isDirectory())
                return HandlerResult::fail(ErrorCode::ValidationFailed,
                                           "not an existing folder: " + path);
            if (std::ranges::find(paths, path.toStdString()) == paths.end())
                paths.push_back(path.toStdString());
        }
    if (static_cast<bool>(input.getProperty("append", false)))
        for (const auto& existing : Config::getInstance().getCustomPluginPaths())
            if (std::ranges::find(paths, existing) == paths.end())
                paths.insert(paths.begin(), existing);
    Config::getInstance().setCustomPluginPaths(paths);
    Config::getInstance().save();
    return HandlerResult::ok(statusJson());
}

HandlerResult pluginsScan(MagdaApi&, const juce::var& input, const RequestContext&) {
    auto& service = PluginService::getInstance();
    if (service.formats() == nullptr || service.knownList() == nullptr)
        return HandlerResult::fail(ErrorCode::Conflict, "the plugin host is not ready yet");
    if (service.isScanRunning())
        return HandlerResult::fail(ErrorCode::Conflict,
                                   "a plugin scan is already running; follow it with "
                                   "plugins.scanStatus");
    const auto mode = input.getProperty("mode", "all").toString();
    const bool onlyNew = mode == "new";
    juce::StringArray retry;
    if (const auto* paths = input["retryPaths"].getArray()) {
        const auto excluded = service.excludedPlugins();
        for (const auto& item : *paths) {
            if (!std::ranges::any_of(
                    excluded, [&item](const auto& entry) { return entry.path == item.toString(); }))
                return HandlerResult::fail(ErrorCode::ValidationFailed,
                                           "path is not on the exclusion list: " + item.toString());
            retry.addIfNotAlreadyThere(item.toString());
        }
    }
    if (mode == "retry" && retry.isEmpty())
        return HandlerResult::fail(ErrorCode::ValidationFailed,
                                   "retry requires at least one path from plugins.scanStatus");
    if (mode != "retry" && !retry.isEmpty())
        return HandlerResult::fail(ErrorCode::ValidationFailed, "retryPaths requires mode retry");
    if (static_cast<bool>(input.getProperty("retryExcluded", false)))
        return HandlerResult::fail(ErrorCode::ValidationFailed,
                                   "use mode retry and explicit retryPaths");
    auto& state = scanState();
    {
        const std::scoped_lock lock(state.mutex);
        state.started = true;
        state.mode = mode;
        state.progress = 0.0f;
        state.current.clear();
        state.finished = false;
        state.success = false;
        state.found = 0;
        state.newPlugins = -1;
        state.failed.clear();
        state.startedMs = juce::Time::currentTimeMillis();
        state.finishedMs = 0;
    }
    const auto progress = [](float value, const juce::String& plugin) {
        auto& s = scanState();
        const std::scoped_lock lock(s.mutex);
        s.progress = value;
        s.current = plugin;
    };
    if (onlyNew || mode == "retry") {
        service.detectNewPlugins(
            [](PluginScanPhase, const juce::String& plugin) {
                auto& s = scanState();
                const std::scoped_lock lock(s.mutex);
                s.current = plugin;
            },
            [](bool success, int newPlugins, int total, const juce::StringArray& failed) {
                auto& s = scanState();
                const std::scoped_lock lock(s.mutex);
                s.finished = true;
                s.success = success;
                s.newPlugins = newPlugins;
                s.found = total;
                s.failed = failed;
                s.progress = 1.0f;
                s.finishedMs = juce::Time::currentTimeMillis();
            },
            retry, progress);
    } else {
        service.setScanCompletionCallback(
            [](bool success, int numPlugins, const juce::StringArray& failed) {
                auto& s = scanState();
                const std::scoped_lock lock(s.mutex);
                s.finished = true;
                s.success = success;
                s.found = numPlugins;
                s.failed = failed;
                s.progress = 1.0f;
                s.finishedMs = juce::Time::currentTimeMillis();
            });
        service.startScan(progress, false);
    }
    return HandlerResult::unchanged(statusJson());
}

// ---------------------------------------------------------------------------
// The audio interface (Settings > Audio): what is open, what could be, and choosing it.
// ---------------------------------------------------------------------------

namespace {
AudioIOControl* audioIO() {
    auto* engine = TrackManager::getInstance().getAudioEngine();
    return engine != nullptr ? engine->getAudioIO() : nullptr;
}

juce::var ints(const std::vector<int>& values) {
    juce::Array<juce::var> array;
    for (const auto value : values)
        array.add(value);
    return array;
}

juce::var names(const juce::StringArray& values) {
    juce::Array<juce::var> array;
    for (const auto& value : values)
        array.add(value);
    return array;
}

juce::var settingsJson(const AudioIOSettings& settings) {
    auto choice = object();
    put(choice, "backend", juce::String(settings.backend));
    put(choice, "inputInterface", juce::String(settings.inputInterface));
    put(choice, "outputInterface", juce::String(settings.outputInterface));
    put(choice, "inputChannels", ints(settings.inputChannels));
    put(choice, "outputChannels", ints(settings.outputChannels));
    put(choice, "sampleRate", settings.sampleRate);
    put(choice, "bufferSize", settings.bufferSize);
    return choice;
}

juce::var audioDeviceJson(AudioIOControl& io) {
    const auto chosen = io.chosen();
    const auto status = io.status();
    auto result = object();
    auto open = object();
    put(open, "deviceOpen", status.deviceOpen);
    put(open, "interface", status.interfaceName);
    put(open, "sampleRate", status.sampleRate);
    put(open, "bufferSize", status.bufferSize);
    const auto milliseconds = [&](int samples) -> juce::var {
        return status.sampleRate > 0 ? juce::var(samples * 1000.0 / status.sampleRate)
                                     : juce::var();
    };
    put(open, "bufferDurationMs", milliseconds(status.bufferSize));
    put(open, "inputLatencyMs", milliseconds(status.inputLatencySamples));
    put(open, "outputLatencyMs", milliseconds(status.outputLatencySamples));
    put(open, "latencyMs", milliseconds(status.bufferSize));  // compatibility alias
    put(open, "cpuUsage", status.cpuUsage);
    put(open, "xruns", status.xruns);
    put(result, "status", open);
    put(result, "chosen", settingsJson(chosen));
    put(result, "effective", status.deviceOpen ? settingsJson(io.openSettings()) : juce::var());
    put(result, "inputChannelNames",
        names(io.channelNames(juce::String(chosen.backend), juce::String(chosen.inputInterface),
                              true)));
    juce::Array<juce::var> backends;
    for (const auto& backend : io.backendNames()) {
        auto entry = object();
        put(entry, "name", backend);
        put(entry, "inputs", names(io.interfaceNames(backend, true)));
        put(entry, "outputs", names(io.interfaceNames(backend, false)));
        put(entry, "oneInterfaceForBoth", io.isSingleInterfaceBackend(backend));
        backends.add(entry);
    }
    put(result, "backends", backends);
    juce::Array<juce::var> rates, buffers;
    for (const auto rate : io.availableSampleRates())
        rates.add(rate);
    for (const auto size : io.availableBufferSizes())
        buffers.add(size);
    put(result, "availableSampleRates", rates);
    put(result, "availableBufferSizes", buffers);
    return result;
}
}  // namespace

HandlerResult audioDeviceGet(MagdaApi&, const juce::var&, const RequestContext&) {
    auto* io = audioIO();
    if (io == nullptr)
        return HandlerResult::fail(ErrorCode::Conflict, "the audio engine is not running");
    return HandlerResult::unchanged(audioDeviceJson(*io));
}

HandlerResult audioDeviceSet(MagdaApi& api, const juce::var& input, const RequestContext&) {
    auto* io = audioIO();
    if (io == nullptr)
        return HandlerResult::fail(ErrorCode::Conflict, "the audio engine is not running");
    auto settings = io->chosen();
    auto* fields = input.getDynamicObject();
    if (fields == nullptr || fields->getProperties().size() == 0)
        return HandlerResult::unchanged(audioDeviceJson(*io));
    if (api.transport().isRecording())
        return HandlerResult::fail(ErrorCode::Conflict,
                                   "stop recording before changing the audio interface");
    const auto text = [fields, &input](const char* name, std::string& into) {
        if (fields != nullptr && fields->hasProperty(name))
            into = input[name].toString().toStdString();
    };
    text("backend", settings.backend);
    text("inputInterface", settings.inputInterface);
    text("outputInterface", settings.outputInterface);
    if (fields != nullptr && fields->hasProperty("sampleRate"))
        settings.sampleRate = static_cast<double>(input["sampleRate"]);
    if (fields != nullptr && fields->hasProperty("bufferSize"))
        settings.bufferSize = static_cast<int>(input["bufferSize"]);
    const auto channels = [&input](const char* name, std::vector<int>& into) {
        if (const auto* array = input[name].getArray()) {
            into.clear();
            for (const auto& item : *array)
                into.push_back(static_cast<int>(item));
        }
    };
    channels("inputChannels", settings.inputChannels);
    channels("outputChannels", settings.outputChannels);
    if (!io->backendNames().contains(juce::String(settings.backend)))
        return HandlerResult::fail(ErrorCode::ValidationFailed,
                                   "unknown backend " + juce::String(settings.backend) +
                                       "; one of " + io->backendNames().joinIntoString(", "));
    const auto backend = juce::String(settings.backend);
    for (const bool inputs : {true, false}) {
        const auto interfaceName =
            juce::String(inputs ? settings.inputInterface : settings.outputInterface);
        const auto& selectedChannels = inputs ? settings.inputChannels : settings.outputChannels;
        if (interfaceName.isNotEmpty() &&
            !io->interfaceNames(backend, inputs).contains(interfaceName) &&
            !(io->isSingleInterfaceBackend(backend) &&
              io->interfaceNames(backend, !inputs).contains(interfaceName)))
            return HandlerResult::fail(ErrorCode::ValidationFailed,
                                       "unknown interface " + interfaceName);
        if (fields->hasProperty(inputs ? "inputChannels" : "outputChannels") &&
            !selectedChannels.empty()) {
            const int count = io->channelNames(backend, interfaceName, inputs).size();
            if (std::ranges::any_of(selectedChannels,
                                    [count](int channel) { return channel >= count; }))
                return HandlerResult::fail(ErrorCode::ValidationFailed,
                                           "audio channel is outside the selected interface");
        }
    }
    if (io->isSingleInterfaceBackend(backend) && !settings.inputInterface.empty() &&
        !settings.outputInterface.empty() && settings.inputInterface != settings.outputInterface)
        return HandlerResult::fail(ErrorCode::ValidationFailed,
                                   "this backend uses one interface for input and output");
    const auto error = io->apply(settings);
    if (error.isNotEmpty())
        return HandlerResult::fail(ErrorCode::Conflict, "the interface did not open: " + error);
    return HandlerResult::ok(audioDeviceJson(*io));
}

namespace {
juce::var historyJson() {
    auto& undo = UndoManager::getInstance();
    auto result = object();
    put(result, "canUndo", undo.canUndo());
    put(result, "canRedo", undo.canRedo());
    put(result, "nextUndo", undo.canUndo() ? undo.getUndoDescription() : juce::String());
    put(result, "nextRedo", undo.canRedo() ? undo.getRedoDescription() : juce::String());
    return result;
}
}  // namespace

HandlerResult editHistory(MagdaApi&, const juce::var&, const RequestContext&) {
    return HandlerResult::unchanged(historyJson());
}

HandlerResult editUndo(MagdaApi&, const juce::var& input, const RequestContext&) {
    const int steps = juce::jlimit(1, 100, static_cast<int>(input.getProperty("steps", 1)));
    juce::Array<juce::var> undone;
    for (int i = 0; i < steps && UndoManager::getInstance().canUndo(); ++i) {
        undone.add(UndoManager::getInstance().getUndoDescription());
        UndoManager::getInstance().undo();
    }
    if (undone.isEmpty())
        return HandlerResult::fail(ErrorCode::Conflict, "there is nothing to undo");
    auto result = historyJson();
    put(result, "undone", undone);
    return HandlerResult::ok(result);
}

HandlerResult editRedo(MagdaApi&, const juce::var& input, const RequestContext&) {
    const int steps = juce::jlimit(1, 100, static_cast<int>(input.getProperty("steps", 1)));
    juce::Array<juce::var> redone;
    for (int i = 0; i < steps && UndoManager::getInstance().canRedo(); ++i) {
        redone.add(UndoManager::getInstance().getRedoDescription());
        UndoManager::getInstance().redo();
    }
    if (redone.isEmpty())
        return HandlerResult::fail(ErrorCode::Conflict, "there is nothing to redo");
    auto result = historyJson();
    put(result, "redone", redone);
    return HandlerResult::ok(result);
}

}  // namespace magda::remote::handlers
