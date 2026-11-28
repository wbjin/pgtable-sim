#include "iommu_api.hpp"
#include "trace.hpp"

#include <bit>
#include <limits>
#include <stdexcept>
#include <utility>
#include <variant>

namespace pgtable_sim {

constexpr bool is_aligned(vaddr_t addr, vaddr_t block_size) {
	return std::has_single_bit(block_size) && (addr & (block_size - 1)) == 0;
}

constexpr std::size_t num_entries_per_table(PG_SIZES pg_size) {
	return static_cast<vaddr_t>(pg_size) / 8;
}

constexpr std::size_t block_size_at_level(PG_SIZES pg_size, int level, int levels) {
	if (levels < 1 || levels > 4 || level < 0 || level >= levels)
		panic_abort("invalid page-table level");

	const auto entries     = num_entries_per_table(pg_size);
	const int index_bits   = std::countr_zero(entries);
	const int levels_below = levels - 1 - level;
	const auto block_size  = static_cast<vaddr_t>(pg_size) << (index_bits * levels_below);
	return block_size;
}

std::size_t get_addr_index(vaddr_t addr, int level, int levels, PG_SIZES pg_size) {
	if (levels < 1 || levels > 4 || level < 0 || level >= levels)
		panic_abort("Cannot compute address index for an invalid page-table level");

	const auto page_bytes        = static_cast<vaddr_t>(pg_size);
	const auto entries_per_table = num_entries_per_table(pg_size);
	const int offset_bits        = std::countr_zero(page_bytes);
	const int index_bits         = std::countr_zero(entries_per_table);
	const int shift              = offset_bits + index_bits * (levels - 1 - level);
	return (addr >> shift) & (entries_per_table - 1);
}

std::ostream& operator<<(std::ostream& out, const PageTable& table) {
	return out << "PageTable{base_iova=" << table.base_iova_ << ", span_bytes=" << table.span_size_
	           << ", page_size=" << static_cast<std::size_t>(table.pg_size_)
	           << ", level=" << table.level_ << ", levels=" << table.levels_ << '}';
}

PageTable::PageTable(PG_SIZES pg_size, vaddr_t base_iova, int level, int levels)
    : pg_size_{pg_size},
      base_iova_{base_iova},
      span_size_{block_size_at_level(pg_size, level, levels) * num_entries_per_table(pg_size)},
      block_size_{block_size_at_level(pg_size, level, levels)},
      level_{level},
      levels_{levels} {}

PageTable::LookupResult PageTable::get_entry(vaddr_t addr) {
	if (addr < base_iova_ || addr - base_iova_ >= span_size_)
		return std::unexpected(EntryError::out_of_range);

	auto index = get_addr_index(addr, level_, levels_, pg_size_);
	auto entry = table_.find(index);
	if (entry == table_.end())
		return std::unexpected(EntryError::missing_entry);
	return std::ref(entry->second);
}

std::expected<PageTable::EntryKind, PageTable::EntryError> PageTable::entry_kind(vaddr_t addr) {
	const auto entry = get_entry(addr);
	if (!entry) {
		if (entry.error() == EntryError::missing_entry)
			return EntryKind::empty;
		return std::unexpected(entry.error());
	}
	return std::holds_alternative<Child>(entry->get()) ? EntryKind::child : EntryKind::mapping;
}

std::reference_wrapper<PageTable> PageTable::create_child(vaddr_t addr) {
	if (addr < base_iova_ || addr - base_iova_ >= span_size_)
		panic_abort("Cannot create child outside the page-table IOVA range");

	if (level_ == levels_ - 1)
		panic_abort("Cannot create a child below the leaf level");

	auto index = get_addr_index(addr, level_, levels_, pg_size_);
	if (table_.contains(index))
		panic_abort("Cannot create a child in an occupied page-table entry");

	vaddr_t child_base_iova = base_iova_ + index * block_size_at_level(pg_size_, level_, levels_);
	const auto entry =
	  table_
	    .insert({index, std::make_unique<PageTable>(pg_size_, child_base_iova, level_ + 1, levels_)})
	    .first;
	return std::ref(*std::get<Child>(entry->second));
}

void PageTable::create_mapping(vaddr_t addr, paddr_t paddr) {
	if (addr < base_iova_ || addr - base_iova_ >= span_size_)
		panic_abort("Cannot create mapping outside the page-table IOVA range");

	if (!is_aligned(addr, block_size_) || !is_aligned(paddr, block_size_))
		panic_abort("IOVA or paddr not aligned to block size");

	const auto index    = get_addr_index(addr, level_, levels_, pg_size_);
	const bool inserted = table_.try_emplace(index, Mapping{paddr}).second;
	if (!inserted)
		panic_abort("IOVA already contains child table or mapping");
}

void PageTable::erase_mapping(vaddr_t addr) {
	if (addr < base_iova_ || addr - base_iova_ >= span_size_)
		panic_abort("Cannot erase mapping outside the page-table IOVA range");

	const auto index = get_addr_index(addr, level_, levels_, pg_size_);
	const auto entry = table_.find(index);
	if (entry == table_.end() || !std::holds_alternative<Mapping>(entry->second))
		panic_abort("Page-table entry does not contain a mapping");

	table_.erase(entry);
}

IOMMU::IOMMU(PG_SIZES page_size, int levels, std::shared_ptr<Trace> trace)
    : pg_size_(page_size),
      levels_(levels),
      trace_(std::move(trace)) {
	if (page_size != PG_SIZES::SIZE_4_KIB && page_size != PG_SIZES::SIZE_16_KIB)
		throw std::invalid_argument("Page size must be 4096 or 16384");
	if (levels < 1 || levels > 4)
		throw std::invalid_argument("Depth must be between 1 and 4");
	record({std::nullopt, TraceEvent::IOMMUConfigured{static_cast<std::size_t>(page_size), levels}});
}

void IOMMU::record(const TraceEvent& event) const noexcept {
	if (trace_)
		trace_->record(event);
}

void IOMMU::record_completion(int domain, TraceOperation operation) const noexcept {
	if (!trace_)
		return;

	TraceEvent::OperationCompleted completion{operation};
	const auto domain_entry = domains_.find(domain);
	if (domain_entry != domains_.end()) {
		const auto& stats       = domain_entry->second.stats;
		completion.mapping_size = stats.mapping_size;
		completion.num_maps     = stats.num_maps;
		completion.num_unmaps   = stats.num_unmaps;
		for (const auto& level : stats.per_level) {
			completion.num_pgtables += level.num_pgtables;
			completion.num_empty_pgtables += level.num_empty_pgtables;
		}
	}
	record({domain, completion});
}

std::expected<int, std::string> IOMMU::domain_alloc() {
	if (domains_.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
		return std::unexpected("No IOMMU domain IDs available");

	const auto id = static_cast<int>(domains_.size());
	domains_.try_emplace(id, pg_size_, levels_);
	record({id, TraceEvent::TableAllocated{0, 0}});
	return id;
}

std::expected<IOMMU::Stats, std::string> IOMMU::get_stats(int domain) const {
	const auto it = domains_.find(domain);
	if (it == domains_.end())
		return std::unexpected("Unknown IOMMU domain: " + std::to_string(domain));
	return it->second.stats;
}

std::expected<void, std::string> IOMMU::record_stats(int domain) const {
	const auto it = domains_.find(domain);
	if (it == domains_.end())
		return std::unexpected("Unknown IOMMU domain: " + std::to_string(domain));
	if (!trace_)
		return {};

	record({domain, it->second.stats});
	return {};
}

std::ostream& operator<<(std::ostream& out, const IOMMU::Stats& stats) {
	out << "Stats{num_maps=" << stats.num_maps << ", num_unmaps=" << stats.num_unmaps
	    << ", mapped_bytes=" << stats.mapping_size << ", per_level=[";
	for (std::size_t level = 0; level < stats.per_level.size(); ++level) {
		if (level != 0)
			out << ", ";
		const auto& counts = stats.per_level[level];
		out << "{level=" << level << ", num_pgtables=" << counts.num_pgtables
		    << ", num_empty_pgtables=" << counts.num_empty_pgtables << '}';
	}
	return out << "]}";
}

IOMMU::MAP_RESULT IOMMU::map(int domain, vaddr_t iova, paddr_t paddr, std::size_t size) {
	const auto finish = [&](MAP_RESULT result) {
		record_completion(domain, TraceOperation::map);
		return result;
	};

	auto domain_entry = domains_.find(domain);
	if (domain_entry == domains_.end())
		return finish(MAP_RESULT::FAILURE);
	auto& state = domain_entry->second;

	const auto page_bytes = static_cast<std::size_t>(pg_size_);
	if (size == 0 || !is_aligned(size, page_bytes) || !is_aligned(iova, page_bytes) ||
	    !is_aligned(paddr, page_bytes))
		return finish(MAP_RESULT::FAILURE);

	const auto root_span =
	  block_size_at_level(pg_size_, 0, levels_) * num_entries_per_table(pg_size_);
	if (iova >= root_span || size > root_span - iova ||
	    size - 1 > std::numeric_limits<paddr_t>::max() - paddr)
		return finish(MAP_RESULT::FAILURE);

	const auto walk_chunk = [&](vaddr_t chunk_iova, paddr_t chunk_paddr, std::size_t remaining,
	                            bool insert) -> std::size_t {
		PageTable* table = &state.root;
		for (int level = 0; level < levels_; ++level) {
			const auto block_size = block_size_at_level(pg_size_, level, levels_);
			const bool block_fits = block_size <= remaining && is_aligned(chunk_iova, block_size) &&
			                        is_aligned(chunk_paddr, block_size);
			if (!block_fits && level == levels_ - 1)
				panic_abort("Mapping chunk did not fit at the leaf");

			// An absent child during preflight leaves all deeper slots empty.
			if (!table) {
				if (block_fits)
					return block_size;
				continue;
			}

			auto lookup = table->get_entry(chunk_iova);
			if (!lookup && lookup.error() != PageTable::EntryError::missing_entry)
				panic_abort("Page-table walk reached a table outside the IOVA range");

			if (!lookup && block_fits) {
				if (insert) {
					const bool was_empty = table->empty();
					table->create_mapping(chunk_iova, chunk_paddr);
					auto& level_stats = state.stats.per_level[level];
					if (was_empty)
						--level_stats.num_empty_pgtables;
					state.stats.mapping_size += block_size;
					record({domain, TraceEvent::MappingChanged{TraceOperation::map, level, chunk_iova,
					                                           block_size, chunk_paddr}});
				}
				return block_size;
			}

			if (!lookup) {
				if (!insert) {
					table = nullptr;
					continue;
				}

				const bool was_empty = table->empty();
				table                = &table->create_child(chunk_iova).get();
				auto& child_stats    = state.stats.per_level[level + 1];
				++child_stats.num_pgtables;
				++child_stats.num_empty_pgtables;
				if (was_empty)
					--state.stats.per_level[level].num_empty_pgtables;
				const auto child_base = chunk_iova & ~(static_cast<vaddr_t>(block_size) - 1);
				record({domain, TraceEvent::TableAllocated{level + 1, child_base}});
				continue;
			}

			if (block_fits)
				return 0;
			const auto* child = std::get_if<PageTable::Child>(&lookup->get());
			if (!child)
				return 0;
			table = child->get();
		}
		panic_abort("Page-table walk ended without selecting a mapping level");
	};

	const auto walk_range = [&](bool insert) -> bool {
		std::size_t offset = 0;
		while (offset < size) {
			const auto block_size = walk_chunk(iova + offset, paddr + offset, size - offset, insert);
			if (block_size == 0)
				return false;
			offset += block_size;
		}
		return true;
	};

	if (!walk_range(false))
		return finish(MAP_RESULT::FAILURE);
	if (!walk_range(true))
		panic_abort("Mapping insertion found a conflict after preflight succeeded");
	++state.stats.num_maps;
	return finish(MAP_RESULT::SUCCESS);
}

std::size_t IOMMU::unmap(int domain, vaddr_t iova, std::size_t size) {
	const auto finish = [&](std::size_t removed) {
		record_completion(domain, TraceOperation::unmap);
		return removed;
	};

	auto domain_entry = domains_.find(domain);
	if (domain_entry == domains_.end())
		return finish(0);
	auto& state = domain_entry->second;

	const auto page_bytes = static_cast<std::size_t>(pg_size_);
	if (size == 0 || !is_aligned(iova, page_bytes) || !is_aligned(size, page_bytes))
		return finish(0);

	const auto root_span =
	  block_size_at_level(pg_size_, 0, levels_) * num_entries_per_table(pg_size_);
	if (iova >= root_span || size > root_span - iova)
		return finish(0);

	const auto unmap_chunk = [&](vaddr_t addr, std::size_t remaining) -> std::size_t {
		PageTable* table = &state.root;
		for (int level = 0; level < levels_; ++level) {
			auto lookup = table->get_entry(addr);
			if (!lookup && lookup.error() == PageTable::EntryError::missing_entry)
				return 0;
			if (!lookup)
				panic_abort("Page-table walk reached a table outside the IOVA range");

			if (const auto* child = std::get_if<PageTable::Child>(&lookup->get())) {
				table = child->get();
				continue;
			}

			const auto block_size = block_size_at_level(pg_size_, level, levels_);
			if (!is_aligned(addr, block_size) || block_size > remaining)
				return 0;

			const auto paddr = std::get<PageTable::Mapping>(lookup->get()).paddr;
			table->erase_mapping(addr);
			state.stats.mapping_size -= block_size;
			auto& level_stats = state.stats.per_level[level];
			if (table->empty())
				++level_stats.num_empty_pgtables;
			record({domain,
			        TraceEvent::MappingChanged{TraceOperation::unmap, level, addr, block_size, paddr}});
			return block_size;
		}
		panic_abort("Page-table walk ended without finding a mapping");
	};

	std::size_t removed = 0;
	while (removed < size) {
		const auto block_size = unmap_chunk(iova + removed, size - removed);
		if (block_size == 0)
			break;
		removed += block_size;
	}
	if (removed != 0)
		++state.stats.num_unmaps;
	return finish(removed);
}

} // namespace pgtable_sim
