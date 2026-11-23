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
#include <vector>

#include "iommu_api.hpp"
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

void replay(std::istream& input, std::ostream& output, Trace::Method method,
            std::size_t& line_number) {
	std::shared_ptr<Trace> trace;
	std::optional<IOMMU> iommu;
	std::string line;
	while (std::getline(input, line)) {
		++line_number;
		const auto comment = line.find('#');
		if (comment != std::string::npos)
			line.erase(comment);

		std::istringstream command(line);
		std::string operation;
		if (!(command >> operation))
			continue;

		if (!iommu) {
			if (operation != "iommu")
				throw std::runtime_error("Expected iommu <page_size> <levels> first");
			const auto page_size = read_number<std::size_t>(command);
			const auto levels    = read_number<int>(command);
			if (page_size != static_cast<std::size_t>(PG_SIZES::SIZE_4_KIB) &&
			    page_size != static_cast<std::size_t>(PG_SIZES::SIZE_16_KIB))
				throw std::runtime_error("Page size must be 4096 or 16384");
			if (levels < 1 || levels > 4)
				throw std::runtime_error("Depth must be between 1 and 4");
			trace = std::make_shared<Trace>(output, method, page_size, levels);
			iommu.emplace(static_cast<PG_SIZES>(page_size), levels, trace);
		} else if (operation == "iommu_domain_alloc") {
			iommu->domain_alloc();
		} else if (operation == "iommu_map") {
			const auto domain = read_number<int>(command);
			const auto iova   = read_number<vaddr_t>(command);
			const auto paddr  = read_number<paddr_t>(command);
			const auto size   = read_number<std::size_t>(command);
			iommu->map(domain, iova, paddr, size);
		} else if (operation == "iommu_unmap") {
			const auto domain = read_number<int>(command);
			const auto iova   = read_number<vaddr_t>(command);
			const auto size   = read_number<std::size_t>(command);
			iommu->unmap(domain, iova, size);
		} else {
			throw std::runtime_error("Unknown operation: " + operation);
		}

		std::string extra;
		if (command >> extra)
			throw std::runtime_error("Unexpected argument: " + extra);
		if (trace->failed())
			throw std::runtime_error("Could not write trace");
	}

	if (!input.eof())
		throw std::runtime_error("Could not read workload");
	if (!iommu)
		throw std::runtime_error("Missing iommu configuration");
	trace->flush();
	if (trace->failed())
		throw std::runtime_error("Could not finish writing trace");
}

void run_workload(const fs::path& input_path, const fs::path& output_path, Trace::Method method) {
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

} // namespace

int main(int argc, char* argv[]) {
	if (argc != 3 && argc != 5) {
		std::cerr << "Usage: " << argv[0]
		          << " <input-directory> <output-directory> [--format jsonl|text]\n";
		return 1;
	}

	Trace::Method method = Trace::Method::jsonl;
	if (argc == 5) {
		const std::string_view format = argv[4];
		if (std::string_view(argv[3]) != "--format" || (format != "jsonl" && format != "text")) {
			std::cerr << "Expected --format jsonl or --format text\n";
			return 1;
		}
		if (format == "text")
			method = Trace::Method::text;
	}

	try {
		const fs::path input_directory  = argv[1];
		const fs::path output_directory = argv[2];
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
				run_workload(workload, output_path, method);
			} catch (const std::exception& error) {
				std::cerr << workload << ": " << error.what() << '\n';
				failed = true;
			}
		}
		return failed ? 1 : 0;
	} catch (const std::exception& error) {
		std::cerr << error.what() << '\n';
		return 1;
	}
}
