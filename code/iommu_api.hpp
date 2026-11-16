#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <iostream>
#include <memory>
#include <unordered_map>
#include <variant>
#include <vector>

namespace pgtable_sim {

class Trace;
struct TraceEvent;
enum class TraceOperation;

using paddr_t = std::uint64_t;
using vaddr_t = std::uint64_t;

enum class PG_SIZES : std::size_t {
	SIZE_4_KIB  = 4 * 1024,
	SIZE_16_KIB = 16 * 1024,
};

class PageTable {
public:
	struct Mapping {
		paddr_t paddr {};
	};

	enum class EntryError {
		out_of_range,
		missing_entry,
	};

	enum class EntryKind {
		empty,
		child,
		mapping,
	};

	using Child        = std::unique_ptr<PageTable>;
	using Entry        = std::variant<Child, Mapping>;
	using LookupResult = std::expected<std::reference_wrapper<Entry>, EntryError>;

	PageTable(PG_SIZES page_size, vaddr_t base_iova, int level, int levels);
	LookupResult get_entry(vaddr_t addr);
	std::expected<EntryKind, EntryError> entry_kind(vaddr_t addr);
	std::reference_wrapper<PageTable> create_child(vaddr_t addr);
	void create_mapping(vaddr_t addr, paddr_t paddr);
	void erase_mapping(vaddr_t addr);
	bool empty() const { return table_.empty(); }
	int get_level() const { return level_; }

private:
	friend std::ostream& operator<<(std::ostream& out, const PageTable& table);

	std::unordered_map<std::size_t, Entry> table_ {};
	PG_SIZES pg_size_ {};
	vaddr_t base_iova_ {};
	std::size_t span_size_ {};
  std::size_t block_size_ {};
	int level_ {};
	int levels_ {};
};

class IOMMU {
public:
	enum class MAP_RESULT { SUCCESS, FAILURE };

	struct Stats {
		struct LevelStats {
			std::uint64_t num_pgtables {};
			std::uint64_t num_empty_pgtables {};
		};

		std::vector<LevelStats> per_level;
		std::uint64_t num_maps {};
		std::uint64_t num_unmaps {};
		vaddr_t mapping_size {};
	};

	IOMMU(PG_SIZES page_size, int levels, std::shared_ptr<Trace> trace = {});
	int domain_alloc();
	MAP_RESULT map(int domain, vaddr_t iova, paddr_t paddr, std::size_t size);
	std::size_t unmap(int domain, vaddr_t iova, std::size_t size);

  Stats get_stats(int domain) const;

private:
	void record(const TraceEvent& event) const noexcept;
	void record_completion(int domain, TraceOperation operation) const noexcept;

	struct Domain {
		Domain(PG_SIZES page_size, int levels)
		  : root(page_size, 0, 0, levels),
		    stats {.per_level = std::vector<Stats::LevelStats>(levels)} {
			stats.per_level[0] = {.num_pgtables = 1, .num_empty_pgtables = 1};
		}

		PageTable root;
		Stats stats;
	};

	std::unordered_map<int, Domain> domains_;
	PG_SIZES pg_size_;
	int levels_;
	std::shared_ptr<Trace> trace_;
};

std::ostream& operator<<(std::ostream& out, const PageTable& table);
std::ostream& operator<<(std::ostream& out, const IOMMU::Stats& stats);

}  // namespace pgtable_sim
