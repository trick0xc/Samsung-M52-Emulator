// Repete, fora do Android, os envios do anel a6xx gravados com DM2Q_GPU_RECORD_RING=arquivo. Serve para medir e para comparar
// a GPU do host com o rasterizador por software, envio a envio.
//
//   gpu-replay arquivo [--mode sw|gl|compare] [--first N] [--count N] [--repeat N] [--pause MS] [--quiet] [--tolerance N]

#include "Clock.hpp"
#include "GpuBands.hpp"
#include "GpuDraw.hpp"
#include "GpuExec.hpp"
#include "GpuMemory.hpp"
#include "GpuMetal.hpp"
#include "HostOs.hpp"
#include "Log.hpp"
#include "Surface.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace
{
struct Page
{
    Types::U8* host;
    bool written;
};

struct Saved
{
    Types::U64 physical;
    std::vector<Types::U8> before;
    std::vector<Types::U8> after;
};

struct Slot
{
    Types::U64 table;
    Types::U64 iova;
    Types::U8* host;
    Types::U64 generation;
    bool writable;
};

struct TableKey
{
    Types::U64 table;
    Types::U64 iova;

    bool operator==(const TableKey& other) const { return table == other.table && iova == other.iova; }
};

struct TableHash
{
    std::size_t operator()(const TableKey& key) const
    {
        return static_cast<std::size_t>((key.iova >> 12) * 0x9E3779B97F4A7C15ull ^ key.table * 0xC2B2AE3D27D4EB4Full);
    }
};
}

static std::unordered_map<Types::U64, Types::U8*> physicalPages;
static std::unordered_map<TableKey, Types::U64, TableHash> mappings;
static std::unordered_map<Types::U64, Saved> writtenPages;
static std::vector<std::unique_ptr<Types::U8[]>> pool;
static std::size_t poolUsed = ~static_cast<std::size_t>(0);
static Types::U64 currentTable;
static Types::U64 generation = 1u;
static bool tracking;
static Types::U64 faults;
static std::mutex pageMutex;
static constexpr std::size_t POOL_BYTES = 16u << 20;

static Types::U8* NewPage()
{
    if (poolUsed + GpuMemory::PAGE_BYTES > POOL_BYTES || pool.empty())
    {
        pool.emplace_back(new Types::U8[POOL_BYTES + GpuMemory::PAGE_BYTES]);
        poolUsed = 0u;
    }

    const std::uintptr_t base = (reinterpret_cast<std::uintptr_t>(pool.back().get()) + 4095u) & ~static_cast<std::uintptr_t>(4095u);
    Types::U8* page = reinterpret_cast<Types::U8*>(base) + poolUsed;

    poolUsed += GpuMemory::PAGE_BYTES;
    std::memset(page, 0, GpuMemory::PAGE_BYTES);

    return page;
}

static Types::U8* ReplayPage(void*, Types::U64 iova, bool write)
{
    static thread_local Slot slots[4096];
    Slot& slot = slots[(iova >> 12) & 4095u];

    if (slot.generation == generation && slot.table == currentTable && slot.iova == iova && (slot.writable || !write)) return slot.host;

    std::lock_guard<std::mutex> lock(pageMutex);
    const auto mapped = mappings.find({ currentTable, iova });

    if (mapped == mappings.end())
    {
        // A gravação só tem as páginas que o software tocou; o OpenGL carrega a textura inteira. O que falta vale zero.
        static Types::U8 blank[2u * GpuMemory::PAGE_BYTES];

        ++faults;

        return write ? nullptr : reinterpret_cast<Types::U8*>((reinterpret_cast<std::uintptr_t>(blank) + 4095u) & ~static_cast<std::uintptr_t>(4095u));
    }

    Types::U8* host = physicalPages[mapped->second];

    if (write && tracking && writtenPages.find(mapped->second) == writtenPages.end())
    {
        Saved& saved = writtenPages[mapped->second];
        saved.physical = mapped->second;
        saved.before.assign(host, host + GpuMemory::PAGE_BYTES);
    }

    slot = { currentTable, iova, host, generation, write || !tracking };

    return host;
}

static void HookTable(void*, Types::U64 table, Types::U32)
{
    currentTable = table;
    ++generation;
}

static void HookInterrupt(void*) {}
static void HookPseudo(void*, Types::U32, Types::U64) {}

static GpuExec::Result Run(const GpuMemory::RingSubmit& submit, const std::vector<Types::U32>& words, double& millis)
{
    const GpuMemory::Space space = { ReplayPage, nullptr };
    const GpuExec::RingHooks hooks = { nullptr, HookTable, HookInterrupt, HookPseudo, submit.pageTable };

    currentTable = submit.pageTable;
    ++generation;

    struct Work
    {
        const GpuMemory::RingSubmit& submit;
        const std::vector<Types::U32>& words;
        const GpuMemory::Space& space;
        const GpuExec::RingHooks& hooks;
        GpuExec::Result result;
    };

    Work work = { submit, words, space, hooks, {} };
    const Types::U64 start = Clock::HostNanos();

    GpuMetal::RunOnDevice([](void* opaque) {
        Work& job = *static_cast<Work*>(opaque);

        job.result = GpuExec::ExecuteRing(job.submit.slot, job.space, job.words.data(), job.submit.dwords, job.submit.sequence, job.hooks);
    }, &work);

    const GpuExec::Result& result = work.result;

    millis = static_cast<double>(Clock::HostNanos() - start) / 1e6;

    return result;
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    HostOs::Initialise();

    Log::Config logging = Log::DefaultConfig();

    logging.maxLevel = Log::Level::Info;
    logging.enabledCategories = ~0u;
    Log::Initialise(logging);

    const char* path = nullptr;
    std::string mode = "sw";
    Types::U32 first = 0u;
    Types::U32 count = 0xFFFFFFFFu;
    Types::U32 tolerance = 2u;
    Types::U32 repeats = 1u;
    Types::U32 pause = 0u; // tempo para os shaders de rodadas anteriores ficarem prontos, como na partida do emulador
    bool quiet = false;

    for (int index = 1; index < argc; ++index)
    {
        const std::string argument = argv[index];

        if (argument == "--mode" && index + 1 < argc) mode = argv[++index];
        else if (argument == "--first" && index + 1 < argc) first = static_cast<Types::U32>(std::strtoul(argv[++index], nullptr, 0));
        else if (argument == "--count" && index + 1 < argc) count = static_cast<Types::U32>(std::strtoul(argv[++index], nullptr, 0));
        else if (argument == "--tolerance" && index + 1 < argc) tolerance = static_cast<Types::U32>(std::strtoul(argv[++index], nullptr, 0));
        else if (argument == "--repeat" && index + 1 < argc) repeats = static_cast<Types::U32>(std::strtoul(argv[++index], nullptr, 0));
        else if (argument == "--pause" && index + 1 < argc) pause = static_cast<Types::U32>(std::strtoul(argv[++index], nullptr, 0));
        else if (argument == "--quiet") quiet = true;
        else path = argv[index];
    }

    std::FILE* file = path != nullptr ? std::fopen(path, "rb") : nullptr;
    Types::U32 magic = 0;

    if (file == nullptr || std::fread(&magic, 4, 1, file) != 1u || magic != GpuMemory::RING_MAGIC)
    {
        std::printf("uso: gpu-replay arquivo [--mode sw|gl|compare] [--first N] [--count N] [--repeat N] [--pause MS] [--quiet] [--tolerance N]\n");

        return 2;
    }

    GpuBands::Start();
    GpuExec::SetPipelineEnabled(true);

    if (mode == "sw") GpuMetal::SetActive(false);
    else if (!GpuMetal::Enabled())
    {
        std::printf("a GPU do host nao abriu\n");

        return 3;
    }

    if (pause != 0u) std::this_thread::sleep_for(std::chrono::milliseconds(pause));

    Types::U32 type = 0;
    Types::U32 submitted = 0;
    Types::U64 draws = 0;
    double total = 0.0;
    double totalReference = 0.0;
    Types::U32 worst = 0u;
    Types::U32 failedSubmits = 0u;

    while (true)
    {
        if (std::fread(&type, 4, 1, file) != 1u)
        {
            if (--repeats == 0u) break;

            std::fseek(file, 4, SEEK_SET);

            continue;
        }

        if (type == GpuMemory::RING_PAGE)
        {
            GpuMemory::RingPage page;

            if (std::fread(&page, sizeof(page), 1, file) != 1u) break;

            Types::U8*& host = physicalPages[page.physical];

            if (host == nullptr) host = NewPage();
            if (page.bytes != 0u && std::fread(host, 1, GpuMemory::PAGE_BYTES, file) != GpuMemory::PAGE_BYTES) break;

            mappings[{ page.pageTable, page.iova }] = page.physical;

            continue;
        }

        GpuMemory::RingSubmit submit;

        if (type != GpuMemory::RING_SUBMIT || std::fread(&submit, sizeof(submit), 1, file) != 1u) break;

        std::vector<Types::U32> words(submit.dwords);

        if (std::fread(words.data(), 4, submit.dwords, file) != submit.dwords) break;

        Surface::SetHighestBankBit(submit.highestBankBit);

        const Types::U32 index = submitted++;

        if (index >= first + count && count != 0xFFFFFFFFu) break;

        const bool compare = mode == "compare" && index >= first;
        double millis = 0.0;
        double reference = 0.0;
        GpuExec::Result result = {};

        if (!compare)
        {
            if (index < first) GpuMetal::SetActive(false);
            result = Run(submit, words, millis);
            if (index < first) GpuMetal::SetActive(mode != "sw");
        }
        else
        {
            std::unique_ptr<GpuExec::Context> saved(new GpuExec::Context(*GpuExec::ContextFor(submit.slot)));
            std::vector<Types::U8> gmem(GpuExec::Gmem(), GpuExec::Gmem() + GpuExec::GMEM_BYTES);

            tracking = true;
            writtenPages.clear();
            GpuMetal::SetActive(false);
            Run(submit, words, reference);

            for (auto& entry : writtenPages)
            {
                Types::U8* host = physicalPages[entry.first];

                entry.second.after.assign(host, host + GpuMemory::PAGE_BYTES);
                std::memcpy(host, entry.second.before.data(), GpuMemory::PAGE_BYTES);
            }

            std::vector<Types::U8> gmemAfter(GpuExec::Gmem(), GpuExec::Gmem() + GpuExec::GMEM_BYTES);
            std::memcpy(GpuExec::Gmem(), gmem.data(), gmem.size());
            *GpuExec::ContextFor(submit.slot) = *saved;
            GpuMetal::SetActive(true);
            result = Run(submit, words, millis);

            Types::U64 different = 0u;
            Types::U64 beyond = 0u;
            Types::U32 largest = 0u;
            Types::U64 bytes = 0u;
            Types::U64 pagesOnlyOne = 0u;
            Types::U32 listed = 0u;

            for (auto& entry : writtenPages)
            {
                Types::U8* host = physicalPages[entry.first];

                if (entry.second.after.empty())
                {
                    entry.second.after = entry.second.before;
                    ++pagesOnlyOne;
                }

                Types::U32 pageDifferent = 0u;
                Types::U32 pageFirst = 0u;

                for (Types::U32 byte = 0; byte < GpuMemory::PAGE_BYTES; ++byte)
                {
                    const Types::U32 delta = static_cast<Types::U32>(std::abs(static_cast<int>(host[byte]) - static_cast<int>(entry.second.after[byte])));

                    ++bytes;
                    if (delta == 0u) continue;
                    ++different;
                    if (delta > tolerance) ++beyond;
                    if (delta > tolerance && pageDifferent++ == 0u) pageFirst = byte;
                    if (delta > largest) largest = delta;
                }

                if (pageDifferent != 0u && listed++ < 6u)
                {
                    Types::U64 iova = 0u;

                    for (const auto& mapping : mappings)
                    {
                        if (mapping.second == entry.first) iova = mapping.first.iova;
                    }

                    std::printf("  pagina iova 0x%llx: %u bytes diferentes, primeiro em 0x%x: antes %02x %02x %02x %02x, sw %02x %02x %02x %02x, gl %02x %02x %02x %02x\n",
                                static_cast<unsigned long long>(iova), pageDifferent, pageFirst, entry.second.before[pageFirst & ~3u], entry.second.before[(pageFirst & ~3u) + 1u],
                                entry.second.before[(pageFirst & ~3u) + 2u], entry.second.before[(pageFirst & ~3u) + 3u], entry.second.after[pageFirst & ~3u],
                                entry.second.after[(pageFirst & ~3u) + 1u], entry.second.after[(pageFirst & ~3u) + 2u], entry.second.after[(pageFirst & ~3u) + 3u],
                                host[pageFirst & ~3u], host[(pageFirst & ~3u) + 1u], host[(pageFirst & ~3u) + 2u], host[(pageFirst & ~3u) + 3u]);
                }

                std::memcpy(host, entry.second.after.data(), GpuMemory::PAGE_BYTES);
            }

            GpuMetal::ReleaseGuestResources();
            std::memcpy(GpuExec::Gmem(), gmemAfter.data(), gmemAfter.size());
            tracking = false;

            if (largest > worst) worst = largest;
            if (beyond != 0u) ++failedSubmits;

            if (!quiet || beyond != 0u)
            {
                std::printf("envio %u (seq %u anel %u): draws %u sw %.2f ms gl %.2f ms, bytes escritos %llu, diferentes %llu, acima de %u: %llu, maior %u%s\n",
                            index, submit.sequence, submit.slot, result.draws, reference, millis, static_cast<unsigned long long>(bytes),
                            static_cast<unsigned long long>(different), tolerance, static_cast<unsigned long long>(beyond), largest,
                            pagesOnlyOne != 0u ? " (paginas so do gl)" : "");
            }
        }

        if (index < first) continue;

        draws += result.draws;
        total += millis;
        totalReference += reference;

        Types::U32 issues = 0;

        for (Types::U32 kind = 0; kind < GpuExec::ISSUE_COUNT; ++kind) issues += result.issues[kind];

        if (!quiet && !compare)
        {
            std::printf("envio %u (seq %u anel %u): draws %u resolves %u blits %u escritas %u problemas %u em %.2f ms (gravado %.2f ms)\n", index,
                        submit.sequence, submit.slot, result.draws, result.resolves, result.blits, result.memoryWrites, issues, millis,
                        submit.micros / 1000.0);
        }
    }

    std::fclose(file);

    std::printf("total: %u envios, %llu draws, %.1f ms (%.3f ms por draw)", submitted, static_cast<unsigned long long>(draws), total,
                draws != 0u ? total / static_cast<double>(draws) : 0.0);

    if (mode == "compare") std::printf(", software %.1f ms, maior diferenca %u, envios acima da tolerancia %u", totalReference, worst, failedSubmits);

    std::printf(", draws falhos %llu, faltas de pagina %llu\n", static_cast<unsigned long long>(GpuDraw::Totals().failed),
                static_cast<unsigned long long>(faults));
    std::printf("tempo: vertices %.1f ms, fragmentos %.1f ms, em cache %llu\n", static_cast<double>(GpuDraw::Totals().vertexNanos) / 1e6,
                static_cast<double>(GpuDraw::Totals().rasterNanos) / 1e6, static_cast<unsigned long long>(GpuDraw::Totals().passCached));

    Types::U64 digest = 0;

    for (const auto& page : physicalPages)
    {
        Types::U64 hash = page.first;

        for (Types::U32 offset = 0; offset < GpuMemory::PAGE_BYTES; offset += 8u)
        {
            Types::U64 word = 0;

            std::memcpy(&word, page.second + offset, 8u);
            hash = (hash ^ word) * 0x9FB21C651E98DF25ull;
            hash ^= hash >> 32;
        }

        digest += hash;
    }

    std::printf("resumo da memoria: %016llx\n", static_cast<unsigned long long>(digest));

    if (mode != "sw") GpuMetal::ReportRefusals();

    GpuBands::Stop();
    Log::Flush();
    std::_Exit(failedSubmits != 0u ? 1 : 0);
}
