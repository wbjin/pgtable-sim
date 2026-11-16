#include "trace.hpp"

#include <format>
#include <iterator>
#include <limits>
#include <ostream>

namespace pgtable_sim {

namespace {

const char* event_name(const TraceEvent::TableAllocated&) { return "table_alloc"; }
const char* event_name(const TraceEvent::MappingChanged& mapping) {
	return mapping.operation == TraceOperation::map ? "mapping_added" : "mapping_removed";
}
const char* event_name(const TraceEvent::OperationCompleted&) { return "op_complete"; }

const char* operation_name(TraceOperation operation) {
	return operation == TraceOperation::map ? "map" : "unmap";
}

} // namespace

Trace::Trace(std::ostream& output) noexcept
    : output_(output) {}

void Trace::record(TraceEvent event) noexcept {
	if (failed_)
		return;
	if (next_sequence_ == std::numeric_limits<std::uint64_t>::max()) {
		failed_ = true;
		return;
	}

	event.sequence = next_sequence_++;
	try {
		record_jsonl(event);
	} catch (...) {
		failed_ = true;
	}
}

void Trace::record_jsonl(const TraceEvent& event) {
	std::visit(
	  [&](const auto& payload) {
		  auto line = std::format("{{\"sequence\":{},\"event\":\"{}\",\"domain\":{}", event.sequence,
			                        event_name(payload), event.domain);
		  auto end  = std::back_inserter(line);
		  if constexpr (requires { payload.level; }) {
			  std::format_to(end, ",\"level\":{},\"iova\":{}", payload.level, payload.iova);
		  }
		  if constexpr (requires { payload.paddr; }) {
			  std::format_to(end, ",\"span_bytes\":{},\"paddr\":{}", payload.span_bytes, payload.paddr);
		  }
		  if constexpr (requires { payload.mapping_size; }) {
			  std::format_to(end,
				               ",\"operation\":\"{}\",\"mapping_size\":{},\"num_pgtables\":{},"
				               "\"num_empty_pgtables\":{},\"num_maps\":{},\"num_unmaps\":{}",
				               operation_name(payload.operation), payload.mapping_size,
				               payload.num_pgtables, payload.num_empty_pgtables, payload.num_maps,
				               payload.num_unmaps);
		  }
		  line += "}\n";
		  output_.write(line.data(), static_cast<std::streamsize>(line.size()));
	  },
	  event.payload);
	failed_ = output_.fail();
}

} // namespace pgtable_sim
