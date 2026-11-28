#include "trace.hpp"

#include <array>
#include <limits>
#include <ostream>
#include <string>
#include <string_view>
#include <type_traits>

namespace pgtable_sim {

namespace {

constexpr std::size_t bytes_per_event = 320;

constexpr auto decimal_pairs = [] {
	std::array<std::array<char, 2>, 100> pairs{};
	for (std::size_t value = 0; value < pairs.size(); ++value) {
		pairs[value] = {static_cast<char>('0' + value / 10), static_cast<char>('0' + value % 10)};
	}
	return pairs;
}();

template <typename Integer> char* write_decimal_backward(char* end, Integer value) {
	using Unsigned     = std::make_unsigned_t<Integer>;
	Unsigned magnitude = static_cast<Unsigned>(value);
	if constexpr (std::is_signed_v<Integer>) {
		// Take the magnitude in unsigned arithmetic so the signed minimum fits.
		if (value < 0)
			magnitude = static_cast<Unsigned>(Unsigned{0} - magnitude);
	}

	char* begin = end;
	while (magnitude >= 100) {
		const auto quotient = magnitude / 100;
		const auto& pair    = decimal_pairs[magnitude - quotient * 100];
		*--begin            = pair[1];
		*--begin            = pair[0];
		magnitude           = quotient;
	}

	if (magnitude < 10) {
		*--begin = static_cast<char>('0' + magnitude);
	} else {
		const auto& pair = decimal_pairs[magnitude];
		*--begin         = pair[1];
		*--begin         = pair[0];
	}

	if constexpr (std::is_signed_v<Integer>) {
		if (value < 0)
			*--begin = '-';
	}
	return begin;
}

template <typename Integer>
void append_number(std::string& line, std::string_view field, Integer value) {
	// One extra decimal digit and a possible minus sign.
	char digits[std::numeric_limits<Integer>::digits10 + 2];
	char* const end         = digits + sizeof(digits);
	const char* const begin = write_decimal_backward(end, value);
	line.append(field);
	line.append(begin, static_cast<std::size_t>(end - begin));
}

const char* operation_name(TraceOperation operation) {
	return operation == TraceOperation::map ? "map" : "unmap";
}

} // namespace

Trace::Trace(std::ostream& output) noexcept
    : Trace(output, Method::jsonl, 0, 0) {}

Trace::Trace(std::ostream& output, Method method, std::size_t page_size, int levels) noexcept
    : output_(output),
      method_(method) {
	try {
		batch_.reserve(events_per_batch * bytes_per_event);
		if (method_ == Method::text) {
			batch_ = "# pgtable-trace 4";
			append_number(batch_, " ", page_size);
			append_number(batch_, " ", levels);
			batch_ += "\n"
			          "# T table_alloc domain level base_iova\n"
			          "# C op_complete domain operation mapping_size num_pgtables "
			          "num_empty_pgtables num_maps num_unmaps\n"
			          "# DM dma_map_pages_complete domain req_size_bytes iova physical_base mapped_size\n"
			          "# DU dma_unmap_pages_complete domain dma_address\n"
			          "# S iommu_stats domain mapping_size num_maps num_unmaps "
			          "(num_pgtables num_empty_pgtables for each level from root to leaf)\n"
			          "# operations M=map U=unmap\n";
		}
	} catch (...) {
		failed_ = true;
	}
}

void Trace::record(const TraceEvent& event) noexcept {
	if (failed_)
		return;
	if (!event.domain && !std::holds_alternative<TraceEvent::IOMMUConfigured>(event.payload)) {
		failed_ = true;
		return;
	}
	if (method_ == Method::text && std::holds_alternative<TraceEvent::MappingChanged>(event.payload))
		return;
	if (method_ == Method::jsonl && next_sequence_ == std::numeric_limits<std::uint64_t>::max()) {
		failed_ = true;
		return;
	}

	try {
		switch (method_) {
		case Method::jsonl:
			record_jsonl(event, batch_);
			break;
		case Method::text:
			record_text(event, batch_);
			break;
		}
		if (++batch_events_ == events_per_batch)
			write_batch();
	} catch (...) {
		failed_ = true;
	}
}

void Trace::flush() noexcept {
	if (failed_)
		return;
	try {
		write_batch();
		if (failed_)
			return;
		output_.flush();
		failed_ = output_.fail();
	} catch (...) {
		failed_ = true;
	}
}

void Trace::record_jsonl(const TraceEvent& event, std::string& line) {
	const auto append_header = [&](std::string_view name) {
		append_number(line, "{\"sequence\":", next_sequence_++);
		line += ",\"event\":\"";
		line += name;
		line += '"';
		if (event.domain)
			append_number(line, ",\"domain\":", *event.domain);
	};

	if (const auto* config = std::get_if<TraceEvent::IOMMUConfigured>(&event.payload)) {
		append_header("iommu_config");
		append_number(line, ",\"page_size\":", config->page_size);
		append_number(line, ",\"levels\":", config->levels);
	} else if (const auto* table = std::get_if<TraceEvent::TableAllocated>(&event.payload)) {
		append_header("table_alloc");
		append_number(line, ",\"level\":", table->level);
		append_number(line, ",\"iova\":", table->iova);
	} else if (const auto* mapping = std::get_if<TraceEvent::MappingChanged>(&event.payload)) {
		append_header(mapping->operation == TraceOperation::map ? "mapping_added" : "mapping_removed");
		append_number(line, ",\"level\":", mapping->level);
		append_number(line, ",\"iova\":", mapping->iova);
		append_number(line, ",\"span_bytes\":", mapping->span_bytes);
		append_number(line, ",\"paddr\":", mapping->paddr);
	} else if (const auto* completion = std::get_if<TraceEvent::OperationCompleted>(&event.payload)) {
		append_header("op_complete");
		line += ",\"operation\":\"";
		line += operation_name(completion->operation);
		line += '"';
		append_number(line, ",\"mapping_size\":", completion->mapping_size);
		append_number(line, ",\"num_pgtables\":", completion->num_pgtables);
		append_number(line, ",\"num_empty_pgtables\":", completion->num_empty_pgtables);
		append_number(line, ",\"num_maps\":", completion->num_maps);
		append_number(line, ",\"num_unmaps\":", completion->num_unmaps);
	} else if (const auto* map = std::get_if<TraceEvent::DMAMapPagesCompleted>(&event.payload)) {
		append_header("dma_map_pages_complete");
		append_number(line, ",\"req_size_bytes\":", map->req_size_bytes);
		append_number(line, ",\"iova\":", map->iova);
		append_number(line, ",\"physical_base\":", map->physical_base);
		append_number(line, ",\"mapped_size\":", map->mapped_size);
	} else if (const auto* unmap = std::get_if<TraceEvent::DMAUnmapPagesCompleted>(&event.payload)) {
		append_header("dma_unmap_pages_complete");
		append_number(line, ",\"dma_address\":", unmap->dma_address);
	} else if (const auto* stats = std::get_if<IOMMU::Stats>(&event.payload)) {
		append_header("iommu_stats");
		append_number(line, ",\"mapping_size\":", stats->mapping_size);
		append_number(line, ",\"num_maps\":", stats->num_maps);
		append_number(line, ",\"num_unmaps\":", stats->num_unmaps);
		line += ",\"per_level\":[";
		for (std::size_t level = 0; level < stats->per_level.size(); ++level) {
			if (level != 0)
				line.push_back(',');
			const auto& counts = stats->per_level[level];
			append_number(line, "{\"num_pgtables\":", counts.num_pgtables);
			append_number(line, ",\"num_empty_pgtables\":", counts.num_empty_pgtables);
			line.push_back('}');
		}
		line.push_back(']');
	}
	line += "}\n";
}

void Trace::record_text(const TraceEvent& event, std::string& line) {
	if (const auto* config = std::get_if<TraceEvent::IOMMUConfigured>(&event.payload)) {
		line += "# iommu_config";
		append_number(line, " ", config->page_size);
		append_number(line, " ", config->levels);
		line.push_back('\n');
		return;
	}
	if (const auto* table = std::get_if<TraceEvent::TableAllocated>(&event.payload)) {
		line.push_back('T');
		append_number(line, " ", *event.domain);
		append_number(line, " ", table->level);
		append_number(line, " ", table->iova);
		line.push_back('\n');
		return;
	}

	if (const auto* map = std::get_if<TraceEvent::DMAMapPagesCompleted>(&event.payload)) {
		line += "DM";
		append_number(line, " ", *event.domain);
		append_number(line, " ", map->req_size_bytes);
		append_number(line, " ", map->iova);
		append_number(line, " ", map->physical_base);
		append_number(line, " ", map->mapped_size);
		line.push_back('\n');
		return;
	}
	if (const auto* unmap = std::get_if<TraceEvent::DMAUnmapPagesCompleted>(&event.payload)) {
		line += "DU";
		append_number(line, " ", *event.domain);
		append_number(line, " ", unmap->dma_address);
		line.push_back('\n');
		return;
	}

	if (const auto* stats = std::get_if<IOMMU::Stats>(&event.payload)) {
		line.push_back('S');
		append_number(line, " ", *event.domain);
		append_number(line, " ", stats->mapping_size);
		append_number(line, " ", stats->num_maps);
		append_number(line, " ", stats->num_unmaps);
		for (const auto& level : stats->per_level) {
			append_number(line, " ", level.num_pgtables);
			append_number(line, " ", level.num_empty_pgtables);
		}
		line.push_back('\n');
		return;
	}

	const auto& completion = std::get<TraceEvent::OperationCompleted>(event.payload);
	line.push_back('C');
	append_number(line, " ", *event.domain);
	line += completion.operation == TraceOperation::map ? " M" : " U";
	append_number(line, " ", completion.mapping_size);
	append_number(line, " ", completion.num_pgtables);
	append_number(line, " ", completion.num_empty_pgtables);
	append_number(line, " ", completion.num_maps);
	append_number(line, " ", completion.num_unmaps);
	line.push_back('\n');
}

void Trace::write_batch() {
	if (batch_.empty())
		return;
	output_.write(batch_.data(), static_cast<std::streamsize>(batch_.size()));
	failed_ = output_.fail();
	batch_.clear();
	batch_events_ = 0;
}

} // namespace pgtable_sim
