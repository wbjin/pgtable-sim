#pragma once

#include "shared.hpp"

#include <cstddef>
#include <expected>
#include <map>
#include <string>

namespace pgtable_sim {

class IOVAAllocator {
public:
	IOVAAllocator(std::size_t granule, vaddr_t start, vaddr_t end);

	std::expected<vaddr_t, std::string> allocate(std::size_t size_bytes, std::size_t alignment_bytes,
	                                             vaddr_t address_limit);

	std::expected<void, std::string> release(vaddr_t base);

private:
	std::size_t granule_{};
	vaddr_t start_{};
	vaddr_t end_{};

	std::map<vaddr_t, std::size_t> reservations_{};
};

} // namespace pgtable_sim
