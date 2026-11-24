#include <algorithm>
#include <charconv>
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
#include <variant>
#include <vector>

#include "dma.hpp"
#include "iommu_api.hpp"
#include "mm.hpp"
#include "trace.hpp"

using namespace pgtable_sim;
namespace fs = std::filesystem;

namespace {

template <typename Integer> Integer read_number(std::istringstream& command) {
	std::string token;
	if (!(command >> token))
		throw std::runtime_error("Missing numeric argument");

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
		throw std::runtime_error("Invalid numeric argument: " + token);
	return value;
}

// Physical allocations have no domain. DMA addresses belong to one domain.
struct Binding {
	std::uint64_t address;
	std::optional<int> domain;
	bool operator==(const Binding&) const = default;
};

using Bindings = std::unordered_map<std::string, Binding>;

std::string read_name(std::istringstream& input, char prefix) {
	std::string name;
	input >> name;
	constexpr std::string_view letters = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_";
	if (name.size() < 2 || name.front() != prefix || letters.find(name[1]) == letters.npos ||
	    name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789",
	                           2) != name.npos)
		throw std::runtime_error("Invalid result name: " + name);
	return name.substr(1);
}

std::optional<std::string> read_result_name(std::istringstream& input, const Bindings& bindings) {
	input >> std::ws;
	if (input.eof())
		return std::nullopt;
	auto name = read_name(input, '@');
	if (bindings.contains(name))
		throw std::runtime_error("Result already bound: " + name);
	return name;
}

std::uint64_t read_address(std::istringstream& input, const Bindings& bindings,
                           std::optional<int> domain = std::nullopt) {
	input >> std::ws;
	if (input.peek() != '$')
		return read_number<std::uint64_t>(input);
	const auto name = read_name(input, '$');
	const auto it   = bindings.find(name);
	if (it == bindings.end())
		throw std::runtime_error("Unknown result: " + name);
	if (it->second.domain != domain)
		throw std::runtime_error("Wrong address type or DMA domain for " + name);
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
	vaddr_t address_limit;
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

Command parse_command(const std::string& operation, std::istringstream& input,
                      const Bindings& bindings) {
	Command command;
	if (operation == "iommu") {
		command = IOMMUConfig{read_number<std::size_t>(input), read_number<int>(input)};
	} else if (operation == "mm") {
		command = MMConfig{read_number<std::size_t>(input), read_number<paddr_t>(input),
		                   read_number<std::size_t>(input), read_number<std::uint32_t>(input)};
	} else if (operation == "mm_alloc_pages") {
		command = MMAllocPages{read_number<std::uint32_t>(input), read_result_name(input, bindings)};
	} else if (operation == "mm_free_pages") {
		command = MMFreePages{read_address(input, bindings), read_number<std::uint32_t>(input)};
	} else if (operation == "iommu_domain_alloc") {
		command = IOMMUDomainAlloc{};
	} else if (operation == "iommu_map") {
		command = IOMMUMap{read_number<int>(input), read_number<vaddr_t>(input),
		                   read_address(input, bindings), read_number<std::size_t>(input)};
	} else if (operation == "iommu_unmap") {
		command = IOMMUUnmap{read_number<int>(input), read_number<vaddr_t>(input),
		                     read_number<std::size_t>(input)};
	} else if (operation == "dma") {
		command = DMAConfig{read_number<std::size_t>(input), read_number<vaddr_t>(input),
		                    read_number<vaddr_t>(input)};
	} else if (operation == "dma_domain_alloc") {
		command = DMADomainAlloc{};
	} else if (operation == "dma_map_pages") {
		command = DMAMapPages{read_number<int>(input),         read_address(input, bindings),
		                      read_number<std::size_t>(input), read_number<std::size_t>(input),
		                      read_number<vaddr_t>(input),     read_result_name(input, bindings)};
	} else if (operation == "dma_unmap_pages") {
		const auto domain = read_number<int>(input);
		command =
		  DMAUnmapPages{domain, read_address(input, bindings, domain), read_number<std::size_t>(input)};
	} else if (operation == "stats") {
		command = StatsCommand{read_number<int>(input)};
	} else if (operation == "flush") {
		command = Flush{};
	} else {
		throw std::runtime_error("Unknown operation: " + operation);
	}

	std::string extra;
	if (input >> extra)
		throw std::runtime_error("Unexpected argument: " + extra);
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

void execute(ReplayState& state, const IOMMUConfig& command) {
	if (state.iommu)
		throw std::runtime_error("IOMMU is already configured");
	if (command.page_size != static_cast<std::size_t>(PG_SIZES::SIZE_4_KIB) &&
	    command.page_size != static_cast<std::size_t>(PG_SIZES::SIZE_16_KIB))
		throw std::runtime_error("Page size must be 4096 or 16384");
	if (command.levels < 1 || command.levels > 4)
		throw std::runtime_error("Depth must be between 1 and 4");

	state.trace =
	  std::make_shared<Trace>(state.output, state.method, command.page_size, command.levels);
	state.iommu =
	  std::make_shared<IOMMU>(static_cast<PG_SIZES>(command.page_size), command.levels, state.trace);
}

void execute(ReplayState& state, const MMConfig& command) {
	if (state.mm)
		throw std::runtime_error("MM is already configured");
	state.mm = std::make_shared<MM>(static_cast<PG_SIZES>(command.page_size), command.base,
	                                command.size, command.max_order);
}

void execute(ReplayState& state, const MMAllocPages& command) {
	if (!state.mm)
		throw std::runtime_error("Expected mm configuration before mm_alloc_pages");
	const auto allocation = state.mm->alloc_pages(command.order);
	if (!allocation)
		throw std::runtime_error("MM allocation failed: " + allocation.error());
	if (command.result)
		state.bindings.emplace(*command.result, Binding{*allocation, std::nullopt});
}

void execute(ReplayState& state, const MMFreePages& command) {
	if (!state.mm)
		throw std::runtime_error("Expected mm configuration before mm_free_pages");
	const auto released = state.mm->__free_pages(command.base, command.order);
	if (!released)
		throw std::runtime_error("MM free failed: " + released.error());
	std::erase_if(state.bindings, [&](const auto& entry) {
		return entry.second == Binding{command.base, std::nullopt};
	});
}

void execute(ReplayState& state, const IOMMUDomainAlloc&) { state.iommu->domain_alloc(); }

void execute(ReplayState& state, const IOMMUMap& command) {
	const auto result = state.iommu->map(command.domain, command.iova, command.paddr, command.size);
	if (result != IOMMU::MAP_RESULT::SUCCESS)
		throw std::runtime_error("IOMMU map failed");
}

void execute(ReplayState& state, const IOMMUUnmap& command) {
	const auto unmapped = state.iommu->unmap(command.domain, command.iova, command.size);
	if (unmapped != command.size)
		throw std::runtime_error("IOMMU unmap incomplete: requested " + std::to_string(command.size) +
		                         " bytes, unmapped " + std::to_string(unmapped));
}

void execute(ReplayState& state, const DMAConfig& command) {
	if (state.dma)
		throw std::runtime_error("DMA is already configured");
	if (!state.mm)
		throw std::runtime_error("Expected mm configuration before dma");
	state.dma.emplace(state.mm, state.iommu, command.granule, command.start, command.end,
	                  state.trace);
}

DMA& require_dma(ReplayState& state) {
	if (!state.dma)
		throw std::runtime_error("Expected dma configuration before DMA operations");
	return *state.dma;
}

void execute(ReplayState& state, const DMADomainAlloc&) { require_dma(state).domain_alloc(); }

void execute(ReplayState& state, const DMAMapPages& command) {
	const auto mapped = require_dma(state).map_pages(
	  command.domain, command.page_base, command.offset, command.size, command.address_limit);
	if (!mapped)
		throw std::runtime_error("DMA map failed: " + mapped.error());
	if (command.result)
		state.bindings.emplace(*command.result, Binding{*mapped, command.domain});
}

void execute(ReplayState& state, const DMAUnmapPages& command) {
	const auto unmapped =
	  require_dma(state).unmap_pages(command.domain, command.dma_address, command.size);
	if (!unmapped)
		throw std::runtime_error("DMA unmap failed: " + unmapped.error());
	std::erase_if(state.bindings, [&](const auto& entry) {
		return entry.second == Binding{command.dma_address, command.domain};
	});
}

void execute(ReplayState& state, const StatsCommand& command) {
	const auto result = state.iommu->record_stats(command.domain);
	if (!result)
		throw std::runtime_error(result.error());
}

void execute(ReplayState& state, const Flush&) { state.trace->flush(); }

void run_commands(ReplayState& state, std::istream& input, std::size_t& line_number,
                  std::ostream* replies) {
	std::string line;
	while (std::getline(input, line)) {
		++line_number;
		std::istringstream arguments(line);
		std::string operation;
		if (!(arguments >> operation) || operation.front() == '#')
			continue;
		if (!state.iommu && operation != "iommu")
			throw std::runtime_error("Expected iommu <page_size> <levels> first");

		const auto command = parse_command(operation, arguments, state.bindings);
		std::visit([&](const auto& parsed) { execute(state, parsed); }, command);
		if (state.trace->failed())
			throw std::runtime_error("Could not write trace");
		if (replies && std::holds_alternative<Flush>(command)) {
			*replies << "ok\n" << std::flush;
			if (!*replies)
				throw std::runtime_error("Could not acknowledge flush");
		}
	}

	if (!input.eof())
		throw std::runtime_error("Could not read workload");
}

void replay(std::istream& input, std::ostream& output, Trace::Method method,
            std::size_t& line_number, std::ostream* replies = nullptr) {
	ReplayState state{output, method, {}, {}, {}, {}, {}};
	try {
		run_commands(state, input, line_number, replies);
	} catch (...) {
		if (state.trace)
			state.trace->flush();
		throw;
	}
	if (!state.trace)
		throw std::runtime_error("Missing iommu configuration");
	state.trace->flush();
	if (state.trace->failed())
		throw std::runtime_error("Could not finish writing trace");
}

void run_file(const fs::path& input_path, const fs::path& output_path, Trace::Method method) {
	if (fs::exists(output_path) && fs::equivalent(input_path, output_path))
		throw std::runtime_error("Input and output files must be different");
	std::ifstream input(input_path);
	if (!input)
		throw std::runtime_error("Could not open workload");

	auto temporary = output_path;
	temporary += ".tmp";
	std::ofstream output(temporary, std::ios::out | std::ios::noreplace);
	if (!output)
		throw std::runtime_error("Could not create temporary trace " + temporary.string());

	std::size_t line_number = 0;
	try {
		replay(input, output, method, line_number);
		output.close();
		if (!output)
			throw std::runtime_error("Could not finish writing trace");
		fs::rename(temporary, output_path);
	} catch (const std::exception& error) {
		if (output.is_open())
			output.close();
		std::error_code ignored;
		fs::remove(temporary, ignored);
		throw std::runtime_error("Line " + std::to_string(line_number) + ": " + error.what());
	}
}

int run_stdin(const fs::path& output_path, Trace::Method method) {
	std::ofstream output(output_path, std::ios::trunc);
	if (!output)
		throw std::runtime_error("Could not open trace file " + output_path.string());
	std::size_t line_number = 0;
	try {
		replay(std::cin, output, method, line_number, &std::cout);
	} catch (const std::exception& error) {
		throw std::runtime_error("Line " + std::to_string(line_number) + ": " + error.what());
	}
	output.close();
	if (!output)
		throw std::runtime_error("Could not finish writing trace");
	return 0;
}

int run_directory(const fs::path& input_directory, const fs::path& output_directory,
                  Trace::Method method) {
	if (!fs::is_directory(input_directory))
		throw std::runtime_error("Input path must be a directory");
	fs::create_directories(output_directory);
	if (fs::equivalent(input_directory, output_directory))
		throw std::runtime_error("Input and output directories must be different");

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
		try {
			run_file(workload, output_path, method);
		} catch (const std::exception& error) {
			std::cerr << workload << ": " << error.what() << '\n';
			failed = true;
		}
	}
	return failed ? 1 : 0;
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
  dma_map_pages <domain> <page_base> <offset> <size_bytes> <address_limit> [@name]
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

	try {
		if (file_mode) {
			run_file(argv[2], argv[3], method);
			return 0;
		}
		if (std::string_view(argv[1]) == "--stdin")
			return run_stdin(argv[2], method);
		return run_directory(argv[1], argv[2], method);
	} catch (const std::exception& error) {
		std::cerr << error.what() << '\n';
		return 1;
	}
}
