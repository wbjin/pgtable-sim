#pragma once

#include "shared.hpp"

#include <cstddef>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

namespace pgtable_sim {

class MM;
class IOMMU;
class Trace;
struct TraceEvent;

class IOVAAllocator {
public:
	IOVAAllocator(std::size_t granule, vaddr_t start, vaddr_t end);

	// Omitting the limit allows allocation through the configured range end.
	std::expected<vaddr_t, std::string> allocate(std::size_t size_bytes, std::size_t alignment_bytes,
	                                             std::optional<vaddr_t> address_limit = std::nullopt);

	std::expected<void, std::string> release(vaddr_t base);

private:
	std::size_t granule_{};
	vaddr_t start_{};
	vaddr_t end_{};

	std::map<vaddr_t, std::size_t> reservations_{};
};

class DMA {
public:
	// Share the simulation's MM and IOMMU. Each domain gets this IOVA geometry.
	DMA(std::shared_ptr<MM> mm, std::shared_ptr<IOMMU> iommu, std::size_t granule, vaddr_t start,
	    vaddr_t end, std::shared_ptr<Trace> trace = {});

	// Create an IOMMU domain and its corresponding IOVA allocator.
	std::expected<int, std::string> domain_alloc();

	// Map existing physical backing and return its DMA address, including the offset.
	std::expected<vaddr_t, std::string> map_pages(int domain, paddr_t page_base, std::size_t offset,
	                                              std::size_t size_bytes);

	std::expected<void, std::string> unmap_pages(int domain, vaddr_t dma_address,
	                                             std::size_t size_bytes);

private:
	void record(const TraceEvent& event) const noexcept;

	std::shared_ptr<MM> mm_;
	std::shared_ptr<IOMMU> iommu_;
	std::shared_ptr<Trace> trace_;
	std::size_t granule_{};
	vaddr_t start_{};
	vaddr_t end_{};

	struct Mapping {
		vaddr_t iova_base;
		std::size_t requested_size;
		std::size_t mapped_size;
	};

	struct Domain {
		Domain(std::size_t granule, vaddr_t start, vaddr_t end)
		    : allocator(granule, start, end) {}

		IOVAAllocator allocator;
		// Returned DMA address to the original buffer and reservation geometry.
		std::unordered_map<vaddr_t, Mapping> mappings;
	};

	std::unordered_map<int, Domain> domains_{};
};

} // namespace pgtable_sim
