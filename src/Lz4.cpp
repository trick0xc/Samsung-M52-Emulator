#include "Lz4.hpp"

#include <cstring>

#if defined(__APPLE__)

#include <compression.h>

std::size_t Lz4::Encode(Types::U8* output, std::size_t capacity, const Types::U8* input, std::size_t bytes)
{
    return compression_encode_buffer(output, capacity, input, bytes, nullptr, COMPRESSION_LZ4_RAW);
}

std::size_t Lz4::Decode(Types::U8* output, std::size_t capacity, const Types::U8* input, std::size_t bytes)
{
    return compression_decode_buffer(output, capacity, input, bytes, nullptr, COMPRESSION_LZ4_RAW);
}

#else

static constexpr std::size_t MIN_MATCH = 4;
static constexpr std::size_t LAST_LITERALS = 5;
static constexpr std::size_t MATCH_FIND_LIMIT = 12;
static constexpr std::size_t MAX_OFFSET = 65535;
static constexpr std::size_t RUN_MASK = 15;
static constexpr std::size_t EXTENSION_BYTE = 255;
static constexpr unsigned HASH_BITS = 12;
static constexpr Types::U32 HASH_MULTIPLIER = 2654435761u;

static Types::U32 Load32(const Types::U8* bytes)
{
    Types::U32 value = 0;
    std::memcpy(&value, bytes, sizeof(value));
    return value;
}

static std::size_t LengthBytes(std::size_t length)
{
    return length < RUN_MASK ? 0 : (length - RUN_MASK) / EXTENSION_BYTE + 1;
}

static Types::U8* PutLength(Types::U8* cursor, std::size_t length)
{
    if (length < RUN_MASK) return cursor;
    length -= RUN_MASK;
    while (length >= EXTENSION_BYTE)
    {
        *cursor++ = static_cast<Types::U8>(EXTENSION_BYTE);
        length -= EXTENSION_BYTE;
    }
    *cursor++ = static_cast<Types::U8>(length);
    return cursor;
}

static bool TakeLength(const Types::U8*& cursor, const Types::U8* end, std::size_t& length)
{
    if (length != RUN_MASK) return true;
    Types::U8 next = 0;
    do
    {
        if (cursor >= end) return false;
        next = *cursor++;
        length += next;
    } while (next == EXTENSION_BYTE);
    return true;
}

// Writes one sequence: literals [anchor, anchor + literals) then, when offset is nonzero, a match.
static bool EmitSequence(Types::U8*& cursor, Types::U8* end, const Types::U8* anchor, std::size_t literals, std::size_t offset,
                         std::size_t matchLength)
{
    const std::size_t needed = 1 + LengthBytes(literals) + literals + (offset ? 2 + LengthBytes(matchLength - MIN_MATCH) : 0);
    if (needed > static_cast<std::size_t>(end - cursor)) return false;
    Types::U8* token = cursor++;
    *token = static_cast<Types::U8>((literals < RUN_MASK ? literals : RUN_MASK) << 4);
    cursor = PutLength(cursor, literals);
    if (literals) std::memcpy(cursor, anchor, literals);
    cursor += literals;
    if (!offset) return true;
    *cursor++ = static_cast<Types::U8>(offset);
    *cursor++ = static_cast<Types::U8>(offset >> 8);
    const std::size_t extra = matchLength - MIN_MATCH;
    *token = static_cast<Types::U8>(*token | (extra < RUN_MASK ? extra : RUN_MASK));
    cursor = PutLength(cursor, extra);
    return true;
}

std::size_t Lz4::Encode(Types::U8* output, std::size_t capacity, const Types::U8* input, std::size_t bytes)
{
    // Positions from earlier calls may linger; every candidate is checked against the input before use.
    thread_local Types::U32 table[1u << HASH_BITS];
    Types::U8* cursor = output;
    Types::U8* const end = output + capacity;
    const Types::U8* anchor = input;
    const Types::U8* const inputEnd = input + bytes;

    if (bytes > MATCH_FIND_LIMIT)
    {
        const Types::U8* const matchEndLimit = inputEnd - LAST_LITERALS;
        const Types::U8* const matchStartLimit = inputEnd - MATCH_FIND_LIMIT;
        const Types::U8* position = input;
        while (position <= matchStartLimit)
        {
            const Types::U32 sequence = Load32(position);
            const Types::U32 hash = (sequence * HASH_MULTIPLIER) >> (32 - HASH_BITS);
            const std::size_t here = static_cast<std::size_t>(position - input);
            const std::size_t earlier = table[hash];
            table[hash] = static_cast<Types::U32>(here);
            if (earlier >= here || here - earlier > MAX_OFFSET || Load32(input + earlier) != sequence)
            {
                ++position;
                continue;
            }
            const Types::U8* reference = input + earlier + MIN_MATCH;
            const Types::U8* matchEnd = position + MIN_MATCH;
            while (matchEnd < matchEndLimit && *matchEnd == *reference)
            {
                ++matchEnd;
                ++reference;
            }
            if (!EmitSequence(cursor, end, anchor, static_cast<std::size_t>(position - anchor), here - earlier,
                              static_cast<std::size_t>(matchEnd - position)))
                return 0;
            position = matchEnd;
            anchor = position;
        }
    }

    if (!EmitSequence(cursor, end, anchor, static_cast<std::size_t>(inputEnd - anchor), 0, 0)) return 0;
    return static_cast<std::size_t>(cursor - output);
}

std::size_t Lz4::Decode(Types::U8* output, std::size_t capacity, const Types::U8* input, std::size_t bytes)
{
    const Types::U8* cursor = input;
    const Types::U8* const inputEnd = input + bytes;
    Types::U8* target = output;
    Types::U8* const end = output + capacity;

    while (cursor < inputEnd)
    {
        const Types::U8 token = *cursor++;
        std::size_t literals = token >> 4;
        if (!TakeLength(cursor, inputEnd, literals)) return 0;
        if (literals > static_cast<std::size_t>(inputEnd - cursor)) return 0;
        const std::size_t room = static_cast<std::size_t>(end - target);
        if (literals >= room)
        {
            std::memcpy(target, cursor, room);
            return capacity;
        }
        std::memcpy(target, cursor, literals);
        target += literals;
        cursor += literals;
        if (cursor == inputEnd) break;

        if (inputEnd - cursor < 2) return 0;
        const std::size_t offset = static_cast<std::size_t>(cursor[0]) | static_cast<std::size_t>(cursor[1]) << 8;
        cursor += 2;
        if (offset == 0 || offset > static_cast<std::size_t>(target - output)) return 0;
        std::size_t matchLength = token & RUN_MASK;
        if (!TakeLength(cursor, inputEnd, matchLength)) return 0;
        matchLength += MIN_MATCH;

        const std::size_t space = static_cast<std::size_t>(end - target);
        const bool full = matchLength >= space;
        if (full) matchLength = space;
        const Types::U8* source = target - offset;
        if (offset >= matchLength)
        {
            std::memcpy(target, source, matchLength);
        }
        else
        {
            for (std::size_t index = 0; index < matchLength; ++index) target[index] = source[index];
        }
        target += matchLength;
        if (full) return capacity;
    }

    return static_cast<std::size_t>(target - output);
}

#endif
