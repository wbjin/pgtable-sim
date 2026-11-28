#pragma once

#include "iommu_api.hpp"

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <optional>
#include <string>
#include <variant>

namespace pgtable_sim {

enum class TraceOperation { map, unmap };

struct TraceEvent {
	struct IOMMUConfigured {
		std::size_t page_size;
		int levels;
	};

	struct TableAllocated {
		int level;
		std::uint64_t iova;
	};

	struct MappingChanged {
		TraceOperation operation;
		int level;
		std::uint64_t iova;
		std::uint64_t span_bytes;
		std::uint64_t paddr;
	};

	struct OperationCompleted {
		TraceOperation operation;
		std::uint64_t mapping_size{};
		std::uint64_t num_pgtables{};
		std::uint64_t num_empty_pgtables{};
		std::uint64_t num_maps{};
		std::uint64_t num_unmaps{};
	};

	struct DMAMapPagesCompleted {
		std::uint64_t req_size_bytes;
		std::uint64_t iova;
		std::uint64_t physical_base;
		std::uint64_t mapped_size;
	};

	struct DMAUnmapPagesCompleted {
		std::uint64_t dma_address;
	};

	using Payload =
	  std::variant<TableAllocated, MappingChanged, OperationCompleted, DMAMapPagesCompleted,
	               DMAUnmapPagesCompleted, IOMMU::Stats, IOMMUConfigured>;

	std::optional<int> domain; // Configuration applies to the entire IOMMU.
	Payload payload;
};

class Trace {
public:
	enum class Method { jsonl, text };

	// The stream must outlive this trace.
	explicit Trace(std::ostream& output) noexcept;
	Trace(std::ostream& output, Method method, std::size_t page_size, int levels) noexcept;

	void record(const TraceEvent& event) noexcept;
	void flush() noexcept;
	bool failed() const noexcept { return failed_; }

private:
	static constexpr std::size_t events_per_batch = 4000;

	void record_jsonl(const TraceEvent& event, std::string& line);
	void record_text(const TraceEvent& event, std::string& line);
	void write_batch();

	std::ostream& output_;
	Method method_;
	std::string batch_;
	std::size_t batch_events_    = 0;
	std::uint64_t next_sequence_ = 0;
	bool failed_                 = false;
};

} // namespace pgtable_sim
