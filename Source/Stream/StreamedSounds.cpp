#include "Stream/StreamedSounds.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <thread>
#include <utility>

namespace PhantomAudio
{
namespace
{
    // Seconds of a source its window must hold before a block that does not wait for time is mixed: many blocks, at any
    // pitch, and well inside the window.
    constexpr double SecondsAhead = PcmWindow::WindowSeconds / 4.0;
    constexpr std::chrono::microseconds AheadWait{100};
}

std::optional<std::string> CheckPcmStream(const PcmStream& stream)
{
    if (stream.prepare == nullptr || stream.read == nullptr)
        return "A stream needs its prepare and read functions.";
    if (stream.frames == 0)
        return "A sound needs at least one frame.";
    if (stream.channels == 0 || stream.channels > IMixerSource::MaxChannels)
        return "A sound has 1.." + std::to_string(IMixerSource::MaxChannels) + " channels.";
    if (stream.sampleRate == 0)
        return "A sound needs a sample rate.";
    return std::nullopt;
}

const StreamedSounds::Sound* StreamedSounds::Find(const IMixerSource* const source) const noexcept
{
    const auto found = std::ranges::find_if(sounds_, [source](const Sound& sound) { return sound.window.get() == source; });
    return found != sounds_.end() ? &*found : nullptr;
}

StreamedSounds::Sound* StreamedSounds::Find(const IMixerSource* const source) noexcept
{
    const auto found = std::ranges::find_if(sounds_, [source](const Sound& sound) { return sound.window.get() == source; });
    return found != sounds_.end() ? &*found : nullptr;
}

std::shared_ptr<PcmWindow> StreamedSounds::Add(const PcmStream& stream)
{
    auto window = std::make_shared<PcmWindow>(PcmStreamFormat{stream.channels, stream.sampleRate, stream.frames});
    // Most sounds are played from their start first.
    window->Aim(0);
    auto supply = std::make_unique<PcmSupply>(stream, window);
    sounds_.push_back(Sound{.window = window, .supply = std::move(supply)});
    return window;
}

std::size_t StreamedSounds::Release(const IMixerSource* const source)
{
    const Sound* const sound = Find(source);
    if (sound == nullptr)
        return 0;
    const auto gaps = static_cast<std::size_t>(sound->window->Gaps());
    sounds_.erase(sounds_.begin() + (sound - sounds_.data()));
    return gaps;
}

void StreamedSounds::Started(AudioMixer& mixer, const IMixerSource* const source, const VoiceId voice,
                             const std::uint64_t frame, const bool paused)
{
    Sound* const sound = Find(source);
    if (sound == nullptr)
        return;
    sound->voice = voice;
    sound->waiting = paused;
    sound->window->Aim(frame);
    LetGo(*sound, mixer);
}

bool StreamedSounds::KeepPaused(const VoiceId voice, const bool paused) noexcept
{
    const auto waits = std::ranges::find_if(sounds_, [voice](const Sound& sound) { return sound.waiting && sound.voice == voice; });
    if (waits == sounds_.end())
        return false;
    waits->waiting = paused;
    return true;
}

void StreamedSounds::Advance(AudioMixer& mixer)
{
    for (Sound& sound : sounds_)
    {
        if (sound.waiting && !mixer.IsVoiceLive(sound.voice))
            sound.waiting.reset();
        if (sound.waiting)
            LetGo(sound, mixer);
    }
}

void StreamedSounds::LetGo(Sound& sound, AudioMixer& mixer)
{
    // The place of a stream that failed never comes: the voice goes on in silence.
    if (!sound.window->IsAimThere() && !sound.window->WhyClosed())
        return;
    // A refused command (the queue is full) is sent again by the next Advance.
    if (!*sound.waiting && mixer.SetVoicePaused(sound.voice, false))
        return;
    sound.window->Started();
    sound.waiting.reset();
}

Readiness StreamedSounds::ReadinessOf(const VoiceId voice)
{
    const auto found = std::ranges::find(sounds_, voice, &Sound::voice);
    if (found == sounds_.end())
        return Readiness::Ready;
    if (found->window->WhyClosed())
        return Readiness::Failed;
    return found->waiting ? Readiness::Waiting : Readiness::Ready;
}

void StreamedSounds::WaitUntilAhead()
{
    for (const Sound& sound : sounds_)
    {
        const auto ahead = static_cast<std::uint64_t>(SecondsAhead * sound.window->SampleRate());
        // A stream that failed gives no more: its window is closed then.
        while (!sound.window->WhyClosed() && !sound.window->IsAhead(ahead))
        {
            sound.window->Wake();
            std::this_thread::sleep_for(AheadWait);
        }
    }
}

} // namespace PhantomAudio
