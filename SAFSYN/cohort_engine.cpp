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
uint64_t wait_for_change(std::atomic<uint64_t>& value, uint64_t previous) noexcept
{
	for (unsigned spin = 0; spin < 256; ++spin)
	{
		const uint64_t current = value.load(std::memory_order_acquire);
		if (current != previous) return current;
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

struct OnsetKey
{
	const SampleRegion* region = nullptr;
	uint8_t note = 0;
	uint8_t velocity = 0;

	bool operator==(const OnsetKey&) const noexcept = default;
};

struct OnsetKeyHash
{
	size_t operator()(const OnsetKey& key) const noexcept
	{
		const size_t region = reinterpret_cast<size_t>(key.region) / alignof(SampleRegion);
		return region * size_t{0x85ebca77} + size_t{key.note} * 0x9e3779b1u + key.velocity;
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

	void invalidate() noexcept { level_frame = (std::numeric_limits<uint64_t>::max)(); }
};

struct LogicalRegionLink
{
	StableHandle cohort;
	size_t region_id = 0;
};

struct LogicalBatch
{
	uint8_t channel = 0;
	uint8_t note = 0;
	uint8_t velocity = 0;
	uint64_t first_serial = 0;
	uint64_t held = 0;
	uint64_t sustained = 0;
	uint64_t onset_identity = 0;
	// Stack entries only append or leave from the back. Restore this prefix
	// after releasing a newer batch instead of revisiting its sustained gap.
	size_t previous_search_end = 0;
	bool one_shot_blocking = false;
	bool one_shot_release_applied = false;
	bool one_shot_release_pending = false;
	bool bounded_run = false;
	std::vector<LogicalRegionLink> links;
};

struct LogicalSlot
{
	LogicalBatch batch;
	uint32_t generation = 1;
	bool occupied = false;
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

	RegionMatchCache() noexcept { channel_presets.fill(unknown); }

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

struct CohortEngineState
{
	// Read the diagnostic override once, before any render workers are started.
	const bool use_avx2 = !std::getenv("SAFSYN_DISABLE_AVX2") && detail::avx2_available();
	// Retirements found while rendering a slot range, applied later by the owner.
	struct RetiredList
	{
		uint32_t* indices = nullptr;
		uint32_t count = 0;

		void push_back(uint32_t index) noexcept { indices[count++] = index; }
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

		size_t lanes() const noexcept { return workers.size() + 1; }

		size_t chunk_begin(size_t chunk) const noexcept
		{
			return slot_count * chunk / chunk_count;
		}

		// One spare cache line between chunk buffers keeps their writers apart.
		static size_t stride_for(size_t samples) noexcept
		{
			return (samples + 15) / 16 * 16 + 16;
		}

		size_t chunks_for(size_t slots, size_t samples) const noexcept
		{
			const size_t affordable = (std::max)(lanes(), maximum_audio_samples / stride_for(samples));
			return (std::max)(size_t{1}, (std::min)({lanes() * chunks_per_lane,
				slots / minimum_chunk_slots, affordable}));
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
	std::vector<uint32_t> free_cohorts;
	std::vector<StealInfo> steal_info;
	std::vector<LogicalSlot> logical_batches;
	std::vector<uint32_t> free_logical_batches;
	std::array<std::vector<StableHandle>, 16 * 128> note_stacks;
	// Sustained batches remain in note_stacks until pedal-up, but have no held
	// notes for a later note-off to match. Remember the unsearched prefix so a
	// burst of note-offs does not repeatedly scan that growing sustained suffix.
	std::array<size_t, 16 * 128> note_search_ends{};
	std::array<std::unordered_map<OnsetKey, StableHandle, OnsetKeyHash>, 16> onset_candidates;
	uint64_t active_logical = 0;
	size_t active_cohort_count = 0;
	std::array<size_t, 16> active_cohorts_by_channel{};
	std::array<size_t, 16> deferred_by_channel{};
	std::array<uint32_t, 16> channel_heads{};
	std::array<uint32_t, 16> steal_cursors{};
	std::array<uint32_t, 16 * 128> note_heads{};
	size_t maximum_cohorts = 0;
	struct StealFade
	{
		std::vector<float> audio;
		uint32_t first = 0;
		uint32_t remaining = 0;

		// Keep the unread samples contiguous. Move them only when another steal
		// needs the full fade window starting at the current audio frame.
		void rewind_for_steal() noexcept
		{
			if (first == 0) return;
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
	std::vector<LogicalRegionLink> links_scratch;

	CohortEngineState() noexcept
	{
		channel_heads.fill(invalid_index);
		steal_cursors.fill(invalid_index);
		note_heads.fill(invalid_index);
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

	LogicalSlot* resolve_logical(StableHandle handle) noexcept
	{
		if (!handle.valid() || handle.index >= logical_batches.size())
			return nullptr;
		auto& slot = logical_batches[handle.index];
		return slot.occupied && slot.generation == handle.generation ? &slot : nullptr;
	}

	void update_peaks(SynthEngine& owner) noexcept
	{
		const size_t logical = static_cast<size_t>((std::min)(active_logical,
			static_cast<uint64_t>((std::numeric_limits<size_t>::max)())));
		owner.stats_.peak_active_logical_voices = (std::max)(
			owner.stats_.peak_active_logical_voices, logical);
		owner.stats_.peak_active_voices = (std::max)(owner.stats_.peak_active_voices, logical);
		owner.stats_.peak_active_cohorts = (std::max)(
			owner.stats_.peak_active_cohorts, active_cohort_count);
	}

	void update_average_multiplicity(SynthEngine& owner) noexcept
	{
		const uint64_t onset_cohorts = owner.stats_.logical_voices_started -
			owner.stats_.logical_voices_merged;
		owner.stats_.average_cohort_multiplicity = onset_cohorts == 0 ? 0.0 :
			static_cast<double>(owner.stats_.logical_voices_started) / onset_cohorts;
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
		slot.channel_previous = invalid_index;
		next = invalid_index;
		slot.note_previous = invalid_index;
		slot.note_next = invalid_index;
	}

	void retire_cohort(SynthEngine& owner, uint32_t index, bool logical_ends) noexcept
	{
		auto& slot = cohorts[index];
		if (!slot.occupied)
			return;

		if (logical_ends)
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
		free_cohorts.push_back(index);
		(void)owner;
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
		for (auto& fade : steal_fades) fade.audio.resize(samples);
		if (parallel_render) reserve_parallel_fades(*parallel_render, samples);
	}

	// Capture the release at the instant of the steal so later MIDI controls
	// can change immediately and the logical slot can be reused.
	void fade_out_stolen(SynthEngine& owner, uint32_t index)
	{
		auto& cohort = cohorts[index].cohort;
		if (cohort.birth_frame == owner.stats_.rendered_frames)
		{
			retire_cohort(owner, index, true);
			return;
		}

		const size_t batch_limit = (std::min)(fade_batch_size, maximum_cohorts);
		if (steal_fades.back().audio.empty() || (parallel_render && pending_fades.capacity() < batch_limit))
			reserve_steal_fades(owner);
		if (!begin_release(owner, cohort, static_cast<float>(steal_fade_seconds), false))
		{
			retire_cohort(owner, index, true);
			return;
		}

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
		retire_cohort(owner, index, true);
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
			if (count == 0) continue;
			add_mix_buffer(out, fade.audio.data() + size_t{fade.first} * 2, size_t{count} * 2);
			fade.first += count;
			fade.remaining -= count;
		}
	}

	struct StealCandidate
	{
		uint32_t index = invalid_index;
		enum class Scope : uint8_t { Channel, Reserve, Global } scope = Scope::Global;
	};

	StealCandidate steal_candidate(SynthEngine& owner, uint8_t request_channel,
		uint8_t request_note) noexcept
	{
		const size_t channel_reserve = maximum_cohorts / active_cohorts_by_channel.size();
		uint8_t victim_channel = request_channel;
		auto scope = StealCandidate::Scope::Global;
		if (active_cohorts_by_channel[request_channel] != 0 &&
			active_cohorts_by_channel[request_channel] >= channel_reserve)
			scope = StealCandidate::Scope::Channel;
		else if (active_cohorts_by_channel[request_channel] < channel_reserve)
		{
			size_t largest_excess = 0;
			for (uint8_t channel = 0; channel < active_cohorts_by_channel.size(); ++channel)
			{
				const size_t count = active_cohorts_by_channel[channel];
				const size_t excess = count > channel_reserve ? count - channel_reserve : 0;
				if (excess > largest_excess)
				{
					largest_excess = excess;
					victim_channel = channel;
				}
			}
			if (largest_excess != 0)
				scope = StealCandidate::Scope::Reserve;
		}

		if (scope == StealCandidate::Scope::Global)
		{
			size_t largest_count = 0;
			for (uint8_t channel = 0; channel < active_cohorts_by_channel.size(); ++channel)
				if (active_cohorts_by_channel[channel] > largest_count)
				{
					largest_count = active_cohorts_by_channel[channel];
					victim_channel = channel;
				}
		}

		const uint32_t head = channel_heads[victim_channel];
		if (head == invalid_index)
			return {};
		constexpr size_t probe_limit = 32;
		const size_t probe_count = (std::min)(probe_limit,
			active_cohorts_by_channel[victim_channel]);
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
		owner.stats_.steal_candidate_visits += probe_count;
		owner.stats_.maximum_steal_probe = (std::max)(owner.stats_.maximum_steal_probe,
			static_cast<uint32_t>(probe_count));

		if (best_priority < 2 && victim_channel == request_channel)
		{
			for (uint16_t distance = 1; distance < 128; ++distance)
			{
				const uint8_t note = static_cast<uint8_t>((request_note + distance) & 0x7f);
				const uint32_t representative = note_heads[note_index(victim_channel, note)];
				if (representative != invalid_index)
				{
					best = representative;
					++owner.stats_.steal_candidate_visits;
					owner.stats_.maximum_steal_probe = (std::max)(
						owner.stats_.maximum_steal_probe,
						static_cast<uint32_t>(probe_count + 1));
					break;
				}
			}
		}
		++owner.stats_.steal_searches;
		return {best, scope};
	}

	uint32_t acquire_slot(SynthEngine& owner, uint8_t channel, uint8_t note)
	{
		if (maximum_cohorts != 0 && active_cohort_count >= maximum_cohorts)
		{
			const StealCandidate victim = steal_candidate(owner, channel, note);
			if (victim.index != invalid_index)
			{
				owner.stats_.stolen_voices += cohorts[victim.index].cohort.phase.multiplicity;
				++owner.stats_.cohort_capacity_steals;
				switch (victim.scope)
				{
				case StealCandidate::Scope::Channel:
					++owner.stats_.channel_scoped_steals;
					break;
				case StealCandidate::Scope::Reserve:
					++owner.stats_.channel_reserve_steals;
					break;
				case StealCandidate::Scope::Global:
					++owner.stats_.global_fallback_steals;
					break;
				}
				fade_out_stolen(owner, victim.index);
			}
		}
		if (free_cohorts.empty())
		{
			if (cohorts.size() >= invalid_index)
				return invalid_index;
			// Grow by slab to amortize vector reallocation. New slots are pushed
			// onto the free list in reverse order so popping from the back yields
			// ascending indices, preserving the same slot ordering as push_back.
			static constexpr uint32_t slab_size = 256;
			const uint32_t base = static_cast<uint32_t>(cohorts.size());
			const size_t new_size = (std::min)(size_t{base} + slab_size, size_t{invalid_index});
			cohorts.resize(new_size);
			steal_info.resize(new_size);
			for (size_t i = new_size; i-- > base; )
				free_cohorts.push_back(static_cast<uint32_t>(i));
		}
		const uint32_t index = free_cohorts.back();
		free_cohorts.pop_back();
		auto& slot = cohorts[index];
		if (++slot.generation == 0)
			++slot.generation;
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
		++owner.stats_.cohorts_created;
		if (starts_logical_voices)
			active_logical += count;
		owner.stats_.maximum_cohort_multiplicity = (std::max)(
			owner.stats_.maximum_cohort_multiplicity, count);
		update_peaks(owner);
		return {index, slot.generation};
	}

	// A retired slot keeps its link storage, so a recycled slot copies the new
	// links without allocating. Nothing leaves the free list if a copy fails.
	StableHandle allocate_logical(LogicalBatch batch, const std::vector<LogicalRegionLink>& links)
	{
		uint32_t index = invalid_index;
		if (!free_logical_batches.empty())
		{
			index = free_logical_batches.back();
			auto& slot = logical_batches[index];
			slot.batch.links.assign(links.begin(), links.end());
			batch.links = std::move(slot.batch.links);
			free_logical_batches.pop_back();
			if (++slot.generation == 0)
				++slot.generation;
		}
		else
		{
			if (logical_batches.size() >= invalid_index)
				return {};
			static constexpr uint32_t slab_size = 256;
			const uint32_t base = static_cast<uint32_t>(logical_batches.size());
			const size_t new_size = (std::min)(size_t{base} + slab_size, size_t{invalid_index});
			logical_batches.resize(new_size);
			for (size_t i = new_size; i-- > base; )
				free_logical_batches.push_back(static_cast<uint32_t>(i));
			index = free_logical_batches.back();
			free_logical_batches.pop_back();
			batch.links = links;
		}
		auto& slot = logical_batches[index];
		slot.batch = std::move(batch);
		slot.occupied = true;
		return {index, slot.generation};
	}

	void retire_logical(StableHandle handle) noexcept
	{
		auto* slot = resolve_logical(handle);
		if (!slot)
			return;
		slot->occupied = false;
		auto storage = std::move(slot->batch.links);
		storage.clear();
		slot->batch = {};
		slot->batch.links = std::move(storage);
		free_logical_batches.push_back(handle.index);
	}

	void begin_envelope(SynthEngine& owner, RenderCohort& cohort) noexcept
	{
		cohort.env = 0.0f;
		cohort.hold_samples_left = static_cast<uint32_t>(std::max(0.0,
			std::round(static_cast<double>(cohort.region->hold) * owner.sample_rate_)));
		if (cohort.region->attack > 0.0f)
		{
			cohort.stage = CohortStage::Attack;
			cohort.env_inc = 1.0f / (cohort.region->attack * owner.sample_rate_);
		}
		else if (cohort.hold_samples_left > 0)
		{
			cohort.stage = CohortStage::Hold;
			cohort.env = 1.0f;
		}
		else if (cohort.region->decay > 0.0f && cohort.region->sustain < 1.0f)
		{
			cohort.stage = CohortStage::Decay;
			cohort.env = 1.0f;
			cohort.env_inc = (cohort.region->sustain - 1.0f) /
				(cohort.region->decay * owner.sample_rate_);
		}
		else
		{
			cohort.stage = CohortStage::Sustain;
			cohort.env = cohort.region->sustain;
		}
	}

	// A note-off during the attack lets the attack reach full level before the
	// release starts, as BASSMIDI does. Otherwise a note shorter than its attack
	// comes out quiet, and one released on its first frame is silent. Chokes and
	// steals do not finish the attack.
	bool begin_release(SynthEngine& owner, RenderCohort& cohort,
		float seconds_override = -1.0f, bool finish_attack = false) noexcept
	{
		const float seconds = seconds_override >= 0.0f
			? seconds_override : owner.release_seconds(*cohort.region, cohort.channel);
		const bool attacking = finish_attack && cohort.stage == CohortStage::Attack;
		if (seconds <= 0.0f || (cohort.env <= 0.0f && !attacking))
			return false;
		cohort.stage = CohortStage::Release;
		cohort.release_frame = owner.stats_.rendered_frames;
		cohort.release_coefficient = owner.release_coefficient(seconds);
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
			aggregate.add(PhaseVoiceState{}, count);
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
		owner.compute_gains(*cohort.region, cohort.channel, cohort.velocity, cohort.gain_l, cohort.gain_r);
		cohort.filter.set(owner.filter_coefficients(*cohort.region, cohort.channel), true);
		begin_envelope(owner, cohort);
	}

	void materialize(SynthEngine& owner, uint32_t index) noexcept
	{
		auto& slot = cohorts[index];
		auto& cohort = slot.cohort;
		auto& info = steal_info[index];
		initialize_voice(owner, cohort);
		cohort.phase.coherent_count = cohort.phase.multiplicity;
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

	void release_range(SynthEngine& owner, LogicalBatch& batch, uint64_t first_serial,
		uint64_t count)
	{
		// Releasing the first of several copies may need a new slot and steal
		// another voice. Only subsequent copies can join that release directly.
		if (batch.bounded_run && count > 1)
		{
			release_layers(owner, batch, first_serial, 1);
			++first_serial;
			--count;
		}
		release_layers(owner, batch, first_serial, count);
	}

	void release_layers(SynthEngine& owner, LogicalBatch& batch, uint64_t first_serial,
		uint64_t count)
	{
		for (const auto& link : batch.links)
		{
			auto* source_slot = resolve(link.cohort);
			if (!source_slot)
				continue;
			auto& source = source_slot->cohort;
			if (!source.region || source.region->loop_mode == LoopMode::OneShot ||
				source.stage == CohortStage::Release)
				continue;
			if (source_slot->deferred)
			{
				const uint32_t index = link.cohort.index;
				if (count == source.phase.multiplicity)
				{
					// A whole release would retire this slot and immediately pop it
					// back. Preserve the new handle and list order without building DSP.
					if (owner.release_seconds(*source.region, source.channel) <= 0.0f)
					{
						retire_cohort(owner, index, true);
						continue;
					}
					unlink_cohort(index);
					if (++source_slot->generation == 0)
						++source_slot->generation;
					source.stage = steal_info[index].stage = CohortStage::Release;
					link_cohort(index);
					++owner.stats_.cohorts_created;
					continue;
				}
				materialize(owner, index);
			}
			PhaseAggregate contribution = make_phase_aggregate(owner, *source.region,
				link.region_id, first_serial, count, batch.channel, batch.note, batch.onset_identity, false);
			contribution.inherit_filter_history(source.phase);
			RenderCohort released = source;
			released.phase = contribution;
			released.release_target = {};
			released.release_target_frame = 0;
			source.phase.subtract(contribution);
			steal_info[link.cohort.index].invalidate();
			const bool source_remains = source.phase.multiplicity != 0;
			const StableHandle cached_release_target = source.release_target;
			const bool cached_release_same_frame =
				source.release_target_frame == owner.stats_.rendered_frames;
			if (!begin_release(owner, released, -1.0f, true))
			{
				active_logical -= contribution.multiplicity;
				if (!source_remains)
					retire_cohort(owner, link.cohort.index, false);
				continue;
			}
			if (!source_remains)
				retire_cohort(owner, link.cohort.index, false);

			CohortSlot* target_slot = nullptr;
			if (cached_release_same_frame)
				target_slot = resolve(cached_release_target);
			if (target_slot && target_slot->cohort.stage == CohortStage::Release)
			{
				target_slot->cohort.phase.add(contribution);
				steal_info[cached_release_target.index].invalidate();
				owner.stats_.maximum_cohort_multiplicity = (std::max)(
					owner.stats_.maximum_cohort_multiplicity,
					target_slot->cohort.phase.multiplicity);
				owner.stats_.cohort_merges += batch.bounded_run ? count : 1;
				if (batch.bounded_run)
					owner.stats_.cohort_splits += count - 1;
			}
			else
			{
				const uint32_t index = acquire_slot(owner, released.channel, released.note);
				if (index == invalid_index)
					continue;
				cohorts[index].cohort = std::move(released);
				const StableHandle target = activate_slot(owner, index, count, false);
				if (target.valid() && source_remains)
				{
					if (auto* fresh_source = resolve(link.cohort))
					{
						fresh_source->cohort.release_target = target;
						fresh_source->cohort.release_target_frame = owner.stats_.rendered_frames;
					}
				}
			}
			if (source_remains)
				++owner.stats_.cohort_splits;
		}
	}

	void cleanup_stack(std::vector<StableHandle>& stack) noexcept
	{
		while (!stack.empty() && !resolve_logical(stack.back()))
			stack.pop_back();
	}

	void refresh_one_shot_batch(StableHandle handle) noexcept
	{
		auto* slot = resolve_logical(handle);
		if (!slot || !slot->batch.one_shot_blocking)
			return;
		auto& batch = slot->batch;
		for (const auto& link : batch.links)
			if (auto* cohort = resolve(link.cohort);
				cohort && cohort->cohort.region &&
				cohort->cohort.region->loop_mode == LoopMode::OneShot)
				return;
		batch.one_shot_blocking = false;
		if (batch.one_shot_release_applied)
		{
			retire_logical(handle);
			return;
		}
		for (const auto& link : batch.links)
			if (auto* cohort = resolve(link.cohort);
				cohort && cohort->cohort.stage != CohortStage::Release)
				return;
		retire_logical(handle);
	}

	void start_batch(SynthEngine& owner, uint8_t channel, uint8_t note,
		uint8_t velocity, uint64_t count, std::span<const RegionMatch> regions,
		bool has_one_shot, bool midi_run)
	{
		const uint64_t first_serial = owner.next_serial_;
		owner.next_serial_ += count;
		LogicalBatch batch;
		batch.channel = channel;
		batch.note = note;
		batch.velocity = velocity;
		batch.first_serial = first_serial;
		batch.held = count;
		batch.onset_identity = owner.midi_tick_.value_or(owner.stats_.rendered_frames);
		batch.one_shot_blocking = has_one_shot;
		batch.bounded_run = midi_run && maximum_cohorts != 0;
		const bool allow_onset_merge = !batch.one_shot_blocking;
		const bool defer_attacks = maximum_cohorts != 0 && !has_one_shot &&
			owner.phase_settings().mode == PhaseMode::Coherent;
		auto& candidates = onset_candidates[channel];
		// The slot that receives the batch keeps its own link storage.
		auto& links = links_scratch;
		links.clear();
		links.reserve(regions.size());
		for (const RegionMatch& match : regions)
		{
			const size_t region_id = match.region_id;
			const SampleRegion* region = match.region;
			const OnsetKey key{region, note, velocity};
			StableHandle handle;
			auto candidate = allow_onset_merge ? candidates.try_emplace(key).first : candidates.end();
			if (candidate != candidates.end())
			{
				if (auto* candidate_slot = resolve(candidate->second);
					candidate_slot && candidate_slot->cohort.stage != CohortStage::Release &&
					candidate_slot->cohort.birth_frame == owner.stats_.rendered_frames)
				{
					auto& phase = candidate_slot->cohort.phase;
					if (candidate_slot->deferred)
						phase.multiplicity += count;
					else
					{
						phase.add(make_phase_aggregate(owner, *region, region_id,
							first_serial, count, channel, note, batch.onset_identity, true));
						steal_info[candidate->second.index].invalidate();
					}
					const auto multiplicity = phase.multiplicity;
					active_logical += count;
					handle = candidate->second;
					owner.stats_.logical_voices_merged += count;
					owner.stats_.cohort_merges += count;
					owner.stats_.maximum_cohort_multiplicity = (std::max)(
						owner.stats_.maximum_cohort_multiplicity, multiplicity);
					update_peaks(owner);
				}
			}
			if (handle.valid())
			{
				links.push_back({handle, region_id});
				owner.stats_.started_voices += count;
				owner.stats_.logical_voices_started += count;
				update_average_multiplicity(owner);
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
			handle = activate_slot(owner, index, count, true);
			if (handle.valid())
			{
				links.push_back({handle, region_id});
				if (candidate != candidates.end())
					candidate->second = handle;
			}
			owner.stats_.started_voices += count;
			owner.stats_.logical_voices_started += count;
			if (count > 1)
			{
				owner.stats_.logical_voices_merged += count - 1;
				owner.stats_.cohort_merges += count - 1;
			}
			update_average_multiplicity(owner);
		}
		if (!links.empty())
		{
			const size_t index = note_index(channel, note);
			batch.previous_search_end = (std::min)(note_search_ends[index], note_stacks[index].size());
			const StableHandle logical = allocate_logical(std::move(batch), links);
			if (logical.valid())
			{
				note_stacks[index].push_back(logical);
				note_search_ends[index] = note_stacks[index].size();
			}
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
				for (const auto id : *candidates) consider(id);
			else
				for (size_t id = 0; id < render_regions.size(); ++id) consider(id);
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

	void note_on_batch(SynthEngine& owner, uint8_t channel, uint8_t note,
		uint8_t velocity, uint64_t count, bool midi_run = false)
	{
		if (count == 0 || velocity == 0 || !owner.soundfont_ || channel >= 16 || note >= 128)
			return;
		bool has_exclusive = false;
		bool has_one_shot = false;
		const std::span<const RegionMatch> matches = matching_regions(owner, channel, note,
			velocity, has_exclusive, has_one_shot);
		if (matches.empty())
		{
			owner.next_serial_ += count;
			return;
		}
		// Layered onsets can steal each other, and analytic phase accumulation
		// depends on addition order. Keep these MIDI messages individual.
		if (count > 1 && (has_exclusive || has_one_shot || (midi_run &&
			(matches.size() != 1 || owner.phase_settings().mode != PhaseMode::Coherent))))
		{
			for (uint64_t index = 0; index < count; ++index)
				note_on_batch(owner, channel, note, velocity, 1);
			return;
		}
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
					retire_cohort(owner, index, true);
				else
					steal_info[index].stage = slot.cohort.stage;
			}
		}
		start_batch(owner, channel, note, velocity, count, matches, has_one_shot, midi_run);
	}

	void note_off_batch(SynthEngine& owner, uint8_t channel, uint8_t note, uint64_t count)
	{
		if (channel >= 16 || note >= 128 || count == 0)
			return;
		const size_t index = note_index(channel, note);
		auto& stack = note_stacks[index];
		auto& search_end = note_search_ends[index];
		while (count != 0)
		{
			cleanup_stack(stack);
			search_end = (std::min)(search_end, stack.size());
			StableHandle selected;
			LogicalSlot* logical = nullptr;
			while (search_end != 0)
			{
				const StableHandle handle = stack[search_end - 1];
				auto* candidate = resolve_logical(handle);
				if (candidate && candidate->batch.one_shot_blocking)
				{
					const size_t resume = candidate->batch.previous_search_end;
					refresh_one_shot_batch(handle);
					candidate = resolve_logical(handle);
					if (!candidate)
					{
						search_end = resume;
						continue;
					}
				}
				if (candidate && candidate->batch.held != 0)
				{
					selected = handle;
					logical = candidate;
					break;
				}
				search_end = candidate ? candidate->batch.previous_search_end : search_end - 1;
			}
			if (!logical)
				break;
			auto& batch = logical->batch;
			if (batch.one_shot_blocking)
			{
				if (!batch.one_shot_release_applied)
				{
					batch.one_shot_release_applied = true;
					if (owner.channels_[channel].sustain_pedal)
						batch.one_shot_release_pending = true;
					else
						release_range(owner, batch, batch.first_serial, 1);
				}
				break;
			}
			const uint64_t released = (std::min)(count, batch.held);
			const uint64_t first_serial = batch.first_serial + batch.held - released;
			batch.held -= released;
			if (owner.channels_[channel].sustain_pedal)
				batch.sustained += released;
			else
				release_range(owner, batch, first_serial, released);
			count -= released;
			if (batch.held == 0)
				search_end = batch.previous_search_end;
			if (batch.held == 0 && batch.sustained == 0)
				retire_logical(selected);
			cleanup_stack(stack);
		}
	}

	void release_sustained(SynthEngine& owner, uint8_t channel)
	{
		if (channel >= 16)
			return;
		for (uint16_t note = 0; note < 128; ++note)
		{
			auto& stack = note_stacks[note_index(channel, static_cast<uint8_t>(note))];
			for (const StableHandle handle : stack)
			{
				auto* slot = resolve_logical(handle);
				if (!slot)
					continue;
				auto& batch = slot->batch;
				if (batch.one_shot_release_pending)
				{
					release_range(owner, batch, batch.first_serial, 1);
					batch.one_shot_release_pending = false;
				}
				if (batch.sustained == 0)
					continue;
				const uint64_t first_serial = batch.first_serial + batch.held;
				release_range(owner, batch, first_serial, batch.sustained);
				batch.sustained = 0;
				if (batch.held == 0)
					retire_logical(handle);
			}
			cleanup_stack(stack);
		}
	}

	void all_notes_off(SynthEngine& owner, uint8_t channel)
	{
		if (channel >= 16)
			return;
		for (uint16_t note = 0; note < 128; ++note)
		{
			auto& stack = note_stacks[note_index(channel, static_cast<uint8_t>(note))];
			for (const StableHandle handle : stack)
			{
				auto* slot = resolve_logical(handle);
				if (!slot)
					continue;
				auto& batch = slot->batch;
				if (owner.channels_[channel].sustain_pedal)
				{
					batch.sustained += batch.held;
					batch.held = 0;
				}
				else
				{
					const uint64_t count = batch.held + batch.sustained;
					if (count != 0)
						release_range(owner, batch, batch.first_serial, count);
					batch.held = 0;
					batch.sustained = 0;
					retire_logical(handle);
				}
			}
			if (!owner.channels_[channel].sustain_pedal)
				stack.clear();
			note_search_ends[note_index(channel, static_cast<uint8_t>(note))] = 0;
		}
	}

	void all_sound_off(SynthEngine& owner, uint8_t channel)
	{
		if (channel >= 16)
			return;
		while (channel_heads[channel] != invalid_index)
			retire_cohort(owner, channel_heads[channel], true);
		std::erase_if(pending_fades, [channel](const FadeVoice& voice) {
			return voice.cohort.channel == channel;
		});
		steal_fades[channel].first = 0;
		std::fill(steal_fades[channel].audio.begin(), steal_fades[channel].audio.end(), 0.0f);
		steal_fades[channel].remaining = 0;
		for (uint32_t index = 0; index < logical_batches.size(); ++index)
			if (logical_batches[index].occupied &&
				logical_batches[index].batch.channel == channel)
				retire_logical({index, logical_batches[index].generation});
		for (uint16_t note = 0; note < 128; ++note)
		{
			const size_t index = note_index(channel, static_cast<uint8_t>(note));
			note_stacks[index].clear();
			note_search_ends[index] = 0;
		}
		onset_candidates[channel].clear();
	}

	void update_channel_gains(SynthEngine& owner, uint8_t channel, float previous_amplitude,
		bool pan_changed) noexcept
	{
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
				owner.compute_gains(*cohort.region, channel, cohort.velocity,
					cohort.gain_l, cohort.gain_r);
			}
			steal_info[index].invalidate();
			cohort.gain_ramp.set(from, {cohort.gain_l * amplitude, cohort.gain_r * amplitude}, frames);
		}
	}

	void update_channel_filters(SynthEngine& owner, uint8_t channel) noexcept
	{
		for (uint32_t index = channel_heads[channel]; index != invalid_index;
			index = steal_info[index].next)
		{
			auto& cohort = cohorts[index].cohort;
			if (cohort.filter.set(owner.filter_coefficients(*cohort.region, channel)))
				cohort.phase.clear_filter_history();
		}
	}

	void update_channel_releases(SynthEngine& owner, uint8_t channel) noexcept
	{
		for (uint32_t index = channel_heads[channel]; index != invalid_index;
			index = steal_info[index].next)
		{
			auto& cohort = cohorts[index].cohort;
			if (cohort.stage == CohortStage::Release && !cohort.release_override)
				cohort.release_coefficient = owner.release_coefficient(
					owner.release_seconds(*cohort.region, channel));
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
		// rendering_fades is constant for the entire block; branch once, not per chunk.
		if (state.rendering_fades)
		{
			for (;;)
			{
				const size_t chunk = state.next_chunk.fetch_add(1, std::memory_order_relaxed);
				if (chunk >= state.chunk_count)
					return;
				const uint32_t begin = static_cast<uint32_t>(state.chunk_begin(chunk));
				const uint32_t end = static_cast<uint32_t>(state.chunk_begin(chunk + 1));
				for (auto i = begin; i < end; ++i)
				{
					auto& voice = pending_fades[i];
					float* audio = state.audio.data() + i * samples;
					std::fill_n(audio, samples, 0.0f);
					render_voice<true>(*state.owner, voice.cohort, audio, state.frames,
						voice.increment, voice.amplitude);
				}
			}
		}
		for (;;)
		{
			const size_t chunk = state.next_chunk.fetch_add(1, std::memory_order_relaxed);
			if (chunk >= state.chunk_count)
				return;
			const uint32_t begin = static_cast<uint32_t>(state.chunk_begin(chunk));
			const uint32_t end = static_cast<uint32_t>(state.chunk_begin(chunk + 1));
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
	using VectorKernel = uint32_t (*)(SynthEngine&, RenderCohort&, float*, uint32_t,
		double, bool, float) noexcept;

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
		[[maybe_unused]] const __m128d count = _mm_set1_pd(static_cast<double>(phase.coherent_count));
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
			if (!(p0 >= 0.0 && p3 < end - 1.0 && p4 < end)) break;
			const uint32_t i0 = static_cast<uint32_t>(p0);
			const uint32_t i1 = static_cast<uint32_t>(p1);
			const uint32_t i2 = static_cast<uint32_t>(p2);
			const uint32_t i3 = static_cast<uint32_t>(p3);
			if constexpr (analytic)
				if (i0 < protect) break;
			// A gain ramp that ends inside these frames finishes on the scalar path.
			auto& gain_ramp = cohort.gain_ramp;
			if (gain_ramp.active() && gain_ramp.remaining < 4) break;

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
		const __m128d count = _mm_set1_pd(static_cast<double>(phase.coherent_count));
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
			return phase.coherent_count == 1 ? layout_kernel<VectorSource::Coherent>(region, frames, ramp)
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

	template<bool Vectorize, bool SingleFrame = false>
	void render_range_impl(SynthEngine& owner, float* out, uint32_t frames,
		uint32_t begin, uint32_t end, RetiredList* retired) noexcept
	{
		if constexpr (SingleFrame) frames = 1;
		for (uint32_t cohort_index = begin; cohort_index < end; ++cohort_index)
		{
			auto& slot = cohorts[cohort_index];
			if (!slot.occupied || !slot.cohort.region)
				continue;
			auto& cohort = slot.cohort;
			const SampleRegion& region = *cohort.region;
			const auto& channel = owner.channels_[cohort.channel];
			const double increment = cohort.base_inc * channel.pitch_bend_ratio;
			const float amplitude = channel.volume * channel.expression * owner.master_volume_;
			const bool looping = region.loop_mode == LoopMode::Forward ||
				region.loop_mode == LoopMode::PingPong ||
				(region.loop_mode == LoopMode::Sustain && cohort.stage != CohortStage::Release);
			const bool valid_loop = looping && region.loop_start < region.loop_end &&
				region.loop_end <= region.pcm_len && region.loop_end - region.loop_start >= 2;
			const bool coherent_phase = cohort.phase.transformed_count == 0;
			const double coherent_count = static_cast<double>(cohort.phase.coherent_count);
			// Ping-pong playback, protected attacks, and loop/sample boundaries
			// use the general kernel.
#if defined(_M_X64) || defined(__SSE2__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
			VectorKernel vector_kernel = nullptr;
			double vector_start = 0.0;
			if constexpr (Vectorize)
				vector_kernel = select_vector_kernel(cohort, vector_start, frames);
#endif
			for (uint32_t frame = 0; frame < frames && slot.occupied; ++frame)
			{
#if defined(_M_X64) || defined(__SSE2__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
				if (vector_kernel && frames - frame >= 4 && cohort.pos >= vector_start)
				{
					frame += vector_kernel(owner, cohort, out + static_cast<size_t>(frame) * 2,
						frames - frame, increment, valid_loop, amplitude);
					if (frame == frames) break;
				}
#endif
				if (cohort.pos < 0.0 || cohort.pos >= region.pcm_len)
				{
					if (retired)
						retired->push_back(cohort_index);
					else
						retire_cohort(owner, cohort_index, true);
					break;
				}
				const float envelope = advance_envelope(owner.sample_rate_, cohort);
				if (cohort.stage == CohortStage::Off)
				{
					if (retired)
						retired->push_back(cohort_index);
					else
						retire_cohort(owner, cohort_index, true);
					break;
				}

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
					if (phase < 0.0) phase += period;
					cohort.loop_dir_fwd = phase <= span;
					cohort.pos = start + (cohort.loop_dir_fwd ? phase : period - phase);
				}
				else if (!valid_loop && cohort.pos >= region.pcm_len)
				{
					if (retired)
						retired->push_back(cohort_index);
					else
						retire_cohort(owner, cohort_index, true);
					break;
				}
			}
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
		const double coherent_count = static_cast<double>(cohort.phase.coherent_count);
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
				if (frame == frames) break;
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
				if (phase < 0.0) phase += period;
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
		const size_t slot_count = cohorts.size();
		const size_t chunk_count = state.chunks_for(slot_count, samples);
		const size_t stride = ParallelRenderState::stride_for(samples);
		try
		{
			if (state.audio.size() < chunk_count * stride)
				state.audio.resize(chunk_count * stride);
			if (state.retired.size() < slot_count)
				state.retired.resize(slot_count);
			if (state.chunks.size() < chunk_count)
				state.chunks.resize(chunk_count);
		}
		catch (...)
		{
			return false;
		}

		state.owner = &owner;
		state.frames = frames;
		state.slot_count = slot_count;
		state.chunk_count = chunk_count;
		state.stride = stride;
		// Short event intervals wake only as many workers as they can keep busy.
		const size_t participants = static_cast<size_t>((std::min)({
			uint64_t{state.lanes()}, uint64_t{chunk_count},
			(std::max)(uint64_t{2}, work / ParallelRenderState::work_per_participant)}));
		run_workers(state, participants);

		std::fill(out, out + samples, 0.0f);
		for (size_t chunk = 0; chunk < chunk_count; ++chunk)
			if (state.chunks[chunk].mixed)
				add_mix_buffer(out, state.audio.data() + chunk * stride, samples);
		for (size_t chunk = 0; chunk < chunk_count; ++chunk)
		{
			const uint32_t* retired = state.retired.data() + state.chunk_begin(chunk);
			for (uint32_t index = 0; index < state.chunks[chunk].retired; ++index)
				if (cohorts[retired[index]].occupied)
					retire_cohort(owner, retired[index], true);
		}
		++owner.stats_.parallel_render_calls;
		owner.stats_.parallel_rendered_frames += frames;
		return true;
	}

	void render_audio(SynthEngine& owner, float* out, uint32_t frames) noexcept
	{
		// Gain and filter caches belong to the producer. Finish setup before
		// publishing slot ranges to render workers.
		for (uint8_t channel = 0; channel < 16; ++channel)
			materialize_channel(owner, channel);
		for (auto& candidates : onset_candidates) candidates.clear();
		flush_stolen_voices(owner);
		if (!render_parallel(owner, out, frames))
		{
			std::fill(out, out + static_cast<size_t>(frames) * 2, 0.0f);
			render_range(owner, out, frames, 0, static_cast<uint32_t>(cohorts.size()), nullptr);
		}
		render_steal_fades(out, frames);
		owner.stats_.rendered_frames += frames;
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
		free_cohorts.clear();
		channel_heads.fill(invalid_index);
		steal_cursors.fill(invalid_index);
		note_heads.fill(invalid_index);
		logical_batches.clear();
		free_logical_batches.clear();
		for (auto& stack : note_stacks)
			stack.clear();
		note_search_ends.fill(0);
		for (auto& candidates : onset_candidates) candidates.clear();
		region_matches.clear();
		active_logical = 0;
		active_cohort_count = 0;
		active_cohorts_by_channel.fill(0);
		deferred_by_channel.fill(0);
	}
};

CohortEngine::CohortEngine() : state_(std::make_unique<CohortEngineState>()) {}
CohortEngine::~CohortEngine() = default;
CohortEngine::CohortEngine(CohortEngine&&) noexcept = default;
CohortEngine& CohortEngine::operator=(CohortEngine&&) noexcept = default;

void CohortEngine::configure(SynthEngine& owner, size_t maximum_cohorts) noexcept
{
	if (!state_)
		return;
	state_->clear();
	state_->maximum_cohorts = maximum_cohorts;
	(void)owner;
}

void CohortEngine::set_render_threads(size_t threads) noexcept
{
	if (state_)
		state_->set_render_threads(threads);
}

void CohortEngine::reserve_playback(SynthEngine& owner, uint32_t maximum_block_frames, size_t region_count)
{
	if (!state_) return;
	auto& state = *state_;
	// Reserve, do not resize: unused slots must not affect iteration/stealing order.
	const size_t capacity = state.maximum_cohorts;
	if (capacity != 0) state.reserve_steal_fades(owner);
	state.cohorts.reserve(capacity);
	state.steal_info.reserve(capacity);
	state.free_cohorts.reserve(capacity);
	state.logical_batches.reserve(capacity);
	state.free_logical_batches.reserve(capacity);
	for (auto& candidates : state.onset_candidates)
		candidates.reserve(capacity / state.onset_candidates.size());
	state.matching_regions_scratch.reserve(region_count);
	if (state.parallel_render)
	{
		auto& parallel = *state.parallel_render;
		const size_t samples = static_cast<size_t>(maximum_block_frames) * 2;
		const size_t chunk_count = parallel.chunks_for(capacity, samples);
		const auto mixing_samples = chunk_count * CohortEngineState::ParallelRenderState::stride_for(samples);
		if (parallel.audio.size() < mixing_samples)
			parallel.audio.resize(mixing_samples);
		parallel.retired.resize(capacity);
		parallel.chunks.resize(chunk_count);
	}
}

size_t CohortEngine::render_threads() const noexcept
{
	return state_ ? state_->render_threads() : 1;
}

void CohortEngine::clear(SynthEngine& owner) noexcept
{
	if (state_)
		state_->clear();
	(void)owner;
}

void CohortEngine::note_on_batch(SynthEngine& owner, uint8_t channel, uint8_t note,
	uint8_t velocity, uint64_t count, bool midi_run) noexcept
{
	if (!state_)
		return;
	try { state_->note_on_batch(owner, channel, note, velocity, count, midi_run); }
	catch (...) {}
}

void CohortEngine::note_off_batch(SynthEngine& owner, uint8_t channel, uint8_t note,
	uint64_t count) noexcept
{
	if (!state_)
		return;
	try { state_->note_off_batch(owner, channel, note, count); }
	catch (...) {}
}

void CohortEngine::release_sustained(SynthEngine& owner, uint8_t channel) noexcept
{
	if (!state_)
		return;
	try { state_->release_sustained(owner, channel); }
	catch (...) {}
}

void CohortEngine::all_notes_off(SynthEngine& owner, uint8_t channel) noexcept
{
	if (!state_)
		return;
	try { state_->all_notes_off(owner, channel); }
	catch (...) {}
}

void CohortEngine::all_sound_off(SynthEngine& owner, uint8_t channel) noexcept
{
	if (!state_)
		return;
	try { state_->all_sound_off(owner, channel); }
	catch (...) {}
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
	if (state_ && channel < state_->onset_candidates.size())
		state_->onset_candidates[channel].clear();
}

void CohortEngine::prepare_control_change(SynthEngine& owner, uint8_t channel,
	uint8_t controller) noexcept
{
	if (!state_ || channel >= state_->channel_heads.size())
		return;
	invalidate_onset_merges(channel);
	// Capture the old pan, filter and release before changing their controls.
	if (controller == 10 || controller == 42 || controller == 71 ||
		controller == 72 || controller == 74 || controller == 121)
		state_->materialize_channel(owner, channel);
	// CC121 resets the amplitude and releases sustained notes before the gain
	// ramps are updated. A split during that release can already need a victim.
	if (controller == 121 && owner.channels_[channel].sustain_pedal)
		for (uint32_t index = state_->channel_heads[channel]; index != invalid_index;
			index = state_->steal_info[index].next)
			state_->steal_info[index].invalidate();
}

void CohortEngine::invalidate_all_onset_merges() noexcept
{
	if (state_)
		for (auto& candidates : state_->onset_candidates) candidates.clear();
}

void CohortEngine::render_audio(SynthEngine& owner, float* out, uint32_t frames) noexcept
{
	if (state_)
		state_->render_audio(owner, out, frames);
}

size_t CohortEngine::active_logical_voices() const noexcept
{
	return state_ ? static_cast<size_t>((std::min)(state_->active_logical,
		static_cast<uint64_t>((std::numeric_limits<size_t>::max)()))) : 0;
}

size_t CohortEngine::active_cohorts() const noexcept
{
	return state_ ? state_->active_cohort_count : 0;
}

auto CohortEngine::has_active_audio() const noexcept -> bool
{
	return this->state_ && (this->state_->active_cohort_count != 0 ||
		std::any_of(this->state_->steal_fades.begin(), this->state_->steal_fades.end(),
			[](const auto& fade) -> bool { return fade.remaining != 0; }));
}

} // namespace safsyn
