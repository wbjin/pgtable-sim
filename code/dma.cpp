#include "dma.hpp"
#include "iommu_api.hpp"
#include "trace.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>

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

DMA::DMA(std::shared_ptr<MM> mm, std::shared_ptr<IOMMU> iommu, std::size_t granule, vaddr_t start,
         vaddr_t end, std::shared_ptr<Trace> trace)
    : mm_(std::move(mm)),
      iommu_(std::move(iommu)),
      trace_(std::move(trace)),
      granule_(granule),
      start_(start),
      end_(end) {
	if (!mm_)
		throw std::invalid_argument("DMA requires an MM object");
	if (!iommu_)
		throw std::invalid_argument("DMA requires an IOMMU object");
	(void)IOVAAllocator{granule_, start_, end_};
}

void DMA::record(const TraceEvent& event) const noexcept {
	if (trace_)
		trace_->record(event);
}

std::expected<int, std::string> DMA::domain_alloc() {
	auto domain = iommu_->domain_alloc();
	if (!domain)
		return domain;
	iova_allocators_.try_emplace(*domain, granule_, start_, end_);
	return domain;
}

std::expected<vaddr_t, std::string> DMA::map_pages(int domain, paddr_t page_base,
                                                   std::size_t offset, std::size_t size_bytes,
                                                   vaddr_t address_limit) {
	auto domain_entry         = iova_allocators_.find(domain);
	const auto granule_mask   = granule_ - 1;
	const auto max_size       = std::numeric_limits<std::size_t>::max();
	const auto max_address    = std::numeric_limits<paddr_t>::max();
	const auto physical_start = page_base + offset;
	const auto page_offset    = static_cast<std::size_t>(physical_start & granule_mask);
	const auto physical_base  = physical_start - page_offset;
	const auto buffer_span    = page_offset + size_bytes;
	const auto mapped_size    = (buffer_span + granule_mask) & ~granule_mask;

	if (domain_entry == iova_allocators_.end())
		return std::unexpected("Unknown DMA domain");
	if (size_bytes == 0)
		return std::unexpected("DMA mapping size must be nonzero");
	if ((page_base & (granule_ - 1)) != 0)
		return std::unexpected("DMA physical page base is not granule aligned");
	if (address_limit < start_)
		return std::unexpected("DMA address limit is below the IOVA range start");

	if (offset > max_address - page_base)
		return std::unexpected("DMA physical address offset overflows");
	if (size_bytes - 1 > max_address - physical_start)
		return std::unexpected("DMA physical range overflows");

	if (size_bytes > max_size - page_offset)
		return std::unexpected("DMA mapping size plus page offset overflows");
	if (buffer_span > max_size - granule_mask)
		return std::unexpected("DMA mapping size rounding overflows");

	auto& allocator = domain_entry->second;
	const auto iova = allocator.allocate(mapped_size, granule_, address_limit);
	if (!iova)
		return std::unexpected(iova.error());

	if (iommu_->map(domain, *iova, physical_base, mapped_size) != IOMMU::MAP_RESULT::SUCCESS) {
		const auto released = allocator.release(*iova).has_value();
		assert(released);
		return std::unexpected("Could not install DMA mapping");
	}

	record({domain, TraceEvent::DMAMapPagesCompleted{size_bytes, *iova, physical_base, mapped_size}});
	return *iova + page_offset;
}

std::expected<void, std::string> DMA::unmap_pages(int domain, vaddr_t dma_address,
                                                  std::size_t size_bytes) {
	auto domain_entry = iova_allocators_.find(domain);
	if (domain_entry == iova_allocators_.end())
		return std::unexpected("Unknown DMA domain");
	if (size_bytes == 0)
		return std::unexpected("DMA unmapping size must be nonzero");
	if (size_bytes - 1 > std::numeric_limits<vaddr_t>::max() - dma_address)
		return std::unexpected("DMA address range overflows");

	const auto granule_mask = granule_ - 1;
	const auto page_offset  = static_cast<std::size_t>(dma_address & granule_mask);
	const auto iova_base    = dma_address - page_offset;
	const auto max_size     = std::numeric_limits<std::size_t>::max();
	if (size_bytes > max_size - page_offset)
		return std::unexpected("DMA unmapping size plus page offset overflows");
	const auto buffer_span = page_offset + size_bytes;
	if (buffer_span > max_size - granule_mask)
		return std::unexpected("DMA unmapping size rounding overflows");
	const auto mapped_size = (buffer_span + granule_mask) & ~granule_mask;
	if (iova_base < start_ || iova_base > end_ || mapped_size - 1 > end_ - iova_base)
		return std::unexpected("DMA unmapping range is outside the IOVA aperture");

	if (iommu_->unmap(domain, iova_base, mapped_size) != mapped_size)
		return std::unexpected("Could not remove the entire DMA mapping");

	auto released = domain_entry->second.release(iova_base);
	if (!released)
		return released;

	record({domain, TraceEvent::DMAUnmapPagesCompleted{dma_address}});
	return {};
}

} // namespace pgtable_sim
