#include "../iommu_api.hpp"
#include "../mm.hpp"
#include "../trace.hpp"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

using namespace pgtable_sim;

namespace {

constexpr auto page_size                = PG_SIZES::SIZE_4_KIB;
constexpr std::size_t page_bytes        = static_cast<std::size_t>(page_size);
constexpr int levels                    = 3;
constexpr std::size_t entries_per_table = page_bytes / 8;
constexpr std::size_t two_mib           = page_bytes * entries_per_table;
constexpr std::size_t one_gib           = two_mib * entries_per_table;
constexpr std::uint32_t backing_order   = std::countr_zero(one_gib / page_bytes);

struct MappingExample {
	std::string_view name;
	vaddr_t iova_base;
	std::size_t entry_bytes;
	std::size_t entry_count;
};

constexpr std::array examples = {
  // Start with large block mappings, then fill tables with smaller entries.
  MappingExample{"One 1 GiB block at L0", 3 * one_gib, one_gib, 1},
  MappingExample{"One 2 MiB block at L1", one_gib, two_mib, 1},
  MappingExample{"512 x 2 MiB blocks in one L1 table", 2 * one_gib, two_mib, entries_per_table},
  MappingExample{"512 x 4 KiB pages in one L2 leaf table", 0, page_bytes, entries_per_table},
  MappingExample{"1 GiB in 4 KiB pages: one L1 table and 512 L2 leaf tables", 4 * one_gib,
	               page_bytes, one_gib / page_bytes},
};

std::expected<void, std::string> report(IOMMU& iommu, int domain, std::string_view phase) {
	IOMMU::Stats stats;
	TRY_ASSIGN(stats, iommu.get_stats(domain));
	std::size_t tables = 0;
	std::size_t empty  = 0;
	std::cout << phase << ": " << stats.mapping_size / (1 << 20) << " MiB mapped";
	for (std::size_t level = 0; level < stats.per_level.size(); ++level) {
		const auto& counts = stats.per_level[level];
		tables += counts.num_pgtables;
		empty += counts.num_empty_pgtables;
		std::cout << ", L" << level << '=' << counts.num_pgtables << '/' << counts.num_empty_pgtables;
	}
	std::cout << " (tables/empty)\n"
	          << "  Page-table memory: " << tables * page_bytes / 1024
	          << " KiB; empty: " << empty * page_bytes / 1024 << " KiB\n";
	return {};
}

std::expected<void, std::string> run_showcase(const std::shared_ptr<Trace>& trace) {
	// Simulated backing shared by sequential examples. Its alignment allows
	// 2 MiB and 1 GiB blocks; smaller calls still force individual 4 KiB entries.
	MM mm(page_size, 0, one_gib, backing_order);
	paddr_t physical{};
	TRY_ASSIGN(physical, mm.alloc_pages(backing_order));
	IOMMU iommu(page_size, levels, trace);
	int domain{};
	TRY_ASSIGN(domain, iommu.domain_alloc());

	std::cout << "Mapping-size showcase: 4 KiB pages, three levels\n"
	          << "L0: 1 GiB blocks; L1: 2 MiB blocks; L2: 4 KiB pages.\n"
	          << "All examples share domain " << domain << ", using separate IOVA regions.\n"
	          << "Start with 1 GiB and 2 MiB blocks, then move to 4 KiB pages.\n"
	          << "Separate aligned regions keep retained child tables out of later block mappings.\n"
	          << "All mappings are removed before the next example.\n"
	          << "Empty tables accumulate in this same domain.\n\n";

	for (const auto& example : examples) {
		TRY(iommu.record_stats(domain));
		std::cout << "Domain " << domain << ", IOVA base " << example.iova_base / one_gib
		          << " GiB: " << example.name << '\n';

		// Keep full per-level reports at table-sized checkpoints in the large
		// 4 KiB example. Every call also emits its ordinary op_complete record.
		const auto report_interval = example.entry_count > entries_per_table ? entries_per_table : 1;
		for (std::size_t entry = 0; entry < example.entry_count; ++entry) {
			const auto offset = entry * example.entry_bytes;
			const auto iova   = example.iova_base + offset;
			// One call per desired terminal entry prevents automatic selection
			// of a larger block when IOVA and physical memory are contiguous.
			if (iommu.map(domain, iova, physical + offset, example.entry_bytes) !=
			    IOMMU::MAP_RESULT::SUCCESS)
				return std::unexpected("Could not map IOVA " + std::to_string(iova) + " in domain " +
				                       std::to_string(domain));
			if ((entry + 1) % report_interval == 0 || entry + 1 == example.entry_count)
				TRY(iommu.record_stats(domain));
			if (trace->failed())
				return std::unexpected("Could not write the simulation trace");
		}
		TRY(report(iommu, domain, "After mapping"));

		for (std::size_t remaining = example.entry_count; remaining > 0; --remaining) {
			const auto offset = (remaining - 1) * example.entry_bytes;
			const auto iova   = example.iova_base + offset;
			if (iommu.unmap(domain, iova, example.entry_bytes) != example.entry_bytes)
				return std::unexpected("Could not unmap IOVA " + std::to_string(iova) + " in domain " +
				                       std::to_string(domain));
			const auto removed = example.entry_count - remaining + 1;
			if (removed % report_interval == 0 || remaining == 1)
				TRY(iommu.record_stats(domain));
			if (trace->failed())
				return std::unexpected("Could not write the simulation trace");
		}
		TRY(report(iommu, domain, "After unmapping"));
		std::cout << '\n';
	}

	TRY(mm.__free_pages(physical, backing_order));
	return {};
}

} // namespace

int main(int argc, char* argv[]) {
	if (argc > 2) {
		std::cerr << "Usage: " << argv[0] << " [trace.jsonl]\n";
		return 1;
	}
	const std::string trace_path = argc == 2 ? argv[1] : "page_table_churn.jsonl";
	std::ofstream output(trace_path);
	if (!output) {
		std::cerr << "Could not open trace file " << trace_path << '\n';
		return 1;
	}

	auto trace        = std::make_shared<Trace>(output, Trace::Method::jsonl, page_bytes, levels);
	const auto result = run_showcase(trace);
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
