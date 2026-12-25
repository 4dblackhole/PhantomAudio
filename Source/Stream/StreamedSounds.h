#pragma once

// The sounds whose samples the program gives piece by piece (PcmStream), beside the ones in memory. A SystemCore owns
// one and tells it of the voices it started; the mixer knows only their windows.

#include "Mixer/AudioMixer.h"
#include "PhantomAudio.h"
#include "Stream/PcmSupply.h"
#include "Stream/PcmWindow.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace PhantomAudio
{
// Why the System cannot play `stream`; empty when it can.
[[nodiscard]] std::optional<std::string> CheckPcmStream(const PcmStream& stream);

// Every start is given to the mixer paused, so its voice exists and takes changes, and is let go once its place is in the
// window: at once when it is there already. What the program asks of its pause meanwhile is remembered here. The window
// moves only after the mixer took the start, so a refused one leaves what plays or waits as it was.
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

    // The mixer took a start of the source at `frame`, given to it paused, as `voice`. `paused` is what the program asked.
    void Started(AudioMixer& mixer, const IMixerSource* source, VoiceId voice, std::uint64_t frame, bool paused);
    // Whether the voice waits: then the pause is kept for when it is let go, and the mixer need not be told.
    [[nodiscard]] bool KeepPaused(VoiceId voice, bool paused) noexcept;
    // Lets go of the starts whose places are there now.
    void Advance(AudioMixer& mixer);
    [[nodiscard]] Readiness ReadinessOf(VoiceId voice);
    // For an output that mixes faster than time passes: returns once the windows hold what the next blocks read, so no
    // block is mixed before its samples are there.
    void WaitUntilAhead();

private:
    struct Sound
    {
        // Shared with the core's sound and its playing voices, which can outlast this entry.
        std::shared_ptr<PcmWindow> window;
        std::unique_ptr<PcmSupply> supply;
        // The voice started last.
        VoiceId voice;
        // While that voice waits for its place: whether the program wants it paused once the place is there.
        std::optional<bool> waiting;
    };

    [[nodiscard]] const Sound* Find(const IMixerSource* source) const noexcept;
    [[nodiscard]] Sound* Find(const IMixerSource* source) noexcept;
    // Lets the start that waits go, if its place is there or never will be.
    static void LetGo(Sound& sound, AudioMixer& mixer);

    std::vector<Sound> sounds_;
};

} // namespace PhantomAudio
