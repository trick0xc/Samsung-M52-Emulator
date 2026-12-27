#pragma once

#include "Types.hpp"

// APR (Asynchronous Packet Router) and the audio services of the ADSP that the kernels before AudioReach speak to: CORE (AVCS),
// AFE, ASM, ADM, LSM and the voice services, on the rpmsg channel "apr_audio_svc". The M52's 5.4 kernel uses it (apr_dlkm.ko,
// q6_dlkm.ko); the S23's kernel uses GPR (Gpr.hpp). Opcodes and payloads come from the disassembly of those two modules.
namespace Apr
{
    static constexpr Types::U32 HEADER_BYTES = 20u;
    static constexpr Types::U32 HEADER_WORDS = 5u;
    static constexpr Types::U32 MAX_PAYLOAD_BYTES = 1024u;
    static constexpr Types::U32 MAX_PACKET_BYTES = HEADER_BYTES + MAX_PAYLOAD_BYTES;

    static constexpr Types::U32 TYPE_EVENT = 0u;
    static constexpr Types::U32 TYPE_RESPONSE = 1u;

    static constexpr Types::U8 DOMAIN_ADSP = 4u;
    static constexpr Types::U8 DOMAIN_APPS = 5u;

    static constexpr Types::U8 SERVICE_CORE = 3u;
    static constexpr Types::U8 SERVICE_AFE = 4u;
    static constexpr Types::U8 SERVICE_ASM = 7u;
    static constexpr Types::U8 SERVICE_ADM = 8u;
    static constexpr Types::U8 SERVICE_MVM = 9u;
    static constexpr Types::U8 SERVICE_CVS = 0xAu;
    static constexpr Types::U8 SERVICE_CVP = 0xBu;
    static constexpr Types::U8 SERVICE_LSM = 0xDu;

    static constexpr Types::U32 BASIC_RSP_RESULT = 0x000110E8u;
    static constexpr Types::U32 STATUS_OK = 0u;
    static constexpr Types::U32 STATUS_UNSUPPORTED = 3u;

    // CORE (aprv2_core_fn_q, q6core_*). q6core_avcs_load_unload_modules wants the state 5 (modules ready).
    static constexpr Types::U32 CORE_GET_STATE = 0x0001290Cu;
    static constexpr Types::U32 CORE_RSP_GET_STATE = 0x0001290Du;
    static constexpr Types::U32 CORE_STATE_MODULES_READY = 5u;
    // License of an optional DSP module. The driver waits a second for the answer; anything but zero means "not licensed".
    static constexpr Types::U32 CORE_GET_LICENSE = 0x0001291Au;
    static constexpr Types::U32 CORE_RSP_GET_LICENSE = 0x0001291Bu;
    static constexpr Types::U32 CORE_MAP_REGIONS = 0x00012924u;
    static constexpr Types::U32 CORE_RSP_MAP_REGIONS = 0x00012925u;
    static constexpr Types::U32 CORE_GET_FWK_VERSION = 0x0001292Cu;
    static constexpr Types::U32 CORE_RSP_GET_FWK_VERSION = 0x0001292Du;
    static constexpr Types::U32 CORE_CREATE_NPA_CLIENT = 0x00012985u;
    static constexpr Types::U32 CORE_RSP_CREATE_NPA_CLIENT = 0x00012986u;
    static constexpr Types::U32 CORE_LOAD_MODULES = 0x00012989u;
    static constexpr Types::U32 CORE_RSP_LOAD_MODULES = 0x0001298Bu;

    // AFE (afe_callback). The hardware vote answers with a client handle, taken from the token's slot.
    static constexpr Types::U32 AFE_MAP_REGIONS = 0x000100EAu;
    static constexpr Types::U32 AFE_RSP_MAP_REGIONS = 0x000100EBu;
    static constexpr Types::U32 AFE_GET_PARAM_V2 = 0x000100F0u;
    static constexpr Types::U32 AFE_GET_PARAM_V3 = 0x000100FBu;
    static constexpr Types::U32 AFE_VOTE_LPASS_HW = 0x000100F4u;
    static constexpr Types::U32 AFE_RSP_VOTE_LPASS_HW = 0x000100F5u;
    static constexpr Types::U32 AFE_PORT_START = 0x000100E5u;
    static constexpr Types::U32 AFE_PORT_STOP = 0x000100E6u;
    static constexpr Types::U32 AFE_RSP_GET_PARAM_V2 = 0x00010106u;

    // The speaker algorithm that Samsung runs in the ADSP for the TFA9878 (afe_tfadsp_read/write, afe_callback). It announces
    // itself when the amplifier's port opens; until then the driver sends it nothing.
    static constexpr Types::U32 TFADSP_EVENT = 0x00010B01u;
    static constexpr Types::U32 TFADSP_STATE_INIT = 1u;
    static constexpr Types::U32 TFADSP_STATE_CLOSE = 2u;
    static constexpr Types::U32 TFADSP_MODULE = 0x1000B910u;
    static constexpr Types::U32 TFADSP_PORT = 0x1016u;
    static constexpr const char* TFADSP_VERSION = "tfadsp9.0.2";

    // ADM (adm_callback).
    static constexpr Types::U32 ADM_MAP_REGIONS = 0x00010322u;
    static constexpr Types::U32 ADM_RSP_MAP_REGIONS = 0x00010323u;
    static constexpr Types::U32 ADM_OPEN_V5 = 0x00010326u;
    static constexpr Types::U32 ADM_RSP_OPEN_V5 = 0x00010329u;
    static constexpr Types::U32 ADM_OPEN_V6 = 0x00010356u;
    static constexpr Types::U32 ADM_RSP_OPEN_V6 = 0x00010357u;
    static constexpr Types::U32 ADM_OPEN_V8 = 0x0001036Au;
    static constexpr Types::U32 ADM_RSP_OPEN_V8 = 0x0001036Bu;
    static constexpr Types::U32 ADM_GET_PARAMS_V5 = 0x0001032Au;
    static constexpr Types::U32 ADM_GET_PARAMS_V6 = 0x0001035Eu;
    static constexpr Types::U32 ADM_GET_TOPO_MODULES = 0x00010349u;
    static constexpr Types::U32 ADM_GET_TOPO_MODULES_V2 = 0x00010360u;
    static constexpr Types::U32 COPP_LIMIT = 90u;

    // ASM (q6asm_callback, q6asm_srvc_callback and their senders).
    static constexpr Types::U32 ASM_MAP_REGIONS = 0x00010D92u;
    static constexpr Types::U32 ASM_RSP_MAP_REGIONS = 0x00010D93u;
    // The decoder format of an opened stream (__q6asm_open_write): the four versions of linear PCM. Anything else is compressed.
    static constexpr Types::U32 ASM_OPEN_WRITE = 0x00010DB3u;
    static constexpr Types::U32 ASM_OPEN_FORMAT_OFFSET = 0xCu;
    static constexpr Types::U32 ASM_FORMAT_PCM_V2 = 0x00010DA5u;
    static constexpr Types::U32 ASM_FORMAT_PCM_V3 = 0x00010DDCu;
    static constexpr Types::U32 ASM_FORMAT_PCM_V4 = 0x0001320Cu;
    static constexpr Types::U32 ASM_FORMAT_PCM_V5 = 0x00013222u;
    static constexpr Types::U32 ASM_WRITE = 0x00010DABu;
    static constexpr Types::U32 ASM_WRITE_DONE = 0x00010D99u;
    static constexpr Types::U32 ASM_READ = 0x00010DACu;
    static constexpr Types::U32 ASM_READ_DONE = 0x00010D9Au;
    static constexpr Types::U32 ASM_MEDIA_FORMAT = 0x00010D98u;
    static constexpr Types::U32 ASM_SET_ENCDEC_PARAM = 0x00010C10u;
    static constexpr Types::U32 ASM_PARAM_ENC_CFG = 0x00010DA3u;
    static constexpr Types::U32 ASM_RUN = 0x00010DAAu;
    static constexpr Types::U32 ASM_PAUSE = 0x00010BD3u;
    static constexpr Types::U32 ASM_SUSPEND = 0x00010DECu;
    static constexpr Types::U32 ASM_FLUSH = 0x00010BCEu;
    static constexpr Types::U32 ASM_FLUSH_READS = 0x00010C09u;
    static constexpr Types::U32 ASM_CLOSE = 0x00010BCDu;
    static constexpr Types::U32 ASM_EOS = 0x00010BDBu;
    static constexpr Types::U32 ASM_RENDERED_EOS = 0x00010C1Cu;
    static constexpr Types::U32 ASM_GET_SESSION_TIME = 0x00010D9Du;
    static constexpr Types::U32 ASM_RSP_SESSION_TIME = 0x00010D9Eu;
    static constexpr Types::U32 ASM_GET_PARAMS_V2 = 0x00010DA2u;
    static constexpr Types::U32 ASM_GET_PARAMS_V3 = 0x0001320Eu;
    static constexpr Types::U32 ASM_GET_MTMX_PARAMS = 0x00010DCFu;
    static constexpr Types::U32 ASM_GET_PATH_DELAY = 0x00010DAFu;
    // Playback and capture over a ring that both sides share (q6asm_open_shared_io, the MM_NOIRQ devices). The DSP publishes how
    // far it got in a position record: frame counter, byte index, wall clock in microseconds.
    static constexpr Types::U32 ASM_OPEN_SHARED_WRITE = 0x00010DD9u;
    static constexpr Types::U32 ASM_OPEN_SHARED_READ = 0x00010DDAu;
    static constexpr Types::U32 SHARED_POSITION_OFFSET = 0x10u;
    static constexpr Types::U32 SHARED_RING_OFFSET = 0x20u;
    static constexpr Types::U32 SHARED_RING_BYTES_OFFSET = 0x28u;
    static constexpr Types::U32 SHARED_FORMAT_OFFSET = 0x38u;
    static constexpr Types::U64 SHARED_PERIOD_NANOS = 1000000ull;
    // The ADSP reaches the buffers through the SMMU as qcom,msm-audio-ion does: iommus = <&apps_smmu 0x1801 0x0>.
    static constexpr Types::U32 STREAM_ID = 0x1801u;

    static constexpr Types::U32 LSM_MAP_REGIONS = 0x00012A7Fu;
    static constexpr Types::U32 LSM_RSP_MAP_REGIONS = 0x00012A80u;
    static constexpr Types::U32 VOICE_MAP_REGIONS = 0x00011334u;
    static constexpr Types::U32 VOICE_RSP_MAP_REGIONS = 0x00011335u;

    static constexpr Types::U32 DEFAULT_BYTES_PER_SECOND = 48000u * 2u * 2u;
    static constexpr Types::U32 STREAM_SLOTS = 32u;
    static constexpr Types::U32 REPLY_SLOTS = 128u;
    static constexpr Types::U32 ANNOUNCED_SLOTS = 96u;
    static constexpr Types::U64 NOT_SCHEDULED = ~Types::U64(0);

    Types::Status Initialise();
    void Shutdown();
    void Reset();

    bool Handle(const Types::U8* packet, Types::U32 length, Types::U64 nowNanos);
    bool NextDue(Types::U64 nowNanos, Types::U8* output, Types::U32 capacity, Types::U32& length);

    // Moves the shared position records on. NextDue does it too.
    void Service(Types::U64 nowNanos);

    // Guest time of the next packet or position record, or NOT_SCHEDULED.
    Types::U64 NextDeadline();

    Types::U32 RequestCount();
    Types::U32 ReplyCount();
    Types::U32 BufferDoneCount();

    struct Stream
    {
        Types::U32 port;
        Types::U32 bytesPerSecond;
        Types::U32 running;
        Types::U32 used;
        Types::U64 busyUntilNanos;
        Types::U64 runSinceNanos;
        Types::U64 playedNanos;
        Types::U64 sharedPosition;
        Types::U32 sharedBytes;
        Types::U32 frameBytes;
        Types::U32 frameCounter;
        Types::U8 channels;
        Types::U8 bits;
        Types::U8 sampleBits;
        // The host may play it: PCM on its way out, not a compressed format or a recording.
        Types::U8 audible;
        Types::U64 sharedRing;
        Types::U64 heardFrames;
    };

    struct Reply
    {
        Types::U64 dueNanos;
        Types::U64 durationNanos;
        Types::U64 sequence;
        Types::U32 stream;
        Types::U32 length;
        // Of a finished playback buffer: what the host plays when the answer leaves.
        Types::U32 heardBytes;
        Types::U32 reserved;
        Types::U8 packet[MAX_PACKET_BYTES];
    };

    struct SavedState
    {
        Types::U64 nextSequence;
        Types::U64 sharedDueNanos;
        Types::U32 initialised;
        Types::U32 nextHandle;
        Types::U32 nextCopp;
        Types::U32 requestCount;
        Types::U32 replyCount;
        Types::U32 bufferDoneCount;
        Types::U32 announcedCount;
        Types::U32 reserved;
        Types::U32 announced[ANNOUNCED_SLOTS];
        Stream streams[STREAM_SLOTS];
        Reply replies[REPLY_SLOTS];
    };

    void SaveState(SavedState& state);
    bool RestoreState(const SavedState& state);
}
