#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <source_location>
#include <string_view>
#include <version>

#define TRY(expression)                                                                            \
	do {                                                                                             \
		auto try_result = (expression);                                                                \
		if (!try_result)                                                                               \
			return std::unexpected(std::move(try_result.error()));                                       \
	} while (false)

#define TRY_ASSIGN(target, expression)                                                             \
	do {                                                                                             \
		auto try_assign_result = (expression);                                                         \
		if (!try_assign_result)                                                                        \
			return std::unexpected(std::move(try_assign_result.error()));                                \
		(target) = std::move(*try_assign_result);                                                      \
	} while (false)

namespace pgtable_sim {

[[noreturn]] inline void
panic_abort(std::string_view message,
            std::source_location where = std::source_location::current()) noexcept {
	std::fputs("panic: ", stderr);
	if (!message.empty())
		std::fwrite(message.data(), 1, message.size(), stderr);
	std::fprintf(stderr, " at %s:%ju in %s\n", where.file_name(),
	             static_cast<std::uintmax_t>(where.line()), where.function_name());
	std::fflush(stderr);
	std::abort();
}

[[noreturn]] inline void
panic_exit(std::string_view message,
           std::source_location where = std::source_location::current()) noexcept {
	std::fputs("panic: ", stderr);
	if (!message.empty())
		std::fwrite(message.data(), 1, message.size(), stderr);
	std::fprintf(stderr, " at %s:%ju in %s\n", where.file_name(),
	             static_cast<std::uintmax_t>(where.line()), where.function_name());
	std::fflush(stderr);
	std::exit(EXIT_FAILURE);
}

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
