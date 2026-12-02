#pragma once

#include "IAudioPlayback.h"

#ifdef _WIN32

#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

struct IMMDevice;
struct IMMDeviceEnumerator;
struct IAudioClient;
struct IAudioRenderClient;
struct IAudioClock;

/**
 * Windows / WASAPI render sink. We open a shared-mode rendering
 * stream against the default playback endpoint with the format the
 * caller asks for (sample rate / channel count of the incoming /raw
 * audio); WASAPI handles resampling to the device mix format
 * automatically in shared mode.
 *
 * A background thread services the WASAPI event handle and drains
 * our intermediate float-PCM queue into the IAudioRenderClient. The
 * decode-side submit() pushes onto the queue without blocking —
 * critical because the video decode loop sits in av_read_frame the
 * rest of the time and can't afford an audio-side stall.
 *
 * getClockUs() takes the PTS at the end of the last submission and
 * subtracts what is still waiting to be heard: our queue plus the
 * device buffer (GetCurrentPadding). Silence the render thread pads
 * with on an underrun therefore never counts as played audio.
 */
class AudioPlaybackWASAPI : public IAudioPlayback
{
public:
    AudioPlaybackWASAPI();
    ~AudioPlaybackWASAPI() override;

    bool open(uint32_t sampleRate, uint32_t channels) override;
    void close() override;
    bool isOpen() const override { return m_audioClient != nullptr; }

    size_t submit(const float *interleaved,
                  size_t sampleCount,
                  int64_t firstPtsUs) override;

    int64_t getClockUs() const override;
    void    flush() override;

    // #200 — monitor latency control: frames queued for the render thread
    // and dropping the oldest of them. (Doesn't touch the playback clock
    // bookkeeping; only the host-side monitor uses these.)
    size_t  queuedFrames() const;
    size_t  discardQueuedFrames(size_t frames);

private:
    void renderThreadFn();

    IMMDeviceEnumerator *m_enumerator   = nullptr;
    IMMDevice           *m_device       = nullptr;
    IAudioClient        *m_audioClient  = nullptr;
    IAudioRenderClient  *m_renderClient = nullptr;
    IAudioClock         *m_audioClock   = nullptr;
    void                *m_eventHandle  = nullptr; // HANDLE

    uint32_t m_sampleRate = 0;
    uint32_t m_channels   = 0;
    uint32_t m_bufferFrameCount = 0;

    // Producer/consumer queue between submit() and the render thread.
    // Float-interleaved; lengths in *frames* (not floats).
    // Read from m_queueHead (in floats) instead of erasing the front on
    // every render pass, which copied the whole rest of the queue each
    // ~10 ms. The consumed prefix is compacted away once it dominates.
    mutable std::mutex   m_queueMutex;
    std::vector<float>   m_queue;
    size_t               m_queueHead = 0;
    std::atomic<bool>    m_running{false};
    std::thread          m_renderThread;

    // Clock tracking: PTS just past the last submitted frame. The PTS
    // being heard is that minus the queued + device-buffered frames.
    mutable std::mutex m_clockMutex;
    int64_t            m_lastSubmittedEndPtsUs = 0;
    bool               m_anySubmitted          = false;
};

#endif // _WIN32
