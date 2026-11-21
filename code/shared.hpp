#pragma once

#include <cstddef>
#include <cstdint>

namespace pgtable_sim {

using paddr_t = std::uint64_t;
using vaddr_t = std::uint64_t;

enum class PG_SIZES : std::size_t {
	SIZE_4_KIB  = 4 * 1024,
	SIZE_16_KIB = 16 * 1024,
};

namespace DDR_SIZES {

inline constexpr std::uint64_t SIZE_4_GIB  = 4ULL << 30;
inline constexpr std::uint64_t SIZE_8_GIB  = 8ULL << 30;
inline constexpr std::uint64_t SIZE_12_GIB = 12ULL << 30;
inline constexpr std::uint64_t SIZE_16_GIB = 16ULL << 30;
inline constexpr std::uint64_t SIZE_24_GIB = 24ULL << 30;
inline constexpr std::uint64_t SIZE_32_GIB = 32ULL << 30;
inline constexpr std::uint64_t SIZE_64_GIB = 64ULL << 30;

} // namespace DDR_SIZES

}; // namespace pgtable_sim
