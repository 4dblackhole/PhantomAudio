#pragma once

// The sounds whose samples the program gives piece by piece (PcmStream), beside the ones in memory. A SystemCore owns
// one and asks it before and after it starts a voice; the mixer knows only their windows.

#include "Mixer/AudioMixer.h"
#include "PhantomAudio.h"
#include "Stream/PcmSupply.h"
#include "Stream/PcmWindow.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace PhantomAudio
{
// Why the System cannot play `stream`; empty when it can.
[[nodiscard]] std::optional<std::string> CheckPcmStream(const PcmStream& stream);

// A start whose place is not in the window yet is given to the mixer paused, so its voice exists and takes changes, and
// is let go once the place is there. What the program asks of its pause meanwhile is remembered here.
//
// The program's thread only.
class StreamedSounds final
{
public:
    // Makes a sound's window and the thread that fills it. The window is what the mixer reads.
    [[nodiscard]] std::shared_ptr<PcmWindow> Add(const PcmStream& stream);
    // Whether the mixer source is one of these: such a sound has one voice at a time.
    [[nodiscard]] bool Holds(const IMixerSource* source) const noexcept { return Find(source) != nullptr; }
    // Ends the sound's supply and releases the program's stream. The voices that fade out read what the window holds.
    // Returns how often the sound ran out of samples.
    std::size_t Release(const IMixerSource* source);
    void Clear() noexcept { sounds_.clear(); }

    // Before a voice of the source starts at start.startFrame: `start` is paused when the place must be waited for.
    void Prepare(const IMixerSource* source, MixerVoiceStart& start);
    // The mixer took that start as `voice`.
    void Started(const IMixerSource* source, VoiceId voice);
    // Whether the voice waits: then the pause is kept for when it is let go, and the mixer need not be told.
    [[nodiscard]] bool KeepPaused(VoiceId voice, bool paused) noexcept;
    // Lets go of the starts whose places are there now.
    void Advance(AudioMixer& mixer);
    [[nodiscard]] Readiness ReadinessOf(VoiceId voice);
    // For an output that mixes faster than time passes: returns once the windows hold what the next blocks read, so no
    // block is mixed before its samples are there.
    void WaitUntilAhead();

private:
    struct Waiting
    {
        // Empty until the mixer took the start.
        std::optional<VoiceId> voice;
        // What the program wants once the place is there.
        bool paused{};
    };
    struct Sound
    {
        // Shared with the core's sound and its playing voices, which can outlast this entry.
        std::shared_ptr<PcmWindow> window;
        std::unique_ptr<PcmSupply> supply;
        // The start that waits for its place; empty while none does.
        std::optional<Waiting> waiting;
        // The voice started last.
        VoiceId voice;
    };

    [[nodiscard]] const Sound* Find(const IMixerSource* source) const noexcept;
    [[nodiscard]] Sound* Find(const IMixerSource* source) noexcept;

    std::vector<Sound> sounds_;
};

} // namespace PhantomAudio
