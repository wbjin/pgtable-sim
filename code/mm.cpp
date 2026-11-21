#include "mm.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <stdexcept>

namespace pgtable_sim {

MM::MM(PG_SIZES page_size, paddr_t base, std::size_t size_bytes, std::uint32_t max_order)
    : page_size_(static_cast<std::size_t>(page_size)),
      max_order_(max_order) {
	if (page_size != PG_SIZES::SIZE_4_KIB && page_size != PG_SIZES::SIZE_16_KIB)
		throw std::invalid_argument("Unsupported physical page size");
	if (size_bytes == 0 || (base & (page_size_ - 1)) != 0 || (size_bytes & (page_size_ - 1)) != 0)
		throw std::invalid_argument("Physical memory range must be nonempty and page aligned");
	if (size_bytes - 1 > std::numeric_limits<paddr_t>::max() - base)
		throw std::out_of_range("Physical memory range overflows");

	if (max_order_ >= std::numeric_limits<std::size_t>::digits)
		throw std::invalid_argument("Maximum order exceeds the supported block size");

	page_shift_ = std::countr_zero(page_size_);
	base_pfn_   = base >> page_shift_;
	num_pages_  = size_bytes >> page_shift_;
	free_blocks_.resize(max_order_ + 1);

	auto pfn       = base_pfn_;
	auto remaining = num_pages_;
	while (remaining != 0) {
		const auto fitting_order   = static_cast<std::uint32_t>(std::bit_width(remaining) - 1);
		const auto alignment_order = static_cast<std::uint32_t>(std::countr_zero(pfn));
		const auto order           = std::min({fitting_order, alignment_order, max_order_});
		free_blocks_[order].insert(pfn);
		const auto block_pages = std::size_t{1} << order;
		pfn += block_pages;
		remaining -= block_pages;
	}
}

std::expected<paddr_t, std::string> MM::alloc_pages(std::uint32_t order) {
	if (order > max_order_)
		return std::unexpected("Order out of range");

	auto fitting_order = order;
	while (fitting_order <= max_order_ && free_blocks_[fitting_order].empty())
		++fitting_order;
	if (fitting_order > max_order_)
		return std::unexpected("No free block large enough for requested order");

	const auto starting_pfn = *free_blocks_[fitting_order].begin();
	free_blocks_[fitting_order].erase(starting_pfn);

	while (fitting_order > order) {
		--fitting_order;
		const auto buddy_pfn = starting_pfn + (std::size_t{1} << fitting_order);
		free_blocks_[fitting_order].insert(buddy_pfn);
	}

	allocated_blocks_.emplace(starting_pfn, order);
	return static_cast<paddr_t>(starting_pfn) << page_shift_;
}

std::expected<void, std::string> MM::__free_pages(paddr_t base, std::uint32_t order) {
	if (order > max_order_)
		return std::unexpected("Order out of range");
	if ((base & (page_size_ - 1)) != 0)
		return std::unexpected("Physical address is not page aligned");

	auto starting_pfn     = static_cast<pfn_t>(base >> page_shift_);
	const auto allocation = allocated_blocks_.find(starting_pfn);
	if (allocation == allocated_blocks_.end())
		return std::unexpected("Physical address does not identify an active allocation");
	if (allocation->second != order)
		return std::unexpected("Order does not match the allocation");

	allocated_blocks_.erase(allocation);
	while (order < max_order_) {
		const auto buddy_pfn = starting_pfn ^ (std::size_t{1} << order);
		auto& blocks         = free_blocks_[order];
		const auto buddy     = blocks.find(buddy_pfn);
		if (buddy == blocks.end())
			break;

		blocks.erase(buddy);
		starting_pfn = std::min(starting_pfn, buddy_pfn);
		++order;
	}

	free_blocks_[order].insert(starting_pfn);
	return {};
}

} // namespace pgtable_sim
