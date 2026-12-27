#include "Apr.hpp"

#include "HostAudio.hpp"
#include "Log.hpp"
#include "Memory.hpp"
#include "Smmu.hpp"

#include <cstring>

namespace
{
    struct Header
    {
        Types::U32 packetBytes;
        Types::U32 headerBytes;
        Types::U8 sourceService;
        Types::U8 sourceDomain;
        Types::U16 sourcePort;
        Types::U8 destinationService;
        Types::U8 destinationDomain;
        Types::U16 destinationPort;
        Types::U32 token;
        Types::U32 opcode;
    };

    // The framework version reply lists the AVS build and the API version of each service. The build and the API numbers are
    // chosen, not read from the phone's ADSP: the driver only uses them to pick between command layouts, and every layout of
    // the ones it would pick is answered here.
    constexpr Types::U32 AVS_BUILD[4] = { 2u, 9u, 3u, 0u };

    struct ServiceVersion
    {
        Types::U32 service;
        Types::U32 api;
    };

    constexpr ServiceVersion SERVICE_VERSIONS[] =
    {
        { Apr::SERVICE_CORE, 5u }, { Apr::SERVICE_AFE, 9u }, { Apr::SERVICE_ASM, 2u }, { Apr::SERVICE_ADM, 3u },
        { Apr::SERVICE_MVM, 3u },  { Apr::SERVICE_CVS, 3u }, { Apr::SERVICE_CVP, 3u }, { Apr::SERVICE_LSM, 3u }
    };

    constexpr Types::U32 SERVICE_VERSION_COUNT = static_cast<Types::U32>(sizeof(SERVICE_VERSIONS) / sizeof(SERVICE_VERSIONS[0]));

    Apr::SavedState state;
    // The earliest due time among the queued packets, kept so that asking for it between slices costs nothing.
    Types::U64 earliestNanos = Apr::NOT_SCHEDULED;

    void RefreshDeadline()
    {
        earliestNanos = state.sharedDueNanos;

        for (const Apr::Reply& reply : state.replies)
        {
            if (reply.length != 0 && reply.dueNanos < earliestNanos) earliestNanos = reply.dueNanos;
        }
    }

    Types::U16 Load16(const Types::U8* bytes)
    {
        return static_cast<Types::U16>(bytes[0] | (static_cast<Types::U16>(bytes[1]) << 8));
    }

    Types::U32 Load32(const Types::U8* bytes)
    {
        return static_cast<Types::U32>(bytes[0]) | (static_cast<Types::U32>(bytes[1]) << 8)
            | (static_cast<Types::U32>(bytes[2]) << 16) | (static_cast<Types::U32>(bytes[3]) << 24);
    }

    void Store16(Types::U8* bytes, Types::U32 value)
    {
        bytes[0] = static_cast<Types::U8>(value);
        bytes[1] = static_cast<Types::U8>(value >> 8);
    }

    void Store32(Types::U8* bytes, Types::U32 value)
    {
        Store16(bytes, value);
        Store16(bytes + 2, value >> 16);
    }

    bool DecodeHeader(const Types::U8* packet, Types::U32 length, Header& header)
    {
        if (packet == nullptr || length < Apr::HEADER_BYTES) return false;

        const Types::U32 field = Load16(packet);

        header.headerBytes = ((field >> 4) & 0xFu) * 4u;
        header.packetBytes = Load16(packet + 2);
        header.sourceService = packet[4];
        header.sourceDomain = packet[5];
        header.sourcePort = Load16(packet + 6);
        header.destinationService = packet[8];
        header.destinationDomain = packet[9];
        header.destinationPort = Load16(packet + 10);
        header.token = Load32(packet + 12);
        header.opcode = Load32(packet + 16);

        return header.headerBytes >= Apr::HEADER_BYTES && header.packetBytes >= header.headerBytes && header.packetBytes <= length;
    }

    // Addresses in commands are the ADSP's: device addresses of its SMMU context, with the stream id's low bits above bit 32.
    bool WriteDsp(Types::U64 address, const void* bytes, Types::U32 length)
    {
        Types::GuestPhys physical = 0;
        const Types::U64 device = address & 0xFFFFFFFFull;

        if ((device & 0xFFFull) + length > 0x1000ull) return false;
        if (Smmu::TranslateStream(Apr::STREAM_ID, device, physical) != Smmu::Mapping::Translated) return false;

        return Types::IsOk(Memory::WriteBlock(physical, bytes, length));
    }

    // Gives the host "bytes" of the stream's samples from "address" on, one guest page at a time.
    void Hear(const Apr::Stream& stream, Types::U64 address, Types::U32 bytes)
    {
        const HostAudio::Format format = { stream.bytesPerSecond / stream.frameBytes, stream.channels, stream.bits, stream.sampleBits };
        static Types::U8 samples[64u * 1024u];
        Types::U32 done = 0;

        bytes = bytes < sizeof(samples) ? bytes : static_cast<Types::U32>(sizeof(samples));

        while (done < bytes)
        {
            const Types::U64 device = (address + done) & 0xFFFFFFFFull;
            const Types::U32 page = 0x1000u - static_cast<Types::U32>(device & 0xFFFull);
            const Types::U32 count = page < bytes - done ? page : bytes - done;
            Types::GuestPhys physical = 0;

            if (Smmu::TranslateStream(Apr::STREAM_ID, device, physical) != Smmu::Mapping::Translated) return;
            if (!Types::IsOk(Memory::ReadBlock(physical, samples + done, count))) return;

            done += count;
        }

        HostAudio::Play(stream.port, format, samples, done);
    }

    // The part of a shared ring that the position record has just moved past.
    void HearShared(Apr::Stream& stream, Types::U64 frames)
    {
        const Types::U64 passed = frames - stream.heardFrames;
        const Types::U64 ringFrames = stream.sharedBytes / stream.frameBytes;

        // After a jump of a whole ring only the last one is still there.
        if (passed > ringFrames) stream.heardFrames = frames - ringFrames;

        while (stream.heardFrames < frames)
        {
            const Types::U64 slot = stream.heardFrames % ringFrames;
            const Types::U64 left = frames - stream.heardFrames;
            const Types::U64 count = left < ringFrames - slot ? left : ringFrames - slot;

            Hear(stream, stream.sharedRing + slot * stream.frameBytes, static_cast<Types::U32>(count) * stream.frameBytes);
            stream.heardFrames += count;
        }
    }

    bool AnnounceOnce(Types::U32 opcode)
    {
        for (Types::U32 index = 0; index < state.announcedCount; ++index)
        {
            if (state.announced[index] == opcode) return false;
        }

        if (state.announcedCount >= Apr::ANNOUNCED_SLOTS) return false;

        state.announced[state.announcedCount++] = opcode;

        return true;
    }

    // Queues a packet from the service the request went to, back to its sender. A session handle is the port it answers from.
    Apr::Reply* Queue(const Header& request, Types::U16 port, Types::U32 type, Types::U32 opcode, const Types::U32* words,
                      Types::U32 count, Types::U64 dueNanos)
    {
        Apr::Reply* slot = nullptr;

        for (Apr::Reply& candidate : state.replies)
        {
            if (candidate.length != 0) continue;

            slot = &candidate;
            break;
        }

        const Types::U32 total = Apr::HEADER_BYTES + count * 4u;

        if (slot == nullptr || total > Apr::MAX_PACKET_BYTES)
        {
            LOG_WARN(Log::Category::Device, "apr: no room for the reply 0x%08x of %u words", opcode, count);
            return nullptr;
        }

        Types::U8* packet = slot->packet;

        Store16(packet, (type << 8) | (Apr::HEADER_WORDS << 4));
        Store16(packet + 2, total);
        packet[4] = request.destinationService;
        packet[5] = Apr::DOMAIN_ADSP;
        Store16(packet + 6, port);
        packet[8] = request.sourceService;
        packet[9] = request.sourceDomain;
        Store16(packet + 10, request.sourcePort);
        Store32(packet + 12, request.token);
        Store32(packet + 16, opcode);

        for (Types::U32 index = 0; index < count; ++index) Store32(packet + Apr::HEADER_BYTES + index * 4u, words[index]);

        slot->dueNanos = dueNanos;
        slot->durationNanos = 0;
        slot->sequence = state.nextSequence++;
        slot->stream = Apr::STREAM_SLOTS;
        slot->heardBytes = 0;
        slot->length = total;
        ++state.replyCount;
        if (dueNanos < earliestNanos) earliestNanos = dueNanos;

        return slot;
    }

    bool Respond(const Header& request, Types::U32 opcode, const Types::U32* words, Types::U32 count, Types::U64 nowNanos)
    {
        return Queue(request, request.destinationPort, Apr::TYPE_RESPONSE, opcode, words, count, nowNanos) != nullptr;
    }

    bool Acknowledge(const Header& request, Types::U32 status, Types::U64 nowNanos)
    {
        const Types::U32 words[2] = { request.opcode, status };

        return Respond(request, Apr::BASIC_RSP_RESULT, words, 2u, nowNanos);
    }

    Types::U32 StreamFor(Types::U32 port)
    {
        Types::U32 freeSlot = Apr::STREAM_SLOTS;

        for (Types::U32 index = 0; index < Apr::STREAM_SLOTS; ++index)
        {
            if (state.streams[index].used != 0 && state.streams[index].port == port) return index;
            if (state.streams[index].used == 0 && freeSlot == Apr::STREAM_SLOTS) freeSlot = index;
        }

        if (freeSlot == Apr::STREAM_SLOTS) freeSlot = 0;

        Apr::Stream& stream = state.streams[freeSlot];

        stream = {};
        stream.used = 1;
        stream.port = port;
        stream.bytesPerSecond = Apr::DEFAULT_BYTES_PER_SECOND;

        return freeSlot;
    }

    // A stream shares its session's clock: RUN, PAUSE and CLOSE go to the session, buffers to one of its streams. The port is
    // (session << 8) | stream, and the driver only opens stream 1 and 2 (__q6asm_add_hdr).
    bool SameSession(Types::U32 left, Types::U32 right)
    {
        return (left >> 8) == (right >> 8);
    }

    // The buffers of a stream play one after the other from the moment the session runs. Everything not yet returned gets its
    // time again whenever the session starts, stops or flushes.
    void Reschedule(Types::U32 index, Types::U64 nowNanos, bool release)
    {
        Apr::Stream& stream = state.streams[index];
        Types::U64 last = 0;

        stream.busyUntilNanos = nowNanos;

        while (true)
        {
            Apr::Reply* next = nullptr;

            for (Apr::Reply& reply : state.replies)
            {
                if (reply.length == 0 || reply.stream != index || reply.sequence < last) continue;
                if (next == nullptr || reply.sequence < next->sequence) next = &reply;
            }

            if (next == nullptr) break;

            last = next->sequence + 1u;

            if (release)
            {
                next->dueNanos = nowNanos;
                next->heardBytes = 0;
                continue;
            }

            if (stream.running == 0)
            {
                next->dueNanos = Apr::NOT_SCHEDULED;
                continue;
            }

            stream.busyUntilNanos = stream.busyUntilNanos + next->durationNanos;
            next->dueNanos = stream.busyUntilNanos;
        }

        RefreshDeadline();
    }

    Types::U64 PlayedNanos(const Apr::Stream& stream, Types::U64 nowNanos)
    {
        return stream.playedNanos + (stream.running != 0 ? nowNanos - stream.runSinceNanos : 0u);
    }

    void PublishPositions(Types::U64 nowNanos)
    {
        bool active = false;

        for (Apr::Stream& stream : state.streams)
        {
            if (stream.used == 0 || stream.running == 0 || stream.sharedBytes == 0) continue;

            const Types::U64 frames = PlayedNanos(stream, nowNanos) * (stream.bytesPerSecond / stream.frameBytes) / 1000000000ull;
            const Types::U64 wall = nowNanos / 1000u;
            Types::U8 record[16];

            // Zero means "not written yet" to the driver.
            stream.frameCounter = stream.frameCounter == 0xFFFFFFFFu ? 1u : stream.frameCounter + 1u;
            Store32(record, stream.frameCounter);
            Store32(record + 4, static_cast<Types::U32>(frames * stream.frameBytes % stream.sharedBytes));
            Store32(record + 8, static_cast<Types::U32>(wall));
            Store32(record + 12, static_cast<Types::U32>(wall >> 32));
            active = WriteDsp(stream.sharedPosition, record, sizeof(record)) || active;
            if (stream.audible != 0 && HostAudio::Listening()) HearShared(stream, frames);
        }

        state.sharedDueNanos = active ? nowNanos + Apr::SHARED_PERIOD_NANOS : Apr::NOT_SCHEDULED;
        RefreshDeadline();
    }

    void ControlSession(Types::U32 port, bool run, bool release, Types::U64 nowNanos)
    {
        for (Types::U32 index = 0; index < Apr::STREAM_SLOTS; ++index)
        {
            Apr::Stream& stream = state.streams[index];

            if (stream.used == 0 || !SameSession(stream.port, port)) continue;
            if (stream.running != 0) stream.playedNanos += nowNanos - stream.runSinceNanos;

            stream.running = run ? 1u : 0u;
            stream.runSinceNanos = nowNanos;
            Reschedule(index, nowNanos, release);
        }

        PublishPositions(nowNanos);
    }

    // Channels, bits and rate open every PCM format block (asm_multi_channel_pcm_fmt_blk_v2 to v5 and the encoder's twin); the
    // sample word size, when given, is what a sample takes in memory.
    void NoteFormat(const Header& request, const Types::U8* format, Types::U32 available)
    {
        if (available < 16u) return;

        const Types::U32 channels = Load16(format);
        const Types::U32 bits = Load16(format + 2);
        const Types::U32 rate = Load32(format + 4);
        const Types::U32 word = Load16(format + 10);

        if (channels == 0u || channels > 32u || rate < 4000u || rate > 768000u) return;
        if (bits != 16u && bits != 24u && bits != 32u) return;

        const Types::U32 sampleBits = word >= bits && word <= 32u ? word : bits;
        Apr::Stream& stream = state.streams[StreamFor(request.destinationPort)];

        stream.channels = static_cast<Types::U8>(channels);
        stream.bits = static_cast<Types::U8>(bits);
        stream.sampleBits = static_cast<Types::U8>(sampleBits);
        stream.frameBytes = channels * sampleBits / 8u;
        stream.bytesPerSecond = rate * stream.frameBytes;
        LOG_INFO(Log::Category::Device, "apr: stream 0x%x is pcm at %u Hz, %u bits in %u, %u channels", request.destinationPort, rate, bits,
                 sampleBits, channels);
    }

    bool QueueBuffer(const Header& request, const Types::U8* body, Types::U32 available, bool capture, Types::U64 nowNanos)
    {
        if (available < (capture ? 20u : 32u)) return Acknowledge(request, Apr::STATUS_UNSUPPORTED, nowNanos);

        const Types::U32 bytes = Load32(body + 12);
        const Types::U32 index = StreamFor(request.destinationPort);
        Apr::Stream& stream = state.streams[index];
        const Types::U64 duration = static_cast<Types::U64>(bytes) * 1000000000ull / stream.bytesPerSecond;
        const Types::U64 start = stream.busyUntilNanos > nowNanos ? stream.busyUntilNanos : nowNanos;
        const Types::U64 due = stream.running != 0 ? start + duration : Apr::NOT_SCHEDULED;
        Apr::Reply* reply = nullptr;

        if (capture)
        {
            // status, address, map handle, bytes, offset, timestamp, flags, frames, sequence. The buffer keeps what the kernel
            // left in it: silence.
            const Types::U32 words[11] = { 0u, Load32(body), Load32(body + 4), Load32(body + 8), bytes, 0u, 0u, 0u, 0u, 1u, Load32(body + 16) };

            reply = Queue(request, request.destinationPort, Apr::TYPE_EVENT, Apr::ASM_READ_DONE, words, 11u, due);
        }
        else
        {
            const Types::U32 words[4] = { Load32(body), Load32(body + 4), Load32(body + 8), 0u };

            reply = Queue(request, request.destinationPort, Apr::TYPE_EVENT, Apr::ASM_WRITE_DONE, words, 4u, due);
        }

        if (reply == nullptr) return false;

        reply->stream = index;
        reply->durationNanos = duration;
        reply->heardBytes = !capture && stream.audible != 0 && stream.frameBytes != 0 ? bytes : 0u;
        if (stream.running != 0) stream.busyUntilNanos = due;
        ++state.bufferDoneCount;

        return true;
    }

    bool HandleCore(const Header& request, const Types::U8* body, Types::U32 available, Types::U64 nowNanos)
    {
        if (request.opcode == Apr::CORE_GET_STATE)
        {
            const Types::U32 ready = Apr::CORE_STATE_MODULES_READY;

            return Respond(request, Apr::CORE_RSP_GET_STATE, &ready, 1u, nowNanos);
        }

        if (request.opcode == Apr::CORE_GET_LICENSE)
        {
            const Types::U32 missing = 1u;

            return Respond(request, Apr::CORE_RSP_GET_LICENSE, &missing, 1u, nowNanos);
        }

        if (request.opcode == Apr::CORE_GET_FWK_VERSION)
        {
            Types::U32 words[5u + SERVICE_VERSION_COUNT * 3u] = {};

            std::memcpy(words, AVS_BUILD, sizeof(AVS_BUILD));
            words[4] = SERVICE_VERSION_COUNT;

            for (Types::U32 index = 0; index < SERVICE_VERSION_COUNT; ++index)
            {
                words[5u + index * 3u] = SERVICE_VERSIONS[index].service;
                words[6u + index * 3u] = SERVICE_VERSIONS[index].api;
            }

            return Respond(request, Apr::CORE_RSP_GET_FWK_VERSION, words, 5u + SERVICE_VERSION_COUNT * 3u, nowNanos);
        }

        if (request.opcode == Apr::CORE_CREATE_NPA_CLIENT)
        {
            const Types::U32 words[2] = { 0u, state.nextHandle++ };

            return Respond(request, Apr::CORE_RSP_CREATE_NPA_CLIENT, words, 2u, nowNanos);
        }

        if (request.opcode == Apr::CORE_LOAD_MODULES)
        {
            // Header: address, map handle and size words, then the count and 20 bytes a module. The answer is that list again,
            // and the driver refuses one of another length.
            Types::U32 words[Apr::MAX_PAYLOAD_BYTES / 4u] = {};
            const Types::U32 list = available > 16u ? (available - 16u) / 4u : 0u;

            if (list == 0u || list > Apr::MAX_PAYLOAD_BYTES / 4u) return Acknowledge(request, Apr::STATUS_UNSUPPORTED, nowNanos);

            for (Types::U32 index = 0; index < list; ++index) words[index] = Load32(body + 16u + index * 4u);

            return Respond(request, Apr::CORE_RSP_LOAD_MODULES, words, list, nowNanos);
        }

        return Acknowledge(request, Apr::STATUS_OK, nowNanos);
    }

    bool HandleAsm(const Header& request, const Types::U8* body, Types::U32 available, Types::U64 nowNanos)
    {
        switch (request.opcode)
        {
            case Apr::ASM_WRITE: return QueueBuffer(request, body, available, false, nowNanos);
            case Apr::ASM_READ: return QueueBuffer(request, body, available, true, nowNanos);
            case Apr::ASM_GET_PARAMS_V2:
            case Apr::ASM_GET_PARAMS_V3:
            case Apr::ASM_GET_MTMX_PARAMS:
            case Apr::ASM_GET_PATH_DELAY: return Acknowledge(request, Apr::STATUS_UNSUPPORTED, nowNanos);
            case Apr::ASM_OPEN_WRITE:
            {
                if (available < Apr::ASM_OPEN_FORMAT_OFFSET + 4u) break;

                const Types::U32 format = Load32(body + Apr::ASM_OPEN_FORMAT_OFFSET);
                const bool pcm = format == Apr::ASM_FORMAT_PCM_V2 || format == Apr::ASM_FORMAT_PCM_V3 || format == Apr::ASM_FORMAT_PCM_V4
                    || format == Apr::ASM_FORMAT_PCM_V5;

                state.streams[StreamFor(request.destinationPort)].audible = pcm ? 1u : 0u;
                if (!pcm) LOG_WARN(Log::Category::Device, "apr: stream 0x%x plays the compressed format 0x%x, which stays silent",
                                   request.destinationPort, format);
                break;
            }
            case Apr::ASM_MEDIA_FORMAT:
                if (available > 4u) NoteFormat(request, body + 4, available - 4u);
                break;
            case Apr::ASM_OPEN_SHARED_WRITE:
            case Apr::ASM_OPEN_SHARED_READ:
            {
                if (available < Apr::SHARED_FORMAT_OFFSET + 16u) return Acknowledge(request, Apr::STATUS_UNSUPPORTED, nowNanos);

                NoteFormat(request, body + Apr::SHARED_FORMAT_OFFSET, available - Apr::SHARED_FORMAT_OFFSET);

                Apr::Stream& stream = state.streams[StreamFor(request.destinationPort)];

                if (stream.frameBytes == 0u) return Acknowledge(request, Apr::STATUS_UNSUPPORTED, nowNanos);

                stream.sharedPosition = Load32(body + Apr::SHARED_POSITION_OFFSET)
                    | (static_cast<Types::U64>(Load32(body + Apr::SHARED_POSITION_OFFSET + 4u)) << 32);
                stream.sharedBytes = Load32(body + Apr::SHARED_RING_BYTES_OFFSET);
                stream.sharedRing = Load32(body + Apr::SHARED_RING_OFFSET);
                stream.audible = request.opcode == Apr::ASM_OPEN_SHARED_WRITE && stream.sharedBytes >= stream.frameBytes ? 1u : 0u;
                break;
            }
            case Apr::ASM_SET_ENCDEC_PARAM:
                if (available > 16u && Load32(body) == Apr::ASM_PARAM_ENC_CFG) NoteFormat(request, body + 16, available - 16u);
                break;
            case Apr::ASM_RUN:
                StreamFor(request.destinationPort);
                ControlSession(request.destinationPort, true, false, nowNanos);
                break;
            case Apr::ASM_PAUSE:
            case Apr::ASM_SUSPEND: ControlSession(request.destinationPort, false, false, nowNanos); break;
            case Apr::ASM_FLUSH:
            case Apr::ASM_FLUSH_READS:
                HostAudio::Silence(request.destinationPort);
                Reschedule(StreamFor(request.destinationPort), nowNanos, true);
                break;
            case Apr::ASM_CLOSE:
            {
                const Types::U32 index = StreamFor(request.destinationPort);

                Reschedule(index, nowNanos, true);
                for (Apr::Reply& reply : state.replies)
                {
                    if (reply.stream == index) reply.stream = Apr::STREAM_SLOTS;
                }
                HostAudio::Silence(request.destinationPort);
                state.streams[index] = {};
                break;
            }
            case Apr::ASM_EOS:
            {
                const Types::U32 index = StreamFor(request.destinationPort);
                const Apr::Stream& stream = state.streams[index];
                const Types::U64 end = stream.busyUntilNanos > nowNanos ? stream.busyUntilNanos : nowNanos;

                Acknowledge(request, Apr::STATUS_OK, nowNanos);

                Apr::Reply* reply = Queue(request, request.destinationPort, Apr::TYPE_EVENT, Apr::ASM_RENDERED_EOS, nullptr, 0u,
                                          stream.running != 0 ? end : Apr::NOT_SCHEDULED);

                if (reply != nullptr) reply->stream = index;

                return reply != nullptr;
            }
            case Apr::ASM_GET_SESSION_TIME:
            {
                const Apr::Stream& stream = state.streams[StreamFor(request.destinationPort)];
                const Types::U64 played = PlayedNanos(stream, nowNanos) / 1000u;
                const Types::U64 wall = nowNanos / 1000u;
                const Types::U32 words[5] = { 0u, static_cast<Types::U32>(played), static_cast<Types::U32>(played >> 32),
                                              static_cast<Types::U32>(wall), static_cast<Types::U32>(wall >> 32) };

                return Respond(request, Apr::ASM_RSP_SESSION_TIME, words, 5u, nowNanos);
            }
            default: break;
        }

        return Acknowledge(request, Apr::STATUS_OK, nowNanos);
    }

    bool HandleAdm(const Header& request, Types::U64 nowNanos)
    {
        const bool v5 = request.opcode == Apr::ADM_OPEN_V5;
        const bool v6 = request.opcode == Apr::ADM_OPEN_V6;

        if (v5 || v6 || request.opcode == Apr::ADM_OPEN_V8)
        {
            // The port of an open copp is its id: every later command for it goes there.
            state.nextCopp = state.nextCopp % Apr::COPP_LIMIT + 1u;

            const Types::U32 words[2] = { 0u, state.nextCopp };

            return Respond(request, v5 ? Apr::ADM_RSP_OPEN_V5 : v6 ? Apr::ADM_RSP_OPEN_V6 : Apr::ADM_RSP_OPEN_V8, words, 2u, nowNanos);
        }

        const bool query = request.opcode == Apr::ADM_GET_PARAMS_V5 || request.opcode == Apr::ADM_GET_PARAMS_V6
            || request.opcode == Apr::ADM_GET_TOPO_MODULES || request.opcode == Apr::ADM_GET_TOPO_MODULES_V2;

        return Acknowledge(request, query ? Apr::STATUS_UNSUPPORTED : Apr::STATUS_OK, nowNanos);
    }

    // The driver asks the speaker algorithm only for its version: text, one character in each 32-bit word, after the parameter
    // header (module, parameter, size) that opens every shared memory answer.
    bool ReadSpeakerAlgorithm(const Header& request, const Types::U8* body, Types::U64 nowNanos)
    {
        const Types::U64 address = Load32(body + 4) | (static_cast<Types::U64>(Load32(body + 8)) << 32);
        const Types::U32 text = static_cast<Types::U32>(std::strlen(Apr::TFADSP_VERSION));
        Types::U8 answer[12u + 20u * 4u] = {};

        std::memcpy(answer, body + 16, 8u);
        Store32(answer + 8, Load16(body + 2));

        for (Types::U32 index = 0; index < text; ++index) answer[12u + index * 4u] = static_cast<Types::U8>(Apr::TFADSP_VERSION[index]);

        if (!WriteDsp(address, answer, sizeof(answer))) return Acknowledge(request, Apr::STATUS_UNSUPPORTED, nowNanos);

        const Types::U32 status = Apr::STATUS_OK;

        return Respond(request, Apr::AFE_RSP_GET_PARAM_V2, &status, 1u, nowNanos);
    }

    bool HandleAfe(const Header& request, const Types::U8* body, Types::U32 available, Types::U64 nowNanos)
    {
        const bool start = request.opcode == Apr::AFE_PORT_START;

        if ((start || request.opcode == Apr::AFE_PORT_STOP) && available >= 2u && Load16(body) == Apr::TFADSP_PORT)
        {
            const Types::U32 words[2] = { start ? Apr::TFADSP_STATE_INIT : Apr::TFADSP_STATE_CLOSE, 0u };

            Queue(request, request.destinationPort, Apr::TYPE_EVENT, Apr::TFADSP_EVENT, words, 2u, nowNanos);
        }

        if (request.opcode == Apr::AFE_GET_PARAM_V2 && available >= 24u && Load32(body + 16) == Apr::TFADSP_MODULE)
        {
            return ReadSpeakerAlgorithm(request, body, nowNanos);
        }

        if (request.opcode == Apr::AFE_VOTE_LPASS_HW)
        {
            const Types::U32 handle = state.nextHandle++;

            return Respond(request, Apr::AFE_RSP_VOTE_LPASS_HW, &handle, 1u, nowNanos);
        }

        const bool query = request.opcode == Apr::AFE_GET_PARAM_V2 || request.opcode == Apr::AFE_GET_PARAM_V3;

        return Acknowledge(request, query ? Apr::STATUS_UNSUPPORTED : Apr::STATUS_OK, nowNanos);
    }

    // The answer a service gives to "map these pages": a handle.
    Types::U32 MapResponse(Types::U32 opcode)
    {
        switch (opcode)
        {
            case Apr::CORE_MAP_REGIONS: return Apr::CORE_RSP_MAP_REGIONS;
            case Apr::AFE_MAP_REGIONS: return Apr::AFE_RSP_MAP_REGIONS;
            case Apr::ADM_MAP_REGIONS: return Apr::ADM_RSP_MAP_REGIONS;
            case Apr::ASM_MAP_REGIONS: return Apr::ASM_RSP_MAP_REGIONS;
            case Apr::LSM_MAP_REGIONS: return Apr::LSM_RSP_MAP_REGIONS;
            case Apr::VOICE_MAP_REGIONS: return Apr::VOICE_RSP_MAP_REGIONS;
            default: return 0u;
        }
    }
}

Types::Status Apr::Initialise()
{
    Apr::Reset();
    state.initialised = 1u;

    return Types::Status::Ok;
}

void Apr::Shutdown()
{
    std::memset(&state, 0, sizeof(state));
}

void Apr::Reset()
{
    const Types::U32 initialised = state.initialised;

    std::memset(&state, 0, sizeof(state));
    state.initialised = initialised;
    state.nextHandle = 1u;
    state.sharedDueNanos = Apr::NOT_SCHEDULED;
    earliestNanos = Apr::NOT_SCHEDULED;
}

bool Apr::Handle(const Types::U8* packet, Types::U32 length, Types::U64 nowNanos)
{
    Header header = {};

    if (state.initialised == 0u) return false;

    if (!DecodeHeader(packet, length, header))
    {
        LOG_WARN(Log::Category::Device, "apr: rejected a %u byte packet", length);
        return false;
    }

    const Types::U8* body = packet + header.headerBytes;
    const Types::U32 available = header.packetBytes - header.headerBytes;

    ++state.requestCount;

    if (AnnounceOnce(header.opcode))
    {
        LOG_INFO(Log::Category::Device, "apr: first 0x%05x to service %u port 0x%x from port 0x%x, %u payload bytes: %08x %08x %08x %08x",
                 header.opcode, header.destinationService, header.destinationPort, header.sourcePort, available,
                 available >= 4u ? Load32(body) : 0u, available >= 8u ? Load32(body + 4) : 0u, available >= 12u ? Load32(body + 8) : 0u,
                 available >= 16u ? Load32(body + 12) : 0u);
    }

    const Types::U32 mapResponse = MapResponse(header.opcode);

    if (mapResponse != 0u)
    {
        const Types::U32 handle = state.nextHandle++;

        return Respond(header, mapResponse, &handle, 1u, nowNanos);
    }

    if (header.destinationService == Apr::SERVICE_CORE) return HandleCore(header, body, available, nowNanos);
    if (header.destinationService == Apr::SERVICE_ASM) return HandleAsm(header, body, available, nowNanos);
    if (header.destinationService == Apr::SERVICE_ADM) return HandleAdm(header, nowNanos);
    if (header.destinationService == Apr::SERVICE_AFE) return HandleAfe(header, body, available, nowNanos);

    const bool voice = header.destinationService == Apr::SERVICE_MVM || header.destinationService == Apr::SERVICE_CVS
        || header.destinationService == Apr::SERVICE_CVP;

    if (voice && header.destinationPort == 0u)
    {
        // A voice command to port 0 creates a session, and the port the answer comes from is its handle.
        const Types::U32 words[2] = { header.opcode, Apr::STATUS_OK };

        return Queue(header, static_cast<Types::U16>(state.nextHandle++), Apr::TYPE_RESPONSE, Apr::BASIC_RSP_RESULT, words, 2u, nowNanos)
            != nullptr;
    }

    return Acknowledge(header, Apr::STATUS_OK, nowNanos);
}

void Apr::Service(Types::U64 nowNanos)
{
    if (state.sharedDueNanos <= nowNanos) PublishPositions(nowNanos);
}

bool Apr::NextDue(Types::U64 nowNanos, Types::U8* output, Types::U32 capacity, Types::U32& length)
{
    Apr::Reply* next = nullptr;

    length = 0;
    Apr::Service(nowNanos);

    for (Apr::Reply& reply : state.replies)
    {
        if (reply.length == 0 || reply.dueNanos > nowNanos) continue;
        if (next == nullptr || reply.dueNanos < next->dueNanos || (reply.dueNanos == next->dueNanos && reply.sequence < next->sequence)) next = &reply;
    }

    if (next == nullptr || next->length > capacity || output == nullptr) return false;

    // The driver may fill the buffer again once it has this packet.
    if (next->heardBytes != 0 && next->stream < Apr::STREAM_SLOTS && HostAudio::Listening())
        Hear(state.streams[next->stream], Load32(next->packet + Apr::HEADER_BYTES), next->heardBytes);

    std::memcpy(output, next->packet, next->length);
    length = next->length;
    next->length = 0;
    RefreshDeadline();

    return true;
}

Types::U64 Apr::NextDeadline()
{
    return earliestNanos;
}

Types::U32 Apr::RequestCount()
{
    return state.requestCount;
}

Types::U32 Apr::ReplyCount()
{
    return state.replyCount;
}

Types::U32 Apr::BufferDoneCount()
{
    return state.bufferDoneCount;
}

void Apr::SaveState(Apr::SavedState& destination)
{
    destination = state;
}

bool Apr::RestoreState(const Apr::SavedState& source)
{
    if (source.announcedCount > Apr::ANNOUNCED_SLOTS) return false;

    for (const Apr::Reply& reply : source.replies)
    {
        if (reply.length > Apr::MAX_PACKET_BYTES || reply.stream > Apr::STREAM_SLOTS) return false;
    }

    for (const Apr::Stream& stream : source.streams)
    {
        if (stream.used != 0 && stream.bytesPerSecond == 0) return false;
        if (stream.sharedBytes != 0 && stream.frameBytes == 0) return false;
    }

    state = source;
    RefreshDeadline();

    return true;
}
