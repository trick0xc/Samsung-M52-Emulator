#pragma once

#include "Types.hpp"

#include <cstddef>

// Raw LZ4 blocks without frame headers (Apple's COMPRESSION_LZ4_RAW), as EROFS images and
// snapshot RAM pages store them.
namespace Lz4
{
    // Returns the compressed size, or 0 when the result does not fit in capacity.
    std::size_t Encode(Types::U8* output, std::size_t capacity, const Types::U8* input, std::size_t bytes);

    // Decodes until the input ends or the output is full and returns the bytes produced; 0 when
    // the input is malformed.
    std::size_t Decode(Types::U8* output, std::size_t capacity, const Types::U8* input, std::size_t bytes);
}
