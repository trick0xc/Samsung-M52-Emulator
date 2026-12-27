// GPU do host no Windows: executa os draws, resolves e blits do guest com OpenGL 4.6, pela mesma costura do backend Metal
// (GpuMetal.hpp). O que não couber aqui devolve false, e o chamador desenha por software.
//
// Todo o OpenGL roda numa thread própria, porque o modelo da GPU é chamado por várias threads. As superfícies do guest em que se
// desenha ficam na placa e só voltam à RAM (WriteBack) quando alguém vai ler: no fim do envio, numa leitura do CP ou antes de um
// caminho por software. Os bytes na placa são os do guest, sem trocar canais, então a troca (swap) é feita no shader.

#include "GpuMetal.hpp"

#include "Astc.hpp"
#include "Clock.hpp"
#include "GlApi.hpp"
#include "GlProgramCache.hpp"
#include "GpuBands.hpp"
#include "GpuGlsl.hpp"
#include "GpuRegs.hpp"
#include "GpuTexture.hpp"
#include "Ir3Glsl.hpp"
#include "HostGpu.hpp"
#include "HostOs.hpp"
#include "Log.hpp"

#include <algorithm>
#include <windows.h>
#include <psapi.h>

#include <atomic>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <emmintrin.h>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using GpuState::Rect;
using Types::I32;
using Types::U32;
using Types::U64;
using Types::U8;

namespace
{
static constexpr U32 NO_LAYER = 0xFFFFFFFFu;
static constexpr U64 RING_SEGMENT_BYTES = 32ull << 20;
static constexpr U32 RING_SEGMENTS = 4u;
static constexpr U64 READ_BYTES = 128ull << 20;
static constexpr U64 TEXTURE_BUDGET = 1024ull << 20;
static constexpr U64 SURFACE_BUDGET = 1024ull << 20;
static constexpr U64 PARALLEL_BYTES = 256ull << 10;
static constexpr U64 UPLOAD_SLICE_BYTES = 8ull << 20;
static constexpr U32 DEVICE_WAIT_SECONDS = 20u;
static constexpr U64 SLOW_SUBMISSION_NANOS = 200000000ull;
static constexpr U32 ROW_ALIGNMENT = 32u;
static constexpr U32 MAX_REFUSALS = 48u;
static constexpr U32 COMMANDS_PER_FLUSH = 8u;
static constexpr U64 SLOW_COMPILE_NANOS = 50000000ull;
static constexpr U32 SHADER_THREADS = 1u; // o driver compila um de cada vez: com três, cada shader levou três vezes mais
static_assert(SHADER_THREADS == 1u, "as receitas são lidas por uma thread só");
static constexpr U64 SMALL_DRAW_PIXELS = 256u * 256u;
static constexpr U32 SOFTWARE_WAIT_DRAWS = 8u;
static constexpr U64 QUIET_NANOS = 500000000ull;

enum class Class : Types::U8
{
    None,
    R8,
    Rg8,
    Rgba8,
    Rgb10A2,
    Rgba16F,
    Rgba16,
    Rgba32F,
    Rgb565,
    Rgba4,
    Rgb5A1,
    DepthStencil
};

struct ClassInfo
{
    GLenum internal;
    GLenum format;
    GLenum type;
    U32 bytes;
};

struct Surf
{
    U64 space;
    U64 address;
    U32 pitch;
    U32 tileMode;
    bool ubwc;
    bool gmem;
    U32 samples;
    Class kind;
    Surface::Desc desc;
    U32 width;
    U32 height;
    GLuint texture;
    Rect valid;
    Rect dirty;
    // A região suja inteira é uma cor só: a volta à RAM não precisa ler a placa.
    bool solid;
    U8 solidBytes[16];
    U64 epoch;
    U64 digest;
    bool digestKnown;
    // Alguém já precisou, num envio seguinte, do que estava desenhado aqui. Só então vale resumir a memória no fim de cada envio.
    bool reused;
    U64 used;
};

struct CachedTexture
{
    GLuint texture;
    U32 width;
    U32 height;
    U32 layers;
    U32 levels;
    U32 swizzle;
    U32 flags;
    I32 windowX;
    I32 windowY;
    U64 digest;
    U64 epoch;
    U64 first;
    U64 last;
    U64 bytes;
    U64 used;
};

struct TextureUse
{
    GLuint texture;
    U32 shape;
    U32 words[8];
};

enum class ProgramState : Types::U8
{
    Compiling,
    Ready,
    Failed
};

struct Program
{
    std::atomic<ProgramState> state{ProgramState::Compiling};
    GLuint name = 0u;
    U32 skipped = 0u; // draws feitos por software enquanto compilava
};

// O driver só gera o código da placa no primeiro draw, e o código depende dos alvos e da mistura. Vai para o disco como está: só inteiros.
struct WarmState
{
    struct Target
    {
        U32 enabled; // 1, com os canais gravados a partir do bit 8; sem nenhum, a receita é de antes de eles serem guardados e valem todos
        U32 format;
        U32 control;
        U32 blend;
    };

    Target targets[GpuDraw::MAX_TARGETS];
    U32 targetCount;
    U32 depth;
    U64 key;
};

static_assert(sizeof(WarmState) == sizeof(WarmState::Target) * GpuDraw::MAX_TARGETS + 16u, "vai para o disco: sem bytes soltos");

struct CompileJob
{
    Program* program; // nulo: veio de uma receita, ninguém pediu ainda
    std::string source;
    WarmState state;
};

struct Deferred
{
    U64 iova;
    U8* host;
    U32 bytes;
    U8 data[16];
};

struct Refusal
{
    const char* why;
    U64 detail;
    U64 count;
};

struct Rows
{
    Surface::View* view;
    U8* pixels;
    U64 pitch;
    U32 x;
    U32 y;
    U32 width;
    U32 height;
    U32 bands;
    bool write;
    std::atomic<bool> failed;
};
}

static const ClassInfo CLASSES[] = {
    { 0, 0, 0, 0u },
    { GL_R8, GL_RED, GL_UNSIGNED_BYTE, 1u },
    { GL_RG8, GL_RG, GL_UNSIGNED_BYTE, 2u },
    { GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE, 4u },
    { GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, 4u },
    { GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, 8u },
    { GL_RGBA16, GL_RGBA, GL_UNSIGNED_SHORT, 8u },
    { GL_RGBA32F, GL_RGBA, GL_FLOAT, 16u },
    { GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5_REV, 2u },
    { GL_RGBA4, GL_RGBA, GL_UNSIGNED_SHORT_4_4_4_4_REV, 2u },
    { GL_RGB5_A1, GL_RGBA, GL_UNSIGNED_SHORT_1_5_5_5_REV, 2u },
    { GL_DEPTH32F_STENCIL8, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, 8u },
};

static std::once_flag startOnce;
static std::atomic<bool> available{false};
static std::atomic<bool> active{true};
static std::thread device;
static std::thread::id deviceId;
static std::mutex callMutex;
static std::condition_variable callReady;
static std::condition_variable callDone;
static const std::function<void()>* call;
static std::atomic<U32> callsPosted{0u};
static std::atomic<U32> callsFinished{0u};
static bool stopping;

static GpuMetal::Counters counters;
static std::vector<Refusal> refusals;
static U32 refusalLog;
static const GpuMemory::Space* currentSpace;
static U64 spaceId;
static U64 epoch = 1u;
static U64 useClock;
static U32 unflushed;
static bool traceEnabled;
static bool announced;

static std::vector<Surf*> surfaces;
static U64 surfaceBytes;
static std::unordered_map<U64, CachedTexture> textures;
static U64 textureBytes;
static std::unordered_map<U64, std::unique_ptr<Program>> programs;
static std::mutex compileMutex;
static std::condition_variable compileReady;
static std::condition_variable compileDone;
static std::atomic<U64> lastSubmission{0u};
static std::deque<CompileJob> compileJobs;
static std::deque<CompileJob> recipeJobs;                      // só quando não há pedido
static std::unordered_map<std::string, GLuint> warmPrograms;   // pelo texto do shader
static std::vector<GlProgramCache::Recipe> usedRecipes;        // já estavam prontos quando o guest pediu; falta renovar a data
static U32 compilers;
static std::atomic<U64> compilesFinished{0u};
static std::atomic<U64> compileNanos{0u};
static std::map<std::vector<U32>, GLuint> framebuffers;
static std::vector<Deferred> deferred;
static U64 deferredLow = ~0ull;
static U64 deferredHigh;

static GLuint ringBuffer;
static U8* ringMap;
static U64 ringUsed;
static U32 ringSegment;
static GLsync ringFences[RING_SEGMENTS];
static GLuint readBuffer;
static U8* readMap;
static GLuint vertexShader;
static GLuint emptyVertexArray;
static GLuint pointSampler;
static GLuint averageProgram;
static std::vector<U8> staging;

static bool OnDevice()
{
    return std::this_thread::get_id() == deviceId;
}

static bool Refuse(const char* why, U64 detail)
{
    ++counters.refusals;

    for (Refusal& entry : refusals)
    {
        if (entry.why != why || entry.detail != detail) continue;

        ++entry.count;

        return false;
    }

    if (refusals.size() < 256u) refusals.push_back({ why, detail, 1u });

    if (refusalLog < MAX_REFUSALS)
    {
        ++refusalLog;
        LOG_INFO(Log::Category::Device, "gpu gl: software fallback: %s (0x%llx)", why, static_cast<unsigned long long>(detail));
        announced = true;
    }

    return false;
}

static void DeviceLoop()
{
    HostOs::ConfigureThread("gpu-gl", HostOs::ThreadClass::UserInteractive);

    U32 seen = 0u;

    while (true)
    {
        // Entre um draw e o próximo passam microssegundos: vale esperar girando um pouco antes de dormir.
        for (U32 spin = 0; spin < 2000u && callsPosted.load(std::memory_order_acquire) == seen; ++spin) _mm_pause();

        if (callsPosted.load(std::memory_order_acquire) == seen)
        {
            std::unique_lock<std::mutex> lock(callMutex);

            callReady.wait(lock, [&] { return stopping || callsPosted.load(std::memory_order_acquire) != seen; });

            if (stopping) return;
        }

        ++seen;
        (*call)();

        // O registro guarda as linhas por thread, e esta passa a vida dormindo: sem isto elas só saem no fim da rodada.
        if (announced) Log::Flush();
        announced = false;

        {
            std::lock_guard<std::mutex> lock(callMutex);

            callsFinished.store(seen, std::memory_order_release);
        }

        callDone.notify_one();
    }
}

static void Call(const std::function<void()>& work)
{
    if (OnDevice())
    {
        work();

        return;
    }

    static std::mutex callers;
    std::lock_guard<std::mutex> only(callers);
    U32 ticket = 0u;

    {
        std::lock_guard<std::mutex> lock(callMutex);

        call = &work;
        ticket = callsPosted.load(std::memory_order_relaxed) + 1u;
        callsPosted.store(ticket, std::memory_order_release);
    }

    callReady.notify_one();

    for (U32 spin = 0; spin < 2000u && callsFinished.load(std::memory_order_acquire) != ticket; ++spin) _mm_pause();

    if (callsFinished.load(std::memory_order_acquire) == ticket) return;

    std::unique_lock<std::mutex> lock(callMutex);

    callDone.wait(lock, [&] { return callsFinished.load(std::memory_order_acquire) == ticket; });
}

static GLuint Compile(GLenum stage, const char* source, const char* what)
{
    const GLuint shader = glCreateShader(stage);
    GLint ok = 0;

    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);

    if (ok != 0) return shader;

    char text[1024] = {};

    glGetShaderInfoLog(shader, sizeof(text), nullptr, text);
    LOG_WARN(Log::Category::Device, "gpu gl: %s does not compile: %s", what, text);
    glDeleteShader(shader);

    return 0u;
}

static void APIENTRY DebugMessage(GLenum, GLenum type, GLuint, GLenum severity, GLsizei, const GLchar* text, const void*)
{
    if (severity == GL_DEBUG_SEVERITY_NOTIFICATION) return;

    LOG_WARN(Log::Category::Device, "gpu gl: driver message 0x%x: %s", type, text);
}

static void StartCompilers();

static bool Prepare()
{
    char description[256] = {};

    if (!GlApi::Open(description, sizeof(description)))
    {
        LOG_WARN(Log::Category::Device, "gpu gl: no host GPU (%s), the guest is drawn in software", description);

        return false;
    }

    vertexShader = Compile(GL_VERTEX_SHADER, GpuGlsl::VertexSource(), "the vertex shader");

    if (vertexShader == 0u) return false;

    GlProgramCache::Open();

    const GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
    const GLbitfield readFlags = GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;

    glCreateBuffers(1, &ringBuffer);
    glNamedBufferStorage(ringBuffer, static_cast<GLsizeiptr>(RING_SEGMENT_BYTES * RING_SEGMENTS), nullptr, flags);
    ringMap = static_cast<U8*>(glMapNamedBufferRange(ringBuffer, 0, static_cast<GLsizeiptr>(RING_SEGMENT_BYTES * RING_SEGMENTS), flags));
    glCreateBuffers(1, &readBuffer);
    glNamedBufferStorage(readBuffer, static_cast<GLsizeiptr>(READ_BYTES), nullptr, readFlags | GL_CLIENT_STORAGE_BIT);
    readMap = static_cast<U8*>(glMapNamedBufferRange(readBuffer, 0, static_cast<GLsizeiptr>(READ_BYTES), readFlags));

    if (ringMap == nullptr || readMap == nullptr) return false;

    StartCompilers();

    if (compilers == 0u) return false;

    glCreateVertexArrays(1, &emptyVertexArray);
    glBindVertexArray(emptyVertexArray);
    glCreateSamplers(1, &pointSampler);
    glSamplerParameteri(pointSampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
    glSamplerParameteri(pointSampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    for (U32 slot = 0; slot < GpuGlsl::SLOTS; ++slot) glBindSampler(slot, pointSampler);

    if (traceEnabled)
    {
        glEnable(GL_DEBUG_OUTPUT);
        glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
        glDebugMessageCallback(DebugMessage, nullptr);
    }

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glDisable(GL_CULL_FACE);
    glDisable(GL_DITHER);
    glDisable(GL_MULTISAMPLE);
    glEnable(GL_SCISSOR_TEST);

    LOG_INFO(Log::Category::Device, "gpu gl: the guest GPU runs on %s", description);

    return true;
}

static void Start()
{
    const char* backend = std::getenv(GpuMetal::BACKEND_ENV);

    traceEnabled = std::getenv(GpuMetal::TRACE_ENV) != nullptr;

    if (backend != nullptr && std::strcmp(backend, "software") == 0) return;

    device = std::thread(DeviceLoop);
    deviceId = device.get_id();
    Call([] {
        available.store(Prepare());
        announced = true;
    });
    device.detach();
}

static Rect None()
{
    return { 0, 0, -1, -1 };
}

static bool Empty(const Rect& rect)
{
    return rect.x2 < rect.x1 || rect.y2 < rect.y1;
}

static bool Inside(const Rect& inner, const Rect& outer)
{
    return inner.x1 >= outer.x1 && inner.y1 >= outer.y1 && inner.x2 <= outer.x2 && inner.y2 <= outer.y2;
}

static Rect Union(const Rect& a, const Rect& b)
{
    if (Empty(a)) return b;
    if (Empty(b)) return a;

    return { std::min(a.x1, b.x1), std::min(a.y1, b.y1), std::max(a.x2, b.x2), std::max(a.y2, b.y2) };
}

static Rect Overlap(const Rect& a, const Rect& b)
{
    return { std::max(a.x1, b.x1), std::max(a.y1, b.y1), std::min(a.x2, b.x2), std::min(a.y2, b.y2) };
}

static const ClassInfo& Info(Class kind)
{
    return CLASSES[static_cast<U32>(kind)];
}

static Class RenderClass(U32 format)
{
    switch (format)
    {
        case Surface::FMT6_8_UNORM: return Class::R8;
        case Surface::FMT6_8_8_UNORM: return Class::Rg8;
        case Surface::FMT6_8_8_8_8_UNORM:
        case Surface::FMT6_8_8_8_X8_UNORM: return Class::Rgba8;
        case Surface::FMT6_10_10_10_2_UNORM:
        case Surface::FMT6_10_10_10_2_UNORM_DEST: return Class::Rgb10A2;
        case Surface::FMT6_16_16_16_16_FLOAT: return Class::Rgba16F;
        case Surface::FMT6_5_6_5_UNORM: return Class::Rgb565;
        default: return Class::None;
    }
}

static void Fence(U32 segment)
{
    if (ringFences[segment] == nullptr) return;

    glClientWaitSync(ringFences[segment], GL_SYNC_FLUSH_COMMANDS_BIT, 2000000000ull);
    glDeleteSync(ringFences[segment]);
    ringFences[segment] = nullptr;
}

static U64 Reserve(U64 bytes)
{
    const U64 aligned = (std::max<U64>(bytes, 16u) + 255u) & ~255ull;

    if (ringUsed + aligned > RING_SEGMENT_BYTES)
    {
        ringFences[ringSegment] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        ringSegment = (ringSegment + 1u) % RING_SEGMENTS;
        ringUsed = 0u;
        Fence(ringSegment);
    }

    const U64 offset = ringSegment * RING_SEGMENT_BYTES + ringUsed;

    ringUsed += aligned;

    return offset;
}

// O driver junta comandos e só os entrega quando enche; entregar aos poucos deixa a placa trabalhar enquanto o resto é montado.
static void Kick()
{
    if (++unflushed < COMMANDS_PER_FLUSH) return;

    unflushed = 0u;
    glFlush();
}

// Onde vai o tempo de um envio, para o registro dos lentos. Cada Mark dá à fase o tempo desde o anterior.
enum Phase : U32
{
    PHASE_SURFACES,
    PHASE_TEXTURES,
    PHASE_SHADER,
    PHASE_DATA,
    PHASE_DRAW,
    PHASE_CLEAR,
    PHASE_COPY,
    PHASE_COUNT
};

static constexpr const char* PHASE_NAMES[PHASE_COUNT] = { "surfaces", "textures", "shader", "draw data", "gl draw", "clears", "copies" };
static U64 phaseNanos[PHASE_COUNT];
static U64 longestNanos;
static Phase longestPhase;

class Laps
{
public:
    void Mark(Phase phase)
    {
        const U64 now = Clock::HostNanos();
        const U64 spent = now - last;

        phaseNanos[phase] += spent;
        last = now;
        if (spent <= longestNanos) return;

        longestNanos = spent;
        longestPhase = phase;
    }

private:
    U64 last = Clock::HostNanos();
};

static void DropFramebuffers(GLuint texture)
{
    for (auto entry = framebuffers.begin(); entry != framebuffers.end();)
    {
        if (std::find(entry->first.begin() + 1, entry->first.end(), texture) == entry->first.end())
        {
            ++entry;
            continue;
        }

        glDeleteFramebuffers(1, &entry->second);
        entry = framebuffers.erase(entry);
    }
}

static GLuint Framebuffer(const GLuint* colors, U32 count, GLuint depth, U32 layer)
{
    std::vector<U32> key;

    key.push_back(layer);
    for (U32 index = 0; index < count; ++index) key.push_back(colors[index]);
    key.push_back(0x80000000u | count);
    key.push_back(depth);

    const auto found = framebuffers.find(key);

    if (found != framebuffers.end()) return found->second;

    GLuint name = 0;
    GLenum buffers[GpuGlsl::TARGETS] = {};

    glCreateFramebuffers(1, &name);

    for (U32 index = 0; index < count; ++index)
    {
        buffers[index] = colors[index] != 0u ? GL_COLOR_ATTACHMENT0 + index : GL_NONE;

        if (colors[index] != 0u) glNamedFramebufferTextureLayer(name, GL_COLOR_ATTACHMENT0 + index, colors[index], 0, static_cast<GLint>(layer));
    }

    glNamedFramebufferDrawBuffers(name, static_cast<GLsizei>(count), buffers);

    if (depth != 0u) glNamedFramebufferTextureLayer(name, GL_DEPTH_STENCIL_ATTACHMENT, depth, 0, static_cast<GLint>(layer));

    const GLenum status = glCheckNamedFramebufferStatus(name, GL_DRAW_FRAMEBUFFER);

    if (status != GL_FRAMEBUFFER_COMPLETE)
    {
        glDeleteFramebuffers(1, &name);
        Refuse("incomplete framebuffer", status);

        return 0u;
    }

    framebuffers.emplace(key, name);

    return name;
}

static void TransferBand(void* opaque, U32 band)
{
    Rows& rows = *static_cast<Rows*>(opaque);
    const U32 first = rows.y & ~(ROW_ALIGNMENT - 1u);
    const U32 total = (rows.y + rows.height - first + ROW_ALIGNMENT - 1u) / ROW_ALIGNMENT;
    const U32 top = std::max(rows.y, first + total * band / rows.bands * ROW_ALIGNMENT);
    const U32 bottom = std::min(rows.y + rows.height, first + total * (band + 1u) / rows.bands * ROW_ALIGNMENT);

    if (bottom <= top) return;

    Surface::View view = *rows.view;
    U8* pixels = rows.pixels + static_cast<U64>(top - rows.y) * rows.pitch;
    const Types::Status status = rows.write ? Surface::WritePixels(view, rows.x, top, rows.width, bottom - top, pixels, rows.pitch)
                                            : Surface::ReadPixels(view, rows.x, top, rows.width, bottom - top, pixels, rows.pitch);

    if (!Types::IsOk(status)) rows.failed.store(true);
}

// Lê ou escreve um retângulo de uma superfície do guest, em faixas que não dividem um macrobloco, usando os ajudantes de GpuBands.
static bool Transfer(Surface::View& view, bool write, U32 x, U32 y, U32 width, U32 height, U8* pixels, U64 pitch)
{
    if (width == 0u || height == 0u) return true;
    if (write && !Types::IsOk(Surface::BeginWrite(view, x, y, width, height))) return false;

    const U64 bytes = static_cast<U64>(width) * height * view.bytesPerPixel;

    Rows rows;
    rows.view = &view;
    rows.pixels = pixels;
    rows.pitch = pitch;
    rows.x = x;
    rows.y = y;
    rows.width = width;
    rows.height = height;
    rows.write = write;
    rows.bands = bytes < PARALLEL_BYTES ? 1u : std::min(GpuBands::Count() * 2u, height / ROW_ALIGNMENT + 1u);
    rows.failed.store(false);

    if (rows.bands > 1u) GpuBands::Run(rows.bands, TransferBand, &rows);
    else TransferBand(&rows, 0u);

    return !rows.failed.load();
}

static U64 MixDigest(U64 hash, U64 value)
{
    hash = (hash ^ value) * 0x9FB21C651E98DF25ull;

    return hash ^ (hash >> 32);
}

static U64 PageDigest(const U8* bytes, U64 length)
{
    __m128i a = _mm_set1_epi64x(0x1B873593CC9E2D51ll);
    __m128i b = _mm_set1_epi64x(0x38495AB5A54FF53All);
    __m128i c = _mm_set1_epi64x(0x510E527F9B05688Cll);
    __m128i d = _mm_set1_epi64x(0x1F83D9AB5BE0CD19ll);
    const __m128i key = _mm_set_epi64x(0x7C01812CF721AD1Cll, 0x5BE0CD19137E2179ll);
    const auto mix = [&](__m128i state, const U8* at, __m128i salt) {
        const __m128i data = _mm_loadu_si128(reinterpret_cast<const __m128i*>(at));
        const __m128i keyed = _mm_xor_si128(data, _mm_add_epi64(salt, state));

        return _mm_add_epi64(_mm_add_epi64(_mm_mul_epu32(keyed, _mm_srli_epi64(keyed, 32)), _mm_shuffle_epi32(data, 0x4E)),
                             _mm_xor_si128(state, _mm_srli_epi64(state, 29)));
    };
    U64 offset = 0;

    for (; offset + 64u <= length; offset += 64u)
    {
        a = mix(a, bytes + offset, key);
        b = mix(b, bytes + offset + 16u, key);
        c = mix(c, bytes + offset + 32u, key);
        d = mix(d, bytes + offset + 48u, key);
    }

    U64 parts[8];

    _mm_storeu_si128(reinterpret_cast<__m128i*>(parts), a);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(parts + 2), b);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(parts + 4), c);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(parts + 6), d);

    U64 hash = length;

    for (const U64 part : parts) hash = MixDigest(hash, part);

    for (; offset < length; ++offset) hash = MixDigest(hash, bytes[offset]);

    return hash;
}

namespace
{
struct DigestWork
{
    const GpuMemory::Space* space;
    U64 first;
    U64 last;
    U64 chunk;
    std::vector<U64> results;
};
}

static void DigestBand(void* opaque, U32 band)
{
    DigestWork& work = *static_cast<DigestWork*>(opaque);
    const U64 end = std::min(work.last, (work.first & ~(work.chunk - 1u)) + (band + 1u) * work.chunk);
    U64 at = band == 0u ? work.first : (work.first & ~(work.chunk - 1u)) + band * work.chunk;
    U64 hash = band;

    while (at < end)
    {
        const U64 page = at & ~GpuMemory::PAGE_OFFSET_MASK;
        const U64 length = std::min(end, page + GpuMemory::PAGE_BYTES) - at;
        const U8* host = work.space->page(work.space->opaque, page, false);

        // Uma página sem mapa (a sobra do alinhamento) não impede a comparação; se for de verdade, a carga da imagem é que falha.
        hash = MixDigest(hash, host != nullptr ? PageDigest(host + (at - page), length) : page);
        at += length;
    }

    work.results[band] = hash;
}

static void Digest(U64 address, U64 bytes, U64& hash)
{
    DigestWork work;

    work.space = currentSpace;
    work.first = address;
    work.last = address + bytes;
    work.chunk = 128ull << 10;

    const U32 bands = static_cast<U32>((work.last - (work.first & ~(work.chunk - 1u)) + work.chunk - 1u) / work.chunk);

    work.results.assign(bands, 0u);

    if (bytes >= PARALLEL_BYTES * 2u) GpuBands::Run(bands, DigestBand, &work);
    else for (U32 band = 0; band < bands; ++band) DigestBand(&work, band);

    for (const U64 part : work.results) hash = MixDigest(hash, part);
}

static U64 FlagBytes(const Surface::Desc& desc, U64& address)
{
    Surface::FlagPlane plane = {};

    if (!desc.ubwc || !Types::IsOk(Surface::ExpectedFlagPlane(desc, plane))) return 0u;

    address = plane.address;

    return plane.bytes;
}

static U64 AlignedRows(const Surface::Desc& desc, U32 rows)
{
    if (desc.tileMode == Surface::TILE6_LINEAR) return rows;

    const U64 alignment = Surface::MacrotileRows(desc.format);

    return (rows + alignment - 1u) / alignment * alignment;
}

static U64 SurfaceDigest(const Surf& surface)
{
    U64 hash = 0x51ED270Bull;
    const U64 first = static_cast<U64>(surface.valid.y1) & ~static_cast<U64>(ROW_ALIGNMENT - 1u);
    const U64 last = AlignedRows(surface.desc, static_cast<U32>(surface.valid.y2 + 1));
    U64 flags = 0;
    const U64 flagBytes = FlagBytes(surface.desc, flags);

    Digest(surface.address + first * surface.pitch, (last - first) * surface.pitch, hash);
    if (flagBytes != 0u) Digest(flags, flagBytes, hash);

    return hash;
}

static void Range(const Surf& surface, U64& first, U64& last)
{
    first = surface.address;
    last = surface.address + AlignedRows(surface.desc, surface.height) * surface.pitch;
}

static void InvalidateTextures(U64 first, U64 last)
{
    for (auto& entry : textures)
    {
        if (entry.second.epoch == epoch && entry.second.first < last && first < entry.second.last) entry.second.epoch = 0u;
    }
}

static void DeleteSurface(Surf* surface)
{
    DropFramebuffers(surface->texture);
    glDeleteTextures(1, &surface->texture);
    surfaceBytes -= static_cast<U64>(surface->width) * surface->height * surface->samples * Info(surface->kind).bytes;
    surfaces.erase(std::find(surfaces.begin(), surfaces.end(), surface));
    delete surface;
}

static bool OpenView(const Surf& surface, Surface::View& view)
{
    GpuSurface::Target target;

    target.desc = surface.desc;
    target.gmem = surface.gmem;

    return GpuSurface::Open(target, *currentSpace, view, "host gpu surface");
}

static void PackDepth(const Surf& surface, const U8* source, U8* pixels, U64 count)
{
    for (U64 index = 0; index < count; ++index)
    {
        float depth = 0.0f;
        U32 stencil = 0u;

        std::memcpy(&depth, source + index * 8u, 4u);
        std::memcpy(&stencil, source + index * 8u + 4u, 4u);

        if (surface.desc.format == GpuRegs::FMT6_16_UNORM)
        {
            const Types::U16 value = static_cast<Types::U16>(static_cast<U32>(depth * 65536.0f + 0.5f));

            std::memcpy(pixels + index * 2u, &value, 2u);
        }
        else if (surface.desc.format == GpuRegs::FMT6_32_FLOAT) std::memcpy(pixels + index * 4u, &depth, 4u);
        else
        {
            const U32 value = static_cast<U32>(static_cast<double>(depth) * 16777216.0 + 0.5) | (stencil << 24);

            std::memcpy(pixels + index * 4u, &value, 4u);
        }
    }
}

static void UnpackDepth(const Surf& surface, const U8* pixels, U8* destination, U64 count)
{
    for (U64 index = 0; index < count; ++index)
    {
        float depth = 0.0f;
        U32 stencil = 0u;

        if (surface.desc.format == GpuRegs::FMT6_16_UNORM)
        {
            Types::U16 value = 0;

            std::memcpy(&value, pixels + index * 2u, 2u);
            depth = static_cast<float>(value) / 65536.0f;
        }
        else if (surface.desc.format == GpuRegs::FMT6_32_FLOAT) std::memcpy(&depth, pixels + index * 4u, 4u);
        else
        {
            U32 value = 0;

            std::memcpy(&value, pixels + index * 4u, 4u);
            depth = static_cast<float>(value & 0xFFFFFFu) / 16777216.0f;
            stencil = value >> 24;
        }

        std::memcpy(destination + index * 8u, &depth, 4u);
        std::memcpy(destination + index * 8u + 4u, &stencil, 4u);
    }
}

// Leva um retângulo da memória do guest para uma textura, sem conversão. Os pixels saem dos ladrilhos direto para o buffer mapeado que a
// placa lê, em fatias, sem cópia intermediária.
static bool UploadRect(Surface::View& view, const ClassInfo& info, GLuint texture, U32 level, U32 layer, U32 x, U32 y, U32 width, U32 height)
{
    const U64 pitch = (static_cast<U64>(width) * info.bytes + 63u) & ~63ull;
    const U32 slice = static_cast<U32>(std::max<U64>(UPLOAD_SLICE_BYTES / pitch, ROW_ALIGNMENT)) & ~(ROW_ALIGNMENT - 1u);
    bool uploaded = true;

    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, ringBuffer);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(pitch / info.bytes));

    for (U32 top = y; top < y + height && uploaded;)
    {
        const U32 bottom = std::min(y + height, (top & ~(ROW_ALIGNMENT - 1u)) + slice);
        const U64 offset = Reserve(pitch * (bottom - top));

        uploaded = Transfer(view, false, x, top, width, bottom - top, ringMap + offset, pitch);

        if (uploaded)
        {
            glTextureSubImage3D(texture, static_cast<GLint>(level), static_cast<GLint>(x), static_cast<GLint>(top), static_cast<GLint>(layer),
                                static_cast<GLsizei>(width), static_cast<GLsizei>(bottom - top), 1, info.format, info.type,
                                reinterpret_cast<const void*>(static_cast<std::uintptr_t>(offset)));
        }

        top = bottom;
    }

    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);

    return uploaded;
}

static bool LoadRect(Surf& surface, const Rect& rect)
{
    if (Empty(rect)) return true;

    Surface::View view;

    if (!OpenView(surface, view)) return false;

    const ClassInfo& info = Info(surface.kind);
    const U32 samples = surface.samples;
    const U32 width = static_cast<U32>(rect.x2 - rect.x1 + 1);
    const U32 height = static_cast<U32>(rect.y2 - rect.y1 + 1);
    const U64 pitch = static_cast<U64>(width) * samples * view.bytesPerPixel;
    const U64 start = Clock::HostNanos();
    const U64 guestBytes = pitch * height;
    const U64 count = static_cast<U64>(width) * height * samples;

    if (samples == 1u && surface.kind != Class::DepthStencil)
    {
        const bool loaded = UploadRect(view, info, surface.texture, 0u, 0u, static_cast<U32>(rect.x1), static_cast<U32>(rect.y1), width, height);

        ++counters.copies;
        counters.decodeNanos += Clock::HostNanos() - start;

        return loaded;
    }

    staging.resize(guestBytes + count * info.bytes * 2u);

    if (!Transfer(view, false, static_cast<U32>(rect.x1) * samples, static_cast<U32>(rect.y1), width * samples, height, staging.data(), pitch)) return false;

    U8* wide = staging.data() + guestBytes;
    U8* split = wide + count * info.bytes;
    const U64 plane = static_cast<U64>(width) * height;

    if (surface.kind == Class::DepthStencil) UnpackDepth(surface, staging.data(), wide, count);
    else std::memcpy(wide, staging.data(), guestBytes);

    for (U64 index = 0; index < plane; ++index)
    {
        for (U32 sample = 0; sample < samples; ++sample)
        {
            std::memcpy(split + (sample * plane + index) * info.bytes, wide + (index * samples + sample) * info.bytes, info.bytes);
        }
    }

    glTextureSubImage3D(surface.texture, 0, rect.x1, rect.y1, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height), static_cast<GLsizei>(samples),
                        info.format, info.type, split);
    ++counters.copies;
    counters.decodeNanos += Clock::HostNanos() - start;

    return true;
}

static void ReadRect(const Surf& surface, const Rect& rect, U64 offset)
{
    const ClassInfo& info = Info(surface.kind);
    const GLsizei width = rect.x2 - rect.x1 + 1;
    const GLsizei height = rect.y2 - rect.y1 + 1;

    glBindBuffer(GL_PIXEL_PACK_BUFFER, readBuffer);
    glGetTextureSubImage(surface.texture, 0, rect.x1, rect.y1, 0, width, height, static_cast<GLsizei>(surface.samples), info.format, info.type,
                         static_cast<GLsizei>(READ_BYTES - offset), reinterpret_cast<void*>(static_cast<std::uintptr_t>(offset)));
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
}

static U64 ReadSize(const Surf& surface, const Rect& rect)
{
    return static_cast<U64>(rect.x2 - rect.x1 + 1) * static_cast<U64>(rect.y2 - rect.y1 + 1) * surface.samples * Info(surface.kind).bytes;
}

// Os pixels já estão na memória do host: grava na superfície do guest e refaz o resumo.
static bool StoreRect(Surf& surface, const Rect& rect, U8* pixels)
{
    Surface::View view;
    const ClassInfo& info = Info(surface.kind);
    const U32 samples = surface.samples;
    const U32 width = static_cast<U32>(rect.x2 - rect.x1 + 1);
    const U32 height = static_cast<U32>(rect.y2 - rect.y1 + 1);
    const U64 plane = static_cast<U64>(width) * height;

    if (!OpenView(surface, view)) return false;

    const U64 pitch = static_cast<U64>(width) * samples * view.bytesPerPixel;

    if (samples != 1u || surface.kind == Class::DepthStencil)
    {
        const U64 count = plane * samples;
        std::vector<U8> joined(count * info.bytes);
        std::vector<U8> packed(count * view.bytesPerPixel);

        for (U64 index = 0; index < plane; ++index)
        {
            for (U32 sample = 0; sample < samples; ++sample)
            {
                std::memcpy(joined.data() + (index * samples + sample) * info.bytes, pixels + (sample * plane + index) * info.bytes, info.bytes);
            }
        }

        if (surface.kind == Class::DepthStencil) PackDepth(surface, joined.data(), packed.data(), count);
        else packed.swap(joined);

        return Transfer(view, true, static_cast<U32>(rect.x1) * samples, static_cast<U32>(rect.y1), width * samples, height, packed.data(), pitch);
    }

    return Transfer(view, true, static_cast<U32>(rect.x1), static_cast<U32>(rect.y1), width, height, pixels, pitch);
}

static bool StoreSolid(Surf& surface, const Rect& rect)
{
    Surface::View view;
    const U32 bytes = Info(surface.kind).bytes;
    const U32 width = static_cast<U32>(rect.x2 - rect.x1 + 1) * surface.samples;
    std::vector<U8> row(static_cast<std::size_t>(width) * bytes);

    if (!OpenView(surface, view)) return false;

    for (U32 column = 0; column < width; ++column) std::memcpy(row.data() + column * bytes, surface.solidBytes, bytes);

    return Transfer(view, true, static_cast<U32>(rect.x1) * surface.samples, static_cast<U32>(rect.y1), width, static_cast<U32>(rect.y2 - rect.y1 + 1),
                    row.data(), 0u);
}

// Os bytes desta superfície mudaram: nem as texturas nem as outras leituras do mesmo trecho valem mais.
static void Supersede(const Surf& surface)
{
    U64 first = 0;
    U64 last = 0;

    Range(surface, first, last);
    InvalidateTextures(first, last);

    for (Surf* other : surfaces)
    {
        U64 otherFirst = 0;
        U64 otherLast = 0;

        if (other == &surface || other->space != surface.space || Empty(other->valid)) continue;

        Range(*other, otherFirst, otherLast);

        if (otherFirst < last && first < otherLast) other->valid = None();
    }
}

static void Settled(Surf& surface)
{
    surface.dirty = None();
    surface.solid = false;
    surface.digestKnown = false;
    Supersede(surface);
}

// Espera a placa terminar tudo o que foi pedido. Se ela não responde (o Windows reinicia o driver depois de um travamento), o contexto não
// volta: daqui em diante o guest é desenhado por software. O que só estava na placa se perde, e o próximo quadro o refaz.
static bool AwaitDevice()
{
    const GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    GLenum result = GL_TIMEOUT_EXPIRED;

    for (U32 attempt = 0; attempt < DEVICE_WAIT_SECONDS && result == GL_TIMEOUT_EXPIRED; ++attempt)
    {
        result = fence != nullptr ? glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ull) : GL_WAIT_FAILED;
    }

    if (fence != nullptr) glDeleteSync(fence);
    if (result == GL_ALREADY_SIGNALED || result == GL_CONDITION_SATISFIED) return true;

    available.store(false);
    announced = true;
    LOG_WARN(Log::Category::Device, "gpu gl: the host GPU stopped answering (0x%x), the guest is drawn in software from now on", result);

    return false;
}

// Leva à RAM do guest o que foi desenhado nas superfícies escolhidas. As leituras da placa são pedidas juntas e esperadas uma vez.
static void WriteBack(const std::vector<Surf*>& chosen)
{
    std::size_t next = 0;

    while (next < chosen.size())
    {
        std::vector<std::pair<Surf*, U64>> batch;
        U64 used = 0;

        for (; next < chosen.size(); ++next)
        {
            Surf& surface = *chosen[next];

            if (Empty(surface.dirty)) continue;

            if (surface.solid)
            {
                if (!StoreSolid(surface, surface.dirty)) Refuse("write-back of a cleared surface", surface.address);
                Settled(surface);

                continue;
            }

            const U64 bytes = (ReadSize(surface, surface.dirty) + 255u) & ~255ull;

            if (used + bytes > READ_BYTES) break;

            ReadRect(surface, surface.dirty, used);
            batch.emplace_back(&surface, used);
            used += bytes;
        }

        if (batch.empty())
        {
            if (next < chosen.size()) ++next; // maior que a área de leitura inteira: não acontece com 128 MiB

            continue;
        }

        const U64 start = Clock::HostNanos();

        if (!AwaitDevice()) return;

        ++counters.flushes;
        counters.waitNanos += Clock::HostNanos() - start;

        for (const auto& entry : batch)
        {
            if (!StoreRect(*entry.first, entry.first->dirty, readMap + entry.second)) Refuse("write-back", entry.first->address);
            Settled(*entry.first);
        }

        counters.encodeNanos += Clock::HostNanos() - start;
    }
}

static void ApplyDeferred()
{
    for (const Deferred& write : deferred) std::memcpy(write.host, write.data, write.bytes);

    if (!deferred.empty()) InvalidateTextures(deferredLow, deferredHigh);

    deferred.clear();
    deferredLow = ~0ull;
    deferredHigh = 0u;
}

static void WriteBackSystem()
{
    std::vector<Surf*> chosen;

    for (Surf* surface : surfaces)
    {
        if (!surface->gmem && surface->space == spaceId && !Empty(surface->dirty)) chosen.push_back(surface);
    }

    if (!chosen.empty()) WriteBack(chosen);

    // O resumo diz, no próximo envio, se a CPU do guest mexeu na superfície enquanto isso.
    for (Surf* surface : surfaces)
    {
        if (surface->gmem || surface->space != spaceId || surface->digestKnown || !surface->reused || Empty(surface->valid)) continue;

        surface->digest = SurfaceDigest(*surface);
        surface->digestKnown = true;
    }

    ApplyDeferred();
}

static void SettleOverlaps(U64 first, U64 last, const Surf* except)
{
    std::vector<Surf*> chosen;

    for (Surf* surface : surfaces)
    {
        if (surface == except || (!surface->gmem && surface->space != spaceId) || Empty(surface->dirty)) continue;

        U64 surfaceFirst = 0;
        U64 surfaceLast = 0;

        Range(*surface, surfaceFirst, surfaceLast);

        if (surfaceFirst < last && first < surfaceLast) chosen.push_back(surface);
    }

    if (!chosen.empty()) WriteBack(chosen);
}

static void Trim()
{
    while (surfaceBytes > SURFACE_BUDGET)
    {
        Surf* oldest = nullptr;

        for (Surf* surface : surfaces)
        {
            if (Empty(surface->dirty) && (oldest == nullptr || surface->used < oldest->used)) oldest = surface;
        }

        if (oldest == nullptr || oldest->used == useClock) break;

        DeleteSurface(oldest);
    }

    while (textureBytes > TEXTURE_BUDGET)
    {
        auto oldest = textures.end();

        for (auto entry = textures.begin(); entry != textures.end(); ++entry)
        {
            if (oldest == textures.end() || entry->second.used < oldest->second.used) oldest = entry;
        }

        if (oldest == textures.end() || oldest->second.used == useClock) break;

        glDeleteTextures(1, &oldest->second.texture);
        textureBytes -= oldest->second.bytes;
        textures.erase(oldest);
    }
}

static GLuint NewTexture(GLenum internal, U32 width, U32 height, U32 layers, U32 levels)
{
    GLuint texture = 0;

    glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &texture);
    glTextureStorage3D(texture, static_cast<GLsizei>(levels), internal, static_cast<GLsizei>(width), static_cast<GLsizei>(height),
                       static_cast<GLsizei>(layers));

    return texture;
}

// Acha ou cria a superfície da placa para uma do guest. "samples" conta as amostras por pixel; a descrição tem a largura já
// multiplicada por elas, como a GMEM guarda.
static Surf* SurfaceFor(const Surface::Desc& desc, bool gmem, U32 samples, Class kind)
{
    const U64 space = gmem ? 0u : spaceId;
    const U32 bytes = Surface::BytesPerPixel(desc.format);

    if (bytes == 0u || desc.pitch < bytes * samples) return nullptr;

    const U32 width = std::min(desc.pitch / bytes, Surface::MAX_DIMENSION) / samples;
    Surf* found = nullptr;

    for (Surf* surface : surfaces)
    {
        if (surface->space != space || surface->address != desc.address || surface->pitch != desc.pitch || surface->tileMode != desc.tileMode ||
            surface->ubwc != desc.ubwc || surface->gmem != gmem || surface->samples != samples || surface->kind != kind || surface->width != width)
        {
            continue;
        }

        found = surface;
        break;
    }

    if (found != nullptr && found->height >= desc.height)
    {
        found->used = ++useClock;

        return found;
    }

    if (width == 0u || desc.height == 0u || width > Surface::MAX_DIMENSION || desc.height > Surface::MAX_DIMENSION) return nullptr;

    Trim();

    Surf* surface = new Surf();

    surface->space = space;
    surface->address = desc.address;
    surface->pitch = desc.pitch;
    surface->tileMode = desc.tileMode;
    surface->ubwc = desc.ubwc;
    surface->gmem = gmem;
    surface->samples = samples;
    surface->kind = kind;
    surface->desc = desc;
    surface->desc.width = width * samples;
    surface->desc.samples = 1u;
    surface->desc.swap = Surface::SWAP_WZYX;
    surface->width = width;
    surface->height = desc.height;
    surface->texture = NewTexture(Info(kind).internal, width, desc.height, samples, 1u);
    surface->valid = None();
    surface->dirty = None();
    surface->solid = false;
    surface->epoch = epoch;
    surface->digest = 0u;
    surface->digestKnown = false;
    surface->reused = false;
    surface->used = ++useClock;

    if (found != nullptr)
    {
        // A mesma superfície com mais linhas: aproveita o que já está na placa.
        glCopyImageSubData(found->texture, GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, surface->texture, GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0,
                           static_cast<GLsizei>(width), static_cast<GLsizei>(found->height), static_cast<GLsizei>(samples));
        surface->valid = found->valid;
        surface->dirty = found->dirty;
        surface->solid = found->solid;
        std::memcpy(surface->solidBytes, found->solidBytes, sizeof(surface->solidBytes));
        surface->epoch = found->epoch;
        surface->digest = found->digest;
        surface->digestKnown = found->digestKnown && !found->ubwc;
        surface->reused = found->reused;
        found->dirty = None();
        DeleteSurface(found);
    }

    surfaces.push_back(surface);
    surfaceBytes += static_cast<U64>(width) * desc.height * samples * Info(kind).bytes;

    return surface;
}

// Garante que a placa tem o conteúdo atual do retângulo. "overwrite": tudo ali será coberto, então nada precisa ser carregado.
static bool Ensure(Surf& surface, Rect rect, bool overwrite)
{
    rect = Overlap(rect, { 0, 0, static_cast<I32>(surface.width) - 1, static_cast<I32>(surface.height) - 1 });

    if (Empty(rect)) return true;

    U64 first = 0;
    U64 last = 0;

    // Outra leitura dos mesmos bytes (formato ou passo diferente) tem de chegar à RAM antes de esta ser carregada ou escrita.
    Range(surface, first, last);
    SettleOverlaps(first, last, &surface);

    if (!surface.gmem && surface.epoch != epoch)
    {
        if (!Empty(surface.valid) && Empty(surface.dirty))
        {
            // Quem cobre tudo não precisa do que havia; quem desenha por cima precisa, e a CPU do guest pode ter mexido.
            if (!overwrite) surface.reused = true;
            if (overwrite || !surface.digestKnown || SurfaceDigest(surface) != surface.digest) surface.valid = None();
        }

        surface.epoch = epoch;
    }

    if (Inside(rect, surface.valid)) return true;

    const Rect before = surface.valid;
    Rect wanted = Union(before, rect);

    if (!overwrite)
    {
        // Superfícies grandes costumam ser redesenhadas por partes: carrega de uma vez faixas alinhadas.
        wanted.x1 = 0;
        wanted.x2 = static_cast<I32>(surface.width) - 1;
        wanted.y1 &= ~static_cast<I32>(ROW_ALIGNMENT - 1u);
        wanted.y2 = std::min(static_cast<I32>(surface.height) - 1, wanted.y2 | static_cast<I32>(ROW_ALIGNMENT - 1u));
    }

    const Rect done = overwrite ? Union(before, rect) : before;

    if (overwrite && (Empty(before) || (rect.x1 <= before.x1 && rect.x2 >= before.x2 && rect.y1 <= before.y2 + 1 && rect.y2 >= before.y1 - 1) ||
                      (rect.y1 <= before.y1 && rect.y2 >= before.y2 && rect.x1 <= before.x2 + 1 && rect.x2 >= before.x1 - 1)))
    {
        surface.valid = done;
        surface.digestKnown = false;

        return true;
    }

    bool loaded = true;

    if (Empty(before)) loaded = LoadRect(surface, wanted);
    else
    {
        loaded = LoadRect(surface, { wanted.x1, wanted.y1, wanted.x2, before.y1 - 1 }) && LoadRect(surface, { wanted.x1, before.y2 + 1, wanted.x2, wanted.y2 }) &&
                 LoadRect(surface, { wanted.x1, before.y1, before.x1 - 1, before.y2 }) && LoadRect(surface, { before.x2 + 1, before.y1, wanted.x2, before.y2 });
    }

    if (!loaded) return Refuse("surface load", surface.address);

    surface.valid = wanted;
    surface.digestKnown = false;

    return true;
}

static void MarkDirty(Surf& surface, const Rect& rect)
{
    surface.dirty = Union(surface.dirty, rect);
    surface.solid = false;
    surface.digestKnown = false;
    Supersede(surface);
}

static U32 Swizzle(const GpuTexture::Descriptor& descriptor, bool swapped)
{
    U32 packed = 0u;

    for (U32 component = 0; component < 4u; ++component)
    {
        U32 from = descriptor.swizzle[component];

        if (from < 4u && descriptor.desc.format == Surface::FMT6_A8_UNORM) from = from == 3u ? 0u : GpuTexture::SWIZZLE_ZERO;
        else if (from < 4u && swapped && Surface::ComponentCount(descriptor.desc.format) >= 3u) from = Surface::SwapSource(descriptor.desc.swap, from);
        else if (from > GpuTexture::SWIZZLE_ONE) from = GpuTexture::SWIZZLE_ZERO;

        packed |= from << (3u * component);
    }

    return packed;
}

static void HashLevels(const GpuTexture::Bound& bound, U64& hash, U64& first, U64& last)
{
    hash = 0xA0761D64ull;
    first = ~0ull;
    last = 0u;

    const auto include = [&](U64 address, U64 bytes) {
        first = std::min(first, address);
        last = std::max(last, address + bytes);
        Digest(address, bytes, hash);
    };

    for (U32 layer = 0; layer < bound.layers; ++layer)
    {
        for (U32 level = 0; level < bound.levelCount; ++level)
        {
            Surface::Desc desc = bound.levels[level].view.desc;

            desc.address += layer * bound.descriptor.arrayPitch;
            if (desc.ubwc) desc.flagAddress += layer * bound.descriptor.flagArrayPitch;

            U64 flags = 0;
            const U64 flagBytes = FlagBytes(desc, flags);

            // A última linha de uma imagem linear pode não ter o passo inteiro mapeado.
            const U64 bytes = desc.tileMode == Surface::TILE6_LINEAR
                                  ? static_cast<U64>(desc.height - 1u) * desc.pitch + static_cast<U64>(desc.width) * bound.levels[level].view.bytesPerPixel
                                  : AlignedRows(desc, desc.height) * desc.pitch;

            include(desc.address, bytes);
            if (flagBytes != 0u) include(flags, flagBytes);
        }
    }

    if (bound.planar)
    {
        const Surface::Desc& desc = bound.chroma.desc;

        include(desc.address, static_cast<U64>(desc.height - 1u) * desc.pitch + static_cast<U64>(desc.width) * bound.chroma.bytesPerPixel);
    }
}

namespace
{
struct DecodeWork
{
    const U8* source;
    U8* destination;
    U32 format;
    U32 bytes;
    U32 blockWidth;
    U32 blockHeight;
    U32 blocks;
    U32 rows;
    U32 width;
    U32 height;
    U32 bands;
    bool srgb;
};
}

static void DecodeAstcBand(void* opaque, U32 band)
{
    const DecodeWork& work = *static_cast<const DecodeWork*>(opaque);
    Types::U16 texels[Astc::MAX_TEXELS][4];

    for (U32 row = work.rows * band / work.bands; row < work.rows * (band + 1u) / work.bands; ++row)
    {
        for (U32 column = 0; column < work.blocks; ++column)
        {
            Astc::DecodeBlock(work.source + (static_cast<U64>(row) * work.blocks + column) * Astc::BLOCK_BYTES, work.blockWidth, work.blockHeight, work.srgb,
                              texels);

            for (U32 y = 0; y < work.blockHeight && row * work.blockHeight + y < work.height; ++y)
            {
                for (U32 x = 0; x < work.blockWidth && column * work.blockWidth + x < work.width; ++x)
                {
                    Types::U16* out = reinterpret_cast<Types::U16*>(work.destination) +
                                      (static_cast<U64>(row * work.blockHeight + y) * work.width + column * work.blockWidth + x) * 4u;

                    for (U32 component = 0; component < 4u; ++component)
                    {
                        const Types::U16 value = texels[y * work.blockWidth + x][component];

                        out[component] = work.srgb ? static_cast<Types::U16>((value >> 8) * 257u) : value;
                    }
                }
            }
        }
    }
}

static void UnpackBand(void* opaque, U32 band)
{
    const DecodeWork& work = *static_cast<const DecodeWork*>(opaque);

    for (U64 index = static_cast<U64>(work.width) * (work.height * band / work.bands); index < static_cast<U64>(work.width) * (work.height * (band + 1u) / work.bands);
         ++index)
    {
        Surface::Texel texel = {};

        Surface::UnpackColor(work.format, work.source + index * work.bytes, texel);
        std::memcpy(work.destination + index * 16u, texel.rgba, 16u);
    }
}

static void RunDecode(DecodeWork& work, GpuBands::Job job, U32 units)
{
    work.bands = static_cast<U64>(work.width) * work.height < 16384u ? 1u : std::min(GpuBands::Count() * 2u, std::max(units, 1u));

    if (work.bands > 1u) GpuBands::Run(work.bands, job, &work);
    else job(&work, 0u);
}

static Class TextureClass(const GpuTexture::Bound& bound)
{
    if (bound.compressed) return Class::Rgba16;
    if (bound.planar) return Class::Rgba8;

    switch (bound.descriptor.desc.format)
    {
        case Surface::FMT6_A8_UNORM: return Class::R8;
        case Surface::FMT6_16_16_16_16_UNORM: return Class::Rgba16;
        case Surface::FMT6_4_4_4_4_UNORM: return Class::Rgba4;
        case Surface::FMT6_5_5_5_1_UNORM: return Class::Rgb5A1;
        default: break;
    }

    const Class direct = RenderClass(bound.descriptor.desc.format);

    return direct != Class::None ? direct : Class::Rgba32F;
}

static bool UploadLevel(GpuTexture::Bound& bound, Class kind, GLuint texture, U32 level, U32 layer)
{
    static std::vector<U8> raw;
    static std::vector<U8> decoded;

    Surface::View view = bound.levels[level].view;

    view.desc.address += layer * bound.descriptor.arrayPitch;
    if (view.desc.ubwc) view.desc.flagAddress += layer * bound.descriptor.flagArrayPitch;

    const ClassInfo& info = Info(kind);
    const U32 width = bound.levels[level].width;
    const U32 height = bound.levels[level].height;
    const U64 pitch = static_cast<U64>(view.desc.width) * view.bytesPerPixel;

    if (!bound.planar && !bound.compressed && kind != Class::Rgba32F) return UploadRect(view, info, texture, level, layer, 0u, 0u, width, height);

    raw.resize(pitch * view.desc.height);

    if (!Transfer(view, false, 0u, 0u, view.desc.width, view.desc.height, raw.data(), pitch)) return false;

    if (bound.planar)
    {
        Surface::View chroma = bound.chroma;
        std::vector<U8> colors(static_cast<std::size_t>(chroma.desc.width) * chroma.desc.height * 2u);

        if (!Transfer(chroma, false, 0u, 0u, chroma.desc.width, chroma.desc.height, colors.data(), chroma.desc.width * 2ull)) return false;

        decoded.resize(static_cast<std::size_t>(width) * height * 4u);

        for (U32 y = 0; y < height; ++y)
        {
            for (U32 x = 0; x < width; ++x)
            {
                U8* out = decoded.data() + (static_cast<std::size_t>(y) * width + x) * 4u;
                const U8* color = colors.data() + (static_cast<std::size_t>(y / 2u) * chroma.desc.width + x / 2u) * 2u;

                out[0] = raw[static_cast<std::size_t>(y) * pitch + x];
                out[1] = color[0];
                out[2] = color[1];
                out[3] = 255u;
            }
        }

    }
    else
    {
        DecodeWork work = {};

        decoded.resize(static_cast<std::size_t>(width) * height * info.bytes);
        work.source = raw.data();
        work.destination = decoded.data();
        work.format = bound.descriptor.desc.format;
        work.bytes = view.bytesPerPixel;
        work.blockWidth = bound.blockWidth;
        work.blockHeight = bound.blockHeight;
        work.blocks = view.desc.width;
        work.rows = view.desc.height;
        work.width = width;
        work.height = height;
        work.srgb = bound.descriptor.srgb;
        RunDecode(work, bound.compressed ? DecodeAstcBand : UnpackBand, bound.compressed ? work.rows : height);
    }

    glTextureSubImage3D(texture, static_cast<GLint>(level), 0, 0, static_cast<GLint>(layer), static_cast<GLsizei>(width), static_cast<GLsizei>(height), 1,
                        info.format, info.type, decoded.data());

    return true;
}

static void DescribeTexture(TextureUse& use, U32 width, U32 height, U32 layers, U32 levels, U32 shape, I32 windowX, I32 windowY)
{
    U32 (&words)[8] = use.words;

    use.shape = shape | GpuGlsl::TEXTURE_USED | (levels > 1u ? GpuGlsl::TEXTURE_LEVELS : 0u) | (layers > 1u ? GpuGlsl::TEXTURE_LAYERS : 0u);
    words[0] = width;
    words[1] = height;
    words[2] = layers;
    words[3] = levels;
    words[4] = static_cast<U32>(windowX);
    words[5] = static_cast<U32>(windowY);
    words[6] = 0u;
    words[7] = 0u;
}

// A textura é uma superfície que está na placa: usa direto, sem passar pela RAM.
static bool RenderedTexture(const GpuTexture::Bound& bound, TextureUse& use, bool& refused)
{
    const Surface::Desc& desc = bound.view.desc;
    const Class kind = RenderClass(bound.descriptor.desc.format);

    refused = false;

    if (bound.planar || bound.compressed || bound.levelCount != 1u || bound.layers != 1u) return false;

    for (Surf* surface : surfaces)
    {
        const bool same = surface->space == (bound.gmem ? 0u : spaceId) && surface->address == desc.address && surface->pitch == desc.pitch &&
                          surface->tileMode == desc.tileMode && surface->ubwc == desc.ubwc && surface->gmem == bound.gmem && surface->samples == 1u &&
                          surface->kind == kind && surface->width >= desc.width;

        if (!same || surface->height < std::min(desc.height, bound.descriptor.desc.height)) continue;
        if (Empty(surface->dirty) && surface->epoch != epoch) continue; // parada desde outro envio: quem decide é o resumo da textura

        const U32 height = std::min(surface->height, bound.gmem ? surface->height : desc.height);

        if (!Ensure(*surface, { 0, 0, static_cast<I32>(desc.width) - 1, static_cast<I32>(height) - 1 }, false))
        {
            refused = true;

            return false;
        }

        surface->used = ++useClock;
        use.texture = surface->texture;
        DescribeTexture(use, bound.levels[0].width, bound.levels[0].height, 1u, 1u,
                        Swizzle(bound.descriptor, true) | (bound.descriptor.srgb ? GpuGlsl::TEXTURE_SRGB : 0u) | (bound.gmem ? GpuGlsl::TEXTURE_WINDOW : 0u),
                        bound.windowX, bound.windowY);

        return true;
    }

    return false;
}

static bool SamplerFor(U64 iova, U32& state, U32 words[4])
{
    U32 raw[GpuTexture::SAMPLER_DWORDS];

    if (!GpuMemory::Read(*currentSpace, iova, raw, sizeof(raw))) return Refuse("sampler unreadable", iova);

    const GpuTexture::Sampler sampler = GpuTexture::DecodeSampler(raw);

    state = sampler.wrapS | (sampler.wrapT << 3) | (sampler.wrapR << 6) | (sampler.magLinear ? GpuGlsl::SAMPLER_MAG_LINEAR : 0u) |
            (sampler.minLinear ? GpuGlsl::SAMPLER_MIN_LINEAR : 0u) | (sampler.mipLinear ? GpuGlsl::SAMPLER_MIP_LINEAR : 0u) |
            (sampler.unnormalized ? GpuGlsl::SAMPLER_UNNORMALIZED : 0u);
    std::memcpy(&words[0], &sampler.lodBias, 4u);
    std::memcpy(&words[1], &sampler.minLod, 4u);
    std::memcpy(&words[2], &sampler.maxLod, 4u);
    words[3] = 0u;

    return true;
}

static bool TextureFor(U64 descriptorIova, U64 samplerIova, U32 windowOffset, TextureUse& use)
{
    static GpuTexture::Bound bound;

    U32 descriptor[GpuTexture::DESCRIPTOR_DWORDS];

    if (!GpuMemory::Read(*currentSpace, descriptorIova, descriptor, sizeof(descriptor))) return Refuse("texture descriptor unreadable", descriptorIova);

    // A janela do ladrilho só muda o que é lido da GMEM; as outras texturas valem para todos os ladrilhos.
    U64 key = MixDigest(spaceId, (descriptor[0] & 3u) == GpuTexture::TILE6_GMEM ? windowOffset : 0u);

    for (U32 word = 0; word < GpuTexture::DESCRIPTOR_DWORDS; word += 2u) key = MixDigest(key, descriptor[word] | (static_cast<U64>(descriptor[word + 1u]) << 32));

    auto found = textures.find(key);

    if (found != textures.end() && found->second.epoch == epoch)
    {
        CachedTexture& entry = found->second;

        entry.used = ++useClock;
        use.texture = entry.texture;
        DescribeTexture(use, entry.width, entry.height, entry.layers, entry.levels, entry.swizzle | entry.flags, entry.windowX, entry.windowY);

        return true;
    }

    if (!GpuTexture::Bind(*currentSpace, descriptorIova, samplerIova, windowOffset, bound)) return Refuse("texture refused by the descriptor or surface", descriptor[0]);
    if (bound.buffer) return Refuse("buffer texture", descriptor[0]);
    if (Surface::IsIntegerFormat(bound.descriptor.desc.format)) return Refuse("integer texture", bound.descriptor.desc.format);

    bool refused = false;

    if (RenderedTexture(bound, use, refused)) return true;
    if (refused) return false;
    if (bound.gmem)
    {
        // Lida da GMEM com outra forma: passa pela cópia na RAM do emulador, como textura comum de uma camada.
        SettleOverlaps(bound.view.desc.address, bound.view.desc.address + static_cast<U64>(bound.view.desc.pitch) * bound.view.desc.height, nullptr);
    }

    U64 hash = 0;
    U64 first = 0;
    U64 last = 0;

    if (!bound.gmem)
    {
        U64 ignored = 0;

        static_cast<void>(ignored);

        for (U32 level = 0; level < bound.levelCount; ++level)
        {
            const Surface::Desc& desc = bound.levels[level].view.desc;

            SettleOverlaps(desc.address, desc.address + AlignedRows(desc, desc.height) * desc.pitch + (bound.layers - 1u) * bound.descriptor.arrayPitch, nullptr);
        }

        if (bound.planar) SettleOverlaps(bound.chroma.desc.address, bound.chroma.desc.address + static_cast<U64>(bound.chroma.desc.pitch) * bound.chroma.desc.height, nullptr);
    }

    HashLevels(bound, hash, first, last);

    found = textures.find(key);

    if (found == textures.end() || found->second.digest != hash)
    {
        const Class kind = TextureClass(bound);
        const U64 start = Clock::HostNanos();
        const U32 storedWidth = bound.gmem ? bound.view.desc.width : bound.levels[0].width;
        const U32 storedHeight = bound.gmem ? bound.view.desc.height : bound.levels[0].height;

        Trim();

        if (found == textures.end())
        {
            CachedTexture entry = {};

            entry.texture = NewTexture(Info(kind).internal, storedWidth, storedHeight, bound.layers, bound.levelCount);
            entry.width = bound.levels[0].width;
            entry.height = bound.levels[0].height;
            entry.layers = bound.layers;
            entry.levels = bound.levelCount;
            entry.swizzle = Swizzle(bound.descriptor, !bound.compressed && !bound.planar);
            entry.flags = (bound.descriptor.srgb ? GpuGlsl::TEXTURE_SRGB : 0u) | (bound.cube ? GpuGlsl::TEXTURE_CUBE : 0u) |
                          (bound.volume ? GpuGlsl::TEXTURE_VOLUME : 0u) | (bound.gmem ? GpuGlsl::TEXTURE_WINDOW : 0u);
            entry.windowX = bound.windowX;
            entry.windowY = bound.windowY;
            entry.bytes = static_cast<U64>(storedWidth) * storedHeight * bound.layers * Info(kind).bytes * 4u / (bound.levelCount > 1u ? 3u : 4u);
            textureBytes += entry.bytes;
            found = textures.emplace(key, entry).first;
        }

        if (bound.gmem)
        {
            bound.levels[0].width = storedWidth;
            bound.levels[0].height = storedHeight;
        }

        for (U32 layer = 0; layer < bound.layers; ++layer)
        {
            for (U32 level = 0; level < bound.levelCount; ++level)
            {
                if (!UploadLevel(bound, kind, found->second.texture, level, layer))
                {
                    found->second.epoch = 0u;
                    found->second.digest = 0u;

                    return Refuse("texture upload", bound.descriptor.desc.format);
                }
            }
        }

        found->second.digest = hash;
        counters.decodeNanos += Clock::HostNanos() - start;
        ++counters.pagesMapped;

        if (traceEnabled)
        {
            LOG_INFO(Log::Category::Device, "gpu gl: texture 0x%llx format 0x%x %ux%u levels %u layers %u tile %u ubwc %u uploaded in %.2f ms",
                     static_cast<unsigned long long>(bound.descriptor.desc.address), bound.descriptor.desc.format, bound.levels[0].width, bound.levels[0].height,
                     bound.levelCount, bound.layers, bound.descriptor.desc.tileMode, bound.descriptor.desc.ubwc ? 1u : 0u,
                     static_cast<double>(Clock::HostNanos() - start) / 1e6);
        }
    }

    CachedTexture& entry = found->second;

    entry.epoch = epoch;
    entry.first = first;
    entry.last = last;
    entry.used = ++useClock;
    use.texture = entry.texture;
    DescribeTexture(use, entry.width, entry.height, entry.layers, entry.levels, entry.swizzle | entry.flags, entry.windowX, entry.windowY);

    return true;
}

static bool BlendFactor(U32 factor, GLenum& value)
{
    switch (factor)
    {
        case 0u: value = GL_ZERO; return true;
        case 1u: value = GL_ONE; return true;
        case 4u: value = GL_SRC_COLOR; return true;
        case 5u: value = GL_ONE_MINUS_SRC_COLOR; return true;
        case 6u: value = GL_SRC_ALPHA; return true;
        case 7u: value = GL_ONE_MINUS_SRC_ALPHA; return true;
        case 8u: value = GL_DST_COLOR; return true;
        case 9u: value = GL_ONE_MINUS_DST_COLOR; return true;
        case 10u: value = GL_DST_ALPHA; return true;
        case 11u: value = GL_ONE_MINUS_DST_ALPHA; return true;
        case 12u: value = GL_CONSTANT_COLOR; return true;
        case 13u: value = GL_ONE_MINUS_CONSTANT_COLOR; return true;
        case 14u: value = GL_CONSTANT_ALPHA; return true;
        case 15u: value = GL_ONE_MINUS_CONSTANT_ALPHA; return true;
        case 16u: value = GL_SRC_ALPHA_SATURATE; return true;
        case 20u: value = GL_SRC1_COLOR; return true;
        case 21u: value = GL_ONE_MINUS_SRC1_COLOR; return true;
        case 22u: value = GL_SRC1_ALPHA; return true;
        case 23u: value = GL_ONE_MINUS_SRC1_ALPHA; return true;
        default: return false;
    }
}

static bool UsesSecondSource(const GpuState::TargetPlan& plan)
{
    if ((plan.control & 3u) == 0u) return false;

    const U32 factors[4] = { plan.blend & 0x1Fu, (plan.blend >> 8) & 0x1Fu, (plan.blend >> 16) & 0x1Fu, (plan.blend >> 24) & 0x1Fu };

    return std::any_of(factors, factors + 4, [](U32 factor) { return factor >= 20u && factor <= 23u; });
}

// Canais da textura que o draw grava, um bit por canal: R, G, B, A.
static U32 WriteMask(U32 control, U32 swap)
{
    U32 mask = 0u;

    for (U32 component = 0; component < 4u; ++component)
    {
        if (((control >> (7u + component)) & 1u) != 0u) mask |= 1u << Surface::SwapSource(swap, component);
    }

    return mask;
}

static void SetWriteMask(U32 index, U32 mask)
{
    const auto on = [mask](U32 bit) -> GLboolean { return ((mask >> bit) & 1u) != 0u ? GL_TRUE : GL_FALSE; };

    glColorMaski(index, on(0u), on(1u), on(2u), on(3u));
}

// O que, fora do texto, faz o driver gerar outro código: medido na RX 580 trocando um estado por vez depois do primeiro draw. Com alfa e mais
// algum canal num alvo de dois canais ou mais, o código é sempre o mesmo.
static U32 OutputClass(Class kind, U32 mask, const GpuState::TargetPlan& plan)
{
    if (kind != Class::R8 && (mask & 8u) != 0u && (mask & 7u) != 0u) return 0u;

    const U32 factors[4] = { plan.blend & 0x1Fu, (plan.blend >> 8) & 0x1Fu, (plan.blend >> 16) & 0x1Fu, (plan.blend >> 24) & 0x1Fu };
    const bool alpha = std::any_of(factors, factors + 4, [](U32 factor) { return factor == 6u || factor == 7u || factor == 16u; });
    const U32 blending = (plan.control & 3u) == 0u ? 0u : (alpha ? 2u : 1u);

    return 1u | (mask << 4) | (kind == Class::R8 ? 1u << 8 : 0u) | (blending << 12);
}

// Roda também nas threads que compilam: não registra recusa, quem desenha é que registra.
static bool SetBlend(U32 index, U32 control, U32 blend)
{
    static const GLenum OPERATIONS[5] = { GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX };
    const bool color = (control & 1u) != 0u;
    const bool alpha = (control & 2u) != 0u;

    if (!color && !alpha)
    {
        glDisablei(GL_BLEND, index);

        return true;
    }

    const U32 operation = color ? (blend >> 5) & 7u : 0u;
    const U32 alphaOperation = alpha ? (blend >> 21) & 7u : 0u;
    GLenum factors[4] = {};

    if (operation > 4u || alphaOperation > 4u || !BlendFactor(color ? blend & 0x1Fu : 1u, factors[0]) ||
        !BlendFactor(color ? (blend >> 8) & 0x1Fu : 0u, factors[1]) || !BlendFactor(alpha ? (blend >> 16) & 0x1Fu : 1u, factors[2]) ||
        !BlendFactor(alpha ? (blend >> 24) & 0x1Fu : 0u, factors[3]))
    {
        return false;
    }

    glEnablei(GL_BLEND, index);
    glBlendEquationSeparatei(index, OPERATIONS[operation], OPERATIONS[alphaOperation]);
    glBlendFuncSeparatei(index, factors[0], factors[1], factors[2], factors[3]);

    return true;
}

static bool LinkProgram(const CompileJob& job, GLuint name)
{
    // O vértice entra na chave: o binário é do par.
    const std::string identity = job.source + GpuGlsl::VertexSource();

    if (GlProgramCache::Load(identity, name)) return true;

    const GLuint fragment = Compile(GL_FRAGMENT_SHADER, job.source.c_str(), "a guest shader");
    GLint linked = 0;

    if (fragment == 0u) return false;

    glProgramParameteri(name, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    glAttachShader(name, vertexShader);
    glAttachShader(name, fragment);
    glLinkProgram(name);
    glGetProgramiv(name, GL_LINK_STATUS, &linked);
    glDeleteShader(fragment);

    if (linked == 0)
    {
        char text[1024] = {};

        glGetProgramInfoLog(name, sizeof(text), nullptr, text);
        LOG_WARN(Log::Category::Device, "gpu gl: a guest shader does not link: %s", text);

        return false;
    }

    GlProgramCache::Store(identity, name);

    return true;
}

// Um draw de 8x8 com os mesmos formatos e a mesma mistura do verdadeiro: é nele que o driver gera o código da placa.
static void WarmUp(const WarmState& state, GLuint name)
{
    static thread_local GLuint buffer;
    static constexpr GLsizeiptr BUFFER_BYTES = 256 << 10;
    static constexpr GLsizei SIZE = 8;

    if (buffer == 0u)
    {
        // Os mesmos zeros servem de triângulos, planos, constantes e parâmetros; só o tamanho do alvo não pode ser zero.
        std::vector<U8> zeros(BUFFER_BYTES, 0u);
        GpuGlsl::Params params = {};
        GLuint array = 0;

        params.width = static_cast<float>(SIZE);
        params.height = static_cast<float>(SIZE);
        std::memcpy(zeros.data(), &params, sizeof(params));
        glCreateBuffers(1, &buffer);
        glNamedBufferStorage(buffer, BUFFER_BYTES, zeros.data(), 0);
        glCreateVertexArrays(1, &array);
        glBindVertexArray(array);
        glDisable(GL_DITHER);
        glDisable(GL_MULTISAMPLE);
        glViewport(0, 0, SIZE, SIZE);
    }

    GLuint framebuffer = 0;
    GLuint attachments[GpuDraw::MAX_TARGETS + 1u] = {};
    GLenum buffers[GpuDraw::MAX_TARGETS] = {};

    glCreateFramebuffers(1, &framebuffer);

    for (U32 index = 0; index < state.targetCount; ++index)
    {
        const WarmState::Target& target = state.targets[index];

        buffers[index] = GL_NONE;

        if (target.enabled == 0u || RenderClass(target.format) == Class::None) continue;

        attachments[index] = NewTexture(Info(RenderClass(target.format)).internal, SIZE, SIZE, 1u, 1u);
        buffers[index] = GL_COLOR_ATTACHMENT0 + index;
        glNamedFramebufferTextureLayer(framebuffer, GL_COLOR_ATTACHMENT0 + index, attachments[index], 0, 0);
        SetBlend(index, target.control, target.blend);
        SetWriteMask(index, (target.enabled >> 8) != 0u ? (target.enabled >> 8) & 0xFu : 0xFu);
    }

    glNamedFramebufferDrawBuffers(framebuffer, static_cast<GLsizei>(state.targetCount), buffers);

    if (state.depth != 0u)
    {
        attachments[GpuDraw::MAX_TARGETS] = NewTexture(Info(Class::DepthStencil).internal, SIZE, SIZE, 1u, 1u);
        glNamedFramebufferTextureLayer(framebuffer, GL_DEPTH_STENCIL_ATTACHMENT, attachments[GpuDraw::MAX_TARGETS], 0, 0);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_ALWAYS);
    }
    else glDisable(GL_DEPTH_TEST);

    for (const GLuint binding : { GpuGlsl::BINDING_TRIANGLES, GpuGlsl::BINDING_PLANES, GpuGlsl::BINDING_UBOS })
    {
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, binding, buffer);
    }

    glBindBufferBase(GL_UNIFORM_BUFFER, GpuGlsl::BINDING_CONSTS, buffer);
    glBindBufferBase(GL_UNIFORM_BUFFER, GpuGlsl::BINDING_PARAMS, buffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glUseProgram(name);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();
    glUseProgram(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &framebuffer);

    for (const GLuint texture : attachments)
    {
        if (texture != 0u) glDeleteTextures(1, &texture);
    }
}

static GlProgramCache::Recipe RecipeOf(const CompileJob& job)
{
    const U8* bytes = reinterpret_cast<const U8*>(&job.state);

    return { job.source, std::vector<U8>(bytes, bytes + sizeof(job.state)) };
}

static void CompilerLoop(GlApi::Shared shared)
{
    HostOs::ConfigureThread("gpu-shader", HostOs::ThreadClass::UserInitiated);

    if (!GlApi::MakeCurrent(shared))
    {
        LOG_WARN(Log::Category::Device, "gpu gl: a shader compiler thread has no context");
        Log::Flush();

        std::lock_guard<std::mutex> lock(compileMutex);

        --compilers;
        compileDone.notify_all();

        return;
    }

    for (GlProgramCache::Recipe& recipe : GlProgramCache::Recall(sizeof(WarmState)))
    {
        CompileJob job = { nullptr, std::move(recipe.source), {} };

        std::memcpy(&job.state, recipe.state.data(), sizeof(job.state));
        if (job.state.targetCount <= GpuDraw::MAX_TARGETS) recipeJobs.push_back(std::move(job));
    }

    const std::size_t recalled = recipeJobs.size();
    U64 recallNanos = 0u;
    std::unique_lock<std::mutex> lock(compileMutex);

    while (true)
    {
        compileReady.wait(lock, [] { return !compileJobs.empty() || !recipeJobs.empty() || !usedRecipes.empty(); });

        if (compileJobs.empty() && recipeJobs.empty())
        {
            const std::vector<GlProgramCache::Recipe> used = std::move(usedRecipes);

            usedRecipes.clear();
            lock.unlock();
            for (const GlProgramCache::Recipe& recipe : used) GlProgramCache::Remember(recipe);
            lock.lock();

            continue;
        }

        // Enquanto o driver compila, qualquer entrega de comandos deste processo à placa fica parada, mesmo de outro contexto: receita só é
        // adiantada quando o guest não está desenhando.
        if (compileJobs.empty() && Clock::HostNanos() - lastSubmission.load() < QUIET_NANOS)
        {
            compileReady.wait_for(lock, std::chrono::nanoseconds(QUIET_NANOS), [] { return !compileJobs.empty(); });

            continue;
        }

        std::deque<CompileJob>& queue = compileJobs.empty() ? recipeJobs : compileJobs;
        const CompileJob job = std::move(queue.front());
        const auto warm = warmPrograms.find(job.source);
        GLuint name = warm != warmPrograms.end() ? warm->second : 0u;

        queue.pop_front();
        lock.unlock();

        const U64 start = Clock::HostNanos();
        bool linked = name != 0u;

        if (!linked)
        {
            name = glCreateProgram();
            linked = LinkProgram(job, name);
            if (linked) WarmUp(job.state, name);
        }

        const U64 elapsed = Clock::HostNanos() - start;

        if (job.program != nullptr)
        {
            compileNanos.fetch_add(elapsed);

            if (traceEnabled || elapsed >= SLOW_COMPILE_NANOS)
            {
                LOG_INFO(Log::Category::Device, "gpu gl: shader 0x%llx (%llu so far) took %.1f ms in the background",
                         static_cast<unsigned long long>(job.state.key), static_cast<unsigned long long>(compilesFinished.load() + 1u),
                         static_cast<double>(elapsed) / 1e6);
                Log::Flush();
            }

            if (linked) GlProgramCache::Remember(RecipeOf(job));
        }
        else recallNanos += elapsed;

        lock.lock();
        if (linked) warmPrograms.emplace(job.source, name);

        if (job.program != nullptr)
        {
            compilesFinished.fetch_add(1u);
            job.program->name = name;
            job.program->state.store(linked ? ProgramState::Ready : ProgramState::Failed, std::memory_order_release);
            compileDone.notify_all();
        }
        else if (recipeJobs.empty())
        {
            LOG_INFO(Log::Category::Device, "gpu gl: %zu shaders of earlier runs are ready, %.0f ms in the background", recalled, static_cast<double>(recallNanos) / 1e6);
            Log::Flush();
        }
    }
}

static void StartCompilers()
{
    for (U32 index = 0; index < SHADER_THREADS; ++index)
    {
        GlApi::Shared shared;

        if (!GlApi::OpenShared(shared)) break;

        ++compilers;
        std::thread(CompilerLoop, shared).detach();
    }

    if (compilers == 0u) LOG_WARN(Log::Category::Device, "gpu gl: no shared context, the guest is drawn in software");
}

// Nulo: o draw vai por software, ou porque o shader não serve, ou porque ainda compila e o draw é pequeno (na partida o SurfaceFlinger aquece
// dezenas de shaders com um draw de 128x128 cada um). Um draw grande espera: por software ele custa mais do que a compilação, que além disso
// segura a placa de qualquer jeito.
static const Program* ProgramFor(const GpuGlsl::Variant& variant, const GpuMetal::DrawRequest& request, U64 pixels)
{
    const U64 key = GpuGlsl::Key(variant);
    auto found = programs.find(key);

    if (found == programs.end())
    {
        CompileJob job = {};
        const char* reason = nullptr;
        U32 reasonPc = 0u;

        found = programs.emplace(key, std::make_unique<Program>()).first;
        ++counters.compiles;

        if (!GpuGlsl::FragmentSource(variant, request.program, job.source, reason, reasonPc))
        {
            Refuse(reason, variant.program);
            LOG_INFO(Log::Category::Device, "gpu gl: shader 0x%llx stays in software: %s at instruction %u", static_cast<unsigned long long>(variant.program), reason,
                     reasonPc);
            announced = true;
            found->second->state.store(ProgramState::Failed);

            return nullptr;
        }

        if (const char* dump = std::getenv(GpuMetal::DUMP_ENV))
        {
            char path[512];

            std::snprintf(path, sizeof(path), "%s/%016llx-%016llx.frag", dump, static_cast<unsigned long long>(variant.program), static_cast<unsigned long long>(key));

            if (std::FILE* file = std::fopen(path, "wb"))
            {
                std::fwrite(job.source.data(), 1, job.source.size(), file);
                std::fclose(file);
            }
        }

        job.program = found->second.get();
        job.state.key = variant.program;
        job.state.targetCount = request.targetCount;
        job.state.depth = request.depth || request.stencil ? 1u : 0u;

        for (U32 index = 0; index < request.targetCount; ++index)
        {
            const GpuState::TargetPlan& plan = request.targets[index];

            const U32 mask = WriteMask(plan.control, variant.targets[index].swap);

            // O bit 4 marca "guardado", para uma máscara vazia não parecer uma receita antiga.
            if (plan.enabled && request.program != nullptr) job.state.targets[index] = { 1u | ((mask | 16u) << 8), plan.format, plan.control, plan.blend };
        }

        {
            std::lock_guard<std::mutex> lock(compileMutex);
            const auto warm = warmPrograms.find(job.source);

            if (warm != warmPrograms.end())
            {
                job.program->name = warm->second;
                job.program->state.store(ProgramState::Ready);
                usedRecipes.push_back(RecipeOf(job));
                ++counters.compilesRecalled;
            }
            else compileJobs.push_back(std::move(job));
        }

        compileReady.notify_one();
    }

    Program& program = *found->second;

    if (program.state.load(std::memory_order_acquire) == ProgramState::Compiling)
    {
        if (pixels <= SMALL_DRAW_PIXELS && program.skipped < SOFTWARE_WAIT_DRAWS)
        {
            ++program.skipped;
            ++counters.compileSkips;

            return nullptr;
        }

        const U64 start = Clock::HostNanos();
        std::unique_lock<std::mutex> lock(compileMutex);

        // Há um draw parado por este shader: passa à frente dos que só foram pedidos.
        const auto queued = std::find_if(compileJobs.begin(), compileJobs.end(), [&](const CompileJob& job) { return job.program == &program; });

        if (queued != compileJobs.end()) std::rotate(compileJobs.begin(), queued, queued + 1);

        compileDone.wait(lock, [&] { return program.state.load(std::memory_order_acquire) != ProgramState::Compiling || compilers == 0u; });
        counters.compileNanos += Clock::HostNanos() - start;
    }

    if (program.state.load(std::memory_order_acquire) == ProgramState::Ready) return &program;

    Refuse("shader compiler", variant.program);

    return nullptr;
}

static void SetDepthStencil(const GpuMetal::DrawRequest& request)
{
    static const GLenum FUNCTIONS[8] = { GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS };
    static const GLenum OPERATIONS[8] = { GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP };
    const GpuState::Setup& setup = *request.setup;

    if (request.depth)
    {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc((setup.depthControl & 1u) != 0u ? FUNCTIONS[(setup.depthControl >> 2) & 7u] : GL_ALWAYS);
        glDepthMask((setup.depthControl & 2u) != 0u ? GL_TRUE : GL_FALSE);
    }
    else glDisable(GL_DEPTH_TEST);

    if (!request.stencil)
    {
        glDisable(GL_STENCIL_TEST);

        return;
    }

    glEnable(GL_STENCIL_TEST);
    glFrontFace(setup.frontClockwise ? GL_CCW : GL_CW);

    for (U32 side = 0; side < 2u; ++side)
    {
        const bool back = side != 0u && (setup.stencilControl & 2u) != 0u && !setup.alwaysFront;
        const U32 control = back ? setup.stencilControl >> 12 : setup.stencilControl;
        const U32 shift = back ? 8u : 0u;
        const GLenum face = side != 0u ? GL_BACK : GL_FRONT;

        glStencilFuncSeparate(face, FUNCTIONS[(control >> 8) & 7u], static_cast<GLint>((setup.stencilReference >> shift) & 0xFFu), (setup.stencilMask >> shift) & 0xFFu);
        glStencilOpSeparate(face, OPERATIONS[(control >> 11) & 7u], OPERATIONS[(control >> 17) & 7u], OPERATIONS[(control >> 14) & 7u]);
        glStencilMaskSeparate(face, (setup.stencilWriteMask >> shift) & 0xFFu);
    }
}

static void PrepareTriangles(const GpuMetal::DrawRequest& request, GpuGlsl::Triangle* out)
{
    const double scale = static_cast<double>(1u << GpuDraw::SUBPIXEL_BITS);
    const GpuState::Setup& setup = *request.setup;

    for (std::size_t index = 0; index < request.triangles->size(); ++index)
    {
        const GpuState::Triangle& triangle = (*request.triangles)[index];
        Types::I64 x[3];
        Types::I64 y[3];
        GpuGlsl::Triangle entry = {};

        for (U32 corner = 0; corner < 3u; ++corner)
        {
            x[corner] = std::llround(static_cast<double>(triangle.vertex[corner].window[0]) * scale);
            y[corner] = std::llround(static_cast<double>(triangle.vertex[corner].window[1]) * scale);
            entry.corners[corner * 2u] = static_cast<I32>(x[corner]);
            entry.corners[corner * 2u + 1u] = static_cast<I32>(y[corner]);
        }

        // EdgeValue(a, b, centro do pixel) escrito como valor em (0,0) + px * passo + py * passo.
        const auto edge = [&](U32 a, U32 b, double values[4]) {
            const Types::I64 dx = x[b] - x[a];
            const Types::I64 dy = y[b] - y[a];

            values[0] = static_cast<double>(dx * (128 - y[a]) - dy * (128 - x[a]));
            values[1] = static_cast<double>(-dy * 256);
            values[2] = static_cast<double>(dx * 256);
        };
        const Types::I64 area = (x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0]);

        edge(2u, 0u, entry.edge1);
        edge(0u, 1u, entry.edge2);
        entry.edge1[3] = static_cast<double>(area);
        entry.edge2[3] = area != 0 ? 1.0 / static_cast<double>(area) : 0.0;

        for (U32 corner = 0; corner < 3u; ++corner) entry.inverseW[corner] = 1.0 / static_cast<double>(triangle.vertex[corner].clip[3]);

        const float bias = request.depthBias != nullptr && index < request.depthBias->size() ? (*request.depthBias)[index] : 0.0f;
        const float z[3] = { triangle.vertex[0].window[2] + bias, triangle.vertex[1].window[2] + bias, triangle.vertex[2].window[2] + bias };

        GpuDraw::DepthScale(z, area, entry.depth);
        entry.depth[3] = triangle.vertex[0].window[2];
        entry.windowZ[0] = triangle.vertex[1].window[2];
        entry.windowZ[1] = triangle.vertex[2].window[2];
        entry.flags = !setup.alwaysFront && (area > 0) != setup.frontClockwise ? GpuGlsl::TRIANGLE_BACK : 0u;

        if (triangle.vertex[0].clip[3] == triangle.vertex[1].clip[3] && triangle.vertex[0].clip[3] == triangle.vertex[2].clip[3]) entry.flags |= GpuGlsl::TRIANGLE_AFFINE;

        std::memcpy(out + index, &entry, sizeof(entry));
    }
}

static U64 BindlessAddress(const GpuState::Setup& setup, U32 base, U32 index)
{
    if (base >= GpuExec::BINDLESS_SETS) return 0u;

    const U64 set = setup.bindlessBases[base];

    return (set & ~3ull) + static_cast<U64>(index) * ((2ull << (set & 3ull)) * 4ull);
}

namespace
{
struct Slots
{
    U64 texture[GpuGlsl::SLOTS];
    U64 samplerOf[GpuGlsl::SLOTS];
    U64 sampler[GpuGlsl::SLOTS];
    U32 usedTextures;
    U32 usedSamplers;
};
}

static void UseSlot(Slots& slots, U32 texture, U64 textureIova, U32 sampler, U64 samplerIova)
{
    slots.texture[texture] = textureIova;
    slots.samplerOf[texture] = samplerIova;
    slots.sampler[sampler] = samplerIova;
    slots.usedTextures |= 1u << texture;
    slots.usedSamplers |= 1u << sampler;
}

static bool CollectSlots(const GpuMetal::DrawRequest& request, Slots& slots, GpuGlsl::Variant& variant)
{
    const GpuState::Setup& setup = *request.setup;
    static Ir3Msl::Bindings bindings;

    slots = {};

    if (!Ir3Msl::AssignBindings(*request.program, bindings)) return Refuse("too many bindings", request.programKey);

    static std::unordered_map<U64, Ir3Glsl::Reach> examined;

    if (examined.size() >= GpuDraw::PROGRAM_CACHE_LIMIT) examined.clear();

    const auto known = examined.find(request.programKey);
    const Ir3Glsl::Reach reach = known != examined.end() ? known->second : examined.emplace(request.programKey, Ir3Glsl::Examine(*request.program, bindings)).first->second;
    const U32 textures = reach.textures;

    variant.program = reach.key;

    for (const Ir3Isa::Instr& instr : request.program->decoded)
    {
        if (instr.cat != 5 || instr.s2enBindless || instr.tex >= GpuGlsl::SLOTS || instr.samp >= GpuGlsl::SLOTS) continue;
        if (((textures >> instr.tex) & 1u) == 0u) continue;

        UseSlot(slots, instr.tex, setup.psTextures + static_cast<U64>(instr.tex) * 64ull, instr.samp, setup.psSamplers + static_cast<U64>(instr.samp) * 16ull);
    }

    for (U32 index = 0; index < bindings.count; ++index)
    {
        const Ir3Msl::Binding& binding = bindings.entries[index];

        if (((textures >> binding.textureSlot) & 1u) == 0u) continue;

        UseSlot(slots, binding.textureSlot, BindlessAddress(setup, binding.base, binding.texture), binding.samplerSlot,
                BindlessAddress(setup, binding.samplerBase, binding.sampler));
    }

    variant.prefetchCount = setup.prefetchCount;

    for (U32 index = 0; index < setup.prefetchCount; ++index)
    {
        const GpuState::Prefetch& prefetch = setup.prefetches[index];
        GpuGlsl::Prefetch& entry = variant.prefetches[index];
        U32 texture = prefetch.texture;
        U32 sampler = prefetch.sampler;

        if (prefetch.command != 1u) return Refuse("prefetch command", prefetch.command);

        if (prefetch.bindless)
        {
            for (texture = 0u; texture < GpuGlsl::SLOTS && ((slots.usedTextures >> texture) & 1u) != 0u;) ++texture;
            for (sampler = 0u; sampler < GpuGlsl::SLOTS && ((slots.usedSamplers >> sampler) & 1u) != 0u;) ++sampler;
        }

        if (texture >= GpuGlsl::SLOTS || sampler >= GpuGlsl::SLOTS) return Refuse("prefetch slot", index);

        if (prefetch.bindless)
        {
            UseSlot(slots, texture, BindlessAddress(setup, prefetch.texture, prefetch.textureIndex), sampler,
                    BindlessAddress(setup, prefetch.sampler, prefetch.samplerIndex));
        }
        else UseSlot(slots, texture, setup.psTextures + static_cast<U64>(texture) * 64ull, sampler, setup.psSamplers + static_cast<U64>(sampler) * 16ull);

        entry.source = prefetch.source;
        entry.texture = texture;
        entry.sampler = sampler;
        entry.destination = prefetch.destination;
        entry.mask = prefetch.mask;
        entry.half = prefetch.half ? 1u : 0u;
        entry.modulated = prefetch.modulated ? 1u : 0u;
    }

    return true;
}

static bool DrawOnDevice(const GpuMetal::DrawRequest& request)
{
    const GpuState::Setup& setup = *request.setup;
    const U32 none = GpuRegs::REGID_NONE;
    static GpuGlsl::Variant variant;
    static GpuGlsl::Params params;
    static Slots slots;

    if (request.triangles->empty()) return true;
    if (request.gpuGeometry != 0u) return Refuse("geometry built on the host", 0u);
    if (request.stencil && request.depth && request.stencilAddress != request.depthAddress) return Refuse("separate stencil buffer", request.stencilBytes);
    if (request.stencil && request.stencilBytes != 4u) return Refuse("separate stencil buffer", request.stencilBytes);

    std::memset(&variant, 0, sizeof(variant));
    std::memset(&params, 0, sizeof(params));
    slots.usedTextures = 0u;
    slots.usedSamplers = 0u;

    variant.hasProgram = request.program != nullptr ? 1u : 0u;
    variant.program = request.program != nullptr ? request.programKey : 0u;
    variant.skipPreamble = request.preambleDone ? 1u : 0u;
    variant.constVectors = std::max(request.constDwords, 64u) / 4u;
    variant.constColor = GpuGlsl::NO_SLOT;
    variant.modulate = GpuGlsl::NO_SLOT;
    variant.fragCoord = none;
    variant.fragDepth = none;
    variant.face = none;
    variant.depthOutput = none;
    for (U32& regid : variant.ij) regid = none;

    if (request.program != nullptr)
    {
        std::copy(setup.ij, setup.ij + 6, variant.ij);
        variant.fragCoord = setup.fragCoordRegid;
        variant.fragDepth = setup.fragDepthRegid;
        variant.face = setup.faceRegid;
        variant.depthOutput = setup.depthOutputRegid;
        variant.constColor = setup.constColorSlot;

        if (!CollectSlots(request, slots, variant)) return false;

        for (U32 index = 0; index < variant.prefetchCount; ++index)
        {
            if (variant.prefetches[index].modulated == 0u) continue;
            if (setup.modulateSlot == GpuGlsl::NO_SLOT) return Refuse("modulated prefetch without a constant", 0u);

            variant.modulate = setup.modulateSlot;
        }

        const U32 constants = std::max(variant.constColor != GpuGlsl::NO_SLOT ? variant.constColor + 1u : 0u,
                                       variant.modulate != GpuGlsl::NO_SLOT ? variant.modulate + 1u : 0u);

        variant.constVectors = std::min((std::max(variant.constVectors, constants) + 15u) & ~15u, GpuExec::CONST_DWORDS / 4u);
    }

    if (request.depth)
    {
        variant.depthMode = request.depthFormat == GpuRegs::FMT6_16_UNORM ? GpuGlsl::DEPTH_16
                                                                         : (request.depthFormat == GpuRegs::FMT6_32_FLOAT ? GpuGlsl::DEPTH_FLOAT : GpuGlsl::DEPTH_24);
    }

    Laps laps;

    // Os alvos e o que o shader devolve para cada um.
    Surf* targets[GpuDraw::MAX_TARGETS] = {};
    Surf* depth = nullptr;
    GLuint names[GpuDraw::MAX_TARGETS] = {};
    const GpuState::TargetPlan* placed = nullptr;
    U32 count = 0u;

    for (U32 index = 0; index < request.targetCount; ++index)
    {
        const GpuState::TargetPlan& plan = request.targets[index];

        if (!plan.enabled || request.program == nullptr) continue;

        const Class kind = RenderClass(plan.format);

        if (kind == Class::None) return Refuse("render target format", plan.format);
        if (placed != nullptr && (placed->offsetX != plan.offsetX || placed->offsetY != plan.offsetY || placed->samples != plan.samples))
        {
            return Refuse("render targets with different windows", index);
        }

        placed = &plan;
        count = index + 1u;
        variant.targets[index] = { 1u, plan.outputRegid, plan.outputHalf ? 1u : 0u, kind == Class::Rgba16F ? 0u : 1u, plan.swap, 0u };

        if (Surface::ComponentCount(plan.format) < 3u) variant.targets[index].swap = Surface::SWAP_WZYX;

        variant.targets[index].output = OutputClass(kind, WriteMask(plan.control, variant.targets[index].swap), plan);
    }

    if (request.targetCount != 0u && request.targets[0].enabled && UsesSecondSource(request.targets[0]))
    {
        if (count > 1u) return Refuse("dual source with several targets", count);

        variant.second = { 1u, request.targets[0].secondRegid, request.targets[0].secondHalf ? 1u : 0u, variant.targets[0].clamped, variant.targets[0].swap, 0u };

        if (variant.second.regid == none) return Refuse("dual source without a second colour", 0u);
    }

    if (request.depth || request.stencil)
    {
        if (placed != nullptr && (placed->offsetX != request.depthStencilPlan.offsetX || placed->offsetY != request.depthStencilPlan.offsetY ||
                                  placed->samples != request.depthStencilPlan.samples))
        {
            return Refuse("depth buffer with a different window", 0u);
        }

        placed = &request.depthStencilPlan;
    }

    if (placed == nullptr) return true;

    const U32 samples = std::max(placed->samples, 1u);
    const I32 offsetX = placed->offsetX;
    const I32 offsetY = placed->offsetY;
    Rect area = { request.area.x1 - offsetX, request.area.y1 - offsetY, request.area.x2 - offsetX, request.area.y2 - offsetY };
    U32 width = Surface::MAX_DIMENSION;
    U32 height = Surface::MAX_DIMENSION;

    for (U32 index = 0; index < count; ++index)
    {
        const GpuState::TargetPlan& plan = request.targets[index];

        if (!plan.enabled) continue;

        targets[index] = SurfaceFor(plan.target.desc, plan.target.gmem, samples, RenderClass(plan.format));

        if (targets[index] == nullptr) return Refuse("render target shape", plan.format);

        // O que o caminho por software corta é a largura descrita, que pode ser menor que o passo.
        area = Overlap(area, { 0, 0, static_cast<I32>(plan.target.desc.width / samples) - 1, static_cast<I32>(plan.target.desc.height) - 1 });
        width = std::min(width, targets[index]->width);
        height = std::min(height, targets[index]->height);
    }

    if (request.depth || request.stencil)
    {
        const GpuState::TargetPlan& plan = request.depthStencilPlan;

        depth = SurfaceFor(plan.target.desc, plan.target.gmem, samples, Class::DepthStencil);

        if (depth == nullptr) return Refuse("depth buffer shape", plan.format);

        area = Overlap(area, { 0, 0, static_cast<I32>(plan.target.desc.width / samples) - 1, static_cast<I32>(plan.target.desc.height) - 1 });
        width = std::min(width, depth->width);
        height = std::min(height, depth->height);
    }

    if (Empty(area)) return true;

    for (U32 index = 0; index < count; ++index)
    {
        if (targets[index] == nullptr) continue;
        if (!Ensure(*targets[index], area, false)) return false;

        names[index] = targets[index]->texture;
    }

    if (depth != nullptr && !Ensure(*depth, area, false)) return false;

    laps.Mark(PHASE_SURFACES);

    // Texturas. Se uma for o próprio alvo, o guest quer o conteúdo de antes do draw: lê de uma cópia.
    static GLuint feedback;
    TextureUse uses[GpuGlsl::SLOTS];
    GLuint copied = 0u;

    for (U32 slot = 0; slot < GpuGlsl::SLOTS; ++slot)
    {
        if (((slots.usedSamplers >> slot) & 1u) != 0u && !SamplerFor(slots.sampler[slot], variant.samplers[slot], params.samplers[slot])) return false;
        if (((slots.usedTextures >> slot) & 1u) == 0u) continue;
        if (!TextureFor(slots.texture[slot], slots.samplerOf[slot], setup.textureWindowOffset, uses[slot])) return false;

        variant.textures[slot] = uses[slot].shape;
        std::memcpy(params.textures[slot], uses[slot].words, sizeof(params.textures[slot]));

        for (U32 index = 0; index < count; ++index)
        {
            if (targets[index] == nullptr || uses[slot].texture != targets[index]->texture) continue;

            if (copied != uses[slot].texture)
            {
                const Surf& source = *targets[index];

                if (feedback != 0u) glDeleteTextures(1, &feedback);
                feedback = NewTexture(Info(source.kind).internal, source.width, source.height, 1u, 1u);
                glCopyImageSubData(source.texture, GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, feedback, GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, static_cast<GLsizei>(source.width),
                                   static_cast<GLsizei>(source.height), 1);
                copied = uses[slot].texture;
            }

            uses[slot].texture = feedback;
            break;
        }
    }

    laps.Mark(PHASE_TEXTURES);

    const Program* program = ProgramFor(variant, request, static_cast<U64>(area.x2 - area.x1 + 1) * static_cast<U64>(area.y2 - area.y1 + 1) * samples);

    laps.Mark(PHASE_SHADER);

    if (program == nullptr) return false;

    // Uma textura pode ter mandado um alvo de volta à RAM; o conteúdo na placa continua valendo.
    for (U32 index = 0; index < count; ++index)
    {
        if (targets[index] != nullptr && !Ensure(*targets[index], area, false)) return false;
    }

    laps.Mark(PHASE_SURFACES);

    // Dados do draw.
    const std::size_t triangleCount = request.triangles->size();
    const U64 triangleBytes = triangleCount * sizeof(GpuGlsl::Triangle);
    const U64 planeBytes = std::max<U64>(request.planes->size() * 4ull, 16u);
    const U64 constBytes = variant.constVectors * 16ull;
    U64 uboBytes = 16u;

    for (U32 slot = 0; slot < request.uboCount; ++slot)
    {
        const U64 size = request.uboAddress[slot] != 0u ? std::min<U64>(request.uboSize[slot], 65536u) : 0u;

        params.ubos[slot][0] = static_cast<U32>(uboBytes / 4u);
        params.ubos[slot][1] = static_cast<U32>(size);
        uboBytes += (size + 15u) & ~15ull;
    }

    if (triangleBytes + planeBytes + constBytes + uboBytes + sizeof(params) + 4096u > RING_SEGMENT_BYTES) return Refuse("draw too large", triangleCount);

    if (ringUsed + triangleBytes + planeBytes + constBytes + uboBytes + sizeof(params) + 4096u > RING_SEGMENT_BYTES) ringUsed = RING_SEGMENT_BYTES;

    const U64 triangleOffset = Reserve(triangleBytes);
    const U64 planeOffset = Reserve(planeBytes);
    const U64 constOffset = Reserve(constBytes);
    const U64 uboOffset = Reserve(uboBytes);

    PrepareTriangles(request, reinterpret_cast<GpuGlsl::Triangle*>(ringMap + triangleOffset));
    std::memcpy(ringMap + planeOffset, request.planes->data(), request.planes->size() * 4u);
    std::memcpy(ringMap + constOffset, request.consts, constBytes);

    for (U32 slot = 0; slot < request.uboCount; ++slot)
    {
        if (params.ubos[slot][1] == 0u) continue;
        if (!GpuMemory::Read(*currentSpace, request.uboAddress[slot], ringMap + uboOffset + params.ubos[slot][0] * 4ull, params.ubos[slot][1]))
        {
            return Refuse("ubo unreadable", slot);
        }
    }

    params.offsetX = offsetX;
    params.offsetY = offsetY;
    params.planeStride = request.planeStride;
    params.booleanMask = request.booleanMask;
    params.width = static_cast<float>(width);
    params.height = static_cast<float>(height);
    params.clampMin = setup.depthClampMin;
    params.clampMax = setup.depthClampMax;
    params.depthClamp = (setup.depthControl >> 5) & 1u;

    laps.Mark(PHASE_DATA);

    // Estado.
    for (U32 index = 0; index < count; ++index)
    {
        if (targets[index] == nullptr) continue;

        const GpuState::TargetPlan& plan = request.targets[index];
        const U32 mask = WriteMask(plan.control, variant.targets[index].swap);

        if (!SetBlend(index, plan.control, plan.blend)) return Refuse("blend mode", plan.blend);

        SetWriteMask(index, mask);
    }

    if (count != 0u)
    {
        float constant[4];

        for (U32 component = 0; component < 4u; ++component) constant[Surface::SwapSource(variant.targets[0].swap, component)] = setup.blendConstant[component];

        glBlendColor(constant[0], constant[1], constant[2], constant[3]);
    }

    SetDepthStencil(request);
    glUseProgram(program->name);
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER, GpuGlsl::BINDING_TRIANGLES, ringBuffer, static_cast<GLintptr>(triangleOffset), static_cast<GLsizeiptr>(triangleBytes));
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER, GpuGlsl::BINDING_PLANES, ringBuffer, static_cast<GLintptr>(planeOffset), static_cast<GLsizeiptr>(planeBytes));
    glBindBufferRange(GL_SHADER_STORAGE_BUFFER, GpuGlsl::BINDING_UBOS, ringBuffer, static_cast<GLintptr>(uboOffset), static_cast<GLsizeiptr>(uboBytes));
    glBindBufferRange(GL_UNIFORM_BUFFER, GpuGlsl::BINDING_CONSTS, ringBuffer, static_cast<GLintptr>(constOffset), static_cast<GLsizeiptr>(constBytes));

    for (U32 slot = 0; slot < GpuGlsl::SLOTS; ++slot)
    {
        if (((slots.usedTextures >> slot) & 1u) != 0u) glBindTextureUnit(slot, uses[slot].texture);
    }

    glViewport(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height));
    glScissor(area.x1, area.y1, area.x2 - area.x1 + 1, area.y2 - area.y1 + 1);

    for (U32 sample = 0; sample < samples; ++sample)
    {
        const GLuint framebuffer = Framebuffer(names, count, depth != nullptr ? depth->texture : 0u, sample);

        if (framebuffer == 0u) return false;

        // Cada amostra é uma camada: a geometria anda até a amostra cair no centro do pixel, e o shader calcula no centro de verdade.
        params.shiftX = static_cast<float>(128 - setup.sampleX[sample]) / 256.0f;
        params.shiftY = static_cast<float>(128 - setup.sampleY[sample]) / 256.0f;

        const U64 paramsOffset = Reserve(sizeof(params));

        std::memcpy(ringMap + paramsOffset, &params, sizeof(params));
        glBindBufferRange(GL_UNIFORM_BUFFER, GpuGlsl::BINDING_PARAMS, ringBuffer, static_cast<GLintptr>(paramsOffset), sizeof(params));
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(triangleCount * 3u));
    }

    for (U32 index = 0; index < count; ++index)
    {
        if (targets[index] != nullptr) MarkDirty(*targets[index], area);
    }

    if (depth != nullptr && ((setup.depthControl & 2u) != 0u || request.stencil)) MarkDirty(*depth, area);

    ++counters.draws;
    counters.geometryTriangles += triangleCount;
    Kick();
    laps.Mark(PHASE_DRAW);

    if (traceEnabled)
    {
        LOG_INFO(Log::Category::Device,
                 "gpu gl: submission %u draw %u: program 0x%llx triangles %llu area %d,%d..%d,%d samples %u targets %u (0x%llx format 0x%x swap %u control 0x%x blend 0x%x) "
                 "depth %u 0x%llx mode %u control 0x%x stencil %u control 0x%x",
                 request.submission, request.ordinal, static_cast<unsigned long long>(variant.program), static_cast<unsigned long long>(triangleCount), area.x1,
                 area.y1, area.x2, area.y2, samples, count, static_cast<unsigned long long>(count != 0u ? targets[0]->address : 0u),
                 count != 0u ? request.targets[0].format : 0u, count != 0u ? request.targets[0].swap : 0u, count != 0u ? request.targets[0].control : 0u,
                 count != 0u ? request.targets[0].blend : 0u, request.depth ? 1u : 0u, static_cast<unsigned long long>(depth != nullptr ? depth->address : 0u),
                 variant.depthMode, setup.depthControl, request.stencil ? 1u : 0u, setup.stencilControl);
    }

    return true;
}

bool GpuMetal::Enabled()
{
    std::call_once(startOnce, Start);

    return available.load(std::memory_order_relaxed) && active.load(std::memory_order_relaxed);
}

void GpuMetal::SetActive(bool value)
{
    active.store(value);
}

Types::U8* GpuMetal::GmemStorage(Types::U64)
{
    return nullptr;
}

bool GpuMetal::Draw(const GpuMemory::Space& space, const GpuMetal::DrawRequest& request)
{
    bool drawn = false;

    Call([&] {
        currentSpace = &space;
        drawn = DrawOnDevice(request);
        if (!drawn) ++counters.drawRefusals;
    });

    return drawn;
}

static bool FillDepth(Surf& surface, const Rect& rect, const U8* packed, U32 byteMask)
{
    const GLuint framebufferNames[1] = { 0u };
    U32 word = 0;

    if (surface.desc.format != GpuRegs::FMT6_8_8_8_8_UNORM) return false;
    if (!Ensure(surface, rect, (byteMask & 0xFu) == 0xFu)) return false;

    std::memcpy(&word, packed, 4u);
    glScissor(rect.x1, rect.y1, rect.x2 - rect.x1 + 1, rect.y2 - rect.y1 + 1);
    glDepthMask(GL_TRUE);
    glStencilMaskSeparate(GL_FRONT_AND_BACK, 0xFFu);

    for (U32 sample = 0; sample < surface.samples; ++sample)
    {
        const GLuint framebuffer = Framebuffer(framebufferNames, 0u, surface.texture, sample);
        const float depth = static_cast<float>(word & 0xFFFFFFu) / 16777216.0f;
        const GLint stencil = static_cast<GLint>(word >> 24);

        if (framebuffer == 0u) return false;

        if ((byteMask & 0xFu) == 0xFu) glClearNamedFramebufferfi(framebuffer, GL_DEPTH_STENCIL, 0, depth, stencil);
        else if ((byteMask & 0xFu) == 0x7u) glClearNamedFramebufferfv(framebuffer, GL_DEPTH, 0, &depth);
        else return false;
    }

    MarkDirty(surface, rect);

    return true;
}

static bool FillOnDevice(Surface::View& view, U32 x, U32 y, U32 width, U32 height, const U8* packed, U32 byteMask)
{
    const Surface::Desc& desc = view.desc;
    const bool gmem = desc.address >= GpuExec::GMEM_IOVA;
    const U32 fullMask = (1u << view.bytesPerPixel) - 1u;

    if (width == 0u || height == 0u) return true;

    // O mesmo endereço pode já ter dono: profundidade e estêncil, ou uma superfície com várias amostras.
    for (Surf* surface : surfaces)
    {
        if (surface->space != (gmem ? 0u : spaceId) || surface->address != desc.address || surface->pitch != desc.pitch || surface->tileMode != desc.tileMode ||
            surface->ubwc != desc.ubwc)
        {
            continue;
        }

        const U32 samples = surface->samples;

        if (x % samples != 0u || width % samples != 0u || y + height > surface->height) continue;

        const Rect rect = { static_cast<I32>(x / samples), static_cast<I32>(y), static_cast<I32>((x + width) / samples) - 1, static_cast<I32>(y + height) - 1 };

        if (surface->kind == Class::DepthStencil)
        {
            if (FillDepth(*surface, rect, packed, byteMask)) return true;

            continue;
        }

        if (samples == 1u || Info(surface->kind).bytes != view.bytesPerPixel || (byteMask & fullMask) != fullMask) continue;
        if (!Ensure(*surface, rect, true)) return false;

        glClearTexSubImage(surface->texture, 0, rect.x1, rect.y1, 0, rect.x2 - rect.x1 + 1, rect.y2 - rect.y1 + 1, static_cast<GLsizei>(samples),
                           Info(surface->kind).format, Info(surface->kind).type, packed);
        MarkDirty(*surface, rect);

        return true;
    }

    if ((byteMask & fullMask) != fullMask) return Refuse("partial clear", byteMask);

    Class kind = RenderClass(desc.format);

    if (kind == Class::None)
    {
        // Só os bytes importam num preenchimento.
        kind = view.bytesPerPixel == 1u ? Class::R8 : (view.bytesPerPixel == 2u ? Class::Rg8 : (view.bytesPerPixel == 4u ? Class::Rgba8 : Class::None));
    }

    if (kind == Class::None) return Refuse("clear format", desc.format);

    Surf* surface = SurfaceFor(desc, gmem, 1u, kind);

    if (surface == nullptr) return Refuse("clear shape", desc.format);

    const Rect rect = { static_cast<I32>(x), static_cast<I32>(y), static_cast<I32>(x + width) - 1, static_cast<I32>(y + height) - 1 };

    if (!Ensure(*surface, rect, true)) return false;

    glClearTexSubImage(surface->texture, 0, rect.x1, rect.y1, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height), 1, Info(kind).format, Info(kind).type,
                       packed);

    const bool solid = Empty(surface->dirty) || Inside(surface->dirty, rect);

    MarkDirty(*surface, rect);
    surface->solid = solid;
    std::memcpy(surface->solidBytes, packed, 16u);
    ++counters.fills;

    return true;
}

bool GpuMetal::Fill(const GpuMemory::Space& space, Surface::View& view, Types::U32 x, Types::U32 y, Types::U32 width, Types::U32 height,
                    const Types::U8* packed, Types::U32 byteMask)
{
    bool filled = false;

    Call([&] {
        currentSpace = &space;
        Laps laps;

        filled = FillOnDevice(view, x, y, width, height, packed, byteMask);
        laps.Mark(PHASE_CLEAR);
    });

    return filled;
}

// glCopyImageSubData só passa bytes entre formatos da mesma família.
static bool SameBits(Class a, Class b)
{
    const auto packed = [](Class kind) { return kind == Class::Rgba8 || kind == Class::Rgb10A2; };

    return a == b || (packed(a) && packed(b));
}

// "exact": a cópia vai chegar a esta superfície, então ela tem de aceitar os bytes de "kind". Sem isso serve qualquer uma do tamanho.
static Surf* CopySurface(const Surface::View& view, U32 samples, Class kind, bool exact)
{
    const bool gmem = view.desc.address >= GpuExec::GMEM_IOVA;

    for (Surf* surface : surfaces)
    {
        if (surface->space == (gmem ? 0u : spaceId) && surface->address == view.desc.address && surface->pitch == view.desc.pitch &&
            surface->tileMode == view.desc.tileMode && surface->ubwc == view.desc.ubwc && surface->samples == samples && surface->height >= view.desc.height &&
            surface->kind != Class::DepthStencil && Info(surface->kind).bytes == view.bytesPerPixel && (!exact || SameBits(surface->kind, kind)))
        {
            surface->used = ++useClock;

            return surface;
        }
    }

    return SurfaceFor(view.desc, gmem, samples, kind);
}

static const char* const FULL_TRIANGLE = R"GLSL(#version 460 core
void main() { gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.5, 1.0); }
)GLSL";

// A média é por byte, com o mesmo arredondamento de GpuResolve.cpp.
static const char* const AVERAGE = R"GLSL(#version 460 core
layout(binding = 0) uniform sampler2DArray dmImage;
layout(location = 0) uniform ivec4 dmMove;
layout(location = 0) out vec4 dmColor;
void main()
{
    vec4 sum = vec4(0.0);
    for (int sampleIndex = 0; sampleIndex < dmMove.z; ++sampleIndex) sum += round(texelFetch(dmImage, ivec3(ivec2(gl_FragCoord.xy) + dmMove.xy, sampleIndex), 0) * 255.0);
    dmColor = floor((sum + float(dmMove.z / 2)) / float(dmMove.z)) / 255.0;
}
)GLSL";

static bool AverageSamples(const Surf& from, const Rect& fromRect, const Surf& to, const Rect& toRect)
{
    if (averageProgram == 0u)
    {
        const GLuint vertex = Compile(GL_VERTEX_SHADER, FULL_TRIANGLE, "the resolve vertex shader");
        const GLuint fragment = Compile(GL_FRAGMENT_SHADER, AVERAGE, "the resolve shader");

        if (vertex == 0u || fragment == 0u) return false;

        averageProgram = glCreateProgram();
        glAttachShader(averageProgram, vertex);
        glAttachShader(averageProgram, fragment);
        glLinkProgram(averageProgram);
        glDeleteShader(vertex);
        glDeleteShader(fragment);
    }

    const GLuint framebuffer = Framebuffer(&to.texture, 1u, 0u, 0u);

    if (framebuffer == 0u) return false;

    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisablei(GL_BLEND, 0u);
    glColorMaski(0u, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glUseProgram(averageProgram);
    glProgramUniform4i(averageProgram, 0, fromRect.x1 - toRect.x1, fromRect.y1 - toRect.y1, static_cast<GLint>(from.samples), 0);
    glBindTextureUnit(0u, from.texture);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glViewport(0, 0, static_cast<GLsizei>(to.width), static_cast<GLsizei>(to.height));
    glScissor(toRect.x1, toRect.y1, toRect.x2 - toRect.x1 + 1, toRect.y2 - toRect.y1 + 1);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    return true;
}

static bool CopyOnDevice(Surface::View& source, U32 sourceX, U32 sourceY, Surface::View& destination, U32 destinationX, U32 destinationY, U32 width, U32 height,
                         U32 sourceSamples, U32 destinationSamples, U32 mode)
{
    if (width == 0u || height == 0u) return true;
    if (source.bytesPerPixel != destination.bytesPerPixel) return Refuse("copy between pixel sizes", source.bytesPerPixel);
    Class kind = RenderClass(destination.desc.format);

    if (kind == Class::None)
    {
        kind = source.bytesPerPixel == 1u ? Class::R8 : (source.bytesPerPixel == 2u ? Class::Rg8 : (source.bytesPerPixel == 4u ? Class::Rgba8 : Class::None));
    }

    if (kind == Class::None) return Refuse("copy format", destination.desc.format);

    Surf* from = CopySurface(source, sourceSamples, kind, false);

    if (from == nullptr) return Refuse("copy source shape", source.desc.format);

    const Rect fromRect = { static_cast<I32>(sourceX), static_cast<I32>(sourceY), static_cast<I32>(sourceX + width) - 1, static_cast<I32>(sourceY + height) - 1 };

    if (!Ensure(*from, fromRect, false)) return false;

    // Os bytes passam iguais, então o destino guarda a mesma classe da origem quando ainda não tem dono.
    Surf* to = CopySurface(destination, destinationSamples, from->kind, true);

    if (to == nullptr || to == from) return Refuse("copy destination shape", destination.desc.format);

    const Rect toRect = { static_cast<I32>(destinationX), static_cast<I32>(destinationY), static_cast<I32>(destinationX + width) - 1,
                          static_cast<I32>(destinationY + height) - 1 };

    const bool average = mode == GpuMetalMsl::COPY_AVERAGE && sourceSamples > 1u;

    if (average && (to->kind == Class::Rgb10A2 || to->kind == Class::Rgba16F || to->kind == Class::Rgb565 || from->kind != to->kind)) return Refuse("multisample resolve", source.desc.format);
    if (!Ensure(*to, toRect, true) || !Inside(fromRect, from->valid)) return Refuse("copy settle", source.desc.format);

    if (average)
    {
        if (!AverageSamples(*from, fromRect, *to, toRect)) return false;

        MarkDirty(*to, toRect);
        ++counters.copies;

        return true;
    }

    for (U32 sample = 0; sample < destinationSamples; ++sample)
    {
        glCopyImageSubData(from->texture, GL_TEXTURE_2D_ARRAY, 0, fromRect.x1, fromRect.y1, 0, to->texture, GL_TEXTURE_2D_ARRAY, 0, toRect.x1, toRect.y1,
                           static_cast<GLint>(sample), static_cast<GLsizei>(width), static_cast<GLsizei>(height), 1);
    }

    MarkDirty(*to, toRect);
    ++counters.copies;

    return true;
}

bool GpuMetal::Copy(const GpuMemory::Space& space, Surface::View& source, Types::U32 sourceX, Types::U32 sourceY, Surface::View& destination,
                    Types::U32 destinationX, Types::U32 destinationY, Types::U32 width, Types::U32 height, Types::U32 sourceSamples,
                    Types::U32 destinationSamples, Types::U32 mode)
{
    bool copied = false;

    Call([&] {
        currentSpace = &space;
        Laps laps;

        copied = CopyOnDevice(source, sourceX, sourceY, destination, destinationX, destinationY, width, height, sourceSamples, destinationSamples, mode);
        laps.Mark(PHASE_COPY);
    });

    return copied;
}

bool GpuMetal::Dispatch(const GpuMemory::Space&, const DispatchRequest&) { return false; }
bool GpuMetal::GeometrySupported() { return false; }
bool GpuMetal::BuildGeometry(const GpuMemory::Space&, const GeometryRequest&) { return false; }
bool GpuMetal::HasGeometry(Types::U64) { return false; }
Types::U64 GpuMetal::GeometryBytes() { return 0; }
Types::U64 GpuMetal::NativeTextureBytes() { return textureBytes; }
Types::U64 GpuMetal::DecodedTextureBytes() { return 0; }
void GpuMetal::ReleaseGeometry(Types::U64) {}
void GpuMetal::ReleaseAllGeometry() {}

void GpuMetal::BeginSubmission(const GpuMemory::Space& space, Types::U64 pageTable)
{
    if (!GpuMetal::Enabled()) return;

    Call([&] {
        currentSpace = &space;
        spaceId = pageTable | 1ull;
        ++epoch; // o guest pode ter escrito em qualquer página desde o envio anterior
    });
}

void GpuMetal::EndSubmission()
{
    if (!available.load() || currentSpace == nullptr) return;

    Call([] {
        WriteBackSystem();
        currentSpace = nullptr;
    });
}

// Tempo de processador desta thread. Bem menor que o do relógio, a thread esperou: a placa, o disco (memória paginada) ou a vez.
static U64 ThreadNanos()
{
    FILETIME created, exited, kernel, user;

    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) return 0u;

    const auto ticks = [](const FILETIME& time) { return (static_cast<U64>(time.dwHighDateTime) << 32) | time.dwLowDateTime; };

    return (ticks(kernel) + ticks(user)) * 100u;
}

static PROCESS_MEMORY_COUNTERS_EX ProcessMemory()
{
    PROCESS_MEMORY_COUNTERS_EX memory = {};

    memory.cb = sizeof(memory);
    K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory));

    return memory;
}

void GpuMetal::RunOnDevice(void (*work)(void*), void* opaque)
{
    if (!GpuMetal::Enabled()) return work(opaque);

    const U64 asked = Clock::HostNanos();

    Call([&] {
        const U64 start = Clock::HostNanos();
        const U64 busy = ThreadNanos();
        const GpuMetal::Counters before = counters;
        const GpuDraw::Counters drawn = GpuDraw::Totals();
        const PROCESS_MEMORY_COUNTERS_EX memory = ProcessMemory();

        std::fill(phaseNanos, phaseNanos + PHASE_COUNT, 0u);
        longestNanos = 0u;
        work(opaque);

        const U64 elapsed = Clock::HostNanos() - start;

        lastSubmission.store(Clock::HostNanos());

        if (elapsed < SLOW_SUBMISSION_NANOS) return;

        const auto spent = [](U64 now, U64 then) { return static_cast<double>(now - then) / 1e6; };

        LOG_INFO(Log::Category::Device,
                 "gpu gl: slow submission: %.0f ms (%.0f ms of this thread's processor, %.0f ms to start), %llu draws, %llu in software while compiling, "
                 "shader wait %.0f ms, uploads %.0f ms, read-back %.0f ms of which waiting %.0f ms",
                 static_cast<double>(elapsed) / 1e6, spent(ThreadNanos(), busy), spent(start, asked), static_cast<unsigned long long>(counters.draws - before.draws),
                 static_cast<unsigned long long>(counters.compileSkips - before.compileSkips), spent(counters.compileNanos, before.compileNanos),
                 spent(counters.decodeNanos, before.decodeNanos), spent(counters.encodeNanos, before.encodeNanos), spent(counters.waitNanos, before.waitNanos));

        const PROCESS_MEMORY_COUNTERS_EX after = ProcessMemory();
        std::string phases;

        for (U32 phase = 0; phase < PHASE_COUNT; ++phase)
        {
            char text[64];

            std::snprintf(text, sizeof(text), "%s %.0f, ", PHASE_NAMES[phase], spent(phaseNanos[phase], 0u));
            phases += text;
        }

        // Conjunto residente bem menor que o reservado: o Windows pôs parte da memória no arquivo de paginação.
        LOG_INFO(Log::Category::Device, "gpu gl:   ms by phase: %svertices %.0f, software pixels %.0f; longest single step: %s %.0f ms; %lu page faults, %llu of %llu MB resident",
                 phases.c_str(), spent(GpuDraw::Totals().vertexNanos, drawn.vertexNanos), spent(GpuDraw::Totals().rasterNanos, drawn.rasterNanos),
                 PHASE_NAMES[longestPhase], spent(longestNanos, 0u), after.PageFaultCount - memory.PageFaultCount,
                 static_cast<unsigned long long>(after.WorkingSetSize >> 20), static_cast<unsigned long long>(after.PrivateUsage >> 20));
        announced = true;
    });
}

void GpuMetal::ReleaseGuestResources()
{
    if (!available.load()) return;

    Call([] {
        for (Surf* surface : surfaces) surface->dirty = None();
        while (!surfaces.empty()) DeleteSurface(surfaces.back());
        for (const auto& entry : textures) glDeleteTextures(1, &entry.second.texture);
        textures.clear();
        textureBytes = 0u;
        deferred.clear();
        ++epoch;
    });
}

bool GpuMetal::Pending()
{
    return !deferred.empty() || std::any_of(surfaces.begin(), surfaces.end(), [](const Surf* surface) { return !Empty(surface->dirty); });
}

bool GpuMetal::PendingWrites(Types::U64 iova, Types::U64 bytes)
{
    if (!deferred.empty() && iova < deferredHigh && deferredLow < iova + bytes) return true;

    for (const Surf* surface : surfaces)
    {
        U64 first = 0;
        U64 last = 0;

        if (Empty(surface->dirty) || (!surface->gmem && surface->space != spaceId)) continue;

        Range(*surface, first, last);

        if (first < iova + bytes && iova < last) return true;
    }

    return false;
}

// Quem chama vai ler ou escrever a memória por software, GMEM inclusive: tudo volta à RAM e nada na placa é dado como certo depois.
void GpuMetal::Flush()
{
    if (!available.load() || currentSpace == nullptr) return;

    Call([] {
        std::vector<Surf*> chosen;

        for (Surf* surface : surfaces)
        {
            if (!Empty(surface->dirty) && (surface->gmem || surface->space == spaceId)) chosen.push_back(surface);
        }

        if (!chosen.empty()) WriteBack(chosen);

        for (Surf* surface : surfaces)
        {
            if (surface->gmem) surface->valid = None();
        }

        WriteBackSystem();
        ++epoch;
    });
}

bool GpuMetal::Read(const GpuMemory::Space& space, Types::U64 iova, void* data, Types::U64 bytes)
{
    if (GpuMetal::Enabled() && currentSpace != nullptr && GpuMetal::PendingWrites(iova, bytes))
    {
        Call([&] {
            SettleOverlaps(iova, iova + bytes, nullptr);
            if (iova < deferredHigh && deferredLow < iova + bytes) ApplyDeferred();
        });
    }

    return GpuMemory::Read(space, iova, data, bytes);
}

bool GpuMetal::DeferWrite(const GpuMemory::Space& space, Types::U64 iova, const void* data, Types::U64 bytes)
{
    if (!GpuMetal::Enabled() || currentSpace == nullptr) return false;
    if (bytes == 0u || bytes > sizeof(Deferred::data) || (iova & GpuMemory::PAGE_OFFSET_MASK) + bytes > GpuMemory::PAGE_BYTES) return false;

    U8* host = space.page(space.opaque, iova & ~GpuMemory::PAGE_OFFSET_MASK, true);

    if (host == nullptr) return false;

    Deferred write;

    write.iova = iova;
    write.host = host + (iova & GpuMemory::PAGE_OFFSET_MASK);
    write.bytes = static_cast<U32>(bytes);
    std::memcpy(write.data, data, bytes);
    deferred.push_back(write);
    deferredLow = std::min(deferredLow, iova);
    deferredHigh = std::max(deferredHigh, iova + bytes);

    return true;
}

void GpuMetal::SetCompletionNotifier(void (*)()) {}
Types::U64 GpuMetal::Submit() { return 0; }
void GpuMetal::Kick() {}
bool GpuMetal::Completed(Types::U64) { return true; }
bool GpuMetal::Timing(Types::U64, TicketTiming&) { return false; }
void GpuMetal::WaitForTicket(Types::U64) {}

const GpuMetal::Counters& GpuMetal::Totals()
{
    return counters;
}

void GpuMetal::ResetTotals()
{
    counters = {};
}

void GpuMetal::ReportRefusals()
{
    if (!available.load()) return;

    LOG_INFO(Log::Category::Device,
             "gpu gl: %llu draws on the host GPU, %llu in software, %llu clears, %llu copies, %llu shaders (%llu ready from earlier runs, %.0f ms compiling, %.0f ms waited, %llu draws in software meanwhile), %llu read-backs (%.0f ms waiting, %.0f ms total), "
             "%llu texture uploads (%.0f ms)",
             static_cast<unsigned long long>(counters.draws), static_cast<unsigned long long>(counters.drawRefusals), static_cast<unsigned long long>(counters.fills),
             static_cast<unsigned long long>(counters.copies), static_cast<unsigned long long>(counters.compiles),
             static_cast<unsigned long long>(counters.compilesRecalled), static_cast<double>(compileNanos.load()) / 1e6,
             static_cast<double>(counters.compileNanos) / 1e6, static_cast<unsigned long long>(counters.compileSkips),
             static_cast<unsigned long long>(counters.flushes), static_cast<double>(counters.waitNanos) / 1e6, static_cast<double>(counters.encodeNanos) / 1e6,
             static_cast<unsigned long long>(counters.pagesMapped), static_cast<double>(counters.decodeNanos) / 1e6);

    for (const Refusal& refusal : refusals)
    {
        LOG_INFO(Log::Category::Device, "gpu gl:   software %llu times: %s (0x%llx)", static_cast<unsigned long long>(refusal.count), refusal.why,
                 static_cast<unsigned long long>(refusal.detail));
    }
}

// A escala de imagem do HostGpu continua no software.
bool HostGpu::Available() { return false; }
bool HostGpu::ScaleRgba(const Types::U8*, Types::U8*, const Scale&) { return false; }
