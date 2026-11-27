#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "dma.hpp"
#include "iommu_api.hpp"
#include "mm.hpp"
#include "trace.hpp"

#define TRY_ASSIGN(target, expression)                                                             \
	do {                                                                                             \
		auto try_assign_result = (expression);                                                         \
		if (!try_assign_result)                                                                        \
			return std::unexpected(std::move(try_assign_result.error()));                                \
		(target) = std::move(*try_assign_result);                                                      \
	} while (false)

using namespace pgtable_sim;
namespace fs = std::filesystem;

namespace {

[[noreturn]] void exit_gracefully(std::string_view error) {
	std::cerr << error << std::endl;
	std::exit(1);
}

template <typename Integer>
std::expected<Integer, std::string> read_number(std::istringstream& command) {
	std::string token;
	if (!(command >> token))
		return std::unexpected("Missing numeric argument");

	std::string_view digits = token;
	int base                = 10;
	if (digits.starts_with("0x") || digits.starts_with("0X")) {
		digits.remove_prefix(2);
		base = 16;
	}

	Integer value{};
	const auto end           = digits.data() + digits.size();
	const auto [last, error] = std::from_chars(digits.data(), end, value, base);
	if (error != std::errc{} || last != end)
		return std::unexpected("Invalid numeric argument: " + token);
	return value;
}

// Physical allocations have no domain. DMA addresses belong to one domain.
struct Binding {
	std::uint64_t address;
	std::optional<int> domain;
	bool operator==(const Binding&) const = default;
};

using Bindings = std::unordered_map<std::string, Binding>;

std::expected<std::string, std::string> read_name(std::istringstream& input, char prefix) {
	std::string name;
	input >> name;
	constexpr std::string_view letters = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_";
	if (name.size() < 2 || name.front() != prefix || letters.find(name[1]) == letters.npos ||
	    name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789",
	                           2) != name.npos)
		return std::unexpected("Invalid result name: " + name);
	return name.substr(1);
}

std::expected<std::optional<std::string>, std::string> read_result_name(std::istringstream& input,
                                                                        const Bindings& bindings) {
	input >> std::ws;
	if (input.eof())
		return std::nullopt;
	std::string name;
	TRY_ASSIGN(name, read_name(input, '@'));
	if (bindings.contains(name))
		return std::unexpected("Result already bound: " + name);
	return name;
}

std::expected<std::uint64_t, std::string> read_address(std::istringstream& input,
                                                       const Bindings& bindings,
                                                       std::optional<int> domain = std::nullopt) {
	input >> std::ws;
	if (input.peek() != '$')
		return read_number<std::uint64_t>(input);
	std::string name;
	TRY_ASSIGN(name, read_name(input, '$'));
	const auto it = bindings.find(name);
	if (it == bindings.end())
		return std::unexpected("Unknown result: " + name);
	if (it->second.domain != domain)
		return std::unexpected("Wrong address type or DMA domain for " + name);
	return it->second.address;
}

struct IOMMUConfig {
	std::size_t page_size;
	int levels;
};

struct MMConfig {
	std::size_t page_size;
	paddr_t base;
	std::size_t size;
	std::uint32_t max_order;
};

struct MMAllocPages {
	std::uint32_t order;
	std::optional<std::string> result;
};

struct MMFreePages {
	paddr_t base;
	std::uint32_t order;
};

struct IOMMUDomainAlloc {};

struct IOMMUMap {
	int domain;
	vaddr_t iova;
	paddr_t paddr;
	std::size_t size;
};

struct IOMMUUnmap {
	int domain;
	vaddr_t iova;
	std::size_t size;
};

struct DMAConfig {
	std::size_t granule;
	vaddr_t start;
	vaddr_t end;
};

struct DMADomainAlloc {};

struct DMAMapPages {
	int domain;
	paddr_t page_base;
	std::size_t offset;
	std::size_t size;
	std::optional<std::string> result;
};

struct DMAUnmapPages {
	int domain;
	vaddr_t dma_address;
	std::size_t size;
};

struct Flush {};

struct StatsCommand {
	int domain;
};

using Command = std::variant<IOMMUConfig, MMConfig, MMAllocPages, MMFreePages, IOMMUDomainAlloc,
                             IOMMUMap, IOMMUUnmap, DMAConfig, DMADomainAlloc, DMAMapPages,
                             DMAUnmapPages, Flush, StatsCommand>;

std::expected<Command, std::string>
parse_command(const std::string& operation, std::istringstream& input, const Bindings& bindings) {
	Command command;
	if (operation == "iommu") {
		auto& args = command.emplace<IOMMUConfig>();
		TRY_ASSIGN(args.page_size, read_number<std::size_t>(input));
		TRY_ASSIGN(args.levels, read_number<int>(input));
	} else if (operation == "mm") {
		auto& args = command.emplace<MMConfig>();
		TRY_ASSIGN(args.page_size, read_number<std::size_t>(input));
		TRY_ASSIGN(args.base, read_number<paddr_t>(input));
		TRY_ASSIGN(args.size, read_number<std::size_t>(input));
		TRY_ASSIGN(args.max_order, read_number<std::uint32_t>(input));
	} else if (operation == "mm_alloc_pages") {
		auto& args = command.emplace<MMAllocPages>();
		TRY_ASSIGN(args.order, read_number<std::uint32_t>(input));
		TRY_ASSIGN(args.result, read_result_name(input, bindings));
	} else if (operation == "mm_free_pages") {
		auto& args = command.emplace<MMFreePages>();
		TRY_ASSIGN(args.base, read_address(input, bindings));
		TRY_ASSIGN(args.order, read_number<std::uint32_t>(input));
	} else if (operation == "iommu_domain_alloc") {
		command.emplace<IOMMUDomainAlloc>();
	} else if (operation == "iommu_map") {
		auto& args = command.emplace<IOMMUMap>();
		TRY_ASSIGN(args.domain, read_number<int>(input));
		TRY_ASSIGN(args.iova, read_number<vaddr_t>(input));
		TRY_ASSIGN(args.paddr, read_address(input, bindings));
		TRY_ASSIGN(args.size, read_number<std::size_t>(input));
	} else if (operation == "iommu_unmap") {
		auto& args = command.emplace<IOMMUUnmap>();
		TRY_ASSIGN(args.domain, read_number<int>(input));
		TRY_ASSIGN(args.iova, read_number<vaddr_t>(input));
		TRY_ASSIGN(args.size, read_number<std::size_t>(input));
	} else if (operation == "dma") {
		auto& args = command.emplace<DMAConfig>();
		TRY_ASSIGN(args.granule, read_number<std::size_t>(input));
		TRY_ASSIGN(args.start, read_number<vaddr_t>(input));
		TRY_ASSIGN(args.end, read_number<vaddr_t>(input));
	} else if (operation == "dma_domain_alloc") {
		command.emplace<DMADomainAlloc>();
	} else if (operation == "dma_map_pages") {
		auto& args = command.emplace<DMAMapPages>();
		TRY_ASSIGN(args.domain, read_number<int>(input));
		TRY_ASSIGN(args.page_base, read_address(input, bindings));
		TRY_ASSIGN(args.offset, read_number<std::size_t>(input));
		TRY_ASSIGN(args.size, read_number<std::size_t>(input));
		TRY_ASSIGN(args.result, read_result_name(input, bindings));
	} else if (operation == "dma_unmap_pages") {
		auto& args = command.emplace<DMAUnmapPages>();
		TRY_ASSIGN(args.domain, read_number<int>(input));
		TRY_ASSIGN(args.dma_address, read_address(input, bindings, args.domain));
		TRY_ASSIGN(args.size, read_number<std::size_t>(input));
	} else if (operation == "stats") {
		auto& args = command.emplace<StatsCommand>();
		TRY_ASSIGN(args.domain, read_number<int>(input));
	} else if (operation == "flush") {
		command.emplace<Flush>();
	} else {
		return std::unexpected("Unknown operation: " + operation);
	}

	std::string extra;
	if (input >> extra)
		return std::unexpected("Unexpected argument: " + extra);
	return command;
}

struct ReplayState {
	std::ostream& output;
	Trace::Method method;
	std::shared_ptr<Trace> trace;
	std::shared_ptr<MM> mm;
	std::shared_ptr<IOMMU> iommu;
	std::optional<DMA> dma;
	Bindings bindings;
};

std::expected<void, std::string> execute(ReplayState& state, const IOMMUConfig& command) {
	if (state.iommu)
		return std::unexpected("IOMMU is already configured");

	auto trace =
	  std::make_shared<Trace>(state.output, state.method, command.page_size, command.levels);
	try {
		state.iommu =
		  std::make_shared<IOMMU>(static_cast<PG_SIZES>(command.page_size), command.levels, trace);
	} catch (const std::invalid_argument& error) {
		return std::unexpected(error.what());
	}
	state.trace = std::move(trace);
	return {};
}

std::expected<void, std::string> execute(ReplayState& state, const MMConfig& command) {
	if (state.mm)
		return std::unexpected("MM is already configured");
	try {
		state.mm = std::make_shared<MM>(static_cast<PG_SIZES>(command.page_size), command.base,
		                                command.size, command.max_order);
	} catch (const std::invalid_argument& error) {
		return std::unexpected(error.what());
	} catch (const std::out_of_range& error) {
		return std::unexpected(error.what());
	}
	return {};
}

std::expected<void, std::string> execute(ReplayState& state, const MMAllocPages& command) {
	if (!state.mm)
		return std::unexpected("Expected mm configuration before mm_alloc_pages");
	const auto allocation = state.mm->alloc_pages(command.order);
	if (!allocation)
		return std::unexpected("MM allocation failed: " + allocation.error());
	if (command.result)
		state.bindings.emplace(*command.result, Binding{*allocation, std::nullopt});
	return {};
}

std::expected<void, std::string> execute(ReplayState& state, const MMFreePages& command) {
	if (!state.mm)
		return std::unexpected("Expected mm configuration before mm_free_pages");
	const auto released = state.mm->__free_pages(command.base, command.order);
	if (!released)
		return std::unexpected("MM free failed: " + released.error());
	std::erase_if(state.bindings, [&](const auto& entry) {
		return entry.second == Binding{command.base, std::nullopt};
	});
	return {};
}

std::expected<void, std::string> execute(ReplayState& state, const IOMMUDomainAlloc&) {
	const auto domain = state.iommu->domain_alloc();
	if (!domain)
		return std::unexpected(domain.error());
	return {};
}

std::expected<void, std::string> execute(ReplayState& state, const IOMMUMap& command) {
	const auto result = state.iommu->map(command.domain, command.iova, command.paddr, command.size);
	if (result != IOMMU::MAP_RESULT::SUCCESS)
		return std::unexpected("IOMMU map failed");
	return {};
}

std::expected<void, std::string> execute(ReplayState& state, const IOMMUUnmap& command) {
	const auto unmapped = state.iommu->unmap(command.domain, command.iova, command.size);
	if (unmapped != command.size)
		return std::unexpected("IOMMU unmap incomplete: requested " + std::to_string(command.size) +
		                       " bytes, unmapped " + std::to_string(unmapped));
	return {};
}

std::expected<void, std::string> execute(ReplayState& state, const DMAConfig& command) {
	if (state.dma)
		return std::unexpected("DMA is already configured");
	if (!state.mm)
		return std::unexpected("Expected mm configuration before dma");
	try {
		state.dma.emplace(state.mm, state.iommu, command.granule, command.start, command.end,
		                  state.trace);
	} catch (const std::invalid_argument& error) {
		return std::unexpected(error.what());
	}
	return {};
}

std::expected<void, std::string> execute(ReplayState& state, const DMADomainAlloc&) {
	if (!state.dma)
		return std::unexpected("Expected dma configuration before DMA operations");
	const auto domain = state.dma->domain_alloc();
	if (!domain)
		return std::unexpected(domain.error());
	return {};
}

std::expected<void, std::string> execute(ReplayState& state, const DMAMapPages& command) {
	if (!state.dma)
		return std::unexpected("Expected dma configuration before DMA operations");
	const auto mapped =
	  state.dma->map_pages(command.domain, command.page_base, command.offset, command.size);
	if (!mapped)
		return std::unexpected("DMA map failed: " + mapped.error());
	if (command.result)
		state.bindings.emplace(*command.result, Binding{*mapped, command.domain});
	return {};
}

std::expected<void, std::string> execute(ReplayState& state, const DMAUnmapPages& command) {
	if (!state.dma)
		return std::unexpected("Expected dma configuration before DMA operations");
	const auto unmapped = state.dma->unmap_pages(command.domain, command.dma_address, command.size);
	if (!unmapped)
		return std::unexpected("DMA unmap failed: " + unmapped.error());
	std::erase_if(state.bindings, [&](const auto& entry) {
		return entry.second == Binding{command.dma_address, command.domain};
	});
	return {};
}

std::expected<void, std::string> execute(ReplayState& state, const StatsCommand& command) {
	return state.iommu->record_stats(command.domain);
}

std::expected<void, std::string> execute(ReplayState& state, const Flush&) {
	state.trace->flush();
	if (state.trace->failed())
		return std::unexpected("Could not write trace");
	return {};
}

std::expected<void, std::string> run_commands(ReplayState& state, std::istream& input,
                                              std::size_t& line_number, std::ostream* replies) {
	std::string line;
	while (std::getline(input, line)) {
		++line_number;
		std::istringstream arguments(line);
		std::string operation;
		if (!(arguments >> operation) || operation.front() == '#')
			continue;
		if (!state.iommu && operation != "iommu")
			return std::unexpected("Expected iommu <page_size> <levels> first");

		const auto parsed_command = parse_command(operation, arguments, state.bindings);
		if (!parsed_command)
			return std::unexpected(parsed_command.error());
		const auto& command = *parsed_command;
		const auto result =
		  std::visit([&](const auto& parsed) { return execute(state, parsed); }, command);
		if (!result)
			return std::unexpected(result.error());
		if (state.trace->failed())
			return std::unexpected("Could not write trace");
		if (replies && std::holds_alternative<Flush>(command)) {
			*replies << "ok\n" << std::flush;
			if (!*replies)
				return std::unexpected("Could not acknowledge flush");
		}
	}

	if (!input.eof())
		return std::unexpected("Could not read workload");
	return {};
}

std::expected<void, std::string> replay(std::istream& input, std::ostream& output,
                                        Trace::Method method, std::size_t& line_number,
                                        std::ostream* replies = nullptr) {
	ReplayState state{output, method, {}, {}, {}, {}, {}};
	const auto result = run_commands(state, input, line_number, replies);
	if (state.trace)
		state.trace->flush();
	if (!result)
		return std::unexpected(result.error());
	if (state.trace && state.trace->failed())
		return std::unexpected("Could not finish writing trace");
	return {};
}

std::expected<void, std::string> run_file(const fs::path& input_path, const fs::path& output_path,
                                          Trace::Method method) {
	std::ifstream input(input_path);
	if (!input)
		return std::unexpected("Could not open workload " + input_path.string());

	if (fs::exists(output_path) && fs::equivalent(input_path, output_path))
		return std::unexpected("Input and output files must be different");

	auto temporary = output_path;
	temporary += ".tmp";
	std::ofstream output(temporary, std::ios::out | std::ios::noreplace);
	if (!output)
		return std::unexpected("Could not create temporary trace " + temporary.string());

	std::size_t line_number = 0;
	const auto result       = replay(input, output, method, line_number);
	if (!result)
		return std::unexpected("Line " + std::to_string(line_number) + ": " + result.error());

	output.close();
	if (!output)
		return std::unexpected("Could not finish writing trace");

	std::error_code error;
	fs::rename(temporary, output_path, error);
	if (error)
		return std::unexpected("Could not publish trace: " + error.message());
	return {};
}

std::expected<void, std::string> run_stdin(const fs::path& output_path, Trace::Method method) {
	std::ofstream output(output_path, std::ios::trunc);
	if (!output)
		return std::unexpected("Could not open trace file " + output_path.string());
	std::size_t line_number = 0;
	const auto result       = replay(std::cin, output, method, line_number, &std::cout);
	if (!result)
		return std::unexpected("Line " + std::to_string(line_number) + ": " + result.error());
	output.close();
	if (!output)
		return std::unexpected("Could not finish writing trace");
	return {};
}

std::expected<void, std::string> run_directory(const fs::path& input_directory,
                                               const fs::path& output_directory,
                                               Trace::Method method) {
	if (!fs::is_directory(input_directory))
		return std::unexpected("Input path must be a directory");
	std::error_code error;
	fs::create_directories(output_directory, error);
	if (error)
		return std::unexpected("Could not create output directory " + output_directory.string() + ": " +
		                       error.message());
	if (fs::equivalent(input_directory, output_directory))
		return std::unexpected("Input and output directories must be different");

	std::vector<fs::path> workloads;
	for (const auto& entry : fs::directory_iterator(input_directory)) {
		if (entry.is_regular_file())
			workloads.push_back(entry.path());
	}
	std::sort(workloads.begin(), workloads.end());

	bool failed = false;
	for (const auto& workload : workloads) {
		auto output_path = output_directory / workload.filename();
		output_path += method == Trace::Method::text ? ".trace" : ".jsonl";
		const auto result = run_file(workload, output_path, method);
		if (!result) {
			std::cerr << workload << ": " << result.error() << '\n';
			failed = true;
		}
	}
	if (failed)
		return std::unexpected("One or more workloads failed");
	return {};
}

void print_help(std::ostream& out, std::string_view program) {
	out << "Usage: " << program << " <input-directory> <output-directory> [--format jsonl|text]\n"
	    << "       " << program << " --file <input-file> <trace-file> [--format jsonl|text]\n"
	    << "       " << program << " --stdin <trace-file> [--format jsonl|text]\n"
	    << "       " << program << " -h | --help\n"
	    << R"(
Stdin mode truncates the trace file and reads one command per line until EOF.
The default trace format is jsonl. Blank lines and comment lines starting with # are skipped.

Commands:
  iommu <page_size> <levels>                 Required first (4096 or 16384 bytes, 1-4 levels).
  iommu_domain_alloc
  iommu_map <domain> <iova> <physical_base> <size_bytes>
  iommu_unmap <domain> <iova> <size_bytes>
  mm <page_size> <physical_base> <size_bytes> <max_order>
  mm_alloc_pages <order> [@name]
  mm_free_pages <physical_base> <order>
  dma <granule> <iova_start> <iova_end_inclusive>    Requires mm.
  dma_domain_alloc
  dma_map_pages <domain> <page_base> <offset> <size_bytes> [@name]
  dma_unmap_pages <domain> <dma_address> <size_bytes>
  stats <domain>                            Trace current counters for the specified domain.
  flush                                     Write pending trace events; stdin mode replies ok.

Numbers may be decimal or hexadecimal (0x). Bind results with @name.
Use $name for an allocated physical page or a DMA address in its originating domain.
)";
}

} // namespace

int main(int argc, char* argv[]) {
	if (argc == 2 && (std::string_view(argv[1]) == "-h" || std::string_view(argv[1]) == "--help")) {
		print_help(std::cout, argv[0]);
		return 0;
	}
	const bool file_mode = argc > 1 && std::string_view(argv[1]) == "--file";
	const int required   = file_mode ? 4 : 3;
	if (argc != required && argc != required + 2) {
		print_help(std::cerr, argv[0]);
		return 1;
	}

	Trace::Method method = Trace::Method::jsonl;
	if (argc == required + 2) {
		const std::string_view format = argv[required + 1];
		if (std::string_view(argv[required]) != "--format" || (format != "jsonl" && format != "text")) {
			std::cerr << "Expected --format jsonl or --format text\n";
			return 1;
		}
		if (format == "text")
			method = Trace::Method::text;
	}

	if (file_mode) {
		const auto result = run_file(argv[2], argv[3], method);
		if (!result)
			exit_gracefully(result.error());
		return 0;
	}
	if (std::string_view(argv[1]) == "--stdin") {
		const auto result = run_stdin(argv[2], method);
		if (!result)
			exit_gracefully(result.error());
		return 0;
	}
	const auto result = run_directory(argv[1], argv[2], method);
	if (!result)
		exit_gracefully(result.error());
	return 0;
}
