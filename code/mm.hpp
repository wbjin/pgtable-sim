#pragma once

#include "shared.hpp"
#include <cstddef>
#include <cstdint>
#include <expected>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace pgtable_sim {

class MM {
public:
	// Manage size_bytes of physical memory starting at base.
	MM(PG_SIZES page_size, paddr_t base, std::size_t size_bytes, std::uint32_t max_order);

	std::expected<paddr_t, std::string> alloc_pages(std::uint32_t order = 0);

	std::expected<void, std::string> __free_pages(paddr_t base, std::uint32_t order);

private:
	using pfn_t = std::size_t;

	std::size_t page_size_{4096};
	int page_shift_{};
	pfn_t base_pfn_{};
	std::size_t num_pages_{};
	std::uint32_t max_order_{};

	std::vector<std::set<pfn_t>> free_blocks_{};

	// Starting PFN to allocation order, used to validate frees.
	std::unordered_map<pfn_t, std::uint32_t> allocated_blocks_{};
};

}; // namespace pgtable_sim
