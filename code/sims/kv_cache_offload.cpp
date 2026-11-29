#include "../dma.hpp"
#include "../iommu_api.hpp"
#include "../mm.hpp"
#include "../trace.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace pgtable_sim;

namespace {

// Llama 3.1 70B: 80 layers, 8 KV heads, 128 values/head, BF16 keys and values.
// https://github.com/meta-llama/llama-models/blob/main/models/sku_list.py
// Active-cache offloading streams host-resident KV back for attention.
// https://huggingface.co/docs/transformers/main/kv_cache
// Single B200 capacity model (180 GB HBM), with approximate BF16 weight storage.
// https://docs.nvidia.com/enterprise-reference-architectures/hgx-ai-factory-h100-h200-b200/latest/components.html
// Runtime reserve, FIFO residency, block size and host pool allocation are
// simulation assumptions, not measurements of a particular serving runtime.
constexpr auto page_size                 = PG_SIZES::SIZE_4_KIB;
constexpr std::size_t page_bytes         = static_cast<std::size_t>(page_size);
constexpr int levels                     = 4;
constexpr std::size_t kv_bytes_per_token = 2 * 80 * 8 * 128 * 2;
// Unit of reserving KV cache capacity by
constexpr std::size_t tokens_per_block = 16;
constexpr std::size_t block_bytes      = tokens_per_block * kv_bytes_per_token;
// Use decimal GB for the nominal hardware capacity; other capacities use GiB.
constexpr std::size_t gpu_hbm_bytes             = 180'000'000'000ULL;
constexpr std::size_t model_parameters          = 70'600'000'000ULL;    // Rounded estimate.
constexpr std::size_t model_weight_bytes        = model_parameters * 2; // BF16.
constexpr std::size_t gpu_runtime_reserve_bytes = 12ULL << 30;          // Assumed headroom.
constexpr std::size_t gpu_kv_budget_bytes =
  gpu_hbm_bytes - model_weight_bytes - gpu_runtime_reserve_bytes;
// Reserve one block for synchronous streaming within the calculated KV budget.
// GPU storage and copies are logical accounting; tensor data is not allocated.
constexpr std::size_t resident_blocks        = (gpu_kv_budget_bytes - block_bytes) / block_bytes;
constexpr std::size_t chunk_bytes            = 2ULL << 20;
constexpr std::size_t chunks_per_slot        = (block_bytes + chunk_bytes - 1) / chunk_bytes;
constexpr std::size_t host_slot_bytes        = chunks_per_slot * chunk_bytes;
constexpr std::uint32_t chunk_order          = std::countr_zero(chunk_bytes / page_bytes);
constexpr std::size_t physical_bytes         = 128ULL << 30;
constexpr std::uint32_t max_order            = 18;
constexpr vaddr_t iova_range_bytes           = 1ULL << 40;
constexpr std::size_t prompt_tokens          = 8192;
constexpr std::size_t context_limit          = 131072;
constexpr std::size_t request_count          = 32;
constexpr std::size_t full_context_request   = 7;
constexpr std::size_t max_parallel_requests  = 8;
constexpr std::size_t min_decode_tokens      = 128;
constexpr std::size_t short_decode_limit     = 2048;
constexpr std::size_t medium_decode_limit    = 8192;
constexpr std::size_t max_decode_tokens      = context_limit - prompt_tokens;
constexpr std::size_t decode_tokens_per_step = 128;
constexpr std::size_t report_interval        = 1024;
constexpr unsigned workload_seed             = 17;
// Reserve against each admitted request's planned final block count. This is
// admission accounting only: host backing still grows and shrinks elastically.
constexpr std::size_t host_block_capacity  = physical_bytes / host_slot_bytes;
constexpr std::size_t total_block_capacity = resident_blocks + host_block_capacity;

constexpr std::size_t request_block_count(std::size_t decode_tokens) {
	return (prompt_tokens + decode_tokens + tokens_per_block - 1) / tokens_per_block;
}

std::array<std::size_t, request_count> make_decode_targets() {
	std::mt19937 random(workload_seed);
	const auto sample = [&](std::size_t low, std::size_t high) {
		return low + random() % (high - low + 1);
	};
	std::array<std::size_t, request_count> targets{};
	// Give the eighth request the full context window. The other requests use
	// a synthetic 70% short / 25% medium / 5% long output-length mixture.
	// These proportions are workload assumptions, not measured traffic.
	targets[full_context_request] = max_decode_tokens;
	for (std::size_t i = 0; i < targets.size(); ++i) {
		if (i == full_context_request)
			continue;
		const auto bucket = random() % 100;
		if (bucket < 70)
			targets[i] = sample(min_decode_tokens, short_decode_limit);
		else if (bucket < 95)
			targets[i] = sample(short_decode_limit + 1, medium_decode_limit);
		else
			targets[i] = sample(medium_decode_limit + 1, max_decode_tokens);
	}
	return targets;
}

static_assert(kv_bytes_per_token == 320 * 1024);
static_assert(host_slot_bytes >= block_bytes);
static_assert(chunk_order <= max_order);
static_assert(chunk_bytes % page_bytes == 0 && std::has_single_bit(chunk_bytes / page_bytes));
static_assert(gpu_hbm_bytes > model_weight_bytes + gpu_runtime_reserve_bytes + block_bytes);
static_assert(resident_blocks > 0);
static_assert(prompt_tokens < context_limit);
static_assert(request_count > 0 && max_parallel_requests > 0);
static_assert(full_context_request < request_count);
static_assert(min_decode_tokens > 0 && min_decode_tokens <= short_decode_limit &&
              short_decode_limit < medium_decode_limit && medium_decode_limit < max_decode_tokens);
static_assert(request_block_count(max_decode_tokens) <= total_block_capacity);
static_assert(decode_tokens_per_step > 0);
static_assert(report_interval > 0);

struct Request {
	bool active = true;
	std::size_t tokens{};
	std::size_t target_decode_tokens{};
	std::vector<std::size_t> blocks;
};

struct Block {
	std::size_t request;
	std::size_t tokens;
	std::optional<std::size_t> host_slot;
};

struct Chunk {
	paddr_t physical;
	vaddr_t address;
};

class KVCacheOffload {
public:
	explicit KVCacheOffload(std::shared_ptr<Trace> trace)
	    : trace_(std::move(trace)),
	      mm_(std::make_shared<MM>(page_size, 0, physical_bytes, max_order)),
	      iommu_(std::make_shared<IOMMU>(page_size, levels, trace_)),
	      dma_(mm_, iommu_, page_bytes, 0, iova_range_bytes - 1, trace_) {}

	std::expected<void, std::string> run() {
		TRY_ASSIGN(domain_, dma_.domain_alloc());
		std::cout
		  << "Llama 3.1 70B active KV-cache offloading (BF16, 320 KiB per cached token)\n"
		  << "One B200 GPU, one DMA domain, 4 KiB pages, 4 levels, 1 TiB IOVA range.\n"
		  << "HBM: " << static_cast<double>(gpu_hbm_bytes) / 1e9
		  << " GB; estimated BF16 weights: " << static_cast<double>(model_weight_bytes) / 1e9
		  << " GB; assumed runtime reserve: " << gpu_runtime_reserve_bytes / (1ULL << 30) << " GiB.\n"
		  << "Calculated GPU KV budget: " << static_cast<double>(gpu_kv_budget_bytes) / (1ULL << 30)
		  << " GiB, including a 5 MiB streaming buffer.\n"
		  << "Each 16-token cache block reserves 5 MiB across all layers.\n"
		  << "Each request prefills " << prompt_tokens << " tokens; each decode batch adds up to "
		  << decode_tokens_per_step << " tokens per active request, capped at its target.\n"
		  << "Decode steps count batches, not individual tokens or elapsed GPU time.\n"
		  << "Streaming bytes are estimated from each request's residency at batch start.\n"
		  << "Continuously batched workload: " << request_count << " queued requests, at most "
		  << max_parallel_requests << " active requests, seed " << workload_seed << ".\n"
		  << "Each request has its own decode target; completed requests immediately free a slot.\n"
		  << "Request " << full_context_request << " reaches the full context window ("
		  << max_decode_tokens << " decoded tokens).\n"
		  << "Other targets: 70% " << min_decode_tokens << '-' << short_decode_limit << ", 25% "
		  << short_decode_limit + 1 << '-' << medium_decode_limit << ", 5% " << medium_decode_limit + 1
		  << '-' << max_decode_tokens << " decoded tokens.\n"
		  << "Length mixture and concurrency are synthetic assumptions, not a throughput benchmark.\n"
		  << "Admission reserves planned final block capacity against GPU plus host memory.\n"
		  << "Prefill is immediate; arrival timing, chunked prefill and compute scheduling are "
		     "omitted.\n"
		  << "When GPU blocks fill, offload the oldest resident block into a reusable host "
		     "slot.\n"
		  << "Each decode streams every active host block through the GPU scratch buffer.\n"
		  << "Copies complete synchronously; streaming preserves the host copy and its mapping.\n"
		  << "Completion releases request blocks, promotes surviving KV when space permits,\n"
		  << "then unmaps free host slots at the end of the pool. Interior holes remain "
		     "reusable.\n"
		  << "A host slot uses " << chunks_per_slot << " separate contiguous "
		  << chunk_bytes / (1ULL << 20) << " MiB MM allocations and DMA maps ("
		  << (host_slot_bytes - block_bytes) / (1ULL << 20) << " MiB unused).\n"
		  << "This backing policy determines page-table granularity; other allocators may "
		     "differ.\n"
		  << "Weight memory is budgeted; tensor contents, compute time and bandwidth are "
		     "omitted.\n";
		TRY(report("initial"));

		const auto targets                  = make_decode_targets();
		std::size_t expected_decoded_tokens = 0;
		for (const auto target : targets)
			expected_decoded_tokens += target;
		while (completed_requests_ < targets.size()) {
			bool admitted = false;
			while (requests_.size() < targets.size() && active_requests_ < max_parallel_requests) {
				const auto target = targets[requests_.size()];
				if (request_block_count(target) > total_block_capacity - reserved_blocks_)
					break;
				TRY(arrive(target));
				admitted = true;
			}
			if (admitted)
				TRY(report("admission"));
			if (active_requests_ == 0)
				return std::unexpected("Next request cannot fit the combined GPU and host capacity");
			TRY(decode());
		}
		if (requests_.size() != targets.size() || decoded_tokens_ != expected_decoded_tokens ||
		    live_tokens_ != 0 || host_tokens_ != 0 || reserved_blocks_ != 0)
			return std::unexpected("Request completion does not match the planned workload");

		TRY(report("cleanup"));
		if (!chunks_.empty() || gpu_blocks_ != 0 || !host_slots_.empty() || maps_ != unmaps_)
			return std::unexpected("KV backing was not completely released");
		std::cout << "\nCompleted requests: " << completed_requests_
		          << "; decoded tokens: " << decoded_tokens_
		          << "; peak active requests: " << peak_active_requests_
		          << "; largest completed context: " << largest_context_ << " tokens\n"
		          << "Peak logical KV: " << static_cast<double>(peak_kv_) / (1ULL << 30)
		          << " GiB; peak DMA-mapped host pool: " << peak_chunks_ * chunk_bytes / (1ULL << 20)
		          << " MiB\nGPU-to-host KV writes: " << offloaded_bytes_
		          << " bytes\nHost-to-GPU streaming: " << streamed_bytes_
		          << " bytes\nHost-to-GPU residency promotions: " << promoted_bytes_ << " bytes\n";
		return {};
	}

private:
	std::expected<void, std::string> grow_slot() {
		// Allocate and DMA-map each backing chunk separately for this host slot.
		for (std::size_t i = 0; i < chunks_per_slot; ++i) {
			paddr_t physical{};
			TRY_ASSIGN(physical, mm_->alloc_pages(chunk_order));
			const auto mapped = dma_.map_pages(domain_, physical, 0, chunk_bytes);
			if (!mapped) {
				TRY(mm_->__free_pages(physical, chunk_order));
				return std::unexpected(mapped.error());
			}
			chunks_.push_back({physical, *mapped});
			++maps_;
			peak_chunks_ = std::max(peak_chunks_, chunks_.size());
			TRY(iommu_->record_stats(domain_));
			if (trace_->failed())
				return std::unexpected("Could not write the simulation trace");
		}
		host_slots_.push_back(std::nullopt);
		return {};
	}

	std::expected<void, std::string> make_gpu_room() {
		if (gpu_blocks_ < resident_blocks)
			return {};
		while (!gpu_fifo_.empty()) {
			const auto index = gpu_fifo_.front();
			gpu_fifo_.pop_front();
			auto& block = blocks_[index];
			if (!requests_[block.request].active || block.host_slot)
				continue;
			auto free       = std::find(host_slots_.begin(), host_slots_.end(), std::nullopt);
			const auto slot = static_cast<std::size_t>(free - host_slots_.begin());
			if (free == host_slots_.end())
				TRY(grow_slot());
			host_slots_[slot] = index;
			block.host_slot   = slot;
			host_tokens_ += block.tokens;
			offloaded_bytes_ += block.tokens * kv_bytes_per_token;
			--gpu_blocks_;
			return {};
		}
		panic_abort("GPU KV accounting has no resident block to offload");
	}

	std::expected<void, std::string> append(std::size_t request_index, std::size_t tokens) {
		auto& request = requests_[request_index];
		if (!request.active || request.tokens + tokens > context_limit)
			return std::unexpected("Request would exceed its active context window");
		while (tokens != 0) {
			if (request.blocks.empty() || blocks_[request.blocks.back()].tokens == tokens_per_block) {
				TRY(make_gpu_room());
				request.blocks.push_back(blocks_.size());
				gpu_fifo_.push_back(blocks_.size());
				blocks_.push_back({request_index, 0, std::nullopt});
				++gpu_blocks_;
			}
			auto& block      = blocks_[request.blocks.back()];
			const auto added = std::min(tokens, tokens_per_block - block.tokens);
			// A partially filled offloaded block gets its new KV through scratch.
			// Its old KV was already streamed for this decode step's attention.
			if (block.host_slot) {
				offloaded_bytes_ += added * kv_bytes_per_token;
				host_tokens_ += added;
			}
			block.tokens += added;
			request.tokens += added;
			live_tokens_ += added;
			peak_kv_ = std::max(peak_kv_, live_tokens_ * kv_bytes_per_token);
			tokens -= added;
		}
		return {};
	}

	std::expected<void, std::string> arrive(std::size_t target_decode_tokens) {
		requests_.push_back({true, 0, target_decode_tokens, {}});
		TRY(append(requests_.size() - 1, prompt_tokens));
		reserved_blocks_ += request_block_count(target_decode_tokens);
		++active_requests_;
		peak_active_requests_ = std::max(peak_active_requests_, active_requests_);
		std::cout << "Request " << requests_.size() - 1 << " admitted at decode step " << decode_step_
		          << ": prompt " << prompt_tokens << ", target decode " << target_decode_tokens
		          << ", target context " << prompt_tokens + target_decode_tokens << " tokens\n";
		return {};
	}

	std::expected<void, std::string> decode() {
		// Full attention streams host KV through the one-block scratch buffer;
		// these temporary copies neither promote blocks nor evict GPU residents.
		// Estimate reads for all tokens in a batch from its starting residency.
		// Residency changes within the batch are reflected in the next estimate.
		std::vector<std::size_t> completed;
		for (std::size_t index = 0; index < requests_.size(); ++index) {
			auto& request = requests_[index];
			if (!request.active)
				continue;
			const auto remaining    = request.target_decode_tokens - (request.tokens - prompt_tokens);
			const auto added        = std::min(decode_tokens_per_step, remaining);
			std::size_t host_tokens = 0;
			for (const auto block_index : request.blocks) {
				const auto& block = blocks_[block_index];
				if (block.host_slot)
					host_tokens += block.tokens;
			}
			streamed_bytes_ += host_tokens * kv_bytes_per_token * added;
			TRY(append(index, added));
			decoded_tokens_ += added;
			if (request.tokens - prompt_tokens == request.target_decode_tokens)
				completed.push_back(index);
		}
		++decode_step_;
		if (!completed.empty())
			TRY(finish(completed));
		if (!completed.empty() || decode_step_ % report_interval == 0)
			TRY(report(completed.empty() ? "decode" : "completion"));
		return {};
	}

	std::expected<void, std::string> finish(const auto& completed) {
		for (const auto index : completed) {
			auto& request = requests_[index];
			if (!request.active)
				return std::unexpected("Request completed more than once");
			for (const auto block_index : request.blocks) {
				auto& block = blocks_[block_index];
				if (block.host_slot) {
					host_slots_[*block.host_slot].reset();
					host_tokens_ -= block.tokens;
					block.host_slot.reset();
				} else {
					--gpu_blocks_;
				}
			}
			if (request.tokens != prompt_tokens + request.target_decode_tokens)
				return std::unexpected("Request completed before its decode target");
			live_tokens_ -= request.tokens;
			reserved_blocks_ -= request_block_count(request.target_decode_tokens);
			request.active = false;
			--active_requests_;
			++completed_requests_;
			largest_context_ = std::max(largest_context_, request.tokens);
			std::cout << "Request " << index << " completed at decode step " << decode_step_
			          << ": decoded " << request.target_decode_tokens << ", context " << request.tokens
			          << " tokens\n";
		}
		// Restore surviving blocks into genuinely free resident capacity.
		for (auto& slot : host_slots_) {
			if (!slot || gpu_blocks_ == resident_blocks)
				continue;
			auto& block = blocks_[*slot];
			promoted_bytes_ += block.tokens * kv_bytes_per_token;
			host_tokens_ -= block.tokens;
			block.host_slot.reset();
			gpu_fifo_.push_back(*slot);
			++gpu_blocks_;
			slot.reset();
		}
		while (!host_slots_.empty() && !host_slots_.back()) {
			for (std::size_t i = 0; i < chunks_per_slot; ++i) {
				const auto chunk = chunks_.back();
				TRY(dma_.unmap_pages(domain_, chunk.address, chunk_bytes));
				++unmaps_;
				TRY(iommu_->record_stats(domain_));
				TRY(mm_->__free_pages(chunk.physical, chunk_order));
				chunks_.pop_back();
				if (trace_->failed())
					return std::unexpected("Could not write the simulation trace");
			}
			host_slots_.pop_back();
		}
		return {};
	}

	std::expected<void, std::string> report(std::string_view label) {
		std::size_t active = 0, tokens = 0, gpu_tokens = 0, host_tokens = 0;
		std::size_t host_blocks = 0, gpu_blocks = 0, reserved_blocks = 0;

		for (const auto& request : requests_) {
			if (request.active) {
				++active;
				tokens += request.tokens;
				reserved_blocks += request_block_count(request.target_decode_tokens);
			}
		}

		for (std::size_t i = 0; i < blocks_.size(); ++i) {
			const auto& block = blocks_[i];
			if (!requests_[block.request].active)
				continue;
			if (block.host_slot) {
				if (*block.host_slot >= host_slots_.size() || host_slots_[*block.host_slot] != i)
					return std::unexpected("Host KV slot ownership is inconsistent");
				host_tokens += block.tokens;
				++host_blocks;
			} else {
				gpu_tokens += block.tokens;
				++gpu_blocks;
			}
		}

		const auto occupied_slots = static_cast<std::size_t>(std::count_if(
		  host_slots_.begin(), host_slots_.end(), [](const auto& slot) { return slot.has_value(); }));
		if (gpu_blocks != gpu_blocks_ || gpu_blocks > resident_blocks ||
		    gpu_tokens + host_tokens != tokens || occupied_slots != host_blocks ||
		    host_tokens != host_tokens_ || tokens != live_tokens_ || active != active_requests_ ||
		    active > max_parallel_requests || reserved_blocks != reserved_blocks_ ||
		    reserved_blocks > total_block_capacity ||
		    chunks_.size() != host_slots_.size() * chunks_per_slot)
			return std::unexpected("KV residency does not match request and pool accounting");

		TRY(iommu_->record_stats(domain_));
		IOMMU::Stats stats;
		TRY_ASSIGN(stats, iommu_->get_stats(domain_));
		if (stats.mapping_size != chunks_.size() * chunk_bytes || stats.num_maps != maps_ ||
		    stats.num_unmaps != unmaps_)
			return std::unexpected("DMA statistics differ from the host pool lifecycle");

		std::uint64_t tables = 0, empty = 0;
		for (const auto& level : stats.per_level) {
			tables += level.num_pgtables;
			empty += level.num_empty_pgtables;
		}
		std::cout << '\n'
		          << label << " at decode step " << decode_step_ << ": " << active << " requests, "
		          << tokens << " cached tokens; " << completed_requests_ << "/" << request_count
		          << " completed\n"
		          << "KV: " << static_cast<double>(tokens * kv_bytes_per_token) / (1ULL << 30)
		          << " GiB total; " << host_tokens * kv_bytes_per_token / (1ULL << 20)
		          << " MiB host-resident; " << stats.mapping_size / (1ULL << 20)
		          << " MiB DMA-mapped host capacity\n"
		          << "DMA maps/unmaps: " << maps_ << '/' << unmaps_ << "; page tables/empty: " << tables
		          << '/' << empty << "; empty table memory: " << empty * page_bytes / 1024 << " KiB\n";

		if (trace_->failed())
			return std::unexpected("Could not write the simulation trace");
		return {};
	}

	std::shared_ptr<Trace> trace_;
	std::shared_ptr<MM> mm_;
	std::shared_ptr<IOMMU> iommu_;
	DMA dma_;
	int domain_{};
	std::vector<Request> requests_;
	std::vector<Block> blocks_;
	std::deque<std::size_t> gpu_fifo_;
	std::size_t gpu_blocks_{};
	std::vector<std::optional<std::size_t>> host_slots_;
	std::vector<Chunk> chunks_;
	std::size_t decode_step_{}, peak_kv_{}, peak_chunks_{};
	std::size_t active_requests_{}, completed_requests_{}, peak_active_requests_{},
	  largest_context_{};
	std::size_t live_tokens_{}, host_tokens_{}, reserved_blocks_{}, decoded_tokens_{};
	std::uint64_t offloaded_bytes_{}, streamed_bytes_{}, promoted_bytes_{}, maps_{}, unmaps_{};
};

} // namespace

int main(int argc, char* argv[]) {
	if (argc > 2) {
		std::cerr << "Usage: " << argv[0] << " [trace.jsonl]\n";
		return 1;
	}
	const std::string trace_path = argc >= 2 ? argv[1] : "kv_cache_offload.jsonl";
	std::ofstream output(trace_path);
	if (!output) {
		std::cerr << "Could not open trace file " << trace_path << '\n';
		return 1;
	}

	auto trace = std::make_shared<Trace>(output, Trace::Method::jsonl, page_bytes, levels);
	KVCacheOffload simulation(trace);
	const auto result = simulation.run();
	trace->flush();
	output.close();
	if (!result) {
		std::cerr << result.error() << '\n';
		return 1;
	}
	if (trace->failed() || !output) {
		std::cerr << "Could not finish writing simulation output\n";
		return 1;
	}
	std::cout << "JSONL trace: " << trace_path << '\n';
	return 0;
}
