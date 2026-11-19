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
    : Trace(output, Method::jsonl, 0, 0) {}

Trace::Trace(std::ostream& output, Method method, std::size_t page_size, int levels) noexcept
    : output_(output),
      method_(method) {
	try {
		batch_.reserve(events_per_batch * bytes_per_event);
		if (method_ == Method::text) {
			batch_ = "# pgtable-trace 2";
			append_number(batch_, " ", page_size);
			append_number(batch_, " ", levels);
			batch_ += "\n"
			          "# T table_alloc domain level base_iova\n"
			          "# C op_complete domain operation mapping_size num_pgtables "
			          "num_empty_pgtables num_maps num_unmaps\n"
			          "# operations M=map U=unmap\n";
		}
	} catch (...) {
		failed_ = true;
	}
}

void Trace::record(TraceEvent event) noexcept {
	if (failed_)
		return;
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
	std::visit(
	  [&](const auto& payload) {
		  append_number(line, "{\"sequence\":", next_sequence_++);
		  line += ",\"event\":\"";
		  line += event_name(payload);
		  line += '"';
		  append_number(line, ",\"domain\":", event.domain);

		  if constexpr (requires { payload.level; }) {
			  append_number(line, ",\"level\":", payload.level);
			  append_number(line, ",\"iova\":", payload.iova);
		  }
		  if constexpr (requires { payload.paddr; }) {
			  append_number(line, ",\"span_bytes\":", payload.span_bytes);
			  append_number(line, ",\"paddr\":", payload.paddr);
		  }
		  if constexpr (requires { payload.mapping_size; }) {
			  line += ",\"operation\":\"";
			  line += operation_name(payload.operation);
			  line += '"';
			  append_number(line, ",\"mapping_size\":", payload.mapping_size);
			  append_number(line, ",\"num_pgtables\":", payload.num_pgtables);
			  append_number(line, ",\"num_empty_pgtables\":", payload.num_empty_pgtables);
			  append_number(line, ",\"num_maps\":", payload.num_maps);
			  append_number(line, ",\"num_unmaps\":", payload.num_unmaps);
		  }
	  },
	  event.payload);
	line += "}\n";
}

void Trace::record_text(const TraceEvent& event, std::string& line) {
	if (const auto* table = std::get_if<TraceEvent::TableAllocated>(&event.payload)) {
		line.push_back('T');
		append_number(line, " ", event.domain);
		append_number(line, " ", table->level);
		append_number(line, " ", table->iova);
		line.push_back('\n');
		return;
	}

	const auto& completion = std::get<TraceEvent::OperationCompleted>(event.payload);
	line.push_back('C');
	append_number(line, " ", event.domain);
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
