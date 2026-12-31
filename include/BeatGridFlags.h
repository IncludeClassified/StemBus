#pragma once
#include <cstddef>
// Exact beat-grid flag values from StemWise NativePacketSchema.h at ccf0719.
// The rest of the Android/JNI packet schema is intentionally not part of this portable API.
namespace stemwise::audio::packet {
inline constexpr std::size_t BEAT_GRID_ACCENT = 1U;
inline constexpr std::size_t BEAT_GRID_KNOWN_ADJACENT = 2U;
inline constexpr std::size_t BEAT_GRID_KNOWN_GAP = 4U;
inline constexpr std::size_t BEAT_GRID_UNVERIFIED_INTERVAL = 8U;
}
