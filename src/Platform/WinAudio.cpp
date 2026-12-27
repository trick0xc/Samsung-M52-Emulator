#include "HostAudio.hpp"

#include "Log.hpp"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

#include <windows.h>
#include <mmsystem.h>

namespace
{
    constexpr Types::U32 BLOCKS = 6u;
    constexpr Types::U32 BLOCK_FRAMES = HostAudio::RATE / 100u;
    // The device closes after this much silence, so an idle phone keeps nothing awake.
    constexpr Types::U32 IDLE_BLOCKS = 300u;
    constexpr DWORD BLOCK_WAIT_MILLIS = 100u;
    constexpr auto RETRY_DELAY = std::chrono::seconds(2);

    std::thread thread;
    std::mutex wakeMutex;
    std::condition_variable wake;
    bool pending = false;
    std::atomic<bool> stopping{false};

    // Plays until the sources stay silent for a while. False when the device could not be opened or went away.
    bool PlayUntilSilent()
    {
        WAVEFORMATEX format = {};
        HWAVEOUT device = nullptr;
        const HANDLE done = CreateEventA(nullptr, FALSE, FALSE, nullptr);

        format.wFormatTag = WAVE_FORMAT_PCM;
        format.nChannels = static_cast<WORD>(HostAudio::CHANNELS);
        format.nSamplesPerSec = HostAudio::RATE;
        format.wBitsPerSample = 16;
        format.nBlockAlign = static_cast<WORD>(HostAudio::CHANNELS * 2u);
        format.nAvgBytesPerSec = format.nSamplesPerSec * format.nBlockAlign;

        if (done == nullptr) return false;

        const MMRESULT opened = waveOutOpen(&device, WAVE_MAPPER, &format, reinterpret_cast<DWORD_PTR>(done), 0, CALLBACK_EVENT);

        if (opened != MMSYSERR_NOERROR)
        {
            CloseHandle(done);
            return false;
        }

        Types::I16 samples[BLOCKS][BLOCK_FRAMES * HostAudio::CHANNELS] = {};
        WAVEHDR headers[BLOCKS] = {};
        bool healthy = true;
        Types::U32 silent = 0;

        for (Types::U32 index = 0; index < BLOCKS; ++index)
        {
            headers[index].lpData = reinterpret_cast<LPSTR>(samples[index]);
            headers[index].dwBufferLength = sizeof(samples[index]);
            healthy = healthy && waveOutPrepareHeader(device, &headers[index], sizeof(WAVEHDR)) == MMSYSERR_NOERROR;
        }

        while (healthy && silent < IDLE_BLOCKS && !stopping.load(std::memory_order_relaxed))
        {
            bool queued = false;

            for (Types::U32 index = 0; index < BLOCKS && healthy; ++index)
            {
                if ((headers[index].dwFlags & WHDR_INQUEUE) != 0) continue;

                silent = HostAudio::Mix(samples[index], BLOCK_FRAMES) ? 0u : silent + 1u;
                healthy = waveOutWrite(device, &headers[index], sizeof(WAVEHDR)) == MMSYSERR_NOERROR;
                queued = true;
            }

            if (!queued) WaitForSingleObject(done, BLOCK_WAIT_MILLIS);
        }

        waveOutReset(device);
        for (WAVEHDR& header : headers) waveOutUnprepareHeader(device, &header, sizeof(WAVEHDR));
        waveOutClose(device);
        CloseHandle(done);

        return healthy;
    }

    void Run()
    {
        bool reported = false;

        while (true)
        {
            {
                std::unique_lock<std::mutex> lock(wakeMutex);

                wake.wait(lock, [] { return pending || stopping.load(std::memory_order_relaxed); });
                pending = false;
            }

            if (stopping.load(std::memory_order_relaxed)) return;
            if (PlayUntilSilent()) continue;

            // No speakers, or somebody unplugged them: try again when the guest still plays.
            if (!reported) LOG_WARN(Log::Category::Device, "sound: this computer has no audio output that opens; still trying");
            reported = true;

            std::unique_lock<std::mutex> lock(wakeMutex);

            wake.wait_for(lock, RETRY_DELAY, [] { return stopping.load(std::memory_order_relaxed); });
        }
    }
}

bool HostAudio::PlatformStart()
{
    stopping.store(false, std::memory_order_relaxed);
    pending = false;
    thread = std::thread(Run);

    return true;
}

void HostAudio::PlatformWake()
{
    {
        const std::lock_guard<std::mutex> lock(wakeMutex);

        if (pending) return;
        pending = true;
    }

    wake.notify_one();
}

void HostAudio::PlatformStop()
{
    {
        const std::lock_guard<std::mutex> lock(wakeMutex);

        stopping.store(true, std::memory_order_relaxed);
    }

    wake.notify_one();
    if (thread.joinable()) thread.join();
}
