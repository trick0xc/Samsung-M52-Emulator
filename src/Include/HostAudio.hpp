#pragma once

#include "Types.hpp"

// What the guest plays, on the speakers of this computer. The model of the audio DSP hands over each piece of PCM when the guest
// has finished with it; the host mixes the streams and plays them. Guest time can run slower than this computer's clock, so a
// stream that runs dry falls silent until it has PREBUFFER_FRAMES again.
namespace HostAudio
{
    static constexpr Types::U32 RATE = 48000u;
    static constexpr Types::U32 CHANNELS = 2u;
    static constexpr Types::U32 SOURCES = 8u;
    static constexpr Types::U32 PREBUFFER_FRAMES = RATE * 80u / 1000u;
    static constexpr Types::U32 CAPACITY_FRAMES = RATE / 2u;

    struct Format
    {
        Types::U32 rate;
        Types::U32 channels;
        // Significant bits of a sample, and the bits it takes in memory. A sample is signed and sits in the low bits.
        Types::U32 bits;
        Types::U32 sampleBits;
    };

    // Opens the host's output. DM2Q_SOUND_FILE=PATH writes everything the guest plays to a WAV file, with or without speakers.
    void Start(bool speakers);
    void Stop();

    // False when nobody listens, so the caller can leave the samples where they are.
    bool Listening();

    void Play(Types::U32 source, const Format& format, const Types::U8* samples, Types::U32 bytes);

    // Drops what the source has not played yet.
    void Silence(Types::U32 source);

    // For the platform's output thread: the next frames of all sources together. False when every source is silent.
    bool Mix(Types::I16* output, Types::U32 frames);

    // Platform/WinAudio.cpp. Hosts without an output have PlatformStart return false.
    bool PlatformStart();
    void PlatformWake();
    void PlatformStop();
}
