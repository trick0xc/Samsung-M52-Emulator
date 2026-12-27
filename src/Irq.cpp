#include "Irq.hpp"

#include <atomic>

static constexpr Types::U32 MAX_LINES = 1024;
static constexpr Types::U32 SLOT_COUNT = MAX_LINES + 1;

struct LineState
{
    std::atomic<bool> guard;
    std::atomic<bool> level;
    Types::U32 interruptId;
    Types::U32 coreIndex;
    const char* name;
};

static LineState lines[SLOT_COUNT];
static std::atomic<Types::U32> lineCount{0};
static std::atomic<Irq::Sink> sink{nullptr};
static void* sinkContext = nullptr;
static std::atomic<bool> sinkGuard{false};

static void Acquire(std::atomic<bool>& guard)
{
    while (guard.exchange(true, std::memory_order_acquire))
    {
        while (guard.load(std::memory_order_relaxed))
        {
        }
    }
}

static void Release(std::atomic<bool>& guard)
{
    guard.store(false, std::memory_order_release);
}

static bool IsValidLine(Irq::Line line)
{
    if (line == Irq::INVALID_LINE) return false;

    return line <= lineCount.load(std::memory_order_acquire);
}

static void Notify(Types::U32 coreIndex, Types::U32 interruptId, bool level)
{
    const Irq::Sink target = sink.load(std::memory_order_acquire);
    if (!target) return;

    Acquire(sinkGuard);
    target(sinkContext, coreIndex, interruptId, level);
    Release(sinkGuard);
}

Types::Status Irq::Initialise()
{
    for (Types::U32 index = 0; index < SLOT_COUNT; ++index)
    {
        lines[index].guard.store(false, std::memory_order_relaxed);
        lines[index].level.store(false, std::memory_order_relaxed);
        lines[index].interruptId = 0;
        lines[index].coreIndex = Irq::SHARED_CORE;
        lines[index].name = nullptr;
    }

    sinkContext = nullptr;
    sinkGuard.store(false, std::memory_order_relaxed);
    sink.store(nullptr, std::memory_order_release);
    lineCount.store(0, std::memory_order_release);

    return Types::Status::Ok;
}

void Irq::Shutdown()
{
    sinkContext = nullptr;
    sinkGuard.store(false, std::memory_order_relaxed);
    sink.store(nullptr, std::memory_order_release);
    lineCount.store(0, std::memory_order_release);
}

Types::Status Irq::SetSink(Irq::Sink newSink, void* context)
{
    if (!newSink) return Types::Status::InvalidArgument;
    if (sink.load(std::memory_order_acquire)) return Types::Status::Unsupported;

    sinkContext = context;
    sink.store(newSink, std::memory_order_release);

    return Types::Status::Ok;
}

Irq::Line Irq::AllocatePrivate(Types::U32 coreIndex, Types::U32 interruptId, const char* name)
{
    const Types::U32 count = lineCount.load(std::memory_order_relaxed);
    if (count >= MAX_LINES) return Irq::INVALID_LINE;

    const Irq::Line line = count + 1;

    lines[line].guard.store(false, std::memory_order_relaxed);
    lines[line].level.store(false, std::memory_order_relaxed);
    lines[line].interruptId = interruptId;
    lines[line].coreIndex = coreIndex;
    lines[line].name = name;
    lineCount.store(line, std::memory_order_release);

    return line;
}

Irq::Line Irq::Allocate(Types::U32 interruptId, const char* name)
{
    return Irq::AllocatePrivate(Irq::SHARED_CORE, interruptId, name);
}

void Irq::SetLevel(Irq::Line line, bool level)
{
    if (!IsValidLine(line)) return;

    LineState& state = lines[line];
    if (state.level.load(std::memory_order_relaxed) == level) return;

    Acquire(state.guard);

    if (state.level.load(std::memory_order_relaxed) != level)
    {
        state.level.store(level, std::memory_order_relaxed);
        Notify(state.coreIndex, state.interruptId, level);
    }

    Release(state.guard);
}

void Irq::Pulse(Irq::Line line)
{
    if (!IsValidLine(line)) return;

    LineState& state = lines[line];

    Acquire(state.guard);

    const bool resting = state.level.load(std::memory_order_relaxed);

    state.level.store(!resting, std::memory_order_relaxed);
    Notify(state.coreIndex, state.interruptId, !resting);

    state.level.store(resting, std::memory_order_relaxed);
    Notify(state.coreIndex, state.interruptId, resting);

    Release(state.guard);
}

bool Irq::CurrentLevel(Irq::Line line)
{
    if (!IsValidLine(line)) return false;

    return lines[line].level.load(std::memory_order_relaxed);
}

Types::U32 Irq::InterruptIdOf(Irq::Line line)
{
    if (!IsValidLine(line)) return 0;

    return lines[line].interruptId;
}

Types::U32 Irq::LineCount()
{
    return lineCount.load(std::memory_order_acquire);
}

bool Irq::SaveState(Irq::SavedLine* destination, Types::U32 capacity)
{
    if (!destination) return false;

    const Types::U32 count = lineCount.load(std::memory_order_acquire);

    if (capacity < count) return false;

    for (Types::U32 index = 0; index < count; ++index)
    {
        const LineState& entry = lines[index + 1];

        destination[index].interruptId = entry.interruptId;
        destination[index].coreIndex = entry.coreIndex;
        destination[index].level = entry.level.load(std::memory_order_relaxed) ? 1u : 0u;
        destination[index].reserved = 0;
    }

    return true;
}

// As linhas casam pelo número da interrupção, não pela posição: um dispositivo novo no emulador acrescenta linhas, e um snapshot
// de antes dele continua valendo (as linhas que ele não conhece ficam em repouso). Uma linha do snapshot sem par é recusada.
bool Irq::RestoreState(const Irq::SavedLine* source, Types::U32 count)
{
    if (!source && count != 0) return false;

    const Types::U32 live = lineCount.load(std::memory_order_acquire);

    if (count > live) return false;

    Types::U32 target[MAX_LINES + 1] = {};
    bool used[MAX_LINES + 1] = {};

    for (Types::U32 index = 0; index < count; ++index)
    {
        for (Types::U32 line = 1; line <= live && target[index] == 0; ++line)
        {
            if (used[line] || lines[line].interruptId != source[index].interruptId || lines[line].coreIndex != source[index].coreIndex) continue;

            used[line] = true;
            target[index] = line;
        }

        if (target[index] == 0) return false;
    }

    for (Types::U32 line = 1; line <= live; ++line) lines[line].level.store(false, std::memory_order_relaxed);

    for (Types::U32 index = 0; index < count; ++index)
    {
        lines[target[index]].level.store(source[index].level != 0, std::memory_order_relaxed);
    }

    return true;
}

Types::U32 Irq::CoreIndexOf(Irq::Line line)
{
    if (!IsValidLine(line)) return Irq::SHARED_CORE;

    return lines[line].coreIndex;
}
