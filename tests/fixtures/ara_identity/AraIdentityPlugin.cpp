// SPDX-FileCopyrightText: Conceptual Machines
// SPDX-License-Identifier: GPL-3.0-or-later

#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_audio_processors/juce_audio_processors.h>

/**
 * @file AraIdentityPlugin.cpp
 * @brief An ARA effect that plays its regions' source audio back unchanged (#1579).
 *
 * The host-side ARA tests load it as a real plugin: whatever it renders came through the host's
 * audio access controller, so a render equal to the file proves the document and the reads.
 */

namespace {

/** @brief Each region's source, read through the host and laid at its playback position. */
class IdentityRenderer final : public juce::ARAPlaybackRenderer {
  public:
    using juce::ARAPlaybackRenderer::ARAPlaybackRenderer;

    void prepareToPlay(double rate, int maxBlock, int channels,
                       juce::AudioProcessor::ProcessingPrecision, AlwaysNonRealtime) override {
        sampleRate_ = rate;
        scratch_.setSize(channels, maxBlock);
        for (auto* region : getPlaybackRegions()) {
            auto* source = region->getAudioModification()->getAudioSource();
            if (!readers_.contains(source))
                readers_.emplace(source, std::make_unique<juce::ARAAudioSourceReader>(source));
        }
    }

    void releaseResources() override {
        readers_.clear();
    }

    bool processBlock(juce::AudioBuffer<float>& buffer, juce::AudioProcessor::Realtime,
                      const juce::AudioPlayHead::PositionInfo& position) noexcept override {
        buffer.clear();
        if (!position.getIsPlaying())
            return true;

        const auto block = juce::Range<juce::int64>::withStartAndLength(
            position.getTimeInSamples().orFallback(0), buffer.getNumSamples());

        for (auto* region : getPlaybackRegions()) {
            const auto playback = region->getSampleRange(
                sampleRate_, juce::ARAPlaybackRegion::IncludeHeadAndTail::no);
            const auto range = block.getIntersectionWith(playback);
            if (range.isEmpty())
                continue;

            auto* source = region->getAudioModification()->getAudioSource();
            const auto offset = region->getStartInAudioModificationSamples() - playback.getStart();
            const int count = static_cast<int>(range.getLength());
            const int at = static_cast<int>(range.getStart() - block.getStart());

            if (!readers_.at(source)->read(&scratch_, 0, count, range.getStart() + offset, true,
                                           true))
                return false;
            for (int c = 0; c < buffer.getNumChannels(); ++c)
                buffer.addFrom(c, at, scratch_, c, 0, count);
        }
        return true;
    }

  private:
    double sampleRate_ = 44100.0;
    juce::AudioBuffer<float> scratch_;
    std::map<juce::ARAAudioSource*, std::unique_ptr<juce::ARAAudioSourceReader>> readers_;
};

/** @brief A modification with the one piece of state the fixture keeps: whether it was edited. */
class IdentityModification final : public juce::ARAAudioModification {
  public:
    using juce::ARAAudioModification::ARAAudioModification;
    bool edited = false;
};

/**
 * @brief Archives each modification's persistent ID, its source's, its edited mark, and how
 * many restores the document has had.
 *
 * The render is a function of the source alone. The edited mark stands in for a plugin's edits:
 * a host test writes it into an archive by hand, and it lives on only in a modification the
 * archive was restored into. A restore fails on an archive it did not write, or on a held
 * modification the archive names under another source, which is where a plugin's edits are lost.
 */
class IdentityDocument final : public juce::ARADocumentControllerSpecialisation {
  public:
    using juce::ARADocumentControllerSpecialisation::ARADocumentControllerSpecialisation;

  protected:
    juce::ARAPlaybackRenderer* doCreatePlaybackRenderer() noexcept override {
        return new IdentityRenderer(getDocumentController());
    }

    juce::ARAAudioModification* doCreateAudioModification(
        juce::ARAAudioSource* source, ARA::ARAAudioModificationHostRef hostRef,
        const juce::ARAAudioModification* clone) noexcept override {
        auto* modification = new IdentityModification(source, hostRef, clone);
        if (const auto* original = dynamic_cast<const IdentityModification*>(clone))
            modification->edited = original->edited;
        return modification;
    }

    bool doRestoreObjectsFromStream(juce::ARAInputStream& input,
                                    const juce::ARARestoreObjectsFilter* filter) noexcept override {
        if (input.readString() != kMagic)
            return false;
        ++restores_;
        const auto modifications = input.readInt();
        for (int i = 0; i < modifications && !input.failed(); ++i) {
            const auto id = input.readString();
            const auto source = input.readString();
            const bool edited = input.readInt() != 0;
            auto* modification =
                filter->getAudioModificationToRestoreStateWithID<IdentityModification>(
                    id.toRawUTF8());
            if (modification == nullptr)
                continue;
            if (modification->getAudioSource()->getPersistentID() != source)
                return false;
            modification->edited = edited;
        }
        return !input.failed();
    }

    bool doStoreObjectsToStream(juce::ARAOutputStream& output,
                                const juce::ARAStoreObjectsFilter* filter) noexcept override {
        // The host's filter picks what to store, as a real plugin follows it (#3708).
        std::vector<const IdentityModification*> modifications;
        if (filter != nullptr)
            for (const auto* modification : filter->getAudioModificationsToStore())
                modifications.push_back(static_cast<const IdentityModification*>(modification));
        else
            for (auto* source : getDocument()->getAudioSources())
                for (auto* modification : source->getAudioModifications())
                    modifications.push_back(static_cast<const IdentityModification*>(modification));

        output.writeString(kMagic);
        output.writeInt(static_cast<int>(modifications.size()));
        for (const auto* modification : modifications) {
            output.writeString(modification->getPersistentID());
            output.writeString(modification->getAudioSource()->getPersistentID());
            output.writeInt(modification->edited ? 1 : 0);
        }
        output.writeInt(restores_);
        return true;
    }

  private:
    static constexpr const char* kMagic = "magda-ara-identity";
    /// How often the host restored into this document: an undo should not need to.
    int restores_ = 0;
};

/** @brief A stereo effect whose only processing is its ARA renderer. */
class IdentityProcessor final : public juce::AudioProcessor,
                                private juce::AudioProcessorARAExtension {
  public:
    IdentityProcessor()
        : AudioProcessor(BusesProperties()
                             .withInput("Input", juce::AudioChannelSet::stereo(), true)
                             .withOutput("Output", juce::AudioChannelSet::stereo(), true)) {
        addParameter(prepares_ = new juce::AudioParameterInt({"prepares", 1}, "Prepares", 0,
                                                             kMaxPrepares, 0));
    }

    /// Prepares so far, normalised: how a host test sees when the plugin was paused.
    static constexpr int kMaxPrepares = 1000;

    void prepareToPlay(double rate, int block) override {
        prepareToPlayForARA(rate, block, getMainBusNumOutputChannels(), getProcessingPrecision());
        *prepares_ = prepares_->get() + 1;
    }

    void releaseResources() override {
        releaseResourcesForARA();
    }

    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override {
        if (!processBlockForARA(buffer, isRealtime(), getPlayHead()))
            buffer.clear();
    }

    using AudioProcessor::processBlock;

    juce::AudioProcessorARAExtension* getARAClientExtensions() override {
        return this;
    }

    const juce::String getName() const override {
        return "MAGDA ARA Identity";
    }
    bool acceptsMidi() const override {
        return false;
    }
    bool producesMidi() const override {
        return false;
    }
    double getTailLengthSeconds() const override {
        return 0.0;
    }
    juce::AudioProcessorEditor* createEditor() override {
        return nullptr;
    }
    bool hasEditor() const override {
        return false;
    }
    int getNumPrograms() override {
        return 1;
    }
    int getCurrentProgram() override {
        return 0;
    }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override {
        return {};
    }
    void changeProgramName(int, const juce::String&) override {}
    void getStateInformation(juce::MemoryBlock&) override {}
    void setStateInformation(const void*, int) override {}

  private:
    juce::AudioParameterInt* prepares_ = nullptr;
};

}  // namespace

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() {
    return new IdentityProcessor();
}

const ARA::ARAFactory* JUCE_CALLTYPE createARAFactory() {
    return juce::ARADocumentControllerSpecialisation::createARAFactory<IdentityDocument>();
}
