#include "../dma.hpp"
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

using namespace pgtable_sim;

namespace {

constexpr auto page_size                    = PG_SIZES::SIZE_4_KIB;
constexpr std::size_t page_bytes            = static_cast<std::size_t>(page_size);
constexpr int levels                        = 4;
constexpr std::size_t domain_count          = 8;
constexpr vaddr_t iova_range_bytes          = 2ULL << 30;
constexpr std::size_t entries_per_table     = page_bytes / 8;
constexpr vaddr_t leaf_span                 = page_bytes * entries_per_table;
constexpr std::size_t regions_per_domain    = iova_range_bytes / leaf_span;
constexpr std::size_t expected_empty_tables = domain_count * regions_per_domain;
constexpr std::uint32_t anchor_order        = std::countr_zero(entries_per_table);

std::expected<void, std::string> run_sweep(const std::shared_ptr<Trace>& trace) {
	// Keep one shared 2 MiB anchor buffer and one page for the current probe.
	// Free the anchor backing only after all its DMA mappings have been removed.
	auto mm    = std::make_shared<MM>(page_size, 0, leaf_span + page_bytes, anchor_order);
	auto iommu = std::make_shared<IOMMU>(page_size, levels, trace);
	DMA dma(mm, iommu, page_bytes, 0, iova_range_bytes - 1, trace);

	std::array<int, domain_count> domains{};
	for (auto& domain : domains) {
		TRY_ASSIGN(domain, dma.domain_alloc());
		TRY(iommu->record_stats(domain));
	}

	std::cout << "DMA IOVA sweep using retained mappings\n"
	          << "4 KiB pages, 4 levels, 8 domains, 2 GiB IOVA range per domain\n"
	          << "DMA chooses the highest aligned free range within its configured IOVA range.\n"
	          << "First fill each domain with 1024 retained, aligned 2 MiB mappings.\n"
	          << "These block mappings share one allocated 2 MiB physical buffer.\n"
	          << "Their alignment lets the IOMMU use blocks without creating leaf tables.\n\n"
	          << "Retire those mappings from the lowest IOVA to the highest.\n"
	          << "In each newly freed region, map one MM page, DMA-unmap it, then free it.\n"
	          << "Higher regions remain reserved, so the page lands at the top of the new hole.\n"
	          << "The page mapping creates a leaf table that remains empty after unmapping.\n"
	          << "Previously visited holes are lower, so they do not attract the next probe.\n\n"
	          << "Expected final empty tables: " << expected_empty_tables << '\n';

	for (const int domain : domains) {
		paddr_t backing{};
		TRY_ASSIGN(backing, mm->alloc_pages(anchor_order));

		std::array<vaddr_t, regions_per_domain> anchors{};
		for (std::size_t region = regions_per_domain; region-- > 0;) {
			TRY_ASSIGN(anchors[region], dma.map_pages(domain, backing, 0, leaf_span));
			if (anchors[region] != region * leaf_span)
				return std::unexpected("Anchor allocation did not reach the expected IOVA");
		}
		IOMMU::Stats filled;
		TRY_ASSIGN(filled, iommu->get_stats(domain));
		if (filled.mapping_size != iova_range_bytes || filled.per_level.back().num_pgtables != 0)
			return std::unexpected("Expected the full IOVA range to contain block mappings");
		std::cout << "\nDomain " << domain << " filled with " << regions_per_domain
		          << " block mappings. Retiring low to high.\n";

		for (std::size_t region = 0; region < regions_per_domain; ++region) {
			TRY(dma.unmap_pages(domain, anchors[region], leaf_span));

			paddr_t physical{};
			TRY_ASSIGN(physical, mm->alloc_pages(0));

			vaddr_t mapped{};
			TRY_ASSIGN(mapped, dma.map_pages(domain, physical, 0, page_bytes));
			const vaddr_t target = (region + 1) * leaf_span - page_bytes;
			if (mapped != target)
				return std::unexpected("Probe allocation did not land in the newly freed region");

			IOMMU::Stats after_map;
			TRY_ASSIGN(after_map, iommu->get_stats(domain));
			const auto retained_bytes = (regions_per_domain - region - 1) * leaf_span;
			if (after_map.mapping_size != retained_bytes + page_bytes)
				return std::unexpected("Mapped bytes do not match retained anchors and one probe");

			TRY(dma.unmap_pages(domain, mapped, page_bytes));
			TRY(mm->__free_pages(physical, 0));

			IOMMU::Stats after_unmap;
			TRY_ASSIGN(after_unmap, iommu->get_stats(domain));
			if (after_unmap.mapping_size != retained_bytes ||
			    after_unmap.per_level.back().num_empty_pgtables != region + 1)
				return std::unexpected("Unmapping did not leave the expected empty leaf tables");
			if (trace->failed())
				return std::unexpected("Could not write the simulation trace");
		}

		TRY(mm->__free_pages(backing, anchor_order));
		TRY(iommu->record_stats(domain));
	}

	std::uint64_t total_tables = 0;
	std::uint64_t empty_tables = 0;
	std::cout << "\nFinal per-domain tables/empty by level\n";
	for (const int domain : domains) {
		IOMMU::Stats stats;
		TRY_ASSIGN(stats, iommu->get_stats(domain));
		if (stats.mapping_size != 0 || stats.num_maps != 2 * regions_per_domain ||
		    stats.num_unmaps != 2 * regions_per_domain)
			return std::unexpected("Final mapping statistics do not match the sweep");

		std::cout << "Domain " << domain;
		for (int level = 0; level < levels; ++level) {
			vaddr_t table_span = page_bytes;
			for (int remaining = levels - level; remaining > 0; --remaining)
				table_span *= entries_per_table;
			const auto expected_tables = (iova_range_bytes + table_span - 1) / table_span;
			const auto expected_empty  = level == levels - 1 ? regions_per_domain : 0;
			const auto& counts         = stats.per_level[level];
			if (counts.num_pgtables != expected_tables || counts.num_empty_pgtables != expected_empty)
				return std::unexpected("Final page-table structure does not match the geometric bound");
			total_tables += counts.num_pgtables;
			empty_tables += counts.num_empty_pgtables;
			std::cout << "  L" << level << '=' << counts.num_pgtables << '/' << counts.num_empty_pgtables;
		}
		std::cout << '\n';
	}
	if (empty_tables != expected_empty_tables)
		return std::unexpected("The sweep did not reach the expected maximum");

	std::cout << "\nReached " << empty_tables << " empty tables out of " << total_tables
	          << " total tables.\n"
	          << "Final mapped bytes and live physical backing: 0\n"
	          << "Peak mapped bytes across all domains: " << iova_range_bytes << '\n'
	          << "Peak live physical backing: " << leaf_span + page_bytes << '\n'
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
	const std::string trace_path = argc == 2 ? argv[1] : "dma_iova_sweep.jsonl";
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
