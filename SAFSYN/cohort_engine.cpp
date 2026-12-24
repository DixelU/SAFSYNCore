#include "cohort_engine.h"

#include "core.h"
#include "cohort_mixer.h"
#include "cpu_features.h"
#include "scoped_denormals.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <span>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_M_X64) || defined(__SSE2__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <immintrin.h>
#endif

namespace safsyn
{
namespace
{

using detail::invalid_index;
using detail::StableHandle;
using detail::PhaseAggregate;
using detail::CohortStage;
using detail::RenderCohort;
using detail::VectorSource;
using detail::advance_envelope;

constexpr double steal_fade_seconds = 0.008;

// Briefly wait in userspace for dense event intervals, then park idle workers.
// Acquire observes the job payload (or the completed audio) published by release.
uint64_t wait_for_change(std::atomic<uint64_t>& value, uint64_t previous, unsigned spins = 256) noexcept
{
	for (unsigned spin = 0; spin < spins; ++spin)
	{
		const uint64_t current = value.load(std::memory_order_acquire);
		if (current != previous)
			return current;
#if defined(_M_X64) || defined(__SSE2__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
		_mm_pause();
#endif
	}

	uint64_t current;
	do
	{
		value.wait(previous, std::memory_order_acquire);
		current = value.load(std::memory_order_acquire);
	} while (current == previous);
	return current;
}

float pcm_to_float(int16_t sample) noexcept
{
	return static_cast<float>(sample) / 32768.0f;
}

void add_mix_buffer(float* destination, const float* source, size_t samples) noexcept
{
	size_t index = 0;
#if defined(_M_X64) || defined(__SSE2__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
	for (; index + 4 <= samples; index += 4)
	{
		const __m128 accumulated = _mm_loadu_ps(destination + index);
		const __m128 contribution = _mm_loadu_ps(source + index);
		_mm_storeu_ps(destination + index, _mm_add_ps(accumulated, contribution));
	}
#endif
	for (; index < samples; ++index)
		destination[index] += source[index];
}

// Generation-stamped open-addressing table for the same-frame onset merge
// candidates. Clearing per output block is one epoch increment; lookups and
// inserts do not allocate after the first growth.
struct OnsetCandidateTable
{
	struct Entry
	{
		const SampleRegion* region = nullptr;
		StableHandle handle;
		uint32_t epoch = 0;
		uint8_t note = 0;
		uint8_t velocity = 0;
	};

	std::vector<Entry> entries;
	uint32_t epoch = 1;
	size_t count = 0;

	void reserve(size_t requested)
	{
		if (requested <= entries.size())
			return;

		size_t capacity = entries.empty() ? size_t{256} : entries.size();

		while (capacity < requested)
			capacity <<= 1;

		rehash(capacity);
	}

	void reset() noexcept
	{
		++epoch;

		if (epoch == 0)
		{
			epoch = 1;

			for (auto& entry : entries)
				entry.epoch = 0;
		}

		count = 0;
	}

	Entry* find_or_insert(const SampleRegion* region, uint8_t note, uint8_t velocity)
	{
		if (entries.empty())
			rehash(256);
		else if ((count + 1) * 2 > entries.size())
			rehash(entries.size() * 2);

		const size_t mask = entries.size() - 1;
		size_t index = hash_key(region, note, velocity) & mask;

		for (;;)
		{
			auto& entry = entries[index];

			if (entry.epoch != epoch)
			{
				entry.epoch = epoch;
				entry.region = region;
				entry.note = note;
				entry.velocity = velocity;
				entry.handle = {};
				++count;
				return &entry;
			}

			if (entry.region == region && entry.note == note && entry.velocity == velocity)
				return &entry;

			index = (index + 1) & mask;
		}
	}

private:
	static size_t hash_key(const SampleRegion* region, uint8_t note, uint8_t velocity) noexcept
	{
		uint64_t hash = reinterpret_cast<uintptr_t>(region);
		hash ^= static_cast<uint64_t>(note) << 8;
		hash ^= static_cast<uint64_t>(velocity) << 16;
		hash ^= hash >> 33;
		hash *= 0xff51afd7ed558ccdULL;
		hash ^= hash >> 33;
		return static_cast<size_t>(hash);
	}

	void rehash(size_t capacity)
	{
		const uint32_t keep_epoch = epoch;
		std::vector<Entry> previous = std::move(entries);
		entries.assign(capacity, Entry{});
		count = 0;
		const size_t mask = capacity - 1;

		for (const auto& old : previous)
		{
			if (old.epoch != keep_epoch || !old.region)
				continue;

			size_t index = hash_key(old.region, old.note, old.velocity) & mask;

			while (entries[index].epoch == keep_epoch)
				index = (index + 1) & mask;

			entries[index] = old;
			++count;
		}
	}
};

#if defined(_M_X64) || defined(__SSE2__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
__m128i load_low_64(const void* source) noexcept
{
	return _mm_loadl_epi64(static_cast<const __m128i*>(source));
}

// 16-bit sample and its successor as one 32-bit lane (low half first).
int32_t load_pcm_pair(const int16_t* pcm) noexcept
{
	int32_t pair;
	std::memcpy(&pair, pcm, sizeof(pair));
	return pair;
}

template<int Control>
__m128i shuffle_lanes(__m128i a, __m128i b) noexcept
{
	return _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b), Control));
}

// Lanes of [x[i] | x[i + 1] << 16] become the float endpoints x[i] and x[i + 1].
void split_pcm_pairs(__m128i pairs, __m128& first, __m128& second) noexcept
{
	const __m128 scale = _mm_set1_ps(1.0f / 32768.0f);
	first = _mm_mul_ps(scale, _mm_cvtepi32_ps(_mm_srai_epi32(_mm_slli_epi32(pairs, 16), 16)));
	second = _mm_mul_ps(scale, _mm_cvtepi32_ps(_mm_srai_epi32(pairs, 16)));
}

// Adjacent 32-bit elements at four element indices, split into element i and
// i + 1. Interleaved stereo PCM uses one L/R pair as its 32-bit element.
void load_adjacent(const void* values, uint32_t i0, uint32_t i1, uint32_t i2,
	uint32_t i3, __m128i& first, __m128i& second) noexcept
{
	const auto* bytes = static_cast<const unsigned char*>(values);
	auto at = [&](uint32_t index) { return load_low_64(bytes + size_t{index} * 4); };
	const __m128i low = _mm_unpacklo_epi64(at(i0), at(i1));
	const __m128i high = _mm_unpacklo_epi64(at(i2), at(i3));
	first = shuffle_lanes<_MM_SHUFFLE(2, 0, 2, 0)>(low, high);
	second = shuffle_lanes<_MM_SHUFFLE(3, 1, 3, 1)>(low, high);
}

// float(x * count), evaluated in double like the scalar cohort path.
__m128 scaled_sum(__m128 x, __m128d count) noexcept
{
	const __m128 low = _mm_cvtpd_ps(_mm_mul_pd(_mm_cvtps_pd(x), count));
	const __m128 high = _mm_cvtpd_ps(_mm_mul_pd(_mm_cvtps_pd(_mm_movehl_ps(x, x)), count));
	return _mm_movelh_ps(low, high);
}

// float(x * count + (x * cosine - q * sine)), evaluated in double.
__m128 rotated_sum(__m128 x, __m128 q, __m128d count, __m128d cosine, __m128d sine) noexcept
{
	auto half = [&](__m128 xs, __m128 qs) {
		const __m128d xd = _mm_cvtps_pd(xs);
		const __m128d qd = _mm_cvtps_pd(qs);
		return _mm_cvtpd_ps(_mm_add_pd(_mm_mul_pd(xd, count),
			_mm_sub_pd(_mm_mul_pd(xd, cosine), _mm_mul_pd(qd, sine))));
	};

	return _mm_movelh_ps(half(x, q), half(_mm_movehl_ps(x, x), _mm_movehl_ps(q, q)));
}
#endif

struct CohortSlot
{
	RenderCohort cohort;
	uint32_t generation = 1;
	uint32_t channel_previous = invalid_index;
	uint32_t note_previous = invalid_index;
	uint32_t note_next = invalid_index;
	bool occupied = false;

	// A coherent attack can be stolen before any sample is needed. Until then
	// only the onset fields, stage and phase multiplicity are live.
	bool deferred = false;

	void next_generation() noexcept
	{
		if (++generation == 0)
			++generation;
	}
};

// A steal probes up to 32 voices. Keep its linked list and comparison fields
// together instead of walking full sample/filter/phase states for every probe.
struct StealInfo
{
	uint64_t oldest_serial = 0;
	uint64_t level_frame = 0;
	double level = 0.0;
	uint32_t next = invalid_index;
	CohortStage stage = CohortStage::Off;
	uint8_t note = 0;

	void invalidate() noexcept
	{
		level_frame = (std::numeric_limits<uint64_t>::max)();
	}
};

// Per-region constants and per-channel/region derivatives used by note dispatch.
// They are computed lazily once per bank/control state so the event path only
// reads them and the render workers can share prepared state later.
struct EnvelopeInit
{
	uint32_t hold_samples = 0;
	float attack_increment = 0.0f;
	float decay_increment = 0.0f;
	float sustain = 1.0f;
	bool decay_enabled = false;
	bool ready = false;
};

struct RegionChannelInit
{
	uint32_t gain_version = 0;
	uint32_t filter_version = 0;
	uint32_t release_version = 0;
	float cosine = 1.0f;
	float sine = 0.0f;
	detail::FilterCoefficients filter;
	float release_seconds = 0.0f;
	float release_coefficient = 0.0f;
};

struct LogicalBatch
{
	uint64_t first_serial = 0;
	uint64_t held = 0;
	uint64_t sustained = 0;
	uint64_t onset_identity = 0;

	// The next older held batch, skipping notes waiting for pedal-up.
	size_t previous_search_end = 0;
	size_t first_link = 0;
	size_t link_count = 0;
	bool one_shot_blocking = false;
	bool one_shot_release_applied = false;
	bool one_shot_release_pending = false;
	bool bounded_run = false;
};

// A logical onset belongs to exactly one key until its note-off and pedal-up.
// Store layers in append order too. Only the render slots can be reused while
// a note still refers to them, so only those links need generation checks.
struct NoteStack
{
	NoteStack* next_free = nullptr;
	std::vector<LogicalBatch> batches;
	std::vector<StableHandle> links;
	size_t search_end = 0;

	std::span<const StableHandle> layers(const LogicalBatch& batch) const noexcept
	{
		return {links.data() + batch.first_link, batch.link_count};
	}

	void trim() noexcept
	{
		// Only remove a finished suffix. Earlier offsets remain valid across pedal changes.
		while (!batches.empty() && batches.back().held == 0 && batches.back().sustained == 0)
		{
			links.resize(batches.back().first_link);
			batches.pop_back();
		}
	}

	void clear() noexcept
	{
		batches.clear();
		links.clear();
		search_end = 0;
	}
};

// One layer a note plays, with its pitch increment for that key.
struct RegionMatch
{
	size_t region_id = 0;
	const SampleRegion* region = nullptr;
	double base_increment = 0.0;
};

// A bank is immutable while attached, so the layers a preset plays for a key
// and velocity are filtered once and reused until the bank is replaced.
struct RegionMatchCache
{
	static constexpr uint32_t unknown = (std::numeric_limits<uint32_t>::max)();

	struct Entry
	{
		uint32_t begin = unknown;
		uint32_t count = 0;
		bool has_exclusive = false;
		bool has_one_shot = false;
	};

	const Soundfont* bank = nullptr;

	// Bank/program to a key-by-velocity table of ranges in matches.
	std::unordered_map<uint32_t, std::vector<Entry>> presets;
	std::vector<RegionMatch> matches;
	std::array<uint32_t, 16> channel_presets;
	std::array<Entry*, 16> channel_tables{};

	RegionMatchCache() noexcept
	{
		channel_presets.fill(unknown);
	}

	void clear() noexcept
	{
		bank = nullptr;
		presets.clear();
		matches.clear();
		channel_presets.fill(unknown);
		channel_tables.fill(nullptr);
	}
};
}

struct CohortShardState
{
	// Read the diagnostic override once, before any render workers are started.
	const bool use_avx2 = !std::getenv("SAFSYN_DISABLE_AVX2") && detail::avx2_available();

	// Retirements found while rendering a slot range, applied later by the owner.
	struct RetiredList
	{
		uint32_t* indices = nullptr;
		uint32_t count = 0;

		void push_back(uint32_t index) noexcept
		{
			indices[count++] = index;
		}
	};

	struct ParallelRenderState
	{
		// The slot range is cut into more chunks than there are threads, and every
		// participant pulls the next chunk from one shared cursor. A thread that is
		// preempted, on a slower core, or holding costlier cohorts therefore delays
		// the block by one chunk at most. Each chunk mixes into its own buffer and
		// the owner adds them in chunk order, so the audio depends on the chunk
		// layout but never on which thread rendered which chunk.
		struct Chunk
		{
			uint32_t retired = 0;
			bool mixed = false;
		};

		static constexpr size_t chunks_per_lane = 8;
		static constexpr size_t minimum_chunk_slots = 16;

		// Bounds chunk buffers for very long offline blocks (float samples).
		static constexpr size_t maximum_audio_samples = size_t{1} << 23;

		// Cohort frames that make a participant worth its wake-up.
		static constexpr uint64_t work_per_participant = 8192;

		// Each lane owns one word: an epoch above a two-bit phase. The owner
		// requests, the worker claims and completes, and the owner takes back any
		// request its worker has not claimed once the chunks have run out, so a
		// late wake-up costs nothing. Separate cache lines keep lanes independent.
		enum Phase : uint64_t { Idle, Requested, Running, Done };
		static constexpr uint64_t epoch_step = 4;
		static constexpr uint64_t stop = (std::numeric_limits<uint64_t>::max)();
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324) // Intentional cache-line separation of worker signals.
#endif
		struct alignas(64) Signal
		{
			std::atomic<uint64_t> state{0};
		};

		std::array<Signal, 64> signals;
		alignas(64) std::atomic<size_t> next_chunk{0};
#ifdef _MSC_VER
#pragma warning(pop)
#endif
		std::vector<std::jthread> workers;
		std::vector<float> audio;
		std::vector<uint32_t> retired;
		std::vector<Chunk> chunks;
		SynthEngine* owner = nullptr;
		uint32_t frames = 0;
		bool rendering_fades = false;
		size_t slot_count = 0;
		size_t chunk_count = 0;
		size_t stride = 0;
		uint64_t epoch = 0;

		size_t lanes() const noexcept
		{
			return workers.size() + 1;
		}

		size_t chunk_begin(size_t chunk) const noexcept
		{
			return slot_count * chunk / chunk_count;
		}

		void prepare_buffers(size_t slots, size_t samples)
		{
			// One spare cache line between chunk buffers keeps their writers apart.
			slot_count = slots;
			stride = (samples + 15) / 16 * 16 + 16;
			const size_t affordable = (std::max)(lanes(), maximum_audio_samples / stride);
			chunk_count = (std::max)(size_t{1}, (std::min)({lanes() * chunks_per_lane,
				slots / minimum_chunk_slots, affordable}));
			const size_t floats = chunk_count * stride;
			if (audio.size() < floats)
				audio.resize(floats);
			if (retired.size() < slots)
				retired.resize(slots);
			if (chunks.size() < chunk_count)
				chunks.resize(chunk_count);
		}

		~ParallelRenderState()
		{
			for (size_t lane = 1; lane <= workers.size(); ++lane)
			{
				signals[lane].state.store(stop, std::memory_order_release);
				signals[lane].state.notify_one();
			}

			workers.clear();
		}
	};

	std::vector<CohortSlot> cohorts;

	// A retired slot uses its channel link for the free list.
	uint32_t first_free = invalid_index;
	std::vector<StealInfo> steal_info;

	// Reuse storage at key granularity. A burst moving across keys should
	// not leave a peak-sized allocation behind on every key.
	std::array<NoteStack, 16 * 128> stack_storage;
	std::array<NoteStack*, 16 * 128> note_stacks{};
	NoteStack* free_stacks = nullptr;
	std::array<OnsetCandidateTable, 16> onset_candidates;
	uint64_t active_logical = 0;
	size_t active_cohort_count = 0;
	std::array<size_t, 16> active_cohorts_by_channel{};
	std::array<size_t, 16> deferred_by_channel{};
	std::array<uint32_t, 16> channel_heads{};
	std::array<uint32_t, 16> steal_cursors{};
	std::array<uint32_t, 16 * 128> note_heads{};
	size_t maximum_cohorts = 0;
	RenderStats shard_stats;
	uint64_t next_serial = 1;

	struct StealFade
	{
		std::vector<float> audio;
		uint32_t first = 0;
		uint32_t remaining = 0;

		// Keep the unread samples contiguous. Move them only when another steal
		// needs the full fade window starting at the current audio frame.
		void rewind_for_steal() noexcept
		{
			if (first == 0)
				return;

			const size_t samples = size_t{remaining} * 2;
			std::memmove(audio.data(), audio.data() + size_t{first} * 2, samples * sizeof(float));
			std::fill(audio.begin() + samples, audio.end(), 0.0f);
			first = 0;
		}
	};

	struct FadeVoice
	{
		RenderCohort cohort;
		double increment;
		float amplitude;
	};

	static constexpr size_t fade_batch_size = 256;
	std::vector<FadeVoice> pending_fades;
	std::array<StealFade, 16> steal_fades;
	std::unique_ptr<ParallelRenderState> parallel_render;
	std::vector<RegionMatch> matching_regions_scratch;
	RegionMatchCache region_matches;
	const Soundfont* init_bank = nullptr;
	bool init_all_regions = false;
	std::array<uint32_t, 16> gain_versions{};
	std::array<uint32_t, 16> filter_versions{};
	std::array<uint32_t, 16> release_versions{};
	std::vector<std::array<RegionChannelInit, 16>> region_channel_init;
	std::vector<EnvelopeInit> region_envelopes;
	float steal_release_coefficient = 0.0f;
	uint32_t steal_release_sample_rate = 0;

	CohortShardState() noexcept
	{
		channel_heads.fill(invalid_index);
		steal_cursors.fill(invalid_index);
		note_heads.fill(invalid_index);
		gain_versions.fill(1);
		filter_versions.fill(1);
		release_versions.fill(1);
		reset_note_stacks();
	}

	void reset_init_caches(const SynthEngine& owner) noexcept
	{
		init_bank = owner.soundfont_;
		init_all_regions = owner.all_regions_mode_;
		region_channel_init.clear();
		region_envelopes.clear();
	}

	void ensure_init_bank(const SynthEngine& owner, size_t region_id)
	{
		if (init_bank != owner.soundfont_ || init_all_regions != owner.all_regions_mode_)
		{
			region_channel_init.clear();
			region_envelopes.clear();
			init_bank = owner.soundfont_;
			init_all_regions = owner.all_regions_mode_;
		}

		if (region_channel_init.size() <= region_id)
			region_channel_init.resize(region_id + 1);
		if (region_envelopes.size() <= region_id)
			region_envelopes.resize(region_id + 1);
	}

	const RegionChannelInit& channel_init(const SynthEngine& owner, uint8_t channel,
		const SampleRegion& region, size_t region_id)
	{
		ensure_init_bank(owner, region_id);
		auto& entry = region_channel_init[region_id][channel];

		if (entry.gain_version != gain_versions[channel])
		{
			owner.prepare_region_gains(region, channel, entry.cosine, entry.sine);
			entry.gain_version = gain_versions[channel];
		}

		if (entry.filter_version != filter_versions[channel])
		{
			entry.filter = owner.prepare_region_filter(region, channel);
			entry.filter_version = filter_versions[channel];
		}

		if (entry.release_version != release_versions[channel])
		{
			entry.release_seconds = owner.release_seconds(region, channel);
			entry.release_coefficient = owner.release_coefficient(entry.release_seconds);
			entry.release_version = release_versions[channel];
		}

		return entry;
	}

	const EnvelopeInit& envelope_init(const SynthEngine& owner, const SampleRegion& region,
		size_t region_id)
	{
		ensure_init_bank(owner, region_id);
		auto& entry = region_envelopes[region_id];

		if (!entry.ready)
		{
			const double rate = static_cast<double>(owner.sample_rate_);
			entry.hold_samples = static_cast<uint32_t>(std::max(0.0,
				std::round(static_cast<double>(region.hold) * rate)));
			if (region.attack > 0.0f)
				entry.attack_increment = 1.0f / (region.attack * owner.sample_rate_);

			entry.decay_enabled = region.decay > 0.0f && region.sustain < 1.0f;
			if (entry.decay_enabled)
				entry.decay_increment = (region.sustain - 1.0f) /
					(region.decay * owner.sample_rate_);
			entry.sustain = region.sustain;
			entry.ready = true;
		}

		return entry;
	}

	void reset_note_stacks() noexcept
	{
		note_stacks.fill(nullptr);
		free_stacks = nullptr;

		for (auto& stack : stack_storage)
		{
			stack.clear();
			stack.next_free = free_stacks;
			free_stacks = &stack;
		}
	}

	void recycle_stack(NoteStack*& stack) noexcept
	{
		stack->clear();
		stack->next_free = free_stacks;
		free_stacks = stack;
		stack = nullptr;
	}

	static size_t note_index(uint8_t channel, uint8_t note) noexcept
	{
		return static_cast<size_t>(channel) * 128 + note;
	}

	CohortSlot* resolve(StableHandle handle) noexcept
	{
		if (!handle.valid() || handle.index >= cohorts.size())
			return nullptr;

		auto& slot = cohorts[handle.index];
		return slot.occupied && slot.generation == handle.generation ? &slot : nullptr;
	}

	void update_peaks(SynthEngine&) noexcept
	{
		const size_t logical = static_cast<size_t>((std::min)(active_logical,
			static_cast<uint64_t>((std::numeric_limits<size_t>::max)())));
		shard_stats.peak_active_logical_voices = (std::max)(
			shard_stats.peak_active_logical_voices, logical);
		shard_stats.peak_active_voices = (std::max)(shard_stats.peak_active_voices, logical);
		shard_stats.peak_active_cohorts = (std::max)(
			shard_stats.peak_active_cohorts, active_cohort_count);
	}

	void record_onsets(SynthEngine&, uint64_t started, uint64_t created) noexcept
	{
		auto& stats = shard_stats;
		stats.started_voices += started;
		stats.logical_voices_started += started;
		stats.logical_voices_merged += started - created;
		stats.cohort_merges += started - created;
		const auto onset_cohorts = stats.logical_voices_started - stats.logical_voices_merged;
		stats.average_cohort_multiplicity = onset_cohorts == 0 ? 0.0 :
			static_cast<double>(stats.logical_voices_started) / onset_cohorts;
	}

	void link_cohort(uint32_t index) noexcept
	{
		auto& slot = cohorts[index];
		auto& next = steal_info[index].next;
		const uint8_t channel = slot.cohort.channel;
		slot.channel_previous = invalid_index;
		next = channel_heads[channel];
		if (next != invalid_index)
			cohorts[next].channel_previous = index;

		channel_heads[channel] = index;
		++active_cohorts_by_channel[channel];

		const size_t key = note_index(channel, slot.cohort.note);
		slot.note_previous = invalid_index;
		slot.note_next = note_heads[key];
		if (slot.note_next != invalid_index)
			cohorts[slot.note_next].note_previous = index;

		note_heads[key] = index;
	}

	void unlink_cohort(uint32_t index) noexcept
	{
		auto& slot = cohorts[index];
		auto& next = steal_info[index].next;
		const uint8_t channel = slot.cohort.channel;
		if (slot.channel_previous == invalid_index)
			channel_heads[channel] = next;
		else
			steal_info[slot.channel_previous].next = next;
		if (next != invalid_index)
			cohorts[next].channel_previous = slot.channel_previous;
		if (steal_cursors[channel] == index)
			steal_cursors[channel] = next != invalid_index ? next : channel_heads[channel];

		--active_cohorts_by_channel[channel];

		const size_t key = note_index(channel, slot.cohort.note);
		if (slot.note_previous == invalid_index)
			note_heads[key] = slot.note_next;
		else
			cohorts[slot.note_previous].note_next = slot.note_next;
		if (slot.note_next != invalid_index)
			cohorts[slot.note_next].note_previous = slot.note_previous;
	}

	void push_free_slot(uint32_t index) noexcept
	{
		steal_info[index].next = first_free;
		first_free = index;
	}

	void retire_cohort(uint32_t index) noexcept
	{
		auto& slot = cohorts[index];
		if (!slot.occupied)
			return;

		active_logical -= slot.cohort.phase.multiplicity;
		unlink_cohort(index);
		--active_cohort_count;
		slot.occupied = false;

		if (slot.deferred)
		{
			--deferred_by_channel[slot.cohort.channel];
			slot.deferred = false;
		}
		else
			slot.cohort = {};

		push_free_slot(index);
	}

	void reserve_parallel_fades(ParallelRenderState& state, size_t samples)
	{
		const size_t batch_limit = (std::min)(fade_batch_size, maximum_cohorts);
		pending_fades.reserve(batch_limit);
		const size_t count = (std::min)(batch_limit, ParallelRenderState::maximum_audio_samples / samples);
		if (state.audio.size() < count * samples)
			state.audio.resize(count * samples);
	}

	void reserve_steal_fades(const SynthEngine& owner)
	{
		const size_t samples = static_cast<size_t>((std::max)(1L,
			std::lround(owner.sample_rate_ * steal_fade_seconds))) * 2;
		for (auto& fade : steal_fades)
			fade.audio.resize(samples);
		if (parallel_render)
			reserve_parallel_fades(*parallel_render, samples);
	}

	// Capture the release at the instant of the steal so later MIDI controls
	// can change immediately and the logical slot can be reused.
	void capture_steal_fade(SynthEngine& owner, RenderCohort& cohort)
	{
		if (cohort.birth_frame == owner.stats_.rendered_frames)
			return;

		const size_t batch_limit = (std::min)(fade_batch_size, maximum_cohorts);
		if (steal_fades.back().audio.empty() || (parallel_render && pending_fades.capacity() < batch_limit))
			reserve_steal_fades(owner);
		if (!begin_release(owner, cohort, static_cast<float>(steal_fade_seconds)))
			return;

		auto& fade = steal_fades[cohort.channel];
		fade.rewind_for_steal();
		const auto frames = static_cast<uint32_t>(fade.audio.size() / 2);
		const double increment = cohort.base_inc * owner.channels_[cohort.channel].pitch_bend_ratio;
		const float amplitude = owner.channel_amplitude(cohort.channel);

		if (parallel_render && batch_limit > 1)
		{
			if (pending_fades.size() >= batch_limit)
				flush_stolen_voices(owner);

			pending_fades.push_back({cohort, increment, amplitude});
		}
		else
		{
			flush_stolen_voices(owner);
			render_voice<true>(owner, cohort, fade.audio.data(), frames, increment, amplitude);
		}

		fade.remaining = frames;
	}

	void flush_stolen_voices(SynthEngine& owner) noexcept
	{
		if (pending_fades.empty())
			return;

		const size_t samples = steal_fades.front().audio.size();
		const auto frames = static_cast<uint32_t>(samples / 2);
		const size_t count = pending_fades.size();
		const uint64_t work = uint64_t{count} * frames;
		const size_t participants = parallel_render ? static_cast<size_t>((std::min)(
			uint64_t{parallel_render->lanes()}, work / ParallelRenderState::work_per_participant)) : 0;
		if (participants >= 2 && count <= parallel_render->audio.size() / samples)
		{
			auto& state = *parallel_render;
			state.rendering_fades = true;
			state.owner = &owner;
			state.frames = frames;
			state.slot_count = count;
			state.chunk_count = (std::min)(count, participants * ParallelRenderState::chunks_per_lane);
			run_workers(state, participants);
			state.rendering_fades = false;

			// Workers write one buffer per victim. Mix in steal order to keep the
			// floating-point sum independent of how the workers divide the batch.
			for (size_t i = 0; i < count; ++i)
				add_mix_buffer(steal_fades[pending_fades[i].cohort.channel].audio.data(),
					state.audio.data() + i * samples, samples);
		}
		else
		{
			for (auto& voice : pending_fades)
				render_voice<true>(owner, voice.cohort, steal_fades[voice.cohort.channel].audio.data(),
					frames, voice.increment, voice.amplitude);
		}

		pending_fades.clear();
	}

	void render_steal_fades(float* out, uint32_t frames) noexcept
	{
		for (auto& fade : steal_fades)
		{
			const auto count = (std::min)(frames, fade.remaining);
			if (count == 0)
				continue;

			add_mix_buffer(out, fade.audio.data() + size_t{fade.first} * 2, size_t{count} * 2);
			fade.first += count;
			fade.remaining -= count;
		}
	}

	uint32_t steal_candidate(SynthEngine& owner, uint8_t request_channel, uint8_t request_note) noexcept
	{
		const auto& counts = active_cohorts_by_channel;
		const size_t reserve = maximum_cohorts / counts.size();
		uint8_t victim_channel = request_channel;
		auto& stats = shard_stats;

		if (counts[request_channel] == 0 || counts[request_channel] < reserve)
		{
			// Every channel has the same reserve, so the largest count also
			// has the largest excess. The first tied channel wins.
			const auto largest = std::max_element(counts.begin(), counts.end());
			victim_channel = static_cast<uint8_t>(largest - counts.begin());
			if (counts[request_channel] < reserve && *largest > reserve)
				++stats.channel_reserve_steals;
			else
				++stats.global_fallback_steals;
		}
		else
			++stats.channel_scoped_steals;

		// A full, nonempty pool always has a donor.
		const uint32_t head = channel_heads[victim_channel];
		if (head == invalid_index)
			return invalid_index;

		constexpr size_t probe_limit = 32;
		const size_t probe_count = (std::min)(probe_limit, counts[victim_channel]);
		uint32_t index = steal_cursors[victim_channel];
		if (index == invalid_index || !cohorts[index].occupied ||
			cohorts[index].cohort.channel != victim_channel)
			index = head;
		uint32_t best = invalid_index;
		const uint8_t protected_note = victim_channel == request_channel ? request_note : 0xff;
		int best_priority = -1;
		double best_level = 0.0;
		uint64_t best_serial = 0;

		for (size_t offset = 0; offset < probe_count; ++offset)
		{
			auto& cohort = steal_info[index];
			const uint32_t current = index;
			index = cohort.next != invalid_index ? cohort.next : head;

			// A new attack is silent. Recompute its level only after rendering,
			// or after a gain, multiplicity or stage change affects the ranking.
			if (cohort.level_frame != owner.stats_.rendered_frames)
			{
				const auto& voice = cohorts[current].cohort;
				const auto& channel = owner.channels_[victim_channel];
				const double gain = (std::max)(std::abs(voice.gain_l), std::abs(voice.gain_r));
				cohort.level = static_cast<double>(voice.env) * channel.volume * channel.expression *
					owner.master_volume_ * gain * voice.phase.multiplicity;
				cohort.stage = voice.stage;
				cohort.level_frame = owner.stats_.rendered_frames;
			}

			// Other keys outrank the incoming key, then prefer releases, lower
			// levels and finally the newest serial. Keep the original tie order.
			const int priority = 2 * (cohort.note != protected_note) +
				(cohort.stage == CohortStage::Release);
			if (priority < best_priority)
				continue;

			const double level = cohort.level;
			if (priority > best_priority || level < best_level ||
				(level == best_level && cohort.oldest_serial > best_serial))
			{
				best = current;
				best_priority = priority;
				best_level = level;
				best_serial = cohort.oldest_serial;
			}
		}

		steal_cursors[victim_channel] = index;
		uint32_t visits = static_cast<uint32_t>(probe_count);

		if (best_priority < 2 && victim_channel == request_channel)
		{
			for (uint16_t distance = 1; distance < 128; ++distance)
			{
				const uint8_t note = static_cast<uint8_t>((request_note + distance) & 0x7f);
				const uint32_t representative = note_heads[note_index(victim_channel, note)];

				if (representative != invalid_index)
				{
					best = representative;
					++visits;
					break;
				}
			}
		}

		stats.steal_candidate_visits += visits;
		stats.maximum_steal_probe = (std::max)(stats.maximum_steal_probe, visits);
		++stats.steal_searches;
		return best;
	}

	uint32_t acquire_slot(SynthEngine& owner, uint8_t channel, uint8_t note)
	{
		if (maximum_cohorts != 0 && active_cohort_count >= maximum_cohorts)
		{
			const uint32_t index = steal_candidate(owner, channel, note);
			if (index == invalid_index)
				return invalid_index;

			auto& victim = cohorts[index].cohort;
			shard_stats.stolen_voices += victim.phase.multiplicity;
			++shard_stats.cohort_capacity_steals;
			capture_steal_fade(owner, victim);
			retire_cohort(index);
		}

		if (first_free == invalid_index)
		{
			if (cohorts.size() >= invalid_index)
				return invalid_index;

			// Hand out fresh slots in ascending order, recycled slots in LIFO order.
			const auto base = static_cast<uint32_t>(cohorts.size());
			const auto end = base + (std::min)(uint32_t{256}, invalid_index - base);
			steal_info.resize(end);
			cohorts.resize(end);

			for (auto i = end; i > base; --i)
				push_free_slot(i - 1);
		}

		const uint32_t index = first_free;
		first_free = steal_info[index].next;
		cohorts[index].next_generation();
		return index;
	}

	StableHandle activate_slot(SynthEngine& owner, uint32_t index, uint64_t count,
		bool starts_logical_voices) noexcept
	{
		auto& slot = cohorts[index];
		const auto& voice = slot.cohort;
		auto& info = steal_info[index];
		info = {voice.oldest_serial, owner.stats_.rendered_frames, 0.0,
			invalid_index, voice.stage, voice.note};
		if (voice.env != 0.0f)
			info.invalidate();

		slot.occupied = true;
		link_cohort(index);
		++active_cohort_count;
		++shard_stats.cohorts_created;
		if (starts_logical_voices)
			active_logical += count;

		shard_stats.maximum_cohort_multiplicity = (std::max)(
			shard_stats.maximum_cohort_multiplicity, count);
		update_peaks(owner);
		return {index, slot.generation};
	}

	void begin_envelope(SynthEngine& owner, RenderCohort& cohort) noexcept
	{
		const auto& init = envelope_init(owner, *cohort.region, cohort.region_id);
		cohort.env = 0.0f;
		cohort.hold_samples_left = init.hold_samples;

		if (cohort.region->attack > 0.0f)
		{
			cohort.stage = CohortStage::Attack;
			cohort.env_inc = init.attack_increment;
		}
		else if (init.hold_samples > 0)
		{
			cohort.stage = CohortStage::Hold;
			cohort.env = 1.0f;
		}
		else if (init.decay_enabled)
		{
			cohort.stage = CohortStage::Decay;
			cohort.env = 1.0f;
			cohort.env_inc = init.decay_increment;
		}
		else
		{
			cohort.stage = CohortStage::Sustain;
			cohort.env = init.sustain;
		}
	}

	// A note-off during the attack lets the attack reach full level before the
	// release starts, as BASSMIDI does. Otherwise a note shorter than its attack
	// comes out quiet, and one released on its first frame is silent. Chokes and
	// steals do not finish the attack.
	bool begin_release(SynthEngine& owner, RenderCohort& cohort,
		float seconds_override = -1.0f, bool finish_attack = false) noexcept
	{
		const auto& init = seconds_override >= 0.0f ? nullptr :
			&channel_init(owner, cohort.channel, *cohort.region, cohort.region_id);
		const float seconds = seconds_override >= 0.0f
			? seconds_override : init->release_seconds;
		const bool attacking = finish_attack && cohort.stage == CohortStage::Attack;
		if (seconds <= 0.0f || (cohort.env <= 0.0f && !attacking))
			return false;

		cohort.stage = CohortStage::Release;

		if (seconds_override >= 0.0f)
		{
			if (seconds_override == static_cast<float>(steal_fade_seconds))
			{
				if (steal_release_sample_rate != owner.sample_rate_)
				{
					steal_release_coefficient = owner.release_coefficient(seconds_override);
					steal_release_sample_rate = owner.sample_rate_;
				}

				cohort.release_coefficient = steal_release_coefficient;
			}
			else
				cohort.release_coefficient = owner.release_coefficient(seconds_override);
		}
		else
			cohort.release_coefficient = init->release_coefficient;

		cohort.release_override = seconds_override >= 0.0f;
		cohort.finish_attack = attacking;
		return true;
	}

	PhaseAggregate make_phase_aggregate(SynthEngine& owner, const SampleRegion& region,
		size_t region_id, uint64_t first_serial, uint64_t count, uint8_t channel,
		uint8_t note, uint64_t onset_identity, bool assignment)
	{
		PhaseAggregate aggregate;

		if (owner.phase_settings().mode == PhaseMode::Coherent)
		{
			aggregate.multiplicity = count;
			aggregate.singleton_valid = count == 1;
			return aggregate;
		}

		for (uint64_t offset = 0; offset < count; ++offset)
		{
			const uint64_t phase_identity = owner.phase_settings().mode == PhaseMode::Analytic
				? onset_identity : first_serial + offset;
			const auto state = assignment
				? owner.phase_processor_.assign(region, region_id, phase_identity, channel, note)
				: owner.phase_processor_.reconstruct(region, region_id, phase_identity,
					channel, note);
			aggregate.add(state);
		}

		return aggregate;
	}

	void initialize_voice(SynthEngine& owner, RenderCohort& cohort) noexcept
	{
		const auto& init = channel_init(owner, cohort.channel, *cohort.region, cohort.region_id);

		// Keep compute_gains' original multiplication order bit-for-bit.
		const float stereo_gain = cohort.region->channels == 2 ? 1.4142135623730951f : 1.0f;
		const float base_gain = cohort.region->attenuation *
			owner.velocity_amplitude(cohort.velocity) * stereo_gain;
		cohort.gain_l = base_gain * init.cosine;
		cohort.gain_r = base_gain * init.sine;
		cohort.filter.set(init.filter, true);
		begin_envelope(owner, cohort);
	}

	void materialize(SynthEngine& owner, uint32_t index) noexcept
	{
		auto& slot = cohorts[index];
		auto& cohort = slot.cohort;
		auto& info = steal_info[index];
		initialize_voice(owner, cohort);
		cohort.phase.singleton_valid = cohort.phase.multiplicity == 1;
		if (info.stage == CohortStage::Release)
			begin_release(owner, cohort, -1.0f, true);

		slot.deferred = false;
		--deferred_by_channel[cohort.channel];
	}

	void materialize_channel(SynthEngine& owner, uint8_t channel) noexcept
	{
		for (uint32_t index = channel_heads[channel]; index != invalid_index &&
			deferred_by_channel[channel] != 0; index = steal_info[index].next)
			if (cohorts[index].deferred)
				materialize(owner, index);
	}

	void release_range(SynthEngine& owner, const NoteStack& stack, const LogicalBatch& batch,
		uint64_t first_serial, uint64_t count)
	{
		// Releasing the first of several copies may need a new slot and steal
		// another voice. Only subsequent copies can join that release directly.
		if (batch.bounded_run && count > 1)
		{
			release_layers(owner, stack, batch, first_serial, 1);
			++first_serial;
			--count;
		}

		release_layers(owner, stack, batch, first_serial, count);
	}

	void release_layers(SynthEngine& owner, const NoteStack& stack, const LogicalBatch& batch,
		uint64_t first_serial, uint64_t count)
	{
		for (const auto link : stack.layers(batch))
		{
			auto* source_slot = resolve(link);
			if (!source_slot)
				continue;

			auto& source = source_slot->cohort;
			if (!source.region || source.region->loop_mode == LoopMode::OneShot ||
				source.stage == CohortStage::Release)
				continue;

			// A whole coherent release can keep its slot unless a previous split
			// has a release to join. Re-link it exactly as a fresh allocation.
			if (count == source.phase.multiplicity && !source.release_target.valid() &&
				owner.phase_settings().mode == PhaseMode::Coherent)
			{
				const bool keep_release = source_slot->deferred
					? channel_init(owner, source.channel, *source.region,
						source.region_id).release_seconds > 0.0f
					: begin_release(owner, source, -1.0f, true);
				if (!keep_release)
				{
					retire_cohort(link.index);
					continue;
				}

				unlink_cohort(link.index);
				source_slot->next_generation();
				source.stage = CohortStage::Release;
				steal_info[link.index].stage = CohortStage::Release;
				link_cohort(link.index);
				++shard_stats.cohorts_created;
				continue;
			}

			if (source_slot->deferred)
				materialize(owner, link.index);

			const auto target = source.release_target;
			auto* target_slot = source.release_target_frame == owner.stats_.rendered_frames
				? resolve(target) : nullptr;
			RenderCohort released = source;
			released.release_target = {};
			released.release_target_frame = 0;
			released.phase = make_phase_aggregate(owner, *source.region, source.region_id,
				first_serial, count, source.channel, source.note, batch.onset_identity, false);
			released.phase.inherit_filter_history(source.phase);
			source.phase.subtract(released.phase);
			steal_info[link.index].invalidate();
			const bool source_remains = source.phase.multiplicity != 0;
			if (!source_remains)
				retire_cohort(link.index);
			if (!begin_release(owner, released, -1.0f, true))
			{
				active_logical -= count;
				continue;
			}

			if (target_slot && target_slot->cohort.stage == CohortStage::Release)
			{
				target_slot->cohort.phase.add(released.phase);
				steal_info[target.index].invalidate();
				shard_stats.maximum_cohort_multiplicity = (std::max)(
					shard_stats.maximum_cohort_multiplicity,
					target_slot->cohort.phase.multiplicity);
				shard_stats.cohort_merges += batch.bounded_run ? count : 1;
				if (batch.bounded_run)
					shard_stats.cohort_splits += count - 1;
			}
			else
			{
				const uint32_t index = acquire_slot(owner, released.channel, released.note);
				if (index == invalid_index)
					continue;

				cohorts[index].cohort = std::move(released);
				const StableHandle handle = activate_slot(owner, index, count, false);

				// Acquiring a slot can move the vector or steal the source.
				if (auto* fresh_source = resolve(link))
				{
					fresh_source->cohort.release_target = handle;
					fresh_source->cohort.release_target_frame = owner.stats_.rendered_frames;
				}
			}

			if (source_remains)
				++shard_stats.cohort_splits;
		}
	}

	void refresh_one_shot_batch(const NoteStack& stack, LogicalBatch& batch) noexcept
	{
		bool active = false;

		for (const auto link : stack.layers(batch))
		{
			auto* slot = resolve(link);
			if (!slot || !slot->cohort.region)
				continue;

			if (slot->cohort.region->loop_mode == LoopMode::OneShot)
				return;

			active = active || slot->cohort.stage != CohortStage::Release;
		}

		batch.one_shot_blocking = false;

		if (batch.one_shot_release_applied || !active)
		{
			batch.one_shot_release_pending = false;
			batch.held = batch.sustained = 0;
		}
	}

	void start_batch(SynthEngine& owner, uint8_t channel, uint8_t note,
		uint8_t velocity, uint64_t count, std::span<const RegionMatch> regions,
		bool has_one_shot, bool midi_run, bool has_onset_identity, uint64_t onset_identity)
	{
		const uint64_t first_serial = next_serial;
		next_serial += count;
		auto& current = note_stacks[note_index(channel, note)];

		if (!current)
		{
			current = free_stacks;
			free_stacks = current->next_free;
		}

		auto& stack = *current;
		LogicalBatch batch;
		batch.first_link = stack.links.size();
		batch.previous_search_end = stack.search_end;
		batch.first_serial = first_serial;
		batch.held = count;
		batch.onset_identity = has_onset_identity ? onset_identity :
			owner.midi_tick_.value_or(owner.stats_.rendered_frames);
		batch.one_shot_blocking = has_one_shot;
		batch.bounded_run = midi_run && maximum_cohorts != 0;
		const bool defer_attacks = maximum_cohorts != 0 && !has_one_shot &&
			owner.phase_settings().mode == PhaseMode::Coherent;
		auto& candidates = onset_candidates[channel];
		uint64_t created = 0;

		for (const RegionMatch& match : regions)
		{
			const size_t region_id = match.region_id;
			const SampleRegion* region = match.region;
			auto* candidate = has_one_shot ? nullptr :
				candidates.find_or_insert(region, note, velocity);
			auto* existing = candidate ? resolve(candidate->handle) : nullptr;
			if (existing && existing->cohort.stage != CohortStage::Release &&
				existing->cohort.birth_frame == owner.stats_.rendered_frames)
			{
				auto& phase = existing->cohort.phase;
				if (existing->deferred)
					phase.multiplicity += count;
				else
				{
					phase.add(make_phase_aggregate(owner, *region, region_id,
						first_serial, count, channel, note, batch.onset_identity, true));
					steal_info[candidate->handle.index].invalidate();
				}

				active_logical += count;
				shard_stats.maximum_cohort_multiplicity = (std::max)(
					shard_stats.maximum_cohort_multiplicity, phase.multiplicity);
				update_peaks(owner);
				stack.links.push_back(candidate->handle);
				continue;
			}

			const uint32_t index = acquire_slot(owner, channel, note);
			if (index == invalid_index)
				continue;

			auto& slot = cohorts[index];
			auto& cohort = slot.cohort;
			cohort.region = region;
			cohort.region_id = region_id;
			cohort.note = note;
			cohort.velocity = velocity;
			cohort.channel = channel;
			cohort.base_inc = match.base_increment;
			cohort.birth_frame = owner.stats_.rendered_frames;
			cohort.oldest_serial = first_serial;

			// Attack starts at zero, so neither gain nor phase can affect the
			// steal ranking until a render or a control change needs the voice.
			if (defer_attacks && region->attack > 0.0f && region->exclusive_class == 0)
			{
				cohort.stage = CohortStage::Attack;
				cohort.phase.multiplicity = count;
				slot.deferred = true;
				++deferred_by_channel[channel];
			}
			else
			{
				initialize_voice(owner, cohort);
				cohort.phase = make_phase_aggregate(owner, *region, region_id,
					first_serial, count, channel, note, batch.onset_identity, true);
			}

			const auto handle = activate_slot(owner, index, count, true);
			stack.links.push_back(handle);
			if (candidate)
				candidate->handle = handle;

			++created;
		}

		batch.link_count = stack.links.size() - batch.first_link;

		if (batch.link_count != 0)
		{
			record_onsets(owner, batch.link_count * count, created);
			stack.batches.push_back(batch);
			stack.search_end = stack.batches.size();
		}
	}

	// Regions a note plays, in bank order. The result stays valid until the next
	// lookup that has to filter (a new preset/key/velocity or the stress mode).
	std::span<const RegionMatch> matching_regions(SynthEngine& owner, uint8_t channel,
		uint8_t note, uint8_t velocity, bool& has_exclusive, bool& has_one_shot)
	{
		const auto& channel_state = owner.channels_[channel];
		const uint16_t selected_bank = static_cast<uint16_t>(
			(static_cast<uint16_t>(channel_state.controllers[0]) << 7) |
			channel_state.controllers[32]);
		const auto& render_regions = owner.all_regions_mode_ &&
			!owner.soundfont_->stress_regions.empty()
			? owner.soundfont_->stress_regions : owner.soundfont_->regions;
		auto collect = [&](std::vector<RegionMatch>& matches)
		{
			auto consider = [&](size_t region_id)
			{
				const auto& region = render_regions[region_id];
				if (!region.pcm || region.pcm_len == 0 || region.channels < 1 || region.channels > 2 ||
					(!owner.all_regions_mode_ && (region.preset_bank != selected_bank ||
						region.preset_program != channel_state.program)) ||
					note < region.lo_key || note > region.hi_key ||
					velocity < region.lo_vel || velocity > region.hi_vel)
					return;

				matches.push_back({region_id, &region, owner.compute_base_increment(region, note)});
				has_exclusive = has_exclusive || region.exclusive_class != 0;
				has_one_shot = has_one_shot || region.loop_mode == LoopMode::OneShot;
			};

			if (const auto* candidates = owner.region_candidates(selected_bank, channel_state.program, note))
				for (const auto id : *candidates)
					consider(id);
			else
				for (size_t id = 0; id < render_regions.size(); ++id)
					consider(id);
		};

		if (owner.all_regions_mode_)
		{
			matching_regions_scratch.clear();
			collect(matching_regions_scratch);
			return matching_regions_scratch;
		}

		auto& cache = region_matches;

		if (cache.bank != owner.soundfont_)
		{
			cache.clear();
			cache.bank = owner.soundfont_;
		}

		const uint32_t preset = (uint32_t{selected_bank} << 16) | channel_state.program;

		if (cache.channel_presets[channel] != preset || !cache.channel_tables[channel])
		{
			auto& table = cache.presets[preset];
			if (table.empty())
				table.resize(size_t{128} * 128);

			cache.channel_tables[channel] = table.data();
			cache.channel_presets[channel] = preset;
		}

		auto& entry = cache.channel_tables[channel][size_t{note} * 128 + velocity];

		if (entry.begin == RegionMatchCache::unknown)
		{
			const size_t begin = cache.matches.size();

			try
			{
				collect(cache.matches);
			}
			catch (...)
			{
				cache.matches.resize(begin);
				throw;
			}

			entry.count = static_cast<uint32_t>(cache.matches.size() - begin);
			entry.has_exclusive = has_exclusive;
			entry.has_one_shot = has_one_shot;
			entry.begin = static_cast<uint32_t>(begin);
		}

		has_exclusive = entry.has_exclusive;
		has_one_shot = entry.has_one_shot;
		return {cache.matches.data() + entry.begin, entry.count};
	}

	void choke(SynthEngine& owner, uint8_t channel, std::span<const RegionMatch> matches)
	{
		for (const RegionMatch& match : matches)
		{
			const SampleRegion* region = match.region;
			if (region->exclusive_class == 0)
				continue;

			for (uint32_t index = 0; index < cohorts.size(); ++index)
			{
				auto& slot = cohorts[index];
				if (!slot.occupied || slot.cohort.channel != channel || !slot.cohort.region ||
					slot.cohort.region->exclusive_class != region->exclusive_class ||
					slot.cohort.stage == CohortStage::Release)
					continue;

				if (!begin_release(owner, slot.cohort, 0.005f))
					retire_cohort(index);
				else
					steal_info[index].stage = slot.cohort.stage;
			}
		}
	}

	void note_on_batch(SynthEngine& owner, uint8_t channel, uint8_t note,
		uint8_t velocity, uint64_t count, bool midi_run = false,
		uint64_t onset_identity = 0, bool has_onset_identity = false)
	{
		if (count == 0 || velocity == 0 || !owner.soundfont_ || channel >= 16 || note >= 128)
			return;

		bool has_exclusive = false;
		bool has_one_shot = false;
		const std::span<const RegionMatch> matches = matching_regions(owner, channel, note,
			velocity, has_exclusive, has_one_shot);
		if (matches.empty())
		{
			next_serial += count;
			return;
		}

		// Layered onsets can steal each other, and analytic phase accumulation
		// depends on addition order. Keep these MIDI messages individual.
		const bool individual = count > 1 && (has_exclusive || has_one_shot || (midi_run &&
			(matches.size() != 1 || owner.phase_settings().mode != PhaseMode::Coherent)));
		const uint64_t batch_size = individual ? 1 : count;

		for (; count != 0; count -= batch_size)
		{
			if (has_exclusive)
				choke(owner, channel, matches);

			start_batch(owner, channel, note, velocity, batch_size, matches, has_one_shot,
				midi_run && !individual, has_onset_identity, onset_identity);
		}
	}

	void note_off_batch(SynthEngine& owner, uint8_t channel, uint8_t note, uint64_t count)
	{
		if (channel >= 16 || note >= 128 || count == 0)
			return;

		auto& current = note_stacks[note_index(channel, note)];
		if (!current)
			return;

		auto& stack = *current;

		while (count != 0 && stack.search_end != 0)
		{
			auto& batch = stack.batches[stack.search_end - 1];
			if (batch.one_shot_blocking)
				refresh_one_shot_batch(stack, batch);
			if (batch.held == 0)
			{
				stack.search_end = batch.previous_search_end;
				continue;
			}

			if (batch.one_shot_blocking)
			{
				if (!batch.one_shot_release_applied)
				{
					batch.one_shot_release_applied = true;
					if (owner.channels_[channel].sustain_pedal)
						batch.one_shot_release_pending = true;
					else
						release_range(owner, stack, batch, batch.first_serial, 1);
				}

				break;
			}

			const uint64_t released = (std::min)(count, batch.held);
			const uint64_t first_serial = batch.first_serial + batch.held - released;
			batch.held -= released;
			if (owner.channels_[channel].sustain_pedal)
				batch.sustained += released;
			else
				release_range(owner, stack, batch, first_serial, released);

			count -= released;
			if (batch.held == 0)
				stack.search_end = batch.previous_search_end;
		}

		stack.trim();
		if (stack.batches.empty())
			recycle_stack(current);
	}

	std::span<NoteStack*> channel_stacks(uint8_t channel) noexcept
	{
		return std::span{note_stacks}.subspan(note_index(channel, 0), 128);
	}

	void release_sustained(SynthEngine& owner, uint8_t channel)
	{
		if (channel >= 16)
			return;

		for (auto& current : channel_stacks(channel))
		{
			if (!current)
				continue;

			auto& stack = *current;

			for (auto& batch : stack.batches)
			{
				if (batch.one_shot_release_pending)
				{
					release_range(owner, stack, batch, batch.first_serial, 1);
					batch.one_shot_release_pending = false;
				}

				if (batch.sustained == 0)
					continue;

				const uint64_t first_serial = batch.first_serial + batch.held;
				release_range(owner, stack, batch, first_serial, batch.sustained);
				batch.sustained = 0;
			}

			stack.trim();
			if (stack.batches.empty())
				recycle_stack(current);
		}
	}

	void all_notes_off(SynthEngine& owner, uint8_t channel)
	{
		if (channel >= 16)
			return;

		for (auto& current : channel_stacks(channel))
		{
			if (!current)
				continue;

			auto& stack = *current;

			for (auto& batch : stack.batches)
			{
				if (owner.channels_[channel].sustain_pedal)
				{
					batch.sustained += batch.held;
					batch.held = 0;
				}
				else
				{
					const uint64_t count = batch.held + batch.sustained;
					if (count != 0)
						release_range(owner, stack, batch, batch.first_serial, count);
				}
			}

			if (owner.channels_[channel].sustain_pedal)
				stack.search_end = 0;
			else
				recycle_stack(current);
		}
	}

	void all_sound_off(uint8_t channel) noexcept
	{
		if (channel >= 16)
			return;

		while (channel_heads[channel] != invalid_index)
			retire_cohort(channel_heads[channel]);

		std::erase_if(pending_fades, [channel](const FadeVoice& voice) {
			return voice.cohort.channel == channel;
		});

		steal_fades[channel].first = 0;
		std::fill(steal_fades[channel].audio.begin(), steal_fades[channel].audio.end(), 0.0f);
		steal_fades[channel].remaining = 0;

		for (auto& stack : channel_stacks(channel))
			if (stack)
				recycle_stack(stack);

		onset_candidates[channel].reset();
	}

	void update_channel_gains(SynthEngine& owner, uint8_t channel, float previous_amplitude,
		bool pan_changed) noexcept
	{
		if (pan_changed)
			++gain_versions[channel];

		materialize_channel(owner, channel);
		const float amplitude = owner.channel_amplitude(channel);
		const uint32_t frames = owner.gain_ramp_frames();

		for (uint32_t index = channel_heads[channel]; index != invalid_index;
			index = steal_info[index].next)
		{
			auto& cohort = cohorts[index].cohort;
			const std::array<float, 2> from{cohort.gain_l * previous_amplitude,
				cohort.gain_r * previous_amplitude};
			if (pan_changed)
			{
				const auto& init = channel_init(owner, channel, *cohort.region,
					cohort.region_id);
				const float stereo_gain = cohort.region->channels == 2 ?
					1.4142135623730951f : 1.0f;
				const float base_gain = cohort.region->attenuation *
					owner.velocity_amplitude(cohort.velocity) * stereo_gain;
				cohort.gain_l = base_gain * init.cosine;
				cohort.gain_r = base_gain * init.sine;
			}

			steal_info[index].invalidate();
			cohort.gain_ramp.set(from, {cohort.gain_l * amplitude, cohort.gain_r * amplitude}, frames);
		}
	}

	void update_channel_filters(SynthEngine& owner, uint8_t channel) noexcept
	{
		++filter_versions[channel];

		for (uint32_t index = channel_heads[channel]; index != invalid_index;
			index = steal_info[index].next)
		{
			auto& cohort = cohorts[index].cohort;
			const auto& init = channel_init(owner, channel, *cohort.region, cohort.region_id);
			if (cohort.filter.set(init.filter))
				cohort.phase.clear_filter_history();
		}
	}

	void update_channel_releases(SynthEngine& owner, uint8_t channel) noexcept
	{
		++release_versions[channel];

		for (uint32_t index = channel_heads[channel]; index != invalid_index;
			index = steal_info[index].next)
		{
			auto& cohort = cohorts[index].cohort;
			if (cohort.stage == CohortStage::Release && !cohort.release_override)
				cohort.release_coefficient = channel_init(owner, channel, *cohort.region,
					cohort.region_id).release_coefficient;
		}
	}

	void set_render_threads(size_t requested) noexcept
	{
		parallel_render.reset();
		const size_t thread_count = std::clamp(requested, size_t{1}, size_t{64});
		if (thread_count == 1)
			return;

		try
		{
			auto state = std::make_unique<ParallelRenderState>();
			state->workers.reserve(thread_count - 1);

			for (size_t lane = 1; lane < thread_count; ++lane)
				state->workers.emplace_back([this, shared = state.get(), lane] {
					using Phase = ParallelRenderState::Phase;
					auto& signal = shared->signals[lane].state;
					uint64_t observed = signal.load(std::memory_order_acquire);

					for (;;)
					{
						if (observed == ParallelRenderState::stop)
							return;

						if ((observed & 3) != Phase::Requested)
						{
							observed = wait_for_change(signal, observed);
							continue;
						}

						// Losing this exchange means the owner withdrew the request.
						const uint64_t epoch = observed - Phase::Requested;
						if (!signal.compare_exchange_strong(observed, epoch + Phase::Running,
							std::memory_order_acq_rel, std::memory_order_acquire))
							continue;

						render_chunks(*shared);
						observed = epoch + Phase::Done;
						signal.store(observed, std::memory_order_release);
						signal.notify_one();
					}
				});
			if (!steal_fades.front().audio.empty())
				reserve_parallel_fades(*state, steal_fades.front().audio.size());

			parallel_render = std::move(state);
		}
		catch (...)
		{
			parallel_render.reset();
		}
	}

	size_t render_threads() const noexcept
	{
		return parallel_render ? parallel_render->lanes() : 1;
	}

	void run_workers(ParallelRenderState& state, size_t participants) noexcept
	{
		using Phase = ParallelRenderState::Phase;
		state.next_chunk.store(0, std::memory_order_relaxed);
		state.epoch += ParallelRenderState::epoch_step;

		for (size_t lane = 1; lane < participants; ++lane)
		{
			auto& signal = state.signals[lane].state;
			signal.store(state.epoch + Phase::Requested, std::memory_order_release);
			signal.notify_one();
		}

		render_chunks(state);

		for (size_t lane = 1; lane < participants; ++lane)
		{
			auto& signal = state.signals[lane].state;
			uint64_t observed = state.epoch + Phase::Requested;
			if (signal.compare_exchange_strong(observed, state.epoch + Phase::Idle,
				std::memory_order_acq_rel, std::memory_order_acquire))
				continue;

			while (observed != state.epoch + Phase::Done)
				observed = wait_for_change(signal, observed);
		}
	}

	// Runs on the owner and on every claimed worker until the cursor runs out.
	void render_chunks(ParallelRenderState& state) noexcept
	{
		const detail::ScopedNoDenormals no_denormals;
		const size_t samples = static_cast<size_t>(state.frames) * 2;

		for (;;)
		{
			const size_t chunk = state.next_chunk.fetch_add(1, std::memory_order_relaxed);
			if (chunk >= state.chunk_count)
				return;

			const uint32_t begin = static_cast<uint32_t>(state.chunk_begin(chunk));
			const uint32_t end = static_cast<uint32_t>(state.chunk_begin(chunk + 1));

			if (state.rendering_fades)
			{
				for (auto i = begin; i < end; ++i)
				{
					auto& voice = pending_fades[i];
					float* audio = state.audio.data() + i * samples;
					std::fill_n(audio, samples, 0.0f);
					render_voice<true>(*state.owner, voice.cohort, audio, state.frames,
						voice.increment, voice.amplitude);
				}

				continue;
			}

			uint32_t first = begin;

			while (first < end && !cohorts[first].occupied)
				++first;

			auto& result = state.chunks[chunk];
			result.retired = 0;
			result.mixed = first != end;
			if (!result.mixed)
				continue;

			float* audio = state.audio.data() + chunk * state.stride;
			std::fill_n(audio, samples, 0.0f);

			// A chunk can retire at most its own slots, so its list lives in them.
			RetiredList retired{state.retired.data() + begin};
			render_range(*state.owner, audio, state.frames, first, end, &retired);
			result.retired = retired.count;
		}
	}

#if defined(_M_X64) || defined(__SSE2__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
	using VectorKernel = detail::VectorKernel;

	// Four output frames per step with the scalar kernel's sequential double
	// positions, envelope order, and float/double operation order. Stops before
	// any loop/sample boundary and before a release would end, so the general
	// renderer keeps every wrapping and retirement decision.
	template<VectorSource Source, bool Stereo, bool Planar>
	static uint32_t render_vector_frames(SynthEngine& owner, RenderCohort& cohort, float* out,
		uint32_t frames, double increment, bool valid_loop, float amplitude) noexcept
	{
		constexpr bool analytic = Source == VectorSource::AnalyticSingle ||
			Source == VectorSource::AnalyticSum;
		constexpr bool singleton = Source == VectorSource::AnalyticSingle;
		const auto& region = *cohort.region;
		const auto& phase = cohort.phase;
		const auto& single = phase.singleton;
		const double end = valid_loop ? region.loop_end : region.pcm_len;
		const __m128 gain_l = _mm_set1_ps(cohort.gain_l);
		const __m128 gain_r = _mm_set1_ps(cohort.gain_r);
		const __m128 amp = _mm_set1_ps(amplitude);

		// Each instantiation uses only its own source weights.
		[[maybe_unused]] const __m128d count = _mm_set1_pd(static_cast<double>(phase.coherent_count()));
		[[maybe_unused]] const __m128d cosine_l = _mm_set1_pd(phase.cosine_left);
		[[maybe_unused]] const __m128d sine_l = _mm_set1_pd(phase.sine_left);
		[[maybe_unused]] const __m128d cosine_r = _mm_set1_pd(phase.cosine_right);
		[[maybe_unused]] const __m128d sine_r = _mm_set1_pd(phase.sine_right);
		[[maybe_unused]] const __m128 single_cosine = _mm_set1_ps(single.cosine);
		[[maybe_unused]] const __m128 single_sine = _mm_set1_ps(single.sine);
		[[maybe_unused]] const __m128 single_scale_l = _mm_set1_ps(single.scale_left);
		[[maybe_unused]] const __m128 single_scale_r = _mm_set1_ps(single.scale_right);
		[[maybe_unused]] const float* quadrature_l = singleton ? single.quadrature_left : phase.quadrature_left;
		[[maybe_unused]] const float* quadrature_r = singleton ? single.quadrature_right : phase.quadrature_right;
		[[maybe_unused]] const uint32_t protect = singleton ? single.protected_frames() : phase.protected_frames();

		auto source = [&](__m128 x, [[maybe_unused]] __m128 q, [[maybe_unused]] bool right) {
			if constexpr (Source == VectorSource::Coherent)
				return x;
			else if constexpr (Source == VectorSource::CoherentSum)
				return scaled_sum(x, count);
			else if constexpr (Source == VectorSource::AnalyticSingle)
				return _mm_mul_ps(_mm_sub_ps(_mm_mul_ps(single_cosine, x),
					_mm_mul_ps(single_sine, q)), right ? single_scale_r : single_scale_l);
			else
				return rotated_sum(x, q, count, right ? cosine_r : cosine_l,
					right ? sine_r : sine_l);
		};

		auto interpolate = [](__m128 first, __m128 second, __m128 fraction) {
			return _mm_add_ps(first, _mm_mul_ps(_mm_sub_ps(second, first), fraction));
		};

		uint32_t frame = 0;

		for (; frames - frame >= 4; frame += 4)
		{
			const double p0 = cohort.pos;
			const double p1 = p0 + increment;
			const double p2 = p1 + increment;
			const double p3 = p2 + increment;
			const double p4 = p3 + increment;
			if (!(p0 >= 0.0 && p3 < end - 1.0 && p4 < end))
				break;

			const uint32_t i0 = static_cast<uint32_t>(p0);
			const uint32_t i1 = static_cast<uint32_t>(p1);
			const uint32_t i2 = static_cast<uint32_t>(p2);
			const uint32_t i3 = static_cast<uint32_t>(p3);
			if constexpr (analytic)
				if (i0 < protect)
					break;

			// A gain ramp that ends inside these frames finishes on the scalar path.
			auto& gain_ramp = cohort.gain_ramp;
			if (gain_ramp.active() && gain_ramp.remaining < 4)
				break;

			// Envelope values in per-frame order. A release that would end inside
			// these frames stays scalar so the cohort retires on its exact frame.
			__m128 envelope;

			switch (cohort.stage)
			{
			case CohortStage::Sustain:
				envelope = _mm_set1_ps(region.sustain);
				cohort.env = region.sustain;
				break;
			case CohortStage::Release:
			{
				if (cohort.finish_attack)
					return frame;

				const float e0 = cohort.env * cohort.release_coefficient;
				const float e1 = e0 * cohort.release_coefficient;
				const float e2 = e1 * cohort.release_coefficient;
				const float e3 = e2 * cohort.release_coefficient;
				if (!(e0 > 1.0e-5f && e1 > 1.0e-5f && e2 > 1.0e-5f && e3 > 1.0e-5f))
					return frame;

				cohort.env = e3;
				envelope = _mm_setr_ps(e0, e1, e2, e3);
				break;
			}
			case CohortStage::Off:
				return frame;
			default:
			{
				// Attack, hold, and decay can only advance towards sustain.
				const float e0 = advance_envelope(owner.sample_rate_, cohort);
				const float e1 = advance_envelope(owner.sample_rate_, cohort);
				const float e2 = advance_envelope(owner.sample_rate_, cohort);
				const float e3 = advance_envelope(owner.sample_rate_, cohort);
				envelope = _mm_setr_ps(e0, e1, e2, e3);
				break;
			}
			}

			const __m128 fraction = _mm_setr_ps(static_cast<float>(p0 - i0),
				static_cast<float>(p1 - i1), static_cast<float>(p2 - i2),
				static_cast<float>(p3 - i3));
			__m128 first_l, second_l, first_r, second_r;

			if constexpr (Stereo && !Planar)
			{
				// One 64-bit load per frame holds L/R at i and i + 1.
				__m128i first, second;
				load_adjacent(region.pcm, i0, i1, i2, i3, first, second);
				const __m128 scale = _mm_set1_ps(1.0f / 32768.0f);
				first_l = _mm_mul_ps(scale, _mm_cvtepi32_ps(_mm_srai_epi32(_mm_slli_epi32(first, 16), 16)));
				first_r = _mm_mul_ps(scale, _mm_cvtepi32_ps(_mm_srai_epi32(first, 16)));
				second_l = _mm_mul_ps(scale, _mm_cvtepi32_ps(_mm_srai_epi32(_mm_slli_epi32(second, 16), 16)));
				second_r = _mm_mul_ps(scale, _mm_cvtepi32_ps(_mm_srai_epi32(second, 16)));
			}
			else
			{
				const int16_t* pcm = region.pcm;
				split_pcm_pairs(_mm_setr_epi32(load_pcm_pair(pcm + i0), load_pcm_pair(pcm + i1),
					load_pcm_pair(pcm + i2), load_pcm_pair(pcm + i3)), first_l, second_l);
				if constexpr (Planar)
				{
					const int16_t* right = region.pcm_right;
					split_pcm_pairs(_mm_setr_epi32(load_pcm_pair(right + i0), load_pcm_pair(right + i1),
						load_pcm_pair(right + i2), load_pcm_pair(right + i3)), first_r, second_r);
				}
			}

			__m128i quadrature_first_l{}, quadrature_second_l{};
			__m128i quadrature_first_r{}, quadrature_second_r{};

			if constexpr (analytic)
			{
				load_adjacent(quadrature_l, i0, i1, i2, i3, quadrature_first_l, quadrature_second_l);
				if constexpr (Stereo)
					load_adjacent(quadrature_r, i0, i1, i2, i3, quadrature_first_r, quadrature_second_r);
			}

			const __m128 sample_l = interpolate(
				source(first_l, _mm_castsi128_ps(quadrature_first_l), false),
				source(second_l, _mm_castsi128_ps(quadrature_second_l), false), fraction);
			__m128 sample_r = sample_l;
			if constexpr (Stereo)
				sample_r = interpolate(
					source(first_r, _mm_castsi128_ps(quadrature_first_r), true),
					source(second_r, _mm_castsi128_ps(quadrature_second_r), true), fraction);
			__m128 left, right;

			if (gain_ramp.active())
			{
				alignas(16) float ramp_l[4];
				alignas(16) float ramp_r[4];

				for (size_t lane = 0; lane < 4; ++lane)
				{
					ramp_l[lane] = gain_ramp.current[0];
					ramp_r[lane] = gain_ramp.current[1];
					gain_ramp.advance();
				}

				left = _mm_mul_ps(_mm_mul_ps(sample_l, envelope), _mm_load_ps(ramp_l));
				right = _mm_mul_ps(_mm_mul_ps(sample_r, envelope), _mm_load_ps(ramp_r));
			}
			else
			{
				left = _mm_mul_ps(_mm_mul_ps(_mm_mul_ps(sample_l, envelope), gain_l), amp);
				right = _mm_mul_ps(_mm_mul_ps(_mm_mul_ps(sample_r, envelope), gain_r), amp);
			}

			float* destination = out + static_cast<size_t>(frame) * 2;
			_mm_storeu_ps(destination, _mm_add_ps(_mm_loadu_ps(destination),
				_mm_unpacklo_ps(left, right)));
			_mm_storeu_ps(destination + 4, _mm_add_ps(_mm_loadu_ps(destination + 4),
				_mm_unpackhi_ps(left, right)));
			cohort.pos = p4;
		}

		return frame;
	}

	// One frame per step for filtered cohorts: the recursive filter cannot span
	// frames, so the four linear bases (original and quadrature, left and right)
	// share one vector with the scalar StereoFilterState operation order. Only
	// cohorts without a protected attack qualify (no protected/changed bases).
	template<bool Analytic, bool Stereo, bool Planar>
	static uint32_t render_filtered_frames(SynthEngine& owner, RenderCohort& cohort, float* out,
		uint32_t frames, double increment, bool valid_loop, float amplitude) noexcept
	{
		auto& filter = cohort.filter;
		if (!filter.active())
			return 0;

		const auto& region = *cohort.region;
		auto& phase = cohort.phase;
		const double end = valid_loop ? region.loop_end : region.pcm_len;
		const __m128 scale = _mm_set1_ps(1.0f / 32768.0f);
		const __m128 gain = _mm_setr_ps(cohort.gain_l, cohort.gain_r, 0.0f, 0.0f);
		const __m128 amp = _mm_set1_ps(amplitude);
		const __m128d count = _mm_set1_pd(static_cast<double>(phase.coherent_count()));
		[[maybe_unused]] const __m128d cosine = _mm_setr_pd(phase.cosine_left, phase.cosine_right);
		[[maybe_unused]] const __m128d sine = _mm_setr_pd(phase.sine_left, phase.sine_right);

		// Lanes: original left, original right, quadrature left, quadrature right.
		__m128 z1 = _mm_setr_ps(phase.original_filter.z1[0], phase.original_filter.z1[1],
			phase.quadrature_filter.z1[0], phase.quadrature_filter.z1[1]);
		__m128 z2 = _mm_setr_ps(phase.original_filter.z2[0], phase.original_filter.z2[1],
			phase.quadrature_filter.z2[0], phase.quadrature_filter.z2[1]);
		__m128 b0, b1, a1, a2, mix;
		auto load_coefficients = [&] {
			b0 = _mm_set1_ps(filter.current.b0);
			b1 = _mm_set1_ps(filter.current.b1);
			a1 = _mm_set1_ps(filter.current.a1);
			a2 = _mm_set1_ps(filter.current.a2);
			mix = _mm_set1_ps(filter.mix);
		};

		load_coefficients();

		uint32_t frame = 0;

		for (; frame < frames; ++frame)
		{
			const double position = cohort.pos;
			const double next = position + increment;
			if (!(position >= 0.0 && position < end - 1.0 && next < end))
				break;

			if (cohort.stage == CohortStage::Off || (cohort.stage == CohortStage::Release &&
				!cohort.finish_attack && !(cohort.env * cohort.release_coefficient > 1.0e-5f)))
				break;

			const float envelope = advance_envelope(owner.sample_rate_, cohort);
			const uint32_t index = static_cast<uint32_t>(position);
			const float fraction = static_cast<float>(position - index);

			// Sixteen-bit [L(i) R(i) L(i + 1) R(i + 1)]; mono repeats its channel.
			__m128i pcm16;
			if constexpr (Stereo && !Planar)
				pcm16 = load_low_64(region.pcm + size_t{index} * 2);
			else if constexpr (Planar)
				pcm16 = _mm_unpacklo_epi16(_mm_cvtsi32_si128(load_pcm_pair(region.pcm + index)),
					_mm_cvtsi32_si128(load_pcm_pair(region.pcm_right + index)));
			else
			{
				const __m128i pair = _mm_cvtsi32_si128(load_pcm_pair(region.pcm + index));
				pcm16 = _mm_unpacklo_epi16(pair, pair);
			}

			const __m128 pcm = _mm_mul_ps(scale,
				_mm_cvtepi32_ps(_mm_srai_epi32(_mm_unpacklo_epi16(pcm16, pcm16), 16)));
			__m128 quadrature = _mm_setzero_ps();

			if constexpr (Analytic)
			{
				const __m128 left = _mm_castsi128_ps(load_low_64(phase.quadrature_left + index));
				const __m128 right = Stereo
					? _mm_castsi128_ps(load_low_64(phase.quadrature_right + index)) : left;
				quadrature = _mm_unpacklo_ps(left, right);
			}

			const __m128 first = _mm_movelh_ps(pcm, quadrature);
			const __m128 second = _mm_movehl_ps(quadrature, pcm);
			const __m128 input = _mm_mul_ps(_mm_add_ps(first, _mm_mul_ps(_mm_sub_ps(second, first),
				_mm_set1_ps(fraction))), _mm_set1_ps(envelope));
			const __m128 wet = _mm_add_ps(_mm_mul_ps(b0, input), z1);
			z1 = _mm_add_ps(_mm_sub_ps(_mm_mul_ps(b1, input), _mm_mul_ps(a1, wet)), z2);
			z2 = _mm_sub_ps(_mm_mul_ps(b0, input), _mm_mul_ps(a2, wet));
			const __m128 filtered = _mm_add_ps(input, _mm_mul_ps(_mm_sub_ps(wet, input), mix));

			const __m128d original = _mm_cvtps_pd(filtered);
			__m128d result = _mm_mul_pd(original, count);
			if constexpr (Analytic)
				result = _mm_add_pd(result, _mm_sub_pd(_mm_mul_pd(original, cosine),
					_mm_mul_pd(_mm_cvtps_pd(_mm_movehl_ps(filtered, filtered)), sine)));
			__m128 mixed = _mm_cvtpd_ps(result);

			if (cohort.gain_ramp.active())
			{
				mixed = _mm_mul_ps(mixed, _mm_setr_ps(cohort.gain_ramp.current[0],
					cohort.gain_ramp.current[1], 0.0f, 0.0f));
				cohort.gain_ramp.advance();
			}
			else
				mixed = _mm_mul_ps(_mm_mul_ps(mixed, gain), amp);

			float* destination = out + static_cast<size_t>(frame) * 2;
			_mm_storel_epi64(reinterpret_cast<__m128i*>(destination), _mm_castps_si128(
				_mm_add_ps(_mm_castsi128_ps(load_low_64(destination)), mixed)));
			cohort.pos = next;

			if (filter.remaining != 0)
			{
				filter.advance();

				// A finished bypass ramp continues on the unfiltered path.
				if (!filter.active())
				{
					++frame;
					break;
				}

				load_coefficients();
			}
		}

		alignas(16) float history1[4];
		alignas(16) float history2[4];
		_mm_store_ps(history1, z1);
		_mm_store_ps(history2, z2);
		phase.original_filter.z1 = {history1[0], history1[1]};
		phase.original_filter.z2 = {history2[0], history2[1]};

		if constexpr (Analytic)
		{
			phase.quadrature_filter.z1 = {history1[2], history1[3]};
			phase.quadrature_filter.z2 = {history2[2], history2[3]};
		}

		return frame;
	}

	template<VectorSource Source>
	VectorKernel layout_kernel(const SampleRegion& region, uint32_t frames,
		bool gain_ramp) const noexcept
	{
		// Double-precision group sums benefit from wider vectors. Single voices
		// and tiny event intervals are faster with the existing four-frame path.
		// Only the four-frame path mixes gain ramps; it is the baseline-ISA one.
		if constexpr (Source == VectorSource::CoherentSum || Source == VectorSource::AnalyticSum)
			if (use_avx2 && frames >= 16 && !gain_ramp)
				return detail::avx2_kernel(Source, region);

		if (region.channels != 2)
			return &render_vector_frames<Source, false, false>;

		if (region.pcm_right)
			return &render_vector_frames<Source, true, true>;

		return &render_vector_frames<Source, true, false>;
	}

	template<bool Analytic>
	static VectorKernel filtered_kernel(const SampleRegion& region) noexcept
	{
		if (region.channels != 2)
			return &render_filtered_frames<Analytic, false, false>;

		if (region.pcm_right)
			return &render_filtered_frames<Analytic, true, true>;

		return &render_filtered_frames<Analytic, true, false>;
	}

	// start receives the first position at which the kernel can run (the end of
	// a protected attack). Null means this cohort always uses the general kernel.
	VectorKernel select_vector_kernel(const RenderCohort& cohort, double& start, uint32_t frames) noexcept
	{
		const auto& region = *cohort.region;
		if (!cohort.loop_dir_fwd || region.loop_mode == LoopMode::PingPong)
			return nullptr;

		const bool ramp = cohort.gain_ramp.active();
		const auto& phase = cohort.phase;

		if (cohort.filter.active())
		{
			if (phase.transformed_count == 0)
				return filtered_kernel<false>(region);

			if (phase.attack_window() || !phase.quadrature_left || !phase.quadrature_right)
				return nullptr;

			return filtered_kernel<true>(region);
		}

		if (cohort.filter.remaining != 0)
			return nullptr;

		if (phase.transformed_count == 0)
			return phase.coherent_count() == 1 ? layout_kernel<VectorSource::Coherent>(region, frames, ramp)
				: layout_kernel<VectorSource::CoherentSum>(region, frames, ramp);
		if (phase.multiplicity == 1 && phase.singleton_valid)
		{
			const auto& single = phase.singleton;
			if (single.kind != PhaseVoiceState::Kind::Analytic ||
				!single.quadrature_left || !single.quadrature_right)
				return nullptr;

			start = single.protected_frames();
			return layout_kernel<VectorSource::AnalyticSingle>(region, frames, ramp);
		}

		if (!phase.quadrature_left || !phase.quadrature_right)
			return nullptr;

		start = phase.protected_frames();
		return layout_kernel<VectorSource::AnalyticSum>(region, frames, ramp);
	}
#endif

	void render_range(SynthEngine& owner, float* out, uint32_t frames,
		uint32_t begin, uint32_t end, RetiredList* retired) noexcept
	{
		// Tiny event intervals must not pay for SIMD eligibility or setup.
		if (frames == 1)
			render_range_impl<false, true>(owner, out, frames, begin, end, retired);
		else if (frames >= 4)
			render_range_impl<true>(owner, out, frames, begin, end, retired);
		else
			render_range_impl<false>(owner, out, frames, begin, end, retired);
	}

	bool can_pair_filtered(const RenderCohort& first, const RenderCohort& second) const noexcept
	{
		const auto& ra = *first.region;
		const auto& rb = *second.region;
		if (ra.channels != 2 || !ra.pcm_right || rb.channels != 2 || !rb.pcm_right)
			return false;

		if (!first.filter.active() || !second.filter.active() ||
			first.filter.remaining != 0 || second.filter.remaining != 0 ||
			first.gain_ramp.active() || second.gain_ramp.active())
			return false;

		if (!first.loop_dir_fwd || !second.loop_dir_fwd ||
			ra.loop_mode == LoopMode::PingPong || rb.loop_mode == LoopMode::PingPong)
			return false;

		const bool analytic_a = first.phase.transformed_count != 0;
		const bool analytic_b = second.phase.transformed_count != 0;
		if (analytic_a != analytic_b)
			return false;

		if (analytic_a &&
			(first.phase.attack_window() || second.phase.attack_window() ||
				!first.phase.quadrature_left || !first.phase.quadrature_right ||
				!second.phase.quadrature_left || !second.phase.quadrature_right))
			return false;

		return true;
	}

	template<bool Vectorize, bool SingleFrame = false>
	void render_range_impl(SynthEngine& owner, float* out, uint32_t frames,
		uint32_t begin, uint32_t end, RetiredList* retired) noexcept
	{
		for (uint32_t index = begin; index < end; ++index)
		{
			auto& slot = cohorts[index];
			auto& voice = slot.cohort;
			if (!slot.occupied || !voice.region)
				continue;

			if constexpr (Vectorize)
			{
				if (!SingleFrame && use_avx2 && frames >= 4 && index + 1 < end)
				{
					auto& next = cohorts[index + 1];
					if (next.occupied && next.cohort.region &&
						can_pair_filtered(voice, next.cohort))
					{
						auto& first = voice;
						auto& second = next.cohort;
						const auto& ra = *first.region;
						const auto& rb = *second.region;
						const bool looping_a = ra.loop_mode == LoopMode::Forward ||
							ra.loop_mode == LoopMode::PingPong ||
							(ra.loop_mode == LoopMode::Sustain && first.stage != CohortStage::Release);
						const bool looping_b = rb.loop_mode == LoopMode::Forward ||
							rb.loop_mode == LoopMode::PingPong ||
							(rb.loop_mode == LoopMode::Sustain && second.stage != CohortStage::Release);
						const bool valid_loop_a = looping_a && ra.loop_start < ra.loop_end &&
							ra.loop_end <= ra.pcm_len && ra.loop_end - ra.loop_start >= 2;
						const bool valid_loop_b = looping_b && rb.loop_start < rb.loop_end &&
							rb.loop_end <= rb.pcm_len && rb.loop_end - rb.loop_start >= 2;
						const double increment_a = first.base_inc *
							owner.channels_[first.channel].pitch_bend_ratio;
						const double increment_b = second.base_inc *
							owner.channels_[second.channel].pitch_bend_ratio;
						const float amplitude_a = owner.channel_amplitude(first.channel);
						const float amplitude_b = owner.channel_amplitude(second.channel);
						const uint32_t processed = detail::avx2_filtered_pair(owner, first, second,
							out, frames, increment_a, valid_loop_a, amplitude_a,
							increment_b, valid_loop_b, amplitude_b,
							first.phase.transformed_count != 0);
						if (processed < frames)
						{
							const bool first_alive = render_voice<Vectorize>(owner, first,
								out + static_cast<size_t>(processed) * 2, frames - processed,
								increment_a, amplitude_a);
							const bool second_alive = render_voice<Vectorize>(owner, second,
								out + static_cast<size_t>(processed) * 2, frames - processed,
								increment_b, amplitude_b);
							if (!first_alive)
							{
								if (retired)
									retired->push_back(index);
								else
									retire_cohort(index);
							}

							if (!second_alive)
							{
								if (retired)
									retired->push_back(index + 1);
								else
									retire_cohort(index + 1);
							}
						}

						++index;
						continue;
					}
				}
			}

			const double increment = voice.base_inc * owner.channels_[voice.channel].pitch_bend_ratio;
			if (render_voice<Vectorize, SingleFrame>(owner, voice, out, frames, increment,
				owner.channel_amplitude(voice.channel)))
				continue;

			if (retired)
				retired->push_back(index);
			else
				retire_cohort(index);
		}
	}

	template<bool Vectorize, bool SingleFrame = false>
	bool render_voice(SynthEngine& owner, RenderCohort& cohort, float* out, uint32_t frames,
		double increment, float amplitude) noexcept
	{
		if constexpr (SingleFrame) frames = 1;
		const SampleRegion& region = *cohort.region;
		const bool looping = region.loop_mode == LoopMode::Forward ||
			region.loop_mode == LoopMode::PingPong ||
			(region.loop_mode == LoopMode::Sustain && cohort.stage != CohortStage::Release);
		const bool valid_loop = looping && region.loop_start < region.loop_end &&
			region.loop_end <= region.pcm_len && region.loop_end - region.loop_start >= 2;
		const bool coherent_phase = cohort.phase.transformed_count == 0;
		const double coherent_count = static_cast<double>(cohort.phase.coherent_count());

		// Ping-pong playback, protected attacks, and loop/sample boundaries
		// use the general kernel.
#if defined(_M_X64) || defined(__SSE2__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
		VectorKernel vector_kernel = nullptr;
		double vector_start = 0.0;
		if constexpr (Vectorize)
			vector_kernel = select_vector_kernel(cohort, vector_start, frames);
#endif
		for (uint32_t frame = 0; frame < frames; ++frame)
		{
#if defined(_M_X64) || defined(__SSE2__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
			if (vector_kernel && frames - frame >= 4 && cohort.pos >= vector_start)
			{
				frame += vector_kernel(owner, cohort, out + static_cast<size_t>(frame) * 2,
					frames - frame, increment, valid_loop, amplitude);
				if (frame == frames)
					break;
			}
#endif
			if (cohort.pos < 0.0 || cohort.pos >= region.pcm_len)
				return false;

			const float envelope = advance_envelope(owner.sample_rate_, cohort);
			if (cohort.stage == CohortStage::Off)
				return false;

			const uint32_t index0 = static_cast<uint32_t>(cohort.pos);
			uint32_t index1 = (std::min)(index0 + 1, region.pcm_len - 1);
			if (valid_loop && cohort.loop_dir_fwd && index1 >= region.loop_end)
				index1 = region.loop_start;

			const float fraction = static_cast<float>(cohort.pos - index0);
			const size_t offset0 = region.pcm_right ? index0 :
				static_cast<size_t>(index0) * region.channels;
			const size_t offset1 = region.pcm_right ? index1 :
				static_cast<size_t>(index1) * region.channels;
			const float original_l0 = pcm_to_float(region.pcm[offset0]);
			const float original_l1 = pcm_to_float(region.pcm[offset1]);
			const float original_r0 = region.channels == 2 ? pcm_to_float(region.pcm_right ?
				region.pcm_right[index0] : region.pcm[offset0 + 1]) : original_l0;
			const float original_r1 = region.channels == 2 ? pcm_to_float(region.pcm_right ?
				region.pcm_right[index1] : region.pcm[offset1 + 1]) : original_l1;
			float filtered_l;
			float filtered_r;

			if (cohort.filter.active())
			{
				const auto filtered = cohort.phase.filtered_sample({original_l0, original_r0},
					{original_l1, original_r1}, index0, index1, fraction, envelope, cohort.filter);
				filtered_l = filtered[0];
				filtered_r = filtered[1];
			}
			else
			{
				const float source_l0 = coherent_phase
					? static_cast<float>(static_cast<double>(original_l0) * coherent_count)
					: cohort.phase.sample(original_l0, index0, false);
				const float source_l1 = coherent_phase
					? static_cast<float>(static_cast<double>(original_l1) * coherent_count)
					: cohort.phase.sample(original_l1, index1, false);
				const float sample_l = source_l0 + (source_l1 - source_l0) * fraction;
				float sample_r = sample_l;

				if (region.channels == 2)
				{
					const float source_r0 = coherent_phase
						? static_cast<float>(static_cast<double>(original_r0) * coherent_count)
						: cohort.phase.sample(original_r0, index0, true);
					const float source_r1 = coherent_phase
						? static_cast<float>(static_cast<double>(original_r1) * coherent_count)
						: cohort.phase.sample(original_r1, index1, true);
					sample_r = source_r0 + (source_r1 - source_r0) * fraction;
				}

				filtered_l = sample_l * envelope;
				filtered_r = sample_r * envelope;
			}

			cohort.filter.advance();

			if (cohort.gain_ramp.active())
			{
				out[static_cast<size_t>(frame) * 2] += filtered_l * cohort.gain_ramp.current[0];
				out[static_cast<size_t>(frame) * 2 + 1] += filtered_r * cohort.gain_ramp.current[1];
				cohort.gain_ramp.advance();
			}
			else
			{
				out[static_cast<size_t>(frame) * 2] += filtered_l * cohort.gain_l * amplitude;
				out[static_cast<size_t>(frame) * 2 + 1] += filtered_r * cohort.gain_r * amplitude;
			}

			cohort.pos += cohort.loop_dir_fwd ? increment : -increment;
			if (valid_loop && (region.loop_mode == LoopMode::Forward ||
				region.loop_mode == LoopMode::Sustain) && cohort.pos >= region.loop_end)
			{
				const double length = region.loop_end - region.loop_start;
				cohort.pos = region.loop_start + std::fmod(cohort.pos - region.loop_start, length);
			}
			else if (valid_loop && region.loop_mode == LoopMode::PingPong)
			{
				const double start = region.loop_start;
				const double span = static_cast<double>(region.loop_end - 1) - start;
				const double period = span * 2.0;
				double phase = std::fmod(cohort.pos - start, period);
				if (phase < 0.0)
					phase += period;

				cohort.loop_dir_fwd = phase <= span;
				cohort.pos = start + (cohort.loop_dir_fwd ? phase : period - phase);
			}
			else if (!valid_loop && cohort.pos >= region.pcm_len)
				return false;
		}

		return true;
	}

	bool render_parallel(SynthEngine& owner, float* out, uint32_t frames) noexcept
	{
		if (!parallel_render ||
			active_cohort_count < ParallelRenderState::minimum_chunk_slots * 2)
			return false;

		const uint64_t work = static_cast<uint64_t>(active_cohort_count) * frames;
		if (work < ParallelRenderState::work_per_participant)
			return false;

		auto& state = *parallel_render;
		const size_t samples = static_cast<size_t>(frames) * 2;

		try
		{
			state.prepare_buffers(cohorts.size(), samples);
		}
		catch (...)
		{
			return false;
		}

		state.owner = &owner;
		state.frames = frames;

		// Short event intervals wake only as many workers as they can keep busy.
		const size_t participants = static_cast<size_t>((std::min)({
			uint64_t{state.lanes()}, uint64_t{state.chunk_count},
			(std::max)(uint64_t{2}, work / ParallelRenderState::work_per_participant)}));
		run_workers(state, participants);

		std::fill(out, out + samples, 0.0f);

		for (size_t chunk = 0; chunk < state.chunk_count; ++chunk)
			if (state.chunks[chunk].mixed)
				add_mix_buffer(out, state.audio.data() + chunk * state.stride, samples);

		for (size_t chunk = 0; chunk < state.chunk_count; ++chunk)
		{
			const uint32_t* retired = state.retired.data() + state.chunk_begin(chunk);

			for (uint32_t index = 0; index < state.chunks[chunk].retired; ++index)
				retire_cohort(retired[index]);
		}

		++shard_stats.parallel_render_calls;
		shard_stats.parallel_rendered_frames += frames;
		return true;
	}

	void render_audio(SynthEngine& owner, float* out, uint32_t frames) noexcept
	{
		// Gain and filter caches belong to the producer. Finish setup before
		// publishing slot ranges to render workers.
		for (uint8_t channel = 0; channel < 16; ++channel)
			materialize_channel(owner, channel);

		for (auto& candidates : onset_candidates)
			candidates.reset();

		flush_stolen_voices(owner);

		if (!render_parallel(owner, out, frames))
		{
			std::fill(out, out + static_cast<size_t>(frames) * 2, 0.0f);
			render_range(owner, out, frames, 0, static_cast<uint32_t>(cohorts.size()), nullptr);
		}

		render_steal_fades(out, frames);
	}

	void reserve_playback(SynthEngine& owner, uint32_t maximum_block_frames, size_t region_count)
	{
		// Reserve, do not resize: unused slots must not affect iteration/stealing order.
		const size_t capacity = maximum_cohorts;
		if (capacity != 0)
			reserve_steal_fades(owner);

		cohorts.reserve(capacity);
		steal_info.reserve(capacity);

		for (auto& stack : stack_storage)
		{
			stack.batches.reserve(capacity / note_stacks.size());
			stack.links.reserve(capacity / note_stacks.size());
		}

		for (auto& candidates : onset_candidates)
			candidates.reserve(capacity / onset_candidates.size());

		matching_regions_scratch.reserve(region_count);
		if (parallel_render)
			parallel_render->prepare_buffers(capacity, size_t{maximum_block_frames} * 2);
	}

	void clear() noexcept
	{
		pending_fades.clear();

		for (auto& fade : steal_fades)
		{
			std::fill(fade.audio.begin(), fade.audio.end(), 0.0f);
			fade.first = 0;
			fade.remaining = 0;
		}

		cohorts.clear();
		steal_info.clear();
		first_free = invalid_index;
		channel_heads.fill(invalid_index);
		steal_cursors.fill(invalid_index);
		note_heads.fill(invalid_index);
		reset_note_stacks();

		for (auto& candidates : onset_candidates)
			candidates.reset();

		region_matches.clear();
		init_bank = nullptr;
		init_all_regions = false;
		region_channel_init.clear();
		region_envelopes.clear();
		steal_release_coefficient = 0.0f;
		steal_release_sample_rate = 0;
		next_serial = 1;
		shard_stats = {};
		active_logical = 0;
		active_cohort_count = 0;
		active_cohorts_by_channel.fill(0);
		deferred_by_channel.fill(0);
	}
};

// Key shards have independent note stacks and cannot borrow each other's slots.
// A finite ceiling needs one pool for admission, channel reserves and stealing.
// Its mixer still distributes voice ranges and stolen tails across workers.
struct CohortEngineState
{
	struct Shard
	{
		std::unique_ptr<CohortShardState> state;
		std::vector<NoteRun> queue;
		std::vector<float> audio;
	};

	enum Phase : uint64_t { Idle, Requested, Running, Done };
	static constexpr uint64_t epoch_step = 4;
	static constexpr uint64_t stop = (std::numeric_limits<uint64_t>::max)();
	static constexpr uint64_t parallel_dispatch_min_messages = 8;
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
	struct alignas(64) Signal
	{
		std::atomic<uint64_t> state{0};
		std::atomic<uint8_t> parked{0};
	};

	alignas(64) std::atomic<uint8_t> owner_waiting{0};
	std::array<Signal, 64> signals;
#ifdef _MSC_VER
#pragma warning(pop)
#endif
	std::vector<std::jthread> workers;
	std::vector<Shard> shards;
	std::array<uint8_t, 16 * 128> key_shard{};
	SynthEngine* job_owner = nullptr;
	uint32_t job_frames = 0;
	bool job_render = false;
	uint64_t epoch = 0;
	size_t requested_threads = 1;
	size_t maximum_cohorts = 0;
	bool parallel_dispatch_requested = false;
	uint64_t pending_messages = 0;

	CohortEngineState()
	{
		rebuild_shards(1);
	}

	~CohortEngineState()
	{
		stop_workers();
	}

	CohortEngineState(const CohortEngineState&) = delete;
	CohortEngineState& operator=(const CohortEngineState&) = delete;

	size_t desired_shard_count() const noexcept
	{
		return parallel_dispatch_enabled() ? requested_threads : 1;
	}

	void stop_workers() noexcept
	{
		for (size_t lane = 1; lane < shards.size() && lane < signals.size(); ++lane)
		{
			signals[lane].state.store(stop, std::memory_order_release);
			signals[lane].state.notify_one();
		}

		workers.clear();
	}

	void rebuild_shards(size_t count) noexcept
	{
		stop_workers();
		shards.clear();
		pending_messages = 0;
		shards.resize(count);

		for (auto& shard : shards)
		{
			shard.state = std::make_unique<CohortShardState>();
			shard.state->maximum_cohorts = maximum_cohorts;
			shard.state->set_render_threads(count == 1 ? requested_threads : 1);
		}

		for (uint32_t key = 0; key < key_shard.size(); ++key)
		{
			uint32_t hash = key * 0x9e3779b1u;
			hash ^= hash >> 16;
			key_shard[key] = static_cast<uint8_t>(hash % count);
		}

		start_workers();
	}

	void start_workers() noexcept
	{
		if (shards.size() <= 1)
			return;

		epoch = 0;
		owner_waiting.store(0, std::memory_order_relaxed);

		for (size_t lane = 1; lane < shards.size() && lane < signals.size(); ++lane)
		{
			signals[lane].state.store(0, std::memory_order_relaxed);
			signals[lane].parked.store(0, std::memory_order_relaxed);
		}

		try
		{
			workers.reserve(shards.size() - 1);

			for (size_t lane = 1; lane < shards.size(); ++lane)
			{
				workers.emplace_back([this, lane] { worker_loop(lane); });
			}
		}
		catch (...)
		{
			stop_workers();
		}
	}

	void worker_loop(size_t lane) noexcept
	{
		auto& signal = signals[lane];
		uint64_t observed = signal.state.load(std::memory_order_acquire);

		for (;;)
		{
			if (observed == stop)
				return;

			while ((observed & 3) != Phase::Requested)
			{
				uint64_t current = observed;

				for (unsigned spin = 0; spin < 4096 && current == observed; ++spin)
				{
					current = signal.state.load(std::memory_order_acquire);

					if (current == observed)
					{
#if defined(_M_X64) || defined(__SSE2__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
						_mm_pause();
#endif
					}
				}

				if (current != observed)
				{
					observed = current;
					if (observed == stop)
						return;

					continue;
				}

				signal.parked.store(1, std::memory_order_seq_cst);

				for (;;)
				{
					observed = signal.state.load(std::memory_order_seq_cst);
					if (observed != current || observed == stop)
						break;

					signal.state.wait(current, std::memory_order_seq_cst);
				}

				signal.parked.store(0, std::memory_order_seq_cst);
				if (observed == stop)
					return;
			}

			const uint64_t job_epoch = observed - Phase::Requested;
			if (!signal.state.compare_exchange_strong(observed, job_epoch + Phase::Running,
				std::memory_order_acq_rel, std::memory_order_acquire))
			{
				observed = signal.state.load(std::memory_order_acquire);
				continue;
			}

			run_lane(lane);
			observed = job_epoch + Phase::Done;
			signal.state.store(observed, std::memory_order_seq_cst);
			if (owner_waiting.load(std::memory_order_seq_cst))
				signal.state.notify_one();
		}
	}

	void apply_run(Shard& shard, SynthEngine& owner, const NoteRun& run) noexcept
	{
		const uint8_t status = static_cast<uint8_t>(run.message & 0xff);
		const uint8_t channel = status & 0x0f;
		const uint8_t note = static_cast<uint8_t>((run.message >> 8) & 0x7f);
		const uint8_t velocity = static_cast<uint8_t>((run.message >> 16) & 0x7f);

		try
		{
			if ((status & 0xf0) == 0x90 && velocity != 0)
				shard.state->note_on_batch(owner, channel, note, velocity, run.count,
					run.count > 1, run.onset_identity, true);
			else
				shard.state->note_off_batch(owner, channel, note, run.count);
		}
		catch (...)
		{
		}
	}

	void run_lane(size_t lane) noexcept
	{
		auto& shard = shards[lane];

		try
		{
			if (job_render)
			{
				shard.state->render_audio(*job_owner, shard.audio.data(), job_frames);
				return;
			}

			for (const auto& run : shard.queue)
				apply_run(shard, *job_owner, run);
		}
		catch (...)
		{
		}
	}

	void wait_workers(const std::array<bool, 64>& active) noexcept
	{
		for (size_t lane = 1; lane < shards.size() && lane < active.size(); ++lane)
		{
			if (!active[lane])
				continue;

			auto& signal = signals[lane].state;
			const uint64_t done = epoch + Phase::Done;
			uint64_t observed = signal.load(std::memory_order_acquire);
			if (observed == done)
				continue;

			bool completed = false;

			for (unsigned spin = 0; spin < 4096; ++spin)
			{
				observed = signal.load(std::memory_order_acquire);

				if (observed == done)
				{
					completed = true;
					break;
				}
#if defined(_M_X64) || defined(__SSE2__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
				_mm_pause();
#endif
			}

			if (!completed)
			{
				owner_waiting.store(1, std::memory_order_seq_cst);

				while ((observed = signal.load(std::memory_order_seq_cst)) != done)
					signal.wait(observed, std::memory_order_seq_cst);

				owner_waiting.store(0, std::memory_order_seq_cst);
			}
		}
	}

	void merge_stats(SynthEngine& owner) noexcept
	{
		auto& out = owner.stats_;

		for (auto& shard : shards)
		{
			auto& in = shard.state->shard_stats;
			out.started_voices += in.started_voices;
			out.stolen_voices += in.stolen_voices;
			out.logical_voices_started += in.logical_voices_started;
			out.cohorts_created += in.cohorts_created;
			out.logical_voices_merged += in.logical_voices_merged;
			out.cohort_splits += in.cohort_splits;
			out.cohort_merges += in.cohort_merges;
			out.cohort_capacity_steals += in.cohort_capacity_steals;
			out.channel_scoped_steals += in.channel_scoped_steals;
			out.channel_reserve_steals += in.channel_reserve_steals;
			out.global_fallback_steals += in.global_fallback_steals;
			out.steal_searches += in.steal_searches;
			out.steal_candidate_visits += in.steal_candidate_visits;
			out.parallel_render_calls += in.parallel_render_calls;
			out.parallel_rendered_frames += in.parallel_rendered_frames;
			out.peak_active_voices = (std::max)(out.peak_active_voices, in.peak_active_voices);
			out.peak_active_logical_voices = (std::max)(out.peak_active_logical_voices,
				in.peak_active_logical_voices);
			out.peak_active_cohorts = (std::max)(out.peak_active_cohorts, in.peak_active_cohorts);
			out.maximum_steal_probe = (std::max)(out.maximum_steal_probe, in.maximum_steal_probe);
			out.maximum_cohort_multiplicity = (std::max)(out.maximum_cohort_multiplicity,
				in.maximum_cohort_multiplicity);
			in = {};
		}

		const uint64_t onset_cohorts = out.logical_voices_started - out.logical_voices_merged;
		out.average_cohort_multiplicity = onset_cohorts == 0 ? 0.0 :
			static_cast<double>(out.logical_voices_started) / static_cast<double>(onset_cohorts);
	}

	size_t shard_index(uint8_t channel, uint8_t note) const noexcept
	{
		if (channel < 16 && note < 128)
			return key_shard[(uint32_t{channel} << 7) | note];

		return 0;
	}

	void configure(size_t max_cohorts) noexcept
	{
		maximum_cohorts = max_cohorts;
		rebuild_shards(desired_shard_count());
	}

	void set_render_threads(size_t threads) noexcept
	{
		requested_threads = std::clamp(threads, size_t{1}, size_t{64});
		const size_t desired = desired_shard_count();
		if (shards.size() != desired)
			rebuild_shards(desired);
		else if (desired == 1)
			shards[0].state->set_render_threads(requested_threads);
	}

	void set_parallel_dispatch(bool enabled) noexcept
	{
		if (parallel_dispatch_requested == enabled)
			return;

		parallel_dispatch_requested = enabled;
		const size_t desired = desired_shard_count();
		if (shards.size() != desired)
			rebuild_shards(desired);
	}

	bool parallel_dispatch_enabled() const noexcept
	{
		return parallel_dispatch_requested && maximum_cohorts == 0;
	}

	bool have_workers() const noexcept
	{
		return shards.size() > 1 && !workers.empty();
	}

	size_t render_threads() const noexcept
	{
		if (shards.empty())
			return 1;

		if (shards.size() > 1)
			return shards.size();

		return shards[0].state->render_threads();
	}

	void reserve_playback(SynthEngine& owner, uint32_t maximum_block_frames, size_t region_count)
	{
		const size_t samples = static_cast<size_t>(maximum_block_frames) * 2;

		for (auto& shard : shards)
		{
			shard.state->reserve_playback(owner, maximum_block_frames, region_count);

			try
			{
				if (shard.audio.size() < samples)
					shard.audio.resize(samples);
			}
			catch (...)
			{
			}
		}
	}

	void clear() noexcept
	{
		pending_messages = 0;

		for (auto& shard : shards)
		{
			shard.state->clear();
			shard.queue.clear();
		}
	}

	void note_on_batch(SynthEngine& owner, uint8_t channel, uint8_t note,
		uint8_t velocity, uint64_t count, bool midi_run) noexcept
	{
		if (shards.empty())
			return;

		const size_t lane = shard_index(channel, note);

		try
		{
			shards[lane].state->note_on_batch(owner, channel, note, velocity, count, midi_run);
		}
		catch (...)
		{
		}

		merge_stats(owner);
	}

	void note_off_batch(SynthEngine& owner, uint8_t channel, uint8_t note,
		uint64_t count) noexcept
	{
		if (shards.empty())
			return;

		const size_t lane = shard_index(channel, note);

		try
		{
			shards[lane].state->note_off_batch(owner, channel, note, count);
		}
		catch (...)
		{
		}

		merge_stats(owner);
	}

	void enqueue_note_run(SynthEngine& owner, const NoteRun& run) noexcept
	{
		if (shards.empty() || run.count == 0)
			return;

		const uint8_t status = static_cast<uint8_t>(run.message & 0xff);
		const uint8_t channel = status & 0x0f;
		const uint8_t note = static_cast<uint8_t>((run.message >> 8) & 0x7f);
		const size_t lane = shard_index(channel, note);

		try
		{
			shards[lane].queue.push_back(run);
			pending_messages += run.count;
		}
		catch (...)
		{
			flush_note_dispatch(owner);
			apply_run(shards[lane], owner, run);
			merge_stats(owner);
		}
	}

	void flush_note_dispatch(SynthEngine& owner) noexcept
	{
		if (shards.empty() || pending_messages == 0)
			return;

		bool any = false;

		for (const auto& shard : shards)
			if (!shard.queue.empty())
			{
				any = true;
				break;
			}
		if (!any)
		{
			pending_messages = 0;
			return;
		}

		const bool use_workers = have_workers() &&
			pending_messages >= parallel_dispatch_min_messages;
		if (!use_workers)
		{
			for (auto& shard : shards)
			{
				for (const auto& run : shard.queue)
					apply_run(shard, owner, run);

				shard.queue.clear();
			}

			pending_messages = 0;
			merge_stats(owner);
			return;
		}

		job_owner = &owner;
		job_frames = 0;
		job_render = false;
		epoch += epoch_step;
		std::array<bool, 64> active{};

		for (size_t lane = 1; lane < shards.size(); ++lane)
		{
			if (shards[lane].queue.empty())
				continue;

			active[lane] = true;
			auto& signal = signals[lane];
			signal.state.store(epoch + Phase::Requested, std::memory_order_seq_cst);
			if (signal.parked.load(std::memory_order_seq_cst))
				signal.state.notify_one();
		}

		if (!shards[0].queue.empty())
			run_lane(0);

		wait_workers(active);
		job_owner = nullptr;

		for (auto& shard : shards)
			shard.queue.clear();

		pending_messages = 0;
		merge_stats(owner);
	}

	void render_audio(SynthEngine& owner, float* out, uint32_t frames) noexcept
	{
		if (shards.empty() || !out)
			return;

		if (shards.size() == 1)
		{
			shards[0].state->render_audio(owner, out, frames);
			merge_stats(owner);
			owner.stats_.rendered_frames += frames;
			return;
		}

		const size_t samples = static_cast<size_t>(frames) * 2;
		bool ready = true;

		for (auto& shard : shards)
		{
			try
			{
				if (shard.audio.size() < samples)
					shard.audio.resize(samples);
			}
			catch (...)
			{
				ready = false;
			}
		}

		if (!ready)
		{
			for (auto& shard : shards)
				shard.queue.clear();

			return;
		}

		job_owner = &owner;
		job_frames = frames;
		job_render = true;

		if (!have_workers())
		{
			for (size_t lane = 0; lane < shards.size(); ++lane)
				run_lane(lane);
		}
		else
		{
			epoch += epoch_step;
			std::array<bool, 64> active{};

			for (size_t lane = 1; lane < shards.size(); ++lane)
			{
				active[lane] = true;
				auto& signal = signals[lane];
				signal.state.store(epoch + Phase::Requested, std::memory_order_seq_cst);
				if (signal.parked.load(std::memory_order_seq_cst))
					signal.state.notify_one();
			}

			run_lane(0);
			wait_workers(active);
		}

		job_owner = nullptr;
		job_render = false;
		std::fill(out, out + samples, 0.0f);

		for (auto& shard : shards)
			add_mix_buffer(out, shard.audio.data(), samples);

		merge_stats(owner);
		owner.stats_.rendered_frames += frames;
		++owner.stats_.parallel_render_calls;
		owner.stats_.parallel_rendered_frames += frames;
	}

	void release_sustained(SynthEngine& owner, uint8_t channel) noexcept
	{
		for (auto& shard : shards)
			try
			{
				shard.state->release_sustained(owner, channel);
			}
			catch (...)
			{
			}
		merge_stats(owner);
	}

	void all_notes_off(SynthEngine& owner, uint8_t channel) noexcept
	{
		for (auto& shard : shards)
			try
			{
				shard.state->all_notes_off(owner, channel);
			}
			catch (...)
			{
			}
		merge_stats(owner);
	}

	void all_sound_off(uint8_t channel) noexcept
	{
		for (auto& shard : shards)
			shard.state->all_sound_off(channel);
	}

	void update_channel_gains(SynthEngine& owner, uint8_t channel, float previous_amplitude,
		bool pan_changed) noexcept
	{
		for (auto& shard : shards)
			shard.state->update_channel_gains(owner, channel, previous_amplitude, pan_changed);

		merge_stats(owner);
	}

	void update_channel_filters(SynthEngine& owner, uint8_t channel) noexcept
	{
		for (auto& shard : shards)
			shard.state->update_channel_filters(owner, channel);

		merge_stats(owner);
	}

	void update_channel_releases(SynthEngine& owner, uint8_t channel) noexcept
	{
		for (auto& shard : shards)
			shard.state->update_channel_releases(owner, channel);

		merge_stats(owner);
	}

	void invalidate_onset_merges(uint8_t channel) noexcept
	{
		if (channel >= 16)
			return;

		for (auto& shard : shards)
			shard.state->onset_candidates[channel].reset();
	}

	void invalidate_all_onset_merges() noexcept
	{
		for (auto& shard : shards)
			for (auto& candidates : shard.state->onset_candidates)
				candidates.reset();
	}

	void prepare_control_change(SynthEngine& owner, uint8_t channel,
		uint8_t controller) noexcept
	{
		if (channel >= 16)
			return;

		invalidate_onset_merges(channel);

		// Capture the old pan, filter and release before changing their controls.
		const bool materialize = controller == 10 || controller == 42 || controller == 71 ||
			controller == 72 || controller == 74 || controller == 121;
		const bool sustain_reset = controller == 121 && owner.channels_[channel].sustain_pedal;

		for (auto& shard : shards)
		{
			auto& state = *shard.state;
			if (materialize)
				state.materialize_channel(owner, channel);

			// CC121 resets the amplitude and releases sustained notes before the gain
			// ramps are updated. A split during that release can already need a victim.
			if (sustain_reset)
				for (uint32_t index = state.channel_heads[channel]; index != invalid_index;
					index = state.steal_info[index].next)
					state.steal_info[index].invalidate();
		}
	}

	size_t active_logical_voices() const noexcept
	{
		uint64_t total = 0;

		for (const auto& shard : shards)
		{
			const uint64_t value = shard.state->active_logical;
			if (value > (std::numeric_limits<uint64_t>::max)() - total)
				total = (std::numeric_limits<uint64_t>::max)();
			else
				total += value;
		}

		return static_cast<size_t>((std::min)(total,
			static_cast<uint64_t>((std::numeric_limits<size_t>::max)())));
	}

	size_t active_cohorts() const noexcept
	{
		size_t total = 0;

		for (const auto& shard : shards)
			total += shard.state->active_cohort_count;

		return total;
	}

	bool has_active_audio() const noexcept
	{
		for (const auto& shard : shards)
		{
			if (shard.state->active_cohort_count != 0)
				return true;

			if (std::any_of(shard.state->steal_fades.begin(), shard.state->steal_fades.end(),
				[](const auto& fade) -> bool { return fade.remaining != 0; }))
				return true;
		}

		return false;
	}
};

CohortEngine::CohortEngine() : state_(std::make_unique<CohortEngineState>()) {}

CohortEngine::~CohortEngine() = default;
CohortEngine::CohortEngine(CohortEngine&&) noexcept = default;
CohortEngine& CohortEngine::operator=(CohortEngine&&) noexcept = default;

void CohortEngine::configure(SynthEngine& owner, size_t maximum_cohorts) noexcept
{
	(void)owner;
	if (state_)
		state_->configure(maximum_cohorts);
}

void CohortEngine::set_render_threads(size_t threads) noexcept
{
	if (state_)
		state_->set_render_threads(threads);
}

void CohortEngine::set_parallel_dispatch(bool enabled) noexcept
{
	if (state_)
		state_->set_parallel_dispatch(enabled);
}

bool CohortEngine::parallel_dispatch() const noexcept
{
	return state_ && state_->parallel_dispatch_enabled();
}

void CohortEngine::reserve_playback(SynthEngine& owner, uint32_t maximum_block_frames, size_t region_count)
{
	if (state_)
		state_->reserve_playback(owner, maximum_block_frames, region_count);
}

size_t CohortEngine::render_threads() const noexcept
{
	return state_ ? state_->render_threads() : 1;
}

void CohortEngine::clear(SynthEngine& owner) noexcept
{
	(void)owner;
	if (state_)
		state_->clear();
}

void CohortEngine::enqueue_note_run(SynthEngine& owner, const NoteRun& run) noexcept
{
	if (state_)
		state_->enqueue_note_run(owner, run);
}

void CohortEngine::flush_note_dispatch(SynthEngine& owner) noexcept
{
	if (state_)
		state_->flush_note_dispatch(owner);
}

void CohortEngine::note_on_batch(SynthEngine& owner, uint8_t channel, uint8_t note,
	uint8_t velocity, uint64_t count, bool midi_run) noexcept
{
	if (state_)
		state_->note_on_batch(owner, channel, note, velocity, count, midi_run);
}

void CohortEngine::note_off_batch(SynthEngine& owner, uint8_t channel, uint8_t note,
	uint64_t count) noexcept
{
	if (state_)
		state_->note_off_batch(owner, channel, note, count);
}

void CohortEngine::release_sustained(SynthEngine& owner, uint8_t channel) noexcept
{
	if (state_)
		state_->release_sustained(owner, channel);
}

void CohortEngine::all_notes_off(SynthEngine& owner, uint8_t channel) noexcept
{
	if (state_)
		state_->all_notes_off(owner, channel);
}

void CohortEngine::all_sound_off(SynthEngine&, uint8_t channel) noexcept
{
	if (state_)
		state_->all_sound_off(channel);
}

void CohortEngine::update_channel_gains(SynthEngine& owner, uint8_t channel,
	float previous_amplitude, bool pan_changed) noexcept
{
	if (state_)
		state_->update_channel_gains(owner, channel, previous_amplitude, pan_changed);
}

void CohortEngine::update_channel_filters(SynthEngine& owner, uint8_t channel) noexcept
{
	if (state_)
		state_->update_channel_filters(owner, channel);
}

void CohortEngine::update_channel_releases(SynthEngine& owner, uint8_t channel) noexcept
{
	if (state_)
		state_->update_channel_releases(owner, channel);
}

void CohortEngine::invalidate_onset_merges(uint8_t channel) noexcept
{
	if (state_)
		state_->invalidate_onset_merges(channel);
}

void CohortEngine::prepare_control_change(SynthEngine& owner, uint8_t channel,
	uint8_t controller) noexcept
{
	if (state_)
		state_->prepare_control_change(owner, channel, controller);
}

void CohortEngine::invalidate_all_onset_merges() noexcept
{
	if (state_)
		state_->invalidate_all_onset_merges();
}

void CohortEngine::render_audio(SynthEngine& owner, float* out, uint32_t frames) noexcept
{
	if (state_)
		state_->render_audio(owner, out, frames);
}

size_t CohortEngine::active_logical_voices() const noexcept
{
	return state_ ? state_->active_logical_voices() : 0;
}

size_t CohortEngine::active_cohorts() const noexcept
{
	return state_ ? state_->active_cohorts() : 0;
}

auto CohortEngine::has_active_audio() const noexcept -> bool
{
	return state_ && state_->has_active_audio();
}

} // namespace safsyn
