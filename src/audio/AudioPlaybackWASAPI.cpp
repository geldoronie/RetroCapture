#include "AudioPlaybackWASAPI.h"
#include <algorithm>

#ifdef _WIN32

#include "../utils/Logger.h"

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <chrono>
#include <cstring>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "avrt.lib")

// The MXE / older mingw-w64 audioclient.h ships with some
// AUDCLNT_STREAMFLAGS_* constants missing. Their bit values are
// stable across SDK versions (defined by the Windows API contract),
// so define them locally when absent. With these flags WASAPI handles
// rate / channel-count conversion for us in shared mode — without
// them we'd have to match the device's mix format exactly.
#ifndef AUDCLNT_STREAMFLAGS_EVENTCALLBACK
#define AUDCLNT_STREAMFLAGS_EVENTCALLBACK   0x00040000
#endif
#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM  0x80000000
#endif

namespace
{
    constexpr REFERENCE_TIME kBufferDurationHns = 50 * 10000; // 50 ms in 100-ns units
    // Safety cap on the render queue. The remote client skips its own
    // backlog (back-to-live) and the monitor trims to its target, so this
    // only bounds memory and latency if nothing else does.
    constexpr uint32_t kMaxQueuedMs = 1000;
}

AudioPlaybackWASAPI::AudioPlaybackWASAPI() = default;

AudioPlaybackWASAPI::~AudioPlaybackWASAPI()
{
    close();
}

bool AudioPlaybackWASAPI::open(uint32_t sampleRate, uint32_t channels)
{
    if (m_audioClient) close();
    if (sampleRate == 0 || channels == 0 || channels > 8) return false;

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // S_FALSE = already initialised on this thread; treat as success.
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE)
    {
        LOG_ERROR("AudioPlaybackWASAPI: CoInitializeEx failed");
        return false;
    }

    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator),
                          nullptr,
                          CLSCTX_ALL,
                          __uuidof(IMMDeviceEnumerator),
                          reinterpret_cast<void **>(&m_enumerator));
    if (FAILED(hr) || !m_enumerator)
    {
        LOG_ERROR("AudioPlaybackWASAPI: MMDeviceEnumerator failed");
        return false;
    }

    hr = m_enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &m_device);
    if (FAILED(hr) || !m_device)
    {
        LOG_ERROR("AudioPlaybackWASAPI: GetDefaultAudioEndpoint failed");
        return false;
    }

    hr = m_device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                            reinterpret_cast<void **>(&m_audioClient));
    if (FAILED(hr) || !m_audioClient)
    {
        LOG_ERROR("AudioPlaybackWASAPI: IAudioClient activate failed");
        return false;
    }

    WAVEFORMATEX fmt = {};
    fmt.wFormatTag      = WAVE_FORMAT_IEEE_FLOAT;
    fmt.nChannels       = static_cast<WORD>(channels);
    fmt.nSamplesPerSec  = sampleRate;
    fmt.wBitsPerSample  = 32;
    fmt.nBlockAlign     = static_cast<WORD>((fmt.wBitsPerSample / 8) * fmt.nChannels);
    fmt.nAvgBytesPerSec = fmt.nSamplesPerSec * fmt.nBlockAlign;
    fmt.cbSize          = 0;

    // AUTOCONVERTPCM lets WASAPI insert its own resampler between us
    // and the device's mix format, so we can submit at whatever rate
    // the AAC stream uses without matching the OS-selected default.
    // SRC_DEFAULT_QUALITY would tune the resampler but isn't defined
    // by the older mingw-w64 headers in the MXE toolchain — the
    // default quality is fine for streaming use anyway.
    DWORD streamFlags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM;
#ifdef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
    streamFlags |= AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
#endif
    hr = m_audioClient->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        streamFlags,
        kBufferDurationHns,
        0,
        &fmt,
        nullptr);
    if (FAILED(hr))
    {
        LOG_ERROR("AudioPlaybackWASAPI: IAudioClient::Initialize failed");
        return false;
    }

    m_eventHandle = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (!m_eventHandle)
    {
        LOG_ERROR("AudioPlaybackWASAPI: CreateEvent failed");
        return false;
    }
    m_audioClient->SetEventHandle(static_cast<HANDLE>(m_eventHandle));

    hr = m_audioClient->GetBufferSize(&m_bufferFrameCount);
    if (FAILED(hr))
    {
        LOG_ERROR("AudioPlaybackWASAPI: GetBufferSize failed");
        return false;
    }
    hr = m_audioClient->GetService(__uuidof(IAudioRenderClient),
                                    reinterpret_cast<void **>(&m_renderClient));
    if (FAILED(hr) || !m_renderClient)
    {
        LOG_ERROR("AudioPlaybackWASAPI: GetService(IAudioRenderClient) failed");
        return false;
    }
    hr = m_audioClient->GetService(__uuidof(IAudioClock),
                                    reinterpret_cast<void **>(&m_audioClock));
    if (FAILED(hr) || !m_audioClock)
    {
        LOG_ERROR("AudioPlaybackWASAPI: GetService(IAudioClock) failed");
        return false;
    }

    m_sampleRate = sampleRate;
    m_channels   = channels;

    // Prime the buffer with silence so Start() doesn't drop into
    // underrun before the decoder catches up.
    BYTE *priming = nullptr;
    if (SUCCEEDED(m_renderClient->GetBuffer(m_bufferFrameCount, &priming)))
    {
        m_renderClient->ReleaseBuffer(m_bufferFrameCount, AUDCLNT_BUFFERFLAGS_SILENT);
    }

    m_audioClient->Start();

    m_running.store(true);
    m_renderThread = std::thread(&AudioPlaybackWASAPI::renderThreadFn, this);
    LOG_INFO("AudioPlaybackWASAPI: opened " + std::to_string(sampleRate) +
             " Hz x " + std::to_string(channels) + " ch");
    return true;
}

void AudioPlaybackWASAPI::close()
{
    m_running.store(false);
    if (m_eventHandle)
    {
        SetEvent(static_cast<HANDLE>(m_eventHandle));
    }
    if (m_renderThread.joinable()) m_renderThread.join();

    if (m_audioClient) m_audioClient->Stop();

    if (m_audioClock)   { m_audioClock->Release();   m_audioClock   = nullptr; }
    if (m_renderClient) { m_renderClient->Release(); m_renderClient = nullptr; }
    if (m_audioClient)  { m_audioClient->Release();  m_audioClient  = nullptr; }
    if (m_device)       { m_device->Release();       m_device       = nullptr; }
    if (m_enumerator)   { m_enumerator->Release();   m_enumerator   = nullptr; }
    if (m_eventHandle)  { CloseHandle(static_cast<HANDLE>(m_eventHandle)); m_eventHandle = nullptr; }

    m_sampleRate = m_channels = m_bufferFrameCount = 0;
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_queue.clear();
        m_queueHead = 0;
    }
    std::lock_guard<std::mutex> lock(m_clockMutex);
    m_lastSubmittedEndPtsUs = 0;
    m_anySubmitted          = false;
}

size_t AudioPlaybackWASAPI::submit(const float *interleaved,
                                   size_t sampleCount,
                                   int64_t firstPtsUs)
{
    if (!m_audioClient || !interleaved || sampleCount == 0) return 0;

    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        const size_t floats = sampleCount * m_channels;
        // Apply the client-side gain on the way into the render queue.
        // At unity we bulk-insert; otherwise scale per sample.
        const float gain = volume();
        if (gain == 1.0f)
        {
            m_queue.insert(m_queue.end(), interleaved, interleaved + floats);
        }
        else
        {
            m_queue.reserve(m_queue.size() + floats);
            for (size_t i = 0; i < floats; ++i)
                m_queue.push_back(interleaved[i] * gain);
        }
        // Bound the queue: drop the oldest audio past kMaxQueuedMs.
        const size_t maxFloats = static_cast<size_t>(m_sampleRate) * kMaxQueuedMs / 1000 * m_channels;
        const size_t queued    = m_queue.size() - m_queueHead;
        if (maxFloats > 0 && queued > maxFloats)
        {
            m_queueHead += queued - maxFloats;
        }
        // Compact once the consumed prefix outweighs the live data.
        if (m_queueHead > 0 && m_queueHead >= m_queue.size() - m_queueHead)
        {
            m_queue.erase(m_queue.begin(), m_queue.begin() + static_cast<std::ptrdiff_t>(m_queueHead));
            m_queueHead = 0;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_clockMutex);
        m_lastSubmittedEndPtsUs = firstPtsUs +
                                  static_cast<int64_t>(sampleCount) * 1'000'000LL / static_cast<int64_t>(m_sampleRate);
        m_anySubmitted          = true;
    }
    return sampleCount;
}

int64_t AudioPlaybackWASAPI::getClockUs() const
{
    if (!m_audioClient || m_sampleRate == 0) return 0;
    int64_t endPtsUs = 0;
    {
        std::lock_guard<std::mutex> lock(m_clockMutex);
        if (!m_anySubmitted) return 0;
        endPtsUs = m_lastSubmittedEndPtsUs;
    }
    // Everything submitted but not heard yet: our queue plus the frames
    // still in the device buffer. Unlike the device position (which also
    // counts the silence played before the first submit and on every
    // underrun), this never runs ahead of the audio actually heard.
    UINT32 padding = 0;
    if (FAILED(m_audioClient->GetCurrentPadding(&padding))) padding = 0;
    const uint64_t pendingFrames = static_cast<uint64_t>(queuedFrames()) + padding;
    const int64_t clock = endPtsUs - static_cast<int64_t>(pendingFrames * 1'000'000ULL / m_sampleRate);
    return clock > 0 ? clock : 0;
}

size_t AudioPlaybackWASAPI::queuedFrames() const
{
    std::lock_guard<std::mutex> lock(m_queueMutex);
    return m_channels ? (m_queue.size() - m_queueHead) / m_channels : 0;
}

size_t AudioPlaybackWASAPI::discardQueuedFrames(size_t frames)
{
    std::lock_guard<std::mutex> lock(m_queueMutex);
    if (!m_channels) return 0;
    const size_t n = std::min(frames, (m_queue.size() - m_queueHead) / m_channels);
    m_queueHead += n * m_channels;
    return n;
}

void AudioPlaybackWASAPI::flush()
{
    if (!m_audioClient) return;
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_queue.clear();
        m_queueHead = 0;
    }
    std::lock_guard<std::mutex> lock(m_clockMutex);
    m_lastSubmittedEndPtsUs = 0;
    m_anySubmitted          = false;
}

void AudioPlaybackWASAPI::renderThreadFn()
{
    // Bump priority so we don't underrun under heavy CPU load.
    DWORD taskIndex = 0;
    HANDLE mmHandle = AvSetMmThreadCharacteristicsA("Pro Audio", &taskIndex);

    while (m_running.load())
    {
        DWORD wait = WaitForSingleObject(static_cast<HANDLE>(m_eventHandle), 100);
        if (!m_running.load()) break;
        if (wait != WAIT_OBJECT_0) continue;

        UINT32 padding = 0;
        if (FAILED(m_audioClient->GetCurrentPadding(&padding))) continue;
        const UINT32 framesAvail = m_bufferFrameCount - padding;
        if (framesAvail == 0) continue;

        BYTE *dst = nullptr;
        if (FAILED(m_renderClient->GetBuffer(framesAvail, &dst))) continue;

        size_t floatsNeeded = static_cast<size_t>(framesAvail) * m_channels;
        size_t floatsCopied = 0;
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            floatsCopied = std::min(floatsNeeded, m_queue.size() - m_queueHead);
            if (floatsCopied > 0)
            {
                std::memcpy(dst, m_queue.data() + m_queueHead, floatsCopied * sizeof(float));
                m_queueHead += floatsCopied;
            }
            if (m_queueHead == m_queue.size())
            {
                m_queue.clear(); // keeps capacity; no copy
                m_queueHead = 0;
            }
        }
        // Pad with silence if the queue ran short — keeps the hardware
        // happy without a glitch flag the user can hear.
        if (floatsCopied < floatsNeeded)
        {
            std::memset(dst + floatsCopied * sizeof(float), 0,
                        (floatsNeeded - floatsCopied) * sizeof(float));
        }
        m_renderClient->ReleaseBuffer(framesAvail, 0);
    }

    if (mmHandle) AvRevertMmThreadCharacteristics(mmHandle);
}

#endif // _WIN32
