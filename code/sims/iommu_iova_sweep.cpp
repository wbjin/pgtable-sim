#include "../iommu_api.hpp"
#include "../mm.hpp"
#include "../trace.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>

using namespace pgtable_sim;

namespace {

constexpr auto page_size                = PG_SIZES::SIZE_4_KIB;
constexpr std::size_t page_bytes        = static_cast<std::size_t>(page_size);
constexpr int levels                    = 4;
constexpr vaddr_t iova_range_bytes      = 1024ULL << 30;
constexpr std::size_t entries_per_table = page_bytes / 8;
constexpr vaddr_t leaf_span             = page_bytes * entries_per_table;
constexpr std::size_t region_count      = iova_range_bytes / leaf_span;

std::expected<void, std::string> run_sweep(const std::shared_ptr<Trace>& trace) {
	MM mm(page_size, 0, page_bytes, 0);
	IOMMU iommu(page_size, levels, trace);

	int domain{};
	TRY_ASSIGN(domain, iommu.domain_alloc());
	TRY(iommu.record_stats(domain));

	// Reuse one physical page, unmapping each probe before advancing to the next region.
	paddr_t backing{};
	TRY_ASSIGN(backing, mm.alloc_pages(0));

	std::cout << "IOMMU IOVA sweep using sparse page probes\n"
	          << "4 KiB pages, 4 levels, 1 domain, 2 GiB IOVA range\n"
	          << "Map one 4 KiB page at the start of each 2 MiB IOVA region, from low to high.\n"
	          << "Immediately unmap it, leaving its L3 page table allocated and empty.\n"
	          << "Direct IOVA placement lets the next probe visit a new region without anchors.\n"
	          << "Reuse one allocated 4 KiB physical page, keeping only one mapping live.\n"
	          << "Record per-level statistics after every map and unmap.\n\n"
	          << "Map/unmap pairs: " << region_count << '\n'
	          << "Expected final empty tables: " << region_count << '\n';

	for (vaddr_t iova = 0; iova < iova_range_bytes; iova += leaf_span) {
		if (iommu.map(domain, iova, backing, page_bytes) != IOMMU::MAP_RESULT::SUCCESS)
			return std::unexpected("Could not map a page at IOVA " + std::to_string(iova));
		TRY(iommu.record_stats(domain));
		if (trace->failed())
			return std::unexpected("Could not write the simulation trace");

		const auto removed = iommu.unmap(domain, iova, page_bytes);
		TRY(iommu.record_stats(domain));
		if (removed != page_bytes)
			return std::unexpected("Could not unmap the entire page at IOVA " + std::to_string(iova));
		if (trace->failed())
			return std::unexpected("Could not write the simulation trace");
	}

	TRY(mm.__free_pages(backing, 0));
	TRY(iommu.record_stats(domain));

	IOMMU::Stats stats;
	TRY_ASSIGN(stats, iommu.get_stats(domain));
	if (stats.mapping_size != 0 || stats.num_maps != region_count || stats.num_unmaps != region_count)
		return std::unexpected("Final mapping statistics do not match the sweep");

	std::uint64_t total_tables = 0;
	std::uint64_t empty_tables = 0;
	std::cout << "\nFinal tables/empty by level\nDomain " << domain;
	for (int level = 0; level < levels; ++level) {
		vaddr_t table_span = page_bytes;
		for (int remaining = levels - level; remaining > 0; --remaining)
			table_span *= entries_per_table;
		const auto expected_tables = (iova_range_bytes + table_span - 1) / table_span;
		const auto expected_empty  = level == levels - 1 ? region_count : 0;
		const auto& counts         = stats.per_level[level];
		if (counts.num_pgtables != expected_tables || counts.num_empty_pgtables != expected_empty)
			return std::unexpected("Final page-table structure does not match the geometric bound");
		total_tables += counts.num_pgtables;
		empty_tables += counts.num_empty_pgtables;
		std::cout << "  L" << level << '=' << counts.num_pgtables << '/' << counts.num_empty_pgtables;
	}

	std::cout << "\n\nReached " << empty_tables << " empty tables out of " << total_tables
	          << " total tables within the 2 GiB IOVA range.\n"
	          << "Final mapped bytes and live physical backing: 0\n"
	          << "Peak mapped bytes: " << page_bytes << '\n'
	          << "Peak live physical backing: " << page_bytes << '\n'
	          << "Successful maps/unmaps: " << stats.num_maps << '/' << stats.num_unmaps << '\n'
	          << "Estimated page-table bytes (one page per table): " << total_tables * page_bytes
	          << '\n'
	          << "Estimated empty page table memory: " << empty_tables << " tables * " << page_bytes
	          << " bytes / 1024 = " << empty_tables * page_bytes / 1024 << " KiB\n";
	return {};
}

} // namespace

int main(int argc, char* argv[]) {
	if (argc > 2) {
		std::cerr << "Usage: " << argv[0] << " [trace.jsonl]\n";
		return 1;
	}
	const std::string trace_path = argc == 2 ? argv[1] : "iommu_iova_sweep.jsonl";
	std::ofstream output(trace_path);
	if (!output) {
		std::cerr << "Could not open trace file " << trace_path << '\n';
		return 1;
	}

	auto trace        = std::make_shared<Trace>(output, Trace::Method::jsonl, page_bytes, levels);
	const auto result = run_sweep(trace);
	trace->flush();
	output.close();
	if (!result) {
		std::cerr << result.error() << '\n';
		return 1;
	}
	if (trace->failed() || !output) {
		std::cerr << "Could not finish writing trace " << trace_path << '\n';
		return 1;
	}
	std::cout << "JSONL trace saved to " << trace_path << '\n';
	return 0;
}
