// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#include "NativeProjectDocumentAdapter.hpp"

#include <juce_audio_formats/juce_audio_formats.h>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "../../audio/plugins/DeviceCatalogParameters.hpp"
#include "../../core/AutomationManager.hpp"
#include "../../core/ClipManager.hpp"
#include "../../core/ParameterUtils.hpp"
#include "../../core/TempoLane.hpp"
#include "../../core/TimeStretchModes.hpp"
#include "../../core/TrackManager.hpp"
#include "../TimeSignaturesByBeat.hpp"
#include "ProjectSerializer.hpp"

namespace magda {

ProjectDocument NativeProjectDocumentAdapter::captureCurrentProject(const ProjectInfo& info) {
    ProjectDocument document;
    document.info = info;
    document.tracks = TrackManager::getInstance().getTracks();

    // MAGDA keeps the master as a singleton outside getTracks(); append it so
    // interchange formats carry its role + FX. It's already TrackType::Master,
    // so the DAWproject adapter emits role="master" and toStagedProjectData
    // peels it back onto MASTER_TRACK_ID on re-import.
    if (auto* master = TrackManager::getInstance().getTrack(MASTER_TRACK_ID))
        document.tracks.push_back(*master);

    document.clips = ClipManager::getInstance().getClips();
    document.automationLanes = AutomationManager::getInstance().getLanes();
    document.automationClips = AutomationManager::getInstance().getClips();
    return document;
}

StagedProjectData NativeProjectDocumentAdapter::toStagedProjectData(
    const ProjectDocument& document) {
    StagedProjectData staged;
    staged.info = document.info;
    staged.clips = document.clips;
    staged.automationLanes = document.automationLanes;
    staged.automationClips = document.automationClips;

    // A master-role track merges into MAGDA's singleton master rather than
    // becoming a new track; commitStaged applies staged.masterTrack onto the
    // existing MASTER_TRACK_ID. Everything else stages as a regular track.
    for (const auto& track : document.tracks) {
        if (track.type == TrackType::Master && !staged.masterTrack)
            staged.masterTrack = std::make_unique<TrackInfo>(track);
        else
            staged.tracks.push_back(track);
    }
    return staged;
}

namespace {

struct WaveformTempo {
    double beat = 0.0;
    double bpm = 120.0;
};

using WaveformMediaPaths = std::map<juce::String, juce::String>;

// TP01 stores a little-endian project ID, followed by the offsets of its item table and
// search index. The item table maps IDs to records containing four NUL-terminated strings.
std::optional<WaveformMediaPaths> readWaveformBinaryIndex(std::string_view bytes,
                                                          const juce::File& directory) {
    constexpr std::size_t headerSize = 20;
    if (bytes.size() < headerSize)
        return std::nullopt;
    const auto numberAt = [&](std::size_t offset) {
        return juce::ByteOrder::littleEndianInt(bytes.data() + offset);
    };
    const auto projectId = numberAt(4);
    const std::size_t table = numberAt(8);
    const std::size_t index = numberAt(12);
    const auto propertyCount = numberAt(16);
    if (projectId == 0 || table < headerSize || index > bytes.size() - 4 || index < table ||
        index - table < 4 || propertyCount > 10000)
        return std::nullopt;

    std::size_t recordsBegin = headerSize;
    for (std::uint32_t p = 0; p < propertyCount; ++p) {
        const auto nameEnd = bytes.substr(recordsBegin, table - recordsBegin).find('\0');
        if (nameEnd == std::string_view::npos || table - recordsBegin - nameEnd < 5)
            return std::nullopt;
        recordsBegin += nameEnd + 1;
        const std::size_t length = numberAt(recordsBegin);
        recordsBegin += 4;
        if (length == 0 || length > table - recordsBegin)
            return std::nullopt;
        recordsBegin += length;
    }

    const auto count = numberAt(table);
    if (count > 20000 || count > (index - table - 4) / 8)
        return std::nullopt;
    std::map<std::size_t, std::uint32_t> records;
    for (std::size_t n = 0; n < count; ++n) {
        const auto itemId = numberAt(table + 4 + n * 8);
        const std::size_t offset = numberAt(table + 8 + n * 8);
        if (itemId == 0 || offset < recordsBegin || offset >= table ||
            !records.emplace(offset, itemId).second)
            return std::nullopt;
    }

    WaveformMediaPaths paths;
    const auto prefix = juce::String::toHexString(static_cast<juce::int64>(projectId)) + "/";
    for (auto it = records.begin(); it != records.end(); ++it) {
        const auto next = std::next(it);
        const auto end = next == records.end() ? table : next->first;
        auto fields = bytes.substr(it->first, end - it->first);
        std::string_view path;
        for (int field = 0; field < 4; ++field) {
            const auto nul = fields.find('\0');
            if (nul == std::string_view::npos)
                return std::nullopt;
            path = fields.substr(0, nul);
            fields.remove_prefix(nul + 1);
        }
        if (fields.size() < 8)
            return std::nullopt;
        if (path.empty())
            continue;
        const auto filename = juce::String::fromUTF8(path.data(), static_cast<int>(path.size()))
                                  .replaceCharacter('\\', '/');
        const auto id = prefix + juce::String::toHexString(static_cast<juce::int64>(it->second));
        if (!paths.emplace(id, directory.getChildFile(filename).getFullPathName()).second)
            return std::nullopt;
    }
    return paths;
}

template <typename Fn>
void visitWaveform(const juce::XmlElement& root, const juce::String& tag, const Fn& visit) {
    for (const auto* entry : root.getChildIterator()) {
        if (entry->hasTagName(tag))
            visit(*entry);
        visitWaveform(*entry, tag, visit);
    }
}

/// The slider position Tracktion stores for 0 dB.
constexpr double kWaveformUnityFader = 0.740818220681718;
constexpr const char* kOmittedStateAttribute = "magdaOmittedStateBytes";

/// Tracktion's fader law: 20·ln(position) + 6 dB.
double waveformFaderDb(double position) {
    return position > 0.0 ? std::min(20.0 * std::log(position) + 6.0, 6.0) : -100.0;
}

float waveformFaderGain(double position) {
    return juce::Decibels::decibelsToGain(static_cast<float>(waveformFaderDb(position)));
}

/// A Youlean Loudness Meter keeps its whole history in its state, 62 MB in one real edit.
/// Such values are cut from the text before parsing and only their size is kept.
juce::String withoutOversizedStates(std::string_view text, std::size_t limit) {
    constexpr std::string_view key = "state=\"";
    std::string kept;
    std::size_t copied = 0;
    for (auto at = text.find(key); at != std::string_view::npos; at = text.find(key, at + 1)) {
        if (at == 0 ||
            !juce::CharacterFunctions::isWhitespace(static_cast<juce::juce_wchar>(text[at - 1])))
            continue;
        const auto begin = at + key.size();
        const auto end = text.find('"', begin);
        if (end == std::string_view::npos)
            break;
        if (end - begin > limit) {
            kept.append(text.substr(copied, begin - copied));
            kept.append("\" " + std::string(kOmittedStateAttribute) + "=\"" +
                        std::to_string(end - begin));
            copied = end;
        }
        at = end;
    }
    if (copied == 0)
        return juce::String::fromUTF8(text.data(), static_cast<int>(text.size()));
    kept.append(text.substr(copied));
    return juce::String::fromUTF8(kept.data(), static_cast<int>(kept.size()));
}

class WaveformStage {
  public:
    WaveformStage(juce::File source, StagedProjectData& staged,
                  const WaveformImportOptions& options)
        : source_(std::move(source)), staged_(staged), options_(options) {
        readerFormats_.registerBasicFormats();
    }

    void parse(const juce::XmlElement& edit) {
        readProjectItems();
        visitWaveform(edit, "TEMPO", [&](const auto& point) {
            const auto beat =
                point.getDoubleAttribute("startBeat", point.getDoubleAttribute("beat"));
            const auto bpm = point.getDoubleAttribute("bpm");
            if (std::isfinite(beat) && beat >= 0 && std::isfinite(bpm) && bpm >= 20 && bpm <= 999)
                tempos_.push_back({beat, bpm});
        });
        std::stable_sort(tempos_.begin(), tempos_.end(),
                         [](auto a, auto b) { return a.beat < b.beat; });
        if (tempos_.empty() || tempos_.front().beat > 0.0)
            tempos_.insert(tempos_.begin(), {0.0, tempos_.empty() ? 120.0 : tempos_.front().bpm});
        staged_.info.tempo = tempos_.front().bpm;
        stageTempoLane();
        nextLane_ = static_cast<AutomationLaneId>(staged_.automationLanes.size()) + 1;
        std::map<double, TimeSignatureAtBeat> meters;
        visitWaveform(edit, "TIMESIG", [&](const auto& point) {
            const auto beat =
                point.getDoubleAttribute("startBeat", point.getDoubleAttribute("beat"));
            const auto numerator = point.getIntAttribute("numerator", 4);
            const auto denominator = point.getIntAttribute("denominator", 4);
            if (std::isfinite(beat) && beat >= 0 && beat <= 1e8 && numerator > 0 &&
                numerator <= 32 && denominator > 0 && denominator <= 32 &&
                (denominator & (denominator - 1)) == 0)
                meters[beat] = {beat, numerator, denominator};
            else
                staged_.importWarnings.addIfNotAlreadyThere(
                    "Skipped an invalid Waveform meter change.");
        });
        if (!meters.empty()) {
            staged_.info.timeSignatureNumerator = meters.begin()->second.numerator;
            staged_.info.timeSignatureDenominator = meters.begin()->second.denominator;
            std::vector<TimeSignatureAtBeat> changes;
            for (const auto& [beat, meter] : meters)
                if (beat > 0.0)
                    changes.push_back(meter);
            if (!setTimeSignaturesByBeat(staged_.info, changes))
                staged_.importWarnings.add("A Waveform meter change does not fit the bars and is "
                                           "placed as near as it goes.");
        }
        stageMarkers(edit);
        collectTracks(edit, INVALID_TRACK_ID);
        stageMaster(edit);
        stageSends();
        if (skippedTracks_ + skippedClips_ > 0)
            staged_.importWarnings.add("Left out " + juce::String(skippedTracks_) +
                                       " muted tracks and " + juce::String(skippedClips_) +
                                       " muted clips.");
    }

  private:
    struct PendingSend {
        TrackId track = INVALID_TRACK_ID;
        int bus = 0;
        float level = 1.0f;
        bool preFader = false;
        bool enabled = true;
    };

    juce::File source_;
    StagedProjectData& staged_;
    const WaveformImportOptions& options_;
    juce::AudioFormatManager readerFormats_;
    WaveformMediaPaths paths_;
    WaveformMediaPaths binaryPaths_;
    std::vector<WaveformTempo> tempos_;
    DeviceId nextDevice_ = 1;
    AutomationLaneId nextLane_ = 1;
    AutomationPointId nextPoint_ = 1;
    std::map<int, TrackId> auxReturns_;
    std::vector<PendingSend> pendingSends_;
    int skippedTracks_ = 0;
    int skippedClips_ = 0;

    void readProjectItems() {
        constexpr int maxIndexSize = 16 * 1024 * 1024;
        const auto directory = source_.getParentDirectory();
        for (const auto& file :
             directory.findChildFiles(juce::File::findFiles, false, "*.tracktion")) {
            if (file.getSize() > maxIndexSize)
                continue;
            auto stream = file.createInputStream();
            juce::MemoryBlock data;
            if (!stream || stream->readIntoMemoryBlock(data, maxIndexSize + 1) == 0 ||
                data.getSize() > maxIndexSize)
                continue;
            const std::string_view bytes(static_cast<const char*>(data.getData()), data.getSize());
            if (bytes.starts_with("TP01")) {
                if (auto paths = readWaveformBinaryIndex(bytes, directory))
                    binaryPaths_.merge(*paths);
                else
                    staged_.importWarnings.add("Invalid Waveform project index: " +
                                               file.getFileName());
            } else if (const auto project =
                           juce::XmlDocument::parse(juce::String::createStringFromData(
                               data.getData(), static_cast<int>(data.getSize())))) {
                const auto projectId =
                    project->getStringAttribute("projectID", project->getStringAttribute("id"));
                visitWaveform(*project, "PROJECTITEM", [&](const auto& item) {
                    const auto id = item.getStringAttribute("id");
                    const auto path =
                        item.getStringAttribute("file", item.getStringAttribute("name"));
                    if (id.isEmpty() || path.isEmpty())
                        return;
                    const auto resolved = directory.getChildFile(path).getFullPathName();
                    paths_[projectId + "/" + id] = resolved;
                    paths_.try_emplace(id, resolved);
                });
            }
        }
    }

    void stageTempoLane() {
        if (tempos_.size() < 2)
            return;
        AutomationLaneInfo lane;
        lane.id = 1;
        lane.target = ControlTarget::tempo();
        lane.name = "Tempo";
        const auto point = [&](double beat, double bpm) {
            AutomationPoint value;
            value.beatPosition = beat;
            value.value = tempo_lane::bpmToNormalized(bpm);
            lane.absolutePoints.push_back(value);
        };
        point(0.0, tempos_.front().bpm);
        for (std::size_t i = 1; i < tempos_.size(); ++i) {
            point(tempos_[i].beat, tempos_[i - 1].bpm);
            point(tempos_[i].beat, tempos_[i].bpm);
        }
        staged_.automationLanes.push_back(std::move(lane));
        staged_.importWarnings.add(
            "Tempo changes use steps; Waveform tempo curve shapes are not imported.");
    }

    double beatAt(double seconds) const {
        for (std::size_t i = 1; i < tempos_.size(); ++i) {
            const auto& previous = tempos_[i - 1];
            const double width = (tempos_[i].beat - previous.beat) * 60.0 / previous.bpm;
            if (seconds < width)
                return previous.beat + seconds * previous.bpm / 60.0;
            seconds -= width;
        }
        return tempos_.back().beat + seconds * tempos_.back().bpm / 60.0;
    }

    TrackInfo& trackAt(TrackId id) {
        return staged_.tracks[static_cast<std::size_t>(id - 1)];
    }

    TrackId addTrack(const juce::String& name, TrackType type, TrackId parent) {
        TrackInfo track;
        track.id = static_cast<TrackId>(staged_.tracks.size() + 1);
        track.name = name;
        track.type = type;
        track.parentId = parent;
        if (parent != INVALID_TRACK_ID) {
            track.audioOutputDevice = "track:" + juce::String(parent);
            trackAt(parent).childIds.push_back(track.id);
        }
        const auto id = track.id;
        staged_.tracks.push_back(std::move(track));
        return id;
    }

    void stageMarkers(const juce::XmlElement& edit) {
        visitWaveform(edit, "MARKERCLIP", [&](const auto& clip) {
            const auto start = clip.getDoubleAttribute("start", -1.0);
            if (!std::isfinite(start) || start < 0.0 || start > 1e7) {
                staged_.importWarnings.addIfNotAlreadyThere(
                    "Skipped a Waveform marker with an invalid position.");
                return;
            }
            ProjectTimelineMarker marker;
            marker.id = static_cast<int>(staged_.info.markers.size()) + 1;
            marker.positionBeats = beatAt(start);
            marker.name = clip.getStringAttribute("name", "Marker");
            if (clip.hasAttribute("colour"))
                marker.colourArgb =
                    static_cast<std::uint32_t>(clip.getStringAttribute("colour").getHexValue64());
            staged_.info.markers.push_back(std::move(marker));
        });
    }

    void collectTracks(const juce::XmlElement& root, TrackId parent) {
        for (const auto* child : root.getChildIterator()) {
            if (child->hasTagName("TRACKS")) {
                collectTracks(*child, parent);
                continue;
            }
            if (!child->hasTagName("TRACK") && !child->hasTagName("FOLDERTRACK"))
                continue;
            if (options_.skipMuted && child->getBoolAttribute("mute")) {
                ++skippedTracks_;
                continue;
            }
            const bool group = child->hasTagName("FOLDERTRACK") || child->getChildByName("TRACK") ||
                               child->getChildByName("FOLDERTRACK") ||
                               child->getChildByName("TRACKS");
            const auto name = child->getStringAttribute("name", "Waveform track");
            const auto id = addTrack(name, group ? TrackType::Group : TrackType::Media, parent);
            trackAt(id).muted = child->getBoolAttribute("mute");
            trackAt(id).soloed = child->getBoolAttribute("solo");
            const auto pitch = stageChain(*child, trackAt(id));
            auto clipTrack = id;
            for (const auto* item : child->getChildIterator()) {
                if (!item->hasTagName("AUDIOCLIP") && !item->hasTagName("MIDICLIP"))
                    continue;
                if (options_.skipMuted && item->getBoolAttribute("mute")) {
                    ++skippedClips_;
                    continue;
                }
                if (trackAt(id).type == TrackType::Aux) {
                    staged_.importWarnings.addIfNotAlreadyThere("Clips on aux return " + name +
                                                                " were not imported.");
                    continue;
                }
                if (group && clipTrack == id)
                    clipTrack = addTrack(name + " media", TrackType::Media, id);
                addClip(*item, clipTrack, pitch);
            }
            if (group)
                collectTracks(*child, id);
        }
    }

    /// Stages @p owner's PLUGIN children on @p track and returns its pitch shift in semitones.
    float stageChain(const juce::XmlElement& owner, TrackInfo& track) {
        std::vector<const juce::XmlElement*> plugins;
        for (const auto* plugin : owner.getChildWithTagNameIterator("PLUGIN"))
            plugins.push_back(plugin);
        const auto isVolume = [](const juce::XmlElement& plugin) {
            const auto type = plugin.getStringAttribute("type");
            return type == "volume" || type == "volumePan";
        };
        // Tracktion's fader is the last volume stage; what follows it runs post-fader.
        std::optional<std::size_t> fader;
        for (std::size_t i = 0; i < plugins.size(); ++i)
            if (isVolume(*plugins[i]))
                fader = i;
        if (fader)
            applyFader(track, *plugins[*fader]);

        float pitch = 0.0f;
        for (std::size_t i = 0; i < plugins.size(); ++i) {
            const auto& plugin = *plugins[i];
            const auto type = plugin.getStringAttribute("type");
            const bool enabled = plugin.getBoolAttribute("enabled", true);
            const bool postFader = fader && i > *fader;
            if (type == "level" || i == fader)
                continue;
            if (isVolume(plugin)) {
                if (enabled)
                    stageExtraVolume(track, plugin);
            } else if (type == "auxsend") {
                const auto position =
                    plugin.getDoubleAttribute("auxSendSliderPos", kWaveformUnityFader);
                pendingSends_.push_back({track.id, plugin.getIntAttribute("busNum"),
                                         waveformFaderGain(position), fader && i < *fader,
                                         enabled});
            } else if (type == "auxreturn") {
                const auto bus = plugin.getIntAttribute("busNum");
                if (track.type != TrackType::Media ||
                    !auxReturns_.try_emplace(bus, track.id).second)
                    staged_.importWarnings.add("Aux return for bus " + juce::String(bus) + " on " +
                                               track.name + " was not imported.");
                else
                    track.type = TrackType::Aux;
            } else if (type == "monoSwitch") {
                if (plugin.getDoubleAttribute("mono", 1.0) > 0.5) {
                    auto device = utilityDevice(0.0f, 0.0f, true);
                    device.bypassed = !enabled;
                    place(track, std::move(device), postFader);
                }
            } else if (type == "pitchShifter") {
                if (enabled)
                    pitch = static_cast<float>(
                        std::clamp(plugin.getDoubleAttribute("semitonesUp"), -48.0, 48.0));
            } else if (type == "vca") {
                if (plugin.hasAttribute("volume") &&
                    std::abs(waveformFaderDb(plugin.getDoubleAttribute("volume"))) > 0.01)
                    staged_.importWarnings.add("VCA level on " + track.name + " was not imported.");
            } else if (type == "vst") {
                if (auto device = externalDevice(plugin, track.name))
                    place(track, std::move(*device), postFader);
            } else {
                ++staged_.unavailableImportedPlugins;
                staged_.importWarnings.add("Plug-in on " + track.name + ": " +
                                           plugin.getStringAttribute("name", type));
            }
        }
        return pitch;
    }

    void applyFader(TrackInfo& track, const juce::XmlElement& plugin) {
        if (!plugin.getBoolAttribute("enabled", true))
            return;
        track.volume = track.manualVolume =
            waveformFaderGain(plugin.getDoubleAttribute("volume", kWaveformUnityFader));
        track.pan = track.manualPan =
            static_cast<float>(std::clamp(plugin.getDoubleAttribute("pan"), -1.0, 1.0));
        stageCurves(track, plugin, 0.0);
    }

    /// A volume stage ahead of the fader: its automation joins the track's lanes on top of the
    /// fader's level, and a static gain or pan becomes a Utility at its place in the chain.
    void stageExtraVolume(TrackInfo& track, const juce::XmlElement& plugin) {
        bool volumeAutomated = false;
        bool panAutomated = false;
        for (const auto* curve : plugin.getChildWithTagNameIterator("AUTOMATIONCURVE")) {
            volumeAutomated |= curve->getStringAttribute("paramID") == "volume";
            panAutomated |= curve->getStringAttribute("paramID") == "pan";
        }
        if (panAutomated && std::abs(track.pan) > 0.001f)
            staged_.importWarnings.add("Pan automation on " + track.name +
                                       " replaces its fader pan.");
        stageCurves(track, plugin, juce::Decibels::gainToDecibels(track.volume, -100.0f));
        const auto gainDb =
            volumeAutomated
                ? 0.0
                : waveformFaderDb(plugin.getDoubleAttribute("volume", kWaveformUnityFader));
        const auto pan =
            panAutomated ? 0.0 : std::clamp(plugin.getDoubleAttribute("pan"), -1.0, 1.0);
        if (std::abs(gainDb) > 0.01 || std::abs(pan) > 0.001)
            place(track, utilityDevice(static_cast<float>(gainDb), static_cast<float>(pan), false),
                  false);
    }

    /// Volume and pan AUTOMATIONCURVEs of @p plugin as lanes; @p offsetDb is added to every level.
    void stageCurves(const TrackInfo& track, const juce::XmlElement& plugin, double offsetDb) {
        for (const auto* curve : plugin.getChildWithTagNameIterator("AUTOMATIONCURVE")) {
            const auto parameter = curve->getStringAttribute("paramID");
            const bool volume = parameter == "volume";
            if (!volume && parameter != "pan") {
                staged_.importWarnings.add("Automation of " + parameter + " on " + track.name +
                                           " was not imported.");
                continue;
            }
            const auto target =
                volume ? ControlTarget::trackVolume(track.id) : ControlTarget::trackPan(track.id);
            if (std::ranges::any_of(staged_.automationLanes,
                                    [&](const auto& lane) { return lane.target == target; })) {
                staged_.importWarnings.add("Only the fader's " + parameter + " automation on " +
                                           track.name + " was imported.");
                continue;
            }
            const auto info = getParameterInfoForTarget(target);
            AutomationLaneInfo lane;
            lane.target = target;
            bool shaped = false;
            for (const auto* point : curve->getChildWithTagNameIterator("POINT")) {
                const auto seconds = point->getDoubleAttribute("t", -1.0);
                const auto value = point->getDoubleAttribute("v");
                if (!std::isfinite(seconds) || seconds < 0.0 || seconds > 1e7 ||
                    !std::isfinite(value))
                    continue;
                shaped |= point->getDoubleAttribute("c") != 0.0;
                const auto real = volume ? std::clamp(waveformFaderDb(value) + offsetDb, -60.0, 6.0)
                                         : std::clamp(value, -1.0, 1.0);
                AutomationPoint staged;
                staged.beatPosition = beatAt(seconds);
                staged.value = ParameterUtils::realToNormalized(static_cast<float>(real), info);
                lane.absolutePoints.push_back(staged);
            }
            if (lane.absolutePoints.empty())
                continue;
            std::ranges::stable_sort(lane.absolutePoints, {}, &AutomationPoint::beatPosition);
            // Waveform holds the first value before the first point; a MAGDA lane needs it spelled
            // out.
            if (lane.absolutePoints.front().beatPosition > 0.0) {
                auto start = lane.absolutePoints.front();
                start.beatPosition = 0.0;
                lane.absolutePoints.insert(lane.absolutePoints.begin(), start);
            }
            for (auto& point : lane.absolutePoints)
                point.id = nextPoint_++;
            if (shaped)
                staged_.importWarnings.addIfNotAlreadyThere(
                    "Waveform automation curve shapes came in as straight lines.");
            lane.id = nextLane_++;
            staged_.automationLanes.push_back(std::move(lane));
        }
    }

    DeviceInfo utilityDevice(float gainDb, float pan, bool mono) {
        DeviceInfo device;
        device.id = nextDevice_++;
        device.name = "Utility";
        device.pluginId = "magda_utility";
        device.format = PluginFormat::Internal;
        device.deviceType = DeviceType::Effect;
        // The declared parameters in real units, then the slots of devices::faust::Utility.
        daw::audio::applyDeviceDeclaration(device);
        const auto set = [&device](int slot, float value) {
            if (auto* parameter = device.findParameterByIndex(slot))
                parameter->currentValue =
                    std::clamp(value, parameter->minValue, parameter->maxValue);
        };
        set(0, gainDb);
        set(1, pan);
        set(4, mono ? 1.0f : 0.0f);
        return device;
    }

    /// The installed plug-in a Waveform PLUGIN names, matched by name and Waveform's uniqueId,
    /// which JUCE puts at the end of the identifier string. The saved state is copied as is:
    /// Waveform and MAGDA both store the plug-in's JUCE base64 chunk.
    std::optional<DeviceInfo> externalDevice(const juce::XmlElement& plugin,
                                             const juce::String& trackName) {
        const auto name = plugin.getStringAttribute("name");
        const auto filename = plugin.getStringAttribute("filename");
        const auto uid = plugin.getStringAttribute("uniqueId").toLowerCase();
        const auto unavailable = [&](const juce::String& why) {
            ++staged_.unavailableImportedPlugins;
            staged_.importWarnings.add("Plug-in on " + trackName + ": " + name + " (" + why + ")");
            return std::nullopt;
        };
        if (filename.endsWithIgnoreCase(".dll"))
            return unavailable("VST2; MAGDA hosts VST3 and LV2");
        const bool vst3 = filename.containsIgnoreCase(".vst3");
        const DeviceInfo* match = nullptr;
        for (const auto& known : options_.knownPlugins) {
            if (known.name != name || uid.isEmpty() ||
                !known.pluginId.toLowerCase().endsWith("-" + uid))
                continue;
            if (match == nullptr || ((known.format == PluginFormat::VST3) == vst3 &&
                                     (match->format == PluginFormat::VST3) != vst3))
                match = &known;
        }
        if (match == nullptr)
            return unavailable("not installed");
        DeviceInfo device = *match;
        device.id = nextDevice_++;
        device.bypassed = !plugin.getBoolAttribute("enabled", true);
        if (plugin.hasAttribute(kOmittedStateAttribute))
            staged_.importWarnings.add(
                "The " +
                juce::File::descriptionOfSizeInBytes(
                    plugin.getStringAttribute(kOmittedStateAttribute).getLargeIntValue()) +
                " saved state of " + name + " on " + trackName +
                " was left out; it opens with its defaults.");
        else
            device.pluginState = plugin.getStringAttribute("state");
        if (plugin.getChildByName("AUTOMATIONCURVE") != nullptr)
            staged_.importWarnings.add("Parameter automation of " + name + " on " + trackName +
                                       " was not imported.");
        return device;
    }

    static void place(TrackInfo& track, DeviceInfo device, bool postFader) {
        if (postFader && !device.isInstrument)
            track.chain.postFxChainElements.push_back({std::move(device)});
        else
            track.chain.fxChainElements.push_back(makeDeviceElement(std::move(device)));
    }

    void stageMaster(const juce::XmlElement& edit) {
        auto master = std::make_unique<TrackInfo>();
        master->id = MASTER_TRACK_ID;
        master->type = TrackType::Master;
        master->name = "Master";
        if (const auto* plugins = edit.getChildByName("MASTERPLUGINS"))
            stageChain(*plugins, *master);
        if (const auto* volume = edit.getChildByName("MASTERVOLUME"))
            if (const auto* fader = volume->getChildByName("PLUGIN"))
                applyFader(*master, *fader);
        staged_.masterTrack = std::move(master);
        staged_.applyMasterMix = true;
    }

    /// Waveform names buses by number; MAGDA numbers its aux tracks densely in bus order.
    void stageSends() {
        std::map<int, int> busIndex;
        for (const auto& [bus, track] : auxReturns_) {
            busIndex[bus] = static_cast<int>(busIndex.size());
            trackAt(track).auxBusIndex = busIndex[bus];
        }
        for (const auto& send : pendingSends_) {
            const auto aux = auxReturns_.find(send.bus);
            if (aux == auxReturns_.end()) {
                staged_.importWarnings.add("Send on " + trackAt(send.track).name +
                                           " to Waveform bus " + juce::String(send.bus) +
                                           " has no return track.");
                continue;
            }
            SendInfo info;
            info.busIndex = busIndex[send.bus];
            info.level = send.level;
            info.preFader = send.preFader;
            info.destTrackId = aux->second;
            info.enabled = send.enabled;
            info.id = "send:" + juce::Uuid().toString();
            trackAt(send.track).sends.push_back(std::move(info));
        }
    }

    Source& mediaSource(const juce::String& reference, double minimumDuration) {
        auto filename = source_.getSiblingFile(reference).getFullPathName();
        const auto id = reference.toLowerCase().replaceCharacter('_', '/');
        if (const auto item = binaryPaths_.find(id); item != binaryPaths_.end()) {
            filename = item->second;
        } else {
            auto path = paths_.find(reference);
            if (path == paths_.end())
                path = paths_.find(reference.fromLastOccurrenceOf("/", false, false));
            if (path != paths_.end())
                filename = path->second;
        }
        for (auto& existing : staged_.sources)
            if (existing.filePath == filename)
                return existing;
        Source source;
        source.id = static_cast<SourceId>(staged_.sources.size() + 1);
        source.filePath = filename;
        source.durationSeconds = minimumDuration;
        if (const std::unique_ptr<juce::AudioFormatReader> file(
                readerFormats_.createReaderFor(juce::File(filename)));
            file && file->sampleRate > 0.0) {
            source.sampleRate = file->sampleRate;
            source.durationSeconds = static_cast<double>(file->lengthInSamples) / file->sampleRate;
        } else {
            staged_.importWarnings.add("Missing or unreadable audio: " + reference);
        }
        staged_.sources.push_back(std::move(source));
        return staged_.sources.back();
    }

    /// @p pitch is the track's pitch shifter, which MAGDA renders per clip; SoundTouch is the
    /// algorithm Tracktion uses, and its HQ mode matched Waveform's render within 0.2 dB.
    void addClip(const juce::XmlElement& item, TrackId track, float pitch) {
        const double start = item.getDoubleAttribute("start");
        const double length = item.getDoubleAttribute("length");
        if (!std::isfinite(start) || !std::isfinite(length) || start < 0.0 || length <= 0.0 ||
            start + length > 1e7) {
            staged_.importWarnings.add("Skipped clip with invalid placement: " +
                                       item.getStringAttribute("name"));
            return;
        }
        ClipInfo clip;
        clip.id = static_cast<ClipId>(staged_.clips.size() + 1);
        clip.trackId = track;
        clip.view = ClipView::Arrangement;
        clip.name = item.getStringAttribute("name", "Waveform clip");
        clip.enabled = !item.getBoolAttribute("mute");
        const double startBeat = beatAt(start);
        const double lengthBeats = beatAt(start + length) - startBeat;
        if (item.hasTagName("AUDIOCLIP")) {
            const double offset = std::clamp(item.getDoubleAttribute("offset"), 0.0, 1e7);
            const double speed = std::clamp(item.getDoubleAttribute("speed", 1.0), 0.1, 20.0);
            const auto& source =
                mediaSource(item.getStringAttribute("source"), offset + length * speed);
            clip.setAudioContent();
            auto& event = clip.audio().addEvent({});
            event.sourceId = source.id;
            event.sourceAnchorSamples = source.secondsToSamples(offset);
            event.speedRatio = speed;
            event.fadeInSeconds = std::clamp(item.getDoubleAttribute("fadeIn"), 0.0, length);
            event.fadeOutSeconds = std::clamp(item.getDoubleAttribute("fadeOut"), 0.0, length);
            event.reversed = item.getBoolAttribute("reversed");
            if (pitch != 0.0f) {
                event.pitchChange = pitch;
                event.timeStretchMode = time_stretch_mode::kSoundTouchBetter;
            }
            clip.gainDB = static_cast<float>(item.getDoubleAttribute("gain"));
            clip.pan = static_cast<float>(std::clamp(item.getDoubleAttribute("pan"), -1.0, 1.0));
        } else {
            clip.setMidiContent();
            visitWaveform(item, "NOTE", [&](const auto& note) {
                MidiNote event;
                event.startBeat = note.getDoubleAttribute("b");
                event.lengthBeats = note.getDoubleAttribute("l");
                event.noteNumber = note.getIntAttribute("p");
                event.velocity = std::clamp(note.getIntAttribute("v", 100), 1, 127);
                if (event.startBeat >= 0 && event.startBeat < lengthBeats &&
                    event.lengthBeats > 0.0 && event.noteNumber >= 0 && event.noteNumber <= 127) {
                    event.id = clip.allocateMidiEventId();
                    clip.midiNotes.push_back(event);
                }
            });
        }
        clip.setPlacementBeats(startBeat, lengthBeats);
        staged_.clips.push_back(std::move(clip));
    }
};

}  // namespace

bool ProjectSerializer::loadWaveformAndStage(const juce::File& file, StagedProjectData& outData,
                                             const ProjectCreationSettings& settings,
                                             const WaveformImportOptions& options) {
    constexpr juce::int64 maxEditSize = juce::int64{1} << 30;
    lastLoadFailure_ = ProjectLoadFailure::Unreadable;
    lastError_ = "Expected a readable Waveform .tracktionedit under 1 GiB";
    juce::MemoryBlock data;
    if (!file.hasFileExtension(".tracktionedit") || !file.existsAsFile() ||
        file.getSize() > maxEditSize || !file.loadFileAsData(data))
        return false;
    std::string_view text(static_cast<const char*>(data.getData()), data.getSize());
    if (text.starts_with("\xEF\xBB\xBF"))
        text.remove_prefix(3);
    const auto xml =
        juce::XmlDocument::parse(withoutOversizedStates(text, options.maxPluginStateBytes));
    data.reset();
    if (!xml || !xml->hasTagName("EDIT")) {
        lastError_ = "Waveform edit XML must have an EDIT root";
        lastLoadFailure_ = ProjectLoadFailure::Malformed;
        return false;
    }
    StagedProjectData staged;
    staged.info.name = file.getFileNameWithoutExtension();
    staged.info.timelineLengthBars = settings.timelineLengthBars;
    staged.info.defaults = settings.defaults;
    WaveformStage(file, staged, options).parse(*xml);
    outData = std::move(staged);
    lastError_.clear();
    lastLoadFailure_ = ProjectLoadFailure::None;
    return true;
}

}  // namespace magda
