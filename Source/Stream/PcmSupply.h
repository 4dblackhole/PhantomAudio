#pragma once

// Keeps a PcmWindow filled with the program's samples (PcmStream, PhantomAudio.h).

#include "PhantomAudio.h"
#include "Stream/PcmWindow.h"

#include <memory>
#include <stop_token>
#include <thread>

namespace PhantomAudio
{
// The thread that asks the program for samples. The program may lock or wait in its functions: only this thread waits
// for them. The program is told where the mixer reads, not where this thread does, so what it keeps decoded can follow
// what is heard.
class PcmSupply final
{
public:
    // `stream` is what `window` was made from.
    PcmSupply(const PcmStream& stream, std::shared_ptr<PcmWindow> window);
    // Ends the thread after the call into the program that runs, if one does, closes the window and releases the stream.
    ~PcmSupply();
    PcmSupply(const PcmSupply&) = delete;
    PcmSupply& operator=(const PcmSupply&) = delete;

private:
    void Run(const std::stop_token& stop);

    const PcmStream stream_;
    // Shared with the sound and its voices: the mixer's thread reads what the window holds until the last voice's end
    // is collected, which can be after the stream was released.
    const std::shared_ptr<PcmWindow> window_;
    // Declared last: it uses everything above, so it stops first.
    std::jthread thread_;
};

} // namespace PhantomAudio
