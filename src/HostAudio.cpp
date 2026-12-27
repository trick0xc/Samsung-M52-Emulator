#include "HostAudio.hpp"

#include "Log.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <vector>

namespace
{
    struct Source
    {
        Types::U32 id = 0;
        bool used = false;
        bool playing = false;
        // The last frame of the piece before, for the resampler, and how far it is into the step to the next one.
        Types::I16 last[HostAudio::CHANNELS] = {};
        Types::U32 phase = 0;
        // Frames mixed since something was left to play that is too short to start on.
        Types::U32 waited = 0;
        Types::U64 written = 0;
        Types::U64 read = 0;
        std::vector<Types::I16> ring;
    };

    std::mutex mutex;
    Source sources[HostAudio::SOURCES];
    std::atomic<bool> listening{false};
    bool speakersOpen = false;
    std::FILE* file = nullptr;
    Types::U32 fileBytes = 0;

    constexpr Types::U32 WAV_HEADER_BYTES = 44u;
    constexpr Types::U32 WAV_LIMIT_BYTES = 0x7FFFFFFFu;

    void Put(Types::U8* bytes, Types::U32 value, Types::U32 count)
    {
        for (Types::U32 index = 0; index < count; ++index) bytes[index] = static_cast<Types::U8>(value >> (index * 8u));
    }

    void WriteWavHeader()
    {
        Types::U8 header[WAV_HEADER_BYTES] = { 'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ' };
        const Types::U32 frameBytes = HostAudio::CHANNELS * 2u;

        Put(header + 4, fileBytes + WAV_HEADER_BYTES - 8u, 4);
        Put(header + 16, 16u, 4);
        Put(header + 20, 1u, 2);
        Put(header + 22, HostAudio::CHANNELS, 2);
        Put(header + 24, HostAudio::RATE, 4);
        Put(header + 28, HostAudio::RATE * frameBytes, 4);
        Put(header + 32, frameBytes, 2);
        Put(header + 34, 16u, 2);
        header[36] = 'd';
        header[37] = 'a';
        header[38] = 't';
        header[39] = 'a';
        Put(header + 40, fileBytes, 4);
        std::fseek(file, 0, SEEK_SET);
        std::fwrite(header, 1, sizeof(header), file);
        std::fseek(file, 0, SEEK_END);
        std::fflush(file);
    }

    Types::I16 Sample(const Types::U8* bytes, const HostAudio::Format& format)
    {
        Types::U32 value = 0;

        for (Types::U32 index = 0; index < format.sampleBits / 8u; ++index) value |= static_cast<Types::U32>(bytes[index]) << (index * 8u);

        // The sample's top 16 significant bits.
        return static_cast<Types::I16>(static_cast<Types::U16>(value >> (format.bits - 16u)));
    }

    Source& SourceFor(Types::U32 id)
    {
        Source* free = nullptr;

        for (Source& source : sources)
        {
            if (source.used && source.id == id) return source;
            if (free == nullptr && (!source.used || source.read == source.written)) free = &source;
        }

        Source& source = free != nullptr ? *free : sources[0];

        source = Source();
        source.used = true;
        source.id = id;
        source.ring.resize(static_cast<size_t>(HostAudio::CAPACITY_FRAMES) * HostAudio::CHANNELS);

        return source;
    }
}

void HostAudio::Start(bool speakers)
{
    const char* const path = std::getenv("DM2Q_SOUND_FILE");

    if (path != nullptr && *path != 0)
    {
        file = std::fopen(path, "wb");
        fileBytes = 0;
        if (file != nullptr) WriteWavHeader();
        else LOG_WARN(Log::Category::Device, "sound: %s could not be opened for writing", path);
    }

    speakersOpen = speakers && PlatformStart();
    listening.store(speakersOpen || file != nullptr, std::memory_order_relaxed);
}

void HostAudio::Stop()
{
    listening.store(false, std::memory_order_relaxed);
    if (speakersOpen) PlatformStop();
    speakersOpen = false;

    const std::lock_guard<std::mutex> lock(mutex);

    for (Source& source : sources) source = Source();

    if (file != nullptr)
    {
        WriteWavHeader();
        std::fclose(file);
        file = nullptr;
    }
}

bool HostAudio::Listening()
{
    return listening.load(std::memory_order_relaxed);
}

void HostAudio::Play(Types::U32 id, const HostAudio::Format& format, const Types::U8* samples, Types::U32 bytes)
{
    if (!Listening() || samples == nullptr || format.channels == 0u || format.rate == 0u) return;
    if (format.bits < 16u || format.sampleBits < format.bits || format.sampleBits > 32u || (format.sampleBits & 7u) != 0u) return;

    const Types::U32 sampleBytes = format.sampleBits / 8u;
    const Types::U32 frameBytes = sampleBytes * format.channels;
    const Types::U32 frames = bytes / frameBytes;

    {
        const std::lock_guard<std::mutex> lock(mutex);
        Source& source = SourceFor(id);
        std::vector<Types::I16> piece;

        for (Types::U32 index = 0; index < frames; ++index)
        {
            const Types::U8* const frame = samples + static_cast<size_t>(index) * frameBytes;
            const Types::I16 next[CHANNELS] = { Sample(frame, format), Sample(frame + (format.channels > 1u ? sampleBytes : 0u), format) };

            // Linear from the frame before to this one: "phase" is how far into that step the next output frame lies, in 1/RATE.
            for (; source.phase < RATE; source.phase += format.rate)
            {
                Types::I16 output[CHANNELS];

                for (Types::U32 channel = 0; channel < CHANNELS; ++channel)
                {
                    const Types::I64 step = static_cast<Types::I64>(next[channel]) - source.last[channel];

                    output[channel] = static_cast<Types::I16>(source.last[channel] + step * source.phase / RATE);
                }

                if (source.written - source.read < CAPACITY_FRAMES)
                {
                    const size_t slot = static_cast<size_t>(source.written % CAPACITY_FRAMES) * CHANNELS;

                    source.ring[slot] = output[0];
                    source.ring[slot + 1u] = output[1];
                    ++source.written;
                }

                if (file != nullptr)
                {
                    piece.push_back(output[0]);
                    piece.push_back(output[1]);
                }
            }

            source.phase -= RATE;
            source.last[0] = next[0];
            source.last[1] = next[1];
        }

        if (file != nullptr)
        {
            if (fileBytes < WAV_LIMIT_BYTES) fileBytes += static_cast<Types::U32>(std::fwrite(piece.data(), 1, piece.size() * 2u, file));
            WriteWavHeader();
        }

        // Without speakers nobody reads the ring.
        if (!speakersOpen) source.read = source.written;
    }

    if (speakersOpen) PlatformWake();
}

void HostAudio::Silence(Types::U32 id)
{
    const std::lock_guard<std::mutex> lock(mutex);

    for (Source& source : sources)
    {
        if (source.used && source.id == id) source = Source();
    }
}

bool HostAudio::Mix(Types::I16* output, Types::U32 frames)
{
    const std::lock_guard<std::mutex> lock(mutex);
    bool heard = false;

    std::fill(output, output + static_cast<size_t>(frames) * CHANNELS, static_cast<Types::I16>(0));

    for (Source& source : sources)
    {
        if (!source.used) continue;

        const Types::U64 ready = source.written - source.read;

        source.waited = source.playing || ready == 0u ? 0u : source.waited + frames;
        if (!source.playing && (ready >= PREBUFFER_FRAMES || source.waited > PREBUFFER_FRAMES * 3u)) source.playing = true;
        if (!source.playing)
        {
            heard = heard || ready != 0u;
            continue;
        }

        const Types::U32 count = static_cast<Types::U32>(std::min<Types::U64>(ready, frames));

        for (Types::U32 index = 0; index < count; ++index)
        {
            const size_t slot = static_cast<size_t>((source.read + index) % CAPACITY_FRAMES) * CHANNELS;

            for (Types::U32 channel = 0; channel < CHANNELS; ++channel)
            {
                const Types::I32 sum = static_cast<Types::I32>(output[index * CHANNELS + channel]) + source.ring[slot + channel];

                output[index * CHANNELS + channel] = static_cast<Types::I16>(std::clamp(sum, -32768, 32767));
            }
        }

        source.read += count;
        if (count < frames) source.playing = false;
        heard = heard || count != 0u;
    }

    return heard;
}
