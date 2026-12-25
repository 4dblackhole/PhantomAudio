#include "Stream/PcmSupply.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>

namespace PhantomAudio
{
PcmSupply::PcmSupply(const PcmStream& stream, std::shared_ptr<PcmWindow> window)
    : stream_(stream), window_(std::move(window)), thread_([this](const std::stop_token& stop) { Run(stop); })
{
}

PcmSupply::~PcmSupply()
{
    thread_.request_stop();
    thread_.join();
    window_->Close("The sound was released.");
    if (stream_.release != nullptr)
        stream_.release(stream_.owner);
}

void PcmSupply::Run(const std::stop_token& stop)
{
    const auto read = [this](const std::uint64_t frame, const std::span<float> samples) {
        const auto frames = static_cast<std::uint32_t>(samples.size() / stream_.channels);
        return static_cast<std::size_t>(std::min(stream_.read(stream_.owner, frame, samples.data(), frames), frames));
    };
    while (!stop.stop_requested())
    {
        const PcmWindow::Place target = window_->Target();
        const Readiness readiness = stream_.prepare(stream_.owner, target.frame);
        if (readiness == Readiness::Failed)
        {
            window_->Close("The program has no more samples of the stream.");
            return;
        }
        // A start waits until the program says that enough is there; what plays already takes all there is.
        if (target.read || readiness == Readiness::Ready)
            window_->Fill(target.frame, read);
        window_->WaitForTurn(stop);
    }
}

} // namespace PhantomAudio
