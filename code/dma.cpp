#include "dma.hpp"

#include <algorithm>
#include <bit>
#include <optional>
#include <stdexcept>

namespace pgtable_sim {

IOVAAllocator::IOVAAllocator(std::size_t granule, vaddr_t start, vaddr_t end)
    : granule_(granule),
      start_(start),
      end_(end) {
	if (!std::has_single_bit(granule_))
		throw std::invalid_argument("IOVA granule must be a nonzero power of two");
	if (start_ > end_)
		throw std::invalid_argument("IOVA range start exceeds its end");
	if ((start_ & (granule_ - 1)) != 0)
		throw std::invalid_argument("IOVA range start is not granule aligned");
	if (end_ - start_ < granule_ - 1)
		throw std::invalid_argument("IOVA range must contain at least one granule");
}

std::expected<vaddr_t, std::string> IOVAAllocator::allocate(std::size_t size_bytes,
                                                            std::size_t alignment_bytes,
                                                            vaddr_t address_limit) {
	if (size_bytes == 0)
		return std::unexpected("IOVA allocation size must be nonzero");
	if ((size_bytes & (granule_ - 1)) != 0)
		return std::unexpected("IOVA allocation size is not a multiple of the granule");
	if (!std::has_single_bit(alignment_bytes))
		return std::unexpected("IOVA alignment must be a nonzero power of two");
	if (alignment_bytes < granule_)
		return std::unexpected("IOVA alignment is smaller than the granule");

	const auto upper = std::min(end_, address_limit);
	if (upper < start_)
		return std::unexpected("IOVA address limit is below the range start");

	const auto fit_below = [&](vaddr_t limit) -> std::optional<vaddr_t> {
		if (limit < start_ || size_bytes - 1 > limit - start_)
			return std::nullopt;

		const auto latest_start = limit - (size_bytes - 1);
		const auto candidate    = latest_start & ~static_cast<vaddr_t>(alignment_bytes - 1);
		if (candidate < start_)
			return std::nullopt;
		return candidate;
	};

	auto candidate = fit_below(upper);
	if (!candidate)
		return std::unexpected("No free IOVA range fits the request");

	for (auto entry = reservations_.rbegin(); entry != reservations_.rend(); ++entry) {
		const auto reserved_start = entry->first;
		const auto reserved_end   = reserved_start + (entry->second - 1);
		if (*candidate > reserved_end)
			break;
		if (*candidate + (size_bytes - 1) < reserved_start)
			continue;

		// The candidate overlaps this reservation. Search below it.
		if (reserved_start == start_)
			return std::unexpected("No free IOVA range fits the request");
		candidate = fit_below(reserved_start - 1);
		if (!candidate)
			return std::unexpected("No free IOVA range fits the request");
	}

	reservations_.emplace(*candidate, size_bytes);
	return *candidate;
}

std::expected<void, std::string> IOVAAllocator::release(vaddr_t base) {
	if (reservations_.erase(base) == 0)
		return std::unexpected("IOVA address does not identify an active reservation");
	return {};
}

} // namespace pgtable_sim
