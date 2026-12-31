#pragma once

#include <cstddef>
#include <limits>
#include <new>

namespace stemwise::audio {
[[nodiscard]] inline std::size_t audioMemoryBytes(std::size_t count, std::size_t elementBytes) {
    if (elementBytes != 0U && count > (std::numeric_limits<std::size_t>::max)() / elementBytes)
        throw std::bad_array_new_length();
    return count * elementBytes;
}
[[nodiscard]] inline std::size_t addAudioMemoryBytes(std::size_t first, std::size_t second) {
    if (first > (std::numeric_limits<std::size_t>::max)() - second) throw std::bad_array_new_length();
    return first + second;
}
struct AudioMemoryFootprint final {
    std::size_t minimumBytes{}, peakBytes{};
};
} // namespace stemwise::audio
