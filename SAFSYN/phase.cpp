#include "phase.h"

#include "core.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <complex>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace safsyn
{
namespace
{
using Complex = std::complex<double>;
constexpr double pi = 3.1415926535897932384626433832795;

struct PreparationCancelled {};

void check_cancel(const std::stop_token& stop, size_t iteration = 0)
{
	if ((iteration & 16383) == 0 && stop.stop_requested())
		throw PreparationCancelled{};
}

uint64_t splitmix64(uint64_t value) noexcept
{
	value += 0x9e3779b97f4a7c15ULL;
	value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
	value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
	return value ^ (value >> 31);
}

uint64_t hash_combine(uint64_t seed, uint64_t value) noexcept
{
	return splitmix64(seed ^ splitmix64(value + 0x9e3779b97f4a7c15ULL));
}

double unit_from_hash(uint64_t value) noexcept
{
	return static_cast<double>(value >> 11) * (1.0 / 9007199254740992.0);
}

size_t next_power_of_two(size_t value)
{
	size_t result = 1;

	while (result < value)
	{
		if (result > (std::numeric_limits<size_t>::max)() / 2)
			throw std::bad_alloc();

		result *= 2;
	}

	return result;
}

bool is_power_of_two(size_t value) noexcept
{
	return value != 0 && (value & (value - 1)) == 0;
}

void bit_reverse_permute(std::vector<Complex>& values, std::stop_token stop)
{
	const size_t n = values.size();

	if (n >= 262144)
	{
		// Split the index into three high bits, a middle, and three low bits.
		// Reversing it transposes an 8x8 tile while reversing each component.
		// Both sides of every swap stay in eight short spans instead of revisiting
		// distant cache lines for each individual sample in the ordinary pass.
		constexpr size_t tile = 8;
		size_t reversed[tile];

		for (size_t index = 0; index < tile; ++index)
		{
			size_t value = index, reverse = 0;

			for (unsigned bit = 0; bit < 3; ++bit)
			{
				reverse = reverse * 2 + (value & 1);
				value >>= 1;
			}

			reversed[index] = reverse;
		}

		const size_t stride = n / tile;
		const size_t middles = stride / tile;

		for (size_t middle = 0, reverse = 0; middle < middles; ++middle)
		{
			check_cancel(stop, middle * tile * tile);
			if (middle <= reverse)
				for (size_t high = 0; high < tile; ++high)
					for (size_t low = 0; low < tile; ++low)
					{
						const size_t first = high * stride + middle * tile + low;
						const size_t second = reversed[low] * stride + reverse * tile + reversed[high];
						if (middle != reverse || first < second)
							std::swap(values[first], values[second]);
					}
			if (middle + 1 != middles)
			{
				size_t bit = middles >> 1;

				for (; reverse & bit; bit >>= 1)
					reverse ^= bit;

				reverse ^= bit;
			}
		}

		return;
	}

	for (size_t i = 1, j = 0; i < n; ++i)
	{
		check_cancel(stop, i);
		size_t bit = n >> 1;

		for (; j & bit; bit >>= 1)
			j ^= bit;

		j ^= bit;
		if (i < j)
			std::swap(values[i], values[j]);
	}
}

void radix2_fft(std::vector<Complex>& values, bool inverse, std::stop_token stop)
{
	check_cancel(stop);
	const size_t n = values.size();
	bit_reverse_permute(values, stop);

	// Every group of a stage uses the same twiddle recurrence, so it is built
	// once per stage. Repeated multiplication (not per-index cos/sin) is the
	// reference arithmetic and keeps cached quadratures bit-identical.
	auto stage_twiddles = [inverse](Complex* table, size_t length) {
		const double angle = (inverse ? 2.0 : -2.0) * pi / static_cast<double>(length);
		const Complex step(std::cos(angle), std::sin(angle));
		Complex factor(1.0, 0.0);

		for (size_t offset = 0; offset < length / 2; ++offset)
		{
			table[offset] = factor;
			factor *= step;
		}
	};

	auto butterflies = [&](size_t start, size_t length, const Complex* twiddles) {
		const size_t half = length / 2;
		Complex* first = values.data() + start;
		Complex* second = first + half;

		// Keep cancellation outside the inner butterfly loop, but retain the
		// original maximum interval between cancellation checks.
		for (size_t chunk = 0; chunk < half; chunk += 16384)
		{
			check_cancel(stop, start + chunk);
			const size_t end = (std::min)(half, chunk + 16384);

			for (size_t offset = chunk; offset < end; ++offset)
			{
				const Complex even = first[offset];
				const Complex odd = second[offset] * twiddles[offset];
				first[offset] = even + odd;
				second[offset] = even - odd;
			}
		}
	};

	// Stages that fit in a cache-sized block run depth-first per block; each
	// butterfly still sees the same inputs, so results match stage order.
	constexpr size_t cache_block = size_t{1} << 14;
	const size_t block = (std::min)(n, cache_block);
	std::vector<Complex> block_twiddles(block > 1 ? block - 1 : 0);

	for (size_t length = 2; length <= block; length <<= 1)
		stage_twiddles(block_twiddles.data() + length / 2 - 1, length);

	for (size_t block_start = 0; block_start < n; block_start += block)
		for (size_t length = 2; length <= block; length <<= 1)
			for (size_t start = block_start; start < block_start + block; start += length)
				butterflies(start, length, block_twiddles.data() + length / 2 - 1);
	if (block < n)
	{
		std::vector<Complex> twiddles(n / 2);

		for (size_t length = block * 2; length <= n; length <<= 1)
		{
			stage_twiddles(twiddles.data(), length);

			for (size_t start = 0; start < n; start += length)
				butterflies(start, length, twiddles.data());
			if (length == n)
				break;
		}
	}

	if (inverse)
		for (Complex& value : values)
			value /= static_cast<double>(n);
}

// Bluestein chirp and transformed chirp filter for one non-power-of-two length.
// Loop bodies reuse one plan for the forward and inverse transform of every
// channel; the values equal those of a per-call construction.
struct BluesteinPlan
{
	std::vector<Complex> chirp; // (cos, sin) of pi * (i^2 mod 2n) / n
	std::vector<Complex> filter;

	BluesteinPlan(size_t n, std::stop_token stop)
	{
		if (n == 0 || is_power_of_two(n))
			return;

		const size_t convolution_size = next_power_of_two(n * 2 - 1);
		chirp.resize(n);
		filter.resize(convolution_size);

		for (size_t index = 0; index < n; ++index)
		{
			check_cancel(stop, index);
			const double i = static_cast<double>(index);
			const double angle = pi * std::fmod(i * i, 2.0 * static_cast<double>(n)) /
				static_cast<double>(n);
			chirp[index] = Complex(std::cos(angle), std::sin(angle));
			filter[index] = chirp[index];
			if (index != 0)
				filter[convolution_size - index] = chirp[index];
		}

		radix2_fft(filter, false, stop);
	}
};

std::vector<Complex> forward_fft_any(const std::vector<Complex>& input, const BluesteinPlan& plan,
	std::stop_token stop)
{
	check_cancel(stop);
	const size_t n = input.size();
	if (n == 0)
		return {};

	if (is_power_of_two(n))
	{
		auto result = input;
		radix2_fft(result, false, stop);
		return result;
	}

	std::vector<Complex> a(plan.filter.size());

	for (size_t index = 0; index < n; ++index)
		a[index] = input[index] * std::conj(plan.chirp[index]);

	radix2_fft(a, false, stop);

	for (size_t index = 0; index < a.size(); ++index)
		a[index] *= plan.filter[index];

	radix2_fft(a, true, stop);
	a.resize(n);

	for (size_t index = 0; index < n; ++index)
		a[index] *= std::conj(plan.chirp[index]);

	return a;
}

std::vector<Complex> inverse_fft_any(const std::vector<Complex>& input, const BluesteinPlan& plan,
	std::stop_token stop)
{
	check_cancel(stop);
	std::vector<Complex> conjugated(input.size());

	for (size_t index = 0; index < input.size(); ++index)
		conjugated[index] = std::conj(input[index]);

	auto result = forward_fft_any(conjugated, plan, stop);
	const double scale = input.empty() ? 1.0 : static_cast<double>(input.size());

	for (Complex& value : result)
		value = std::conj(value) / scale;

	return result;
}

std::vector<float> periodic_quadrature(const std::vector<double>& input, const BluesteinPlan& plan,
	std::stop_token stop)
{
	std::vector<Complex> complex_input(input.size());

	for (size_t index = 0; index < input.size(); ++index)
		complex_input[index] = Complex(input[index], 0.0);

	auto spectrum = forward_fft_any(complex_input, plan, stop);
	const size_t n = spectrum.size();

	for (size_t bin = 1; bin < (n + 1) / 2; ++bin)
		spectrum[bin] *= 2.0;

	for (size_t bin = n / 2 + 1; bin < n; ++bin)
		spectrum[bin] = Complex{};
	if (n % 2 != 0)
		for (size_t bin = (n + 1) / 2; bin < n; ++bin)
			spectrum[bin] = Complex{};

	auto analytic = inverse_fft_any(spectrum, plan, stop);
	std::vector<float> result(n);

	for (size_t index = 0; index < n; ++index)
		result[index] = static_cast<float>(analytic[index].imag());

	return result;
}

std::vector<float> padded_quadrature(const std::vector<double>& input, std::stop_token stop)
{
	check_cancel(stop);
	if (input.empty())
		return {};

	const size_t padded_size = next_power_of_two(input.size() * 2);
	std::vector<Complex> analytic(padded_size);

	for (size_t index = 0; index < input.size(); ++index)
		analytic[index] = Complex(input[index], 0.0);

	radix2_fft(analytic, false, stop);

	for (size_t bin = 1; bin < padded_size / 2; ++bin)
		analytic[bin] *= 2.0;

	for (size_t bin = padded_size / 2 + 1; bin < padded_size; ++bin)
		analytic[bin] = Complex{};

	radix2_fft(analytic, true, stop);
	std::vector<float> result(input.size());

	for (size_t index = 0; index < input.size(); ++index)
		result[index] = static_cast<float>(analytic[index].imag());

	return result;
}

double smoothstep(double value) noexcept
{
	value = std::clamp(value, 0.0, 1.0);
	return value * value * (3.0 - 2.0 * value);
}

void install_periodic_body(std::vector<float>& destination,
	const std::vector<float>& periodic, uint32_t loop_start, uint32_t sample_rate)
{
	if (periodic.empty() || loop_start + periodic.size() > destination.size())
		return;

	const size_t fade = (std::min)({static_cast<size_t>(loop_start), periodic.size() / 4,
		static_cast<size_t>(std::llround(sample_rate * 0.010))});
	for (size_t offset = 0; offset < fade; ++offset)
	{
		const size_t destination_index = loop_start - fade + offset;
		const size_t periodic_index = periodic.size() - fade + offset;
		const double blend = smoothstep(static_cast<double>(offset + 1) /
			static_cast<double>(fade + 1));
		destination[destination_index] = static_cast<float>(
			destination[destination_index] * (1.0 - blend) + periodic[periodic_index] * blend);
	}

	std::copy(periodic.begin(), periodic.end(), destination.begin() + loop_start);
}

float pcm_to_float(int16_t value) noexcept
{
	return static_cast<float>(value) / 32768.0f;
}

std::vector<double> read_channel(const SampleRegion& region, bool right)
{
	std::vector<double> result(region.pcm_len);

	for (uint32_t index = 0; index < region.pcm_len; ++index)
	{
		int16_t sample = 0;
		if (right && region.channels == 2)
			sample = region.pcm_right ? region.pcm_right[index] :
				region.pcm[static_cast<size_t>(index) * 2 + 1];
		else
			sample = region.pcm_right ? region.pcm[index] :
				region.pcm[static_cast<size_t>(index) * region.channels];
		result[index] = pcm_to_float(sample);
	}

	return result;
}

bool has_valid_loop(const SampleRegion& region) noexcept
{
	const bool looping = region.loop_mode == LoopMode::Forward ||
		region.loop_mode == LoopMode::Sustain || region.loop_mode == LoopMode::PingPong;
	return looping && region.loop_start < region.loop_end && region.loop_end <= region.pcm_len &&
		region.loop_end - region.loop_start >= 2;
}

bool same_settings(const PhaseSettings& left, const PhaseSettings& right) noexcept
{
	return left.mode == right.mode && left.strength == right.strength &&
		left.seed == right.seed && left.pool_size == right.pool_size &&
		left.continuous == right.continuous &&
		left.preserve_attack_ms == right.preserve_attack_ms;
}

struct ChannelQuadrature
{
	std::vector<float> quadrature;
	double original_energy = 0.0;
	double quadrature_energy = 0.0;
	double cross_energy = 0.0;
};

struct SampleQuadrature
{
	ChannelQuadrature left;
	ChannelQuadrature right;
};

// Pure function of the region's PCM and loop, safe to run on any thread.
ChannelQuadrature build_channel_quadrature(const SampleRegion& region, bool right,
	const BluesteinPlan& loop_plan, std::stop_token stop)
{
	ChannelQuadrature result;
	const auto original = read_channel(region, right);
	result.quadrature = padded_quadrature(original, stop);

	if (has_valid_loop(region))
	{
		const std::vector<double> loop(original.begin() + region.loop_start,
			original.begin() + region.loop_end);
		install_periodic_body(result.quadrature, periodic_quadrature(loop, loop_plan, stop),
			region.loop_start, region.sample_rate);
	}

	for (size_t index = 0; index < original.size(); ++index)
	{
		result.original_energy += original[index] * original[index];
		result.quadrature_energy += static_cast<double>(result.quadrature[index]) *
			result.quadrature[index];
		result.cross_energy += original[index] * result.quadrature[index];
	}

	return result;
}

SampleQuadrature build_sample_quadrature(const SampleRegion& region, std::stop_token stop)
{
	check_cancel(stop);
	const BluesteinPlan loop_plan(has_valid_loop(region) ?
		region.loop_end - region.loop_start : 0, stop);
	SampleQuadrature result;
	result.left = build_channel_quadrature(region, false, loop_plan, stop);
	if (region.channels == 2)
		result.right = build_channel_quadrature(region, true, loop_plan, stop);

	return result;
}

size_t automatic_preparation_threads() noexcept
{
	const unsigned hardware = std::thread::hardware_concurrency();
	return std::clamp<size_t>(hardware > 1 ? hardware - 1 : 1, 1, 8);
}

// ---- Persistent quadrature cache -------------------------------------------
//
// One file per unique-sample set, named by a digest of every sample's content
// key. Each record repeats its own key, so a file is only ever applied to the
// exact PCM, loop and rate that produced it. Files are written to a temporary
// name and renamed, so a crash leaves either the old file or none.

// Bump whenever build_sample_quadrature() arithmetic or the file layout changes;
// it is part of every content key, so old files simply stop matching.
constexpr uint64_t quadrature_cache_version = 1;
constexpr char quadrature_cache_magic[8] = {'S', 'A', 'F', 'P', 'H', 'Q', 'C', '1'};
constexpr const char* quadrature_cache_extension = ".safphase";

struct ContentKey
{
	uint64_t first = 0;
	uint64_t second = 0;
	bool operator==(const ContentKey&) const noexcept = default;
};

struct ContentKeyHash
{
	size_t operator()(const ContentKey& key) const noexcept
	{
		return static_cast<size_t>(key.first);
	}
};

// Two independently mixed 64-bit lanes. Not cryptographic; it only has to tell
// apart sample contents that are already known to share length and loop.
class ContentHasher
{
	uint64_t first_ = 0x243f6a8885a308d3ULL;
	uint64_t second_ = 0x13198a2e03707344ULL;

public:
	void add(uint64_t word) noexcept
	{
		first_ = std::rotl((first_ ^ word) * 0x9e3779b97f4a7c15ULL, 29);
		second_ = std::rotl((second_ + word) * 0xc2b2ae3d27d4eb4fULL, 31) ^ first_;
	}

	void add_bytes(const void* data, size_t size) noexcept
	{
		const auto* bytes = static_cast<const unsigned char*>(data);
		size_t offset = 0;

		for (; offset + 8 <= size; offset += 8)
		{
			uint64_t word;
			std::memcpy(&word, bytes + offset, 8);
			add(word);
		}

		uint64_t tail = 0;
		std::memcpy(&tail, bytes + offset, size - offset);
		add(tail);
		add(size);
	}

	ContentKey finish() const noexcept
	{
		return {splitmix64(first_ ^ std::rotl(second_, 17)),
			splitmix64(second_ + 0x9e3779b97f4a7c15ULL * first_)};
	}
};

// Covers exactly the inputs build_sample_quadrature() reads.
ContentKey sample_content_key(const SampleRegion& region) noexcept
{
	ContentHasher hasher;
	hasher.add(quadrature_cache_version);
	hasher.add(region.pcm_len);
	hasher.add(region.channels);
	hasher.add(region.sample_rate);
	const bool looped = has_valid_loop(region);
	hasher.add(looped ? (static_cast<uint64_t>(region.loop_start) << 32) | region.loop_end :
		~uint64_t{0});
	const size_t frames = region.pcm_len;

	if (region.pcm_right)
	{
		hasher.add_bytes(region.pcm, frames * sizeof(int16_t));
		if (region.channels == 2)
			hasher.add_bytes(region.pcm_right, frames * sizeof(int16_t));
	}
	else
		hasher.add_bytes(region.pcm, frames * region.channels * sizeof(int16_t));

	return hasher.finish();
}

struct CacheFileHeader
{
	char magic[8];
	uint64_t version;
	uint64_t record_count;
	uint64_t set_first;
	uint64_t set_second;
};

struct CacheFileRecord
{
	uint64_t key_first;
	uint64_t key_second;
	uint32_t length;
	uint32_t channels;
	double energies[6]; // original, quadrature, cross; left then right.
};

static_assert(std::is_trivially_copyable_v<CacheFileHeader> && sizeof(CacheFileHeader) == 40);
static_assert(std::is_trivially_copyable_v<CacheFileRecord> && sizeof(CacheFileRecord) == 72);

std::string hex_digest(const ContentKey& key)
{
	static constexpr char digits[] = "0123456789abcdef";
	std::string result(32, '0');

	for (int index = 0; index < 16; ++index)
	{
		result[15 - index] = digits[(key.first >> (index * 4)) & 15];
		result[31 - index] = digits[(key.second >> (index * 4)) & 15];
	}

	return result;
}

uint64_t record_payload_bytes(const CacheFileRecord& record) noexcept
{
	return uint64_t{record.length} * record.channels * sizeof(float);
}

// Drops least recently used cache files beyond the budget, never `keep`.
void prune_disk_cache(const std::filesystem::path& directory, const std::filesystem::path& keep,
	uint64_t maximum_bytes) noexcept
{
	try
	{
		namespace fs = std::filesystem;

		struct CacheFile
		{
			fs::file_time_type time;
			uint64_t size;
			fs::path path;
		};

		std::vector<CacheFile> files;
		uint64_t total = 0;
		std::error_code error;
		const auto now = fs::file_time_type::clock::now();

		for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error))
		{
			const auto& path = it->path();
			const auto name = path.filename().string();
			const auto time = it->last_write_time(error);

			if (error)
			{
				error.clear();
				continue;
			}

			// Temporary files of a crashed or concurrent writer; give live ones a day.
			if (name.find(std::string(quadrature_cache_extension) + ".tmp") != std::string::npos)
			{
				if (now - time > std::chrono::hours(24))
					fs::remove(path, error);

				error.clear();
				continue;
			}

			if (path.extension() != quadrature_cache_extension)
				continue;

			const uint64_t size = it->file_size(error);

			if (error)
			{
				error.clear();
				continue;
			}

			files.push_back({time, size, path});
			total += size;
		}

		if (maximum_bytes == 0 || total <= maximum_bytes)
			return;

		std::sort(files.begin(), files.end(), [](const CacheFile& left, const CacheFile& right) {
			return left.time < right.time;
		});

		for (const auto& file : files)
		{
			if (total <= maximum_bytes)
				break;

			if (file.path == keep)
				continue;

			if (fs::remove(file.path, error))
				total -= file.size;

			error.clear();
		}
	}
	catch (...)
	{
		// The cache is an optimization; a directory error must not fail playback.
	}
}
} // namespace

struct PhaseProcessor::Impl
{
	struct SampleKey
	{
		uint64_t logical_id = 0;
		const int16_t* left = nullptr;
		const int16_t* right = nullptr;
		uint32_t length = 0;
		uint32_t sample_rate = 0;
		uint32_t loop_start = 0;
		uint32_t loop_end = 0;
		uint8_t channels = 0;
		LoopMode loop_mode = LoopMode::None;

		bool operator==(const SampleKey& other) const noexcept
		{
			return logical_id == other.logical_id && left == other.left && right == other.right &&
				length == other.length && sample_rate == other.sample_rate &&
				loop_start == other.loop_start && loop_end == other.loop_end &&
				channels == other.channels && loop_mode == other.loop_mode;
		}
	};

	struct SampleKeyHash
	{
		size_t operator()(const SampleKey& key) const noexcept
		{
			uint64_t hash = hash_combine(key.logical_id, key.length);
			hash = hash_combine(hash, reinterpret_cast<uintptr_t>(key.left));
			hash = hash_combine(hash, reinterpret_cast<uintptr_t>(key.right));
			hash = hash_combine(hash, (static_cast<uint64_t>(key.loop_start) << 32) | key.loop_end);
			hash = hash_combine(hash, static_cast<uint64_t>(key.loop_mode));
			return static_cast<size_t>(hash);
		}
	};

	struct Entry
	{
		SampleKey key;
		std::vector<float> quadrature_left;
		std::vector<float> quadrature_right;
		double original_energy_left = 0.0;
		double quadrature_energy_left = 0.0;
		double cross_energy_left = 0.0;
		double original_energy_right = 0.0;
		double quadrature_energy_right = 0.0;
		double cross_energy_right = 0.0;
		std::array<std::atomic<uint8_t>, 64> analytic_variants_seen{};

		// A pool variant's angle and scales depend only on this sample, so they
		// are computed once and valid wherever the variant has been seen.
		struct Rotation
		{
			float cosine = 1.0f;
			float sine = 0.0f;
			float scale_left = 1.0f;
			float scale_right = 1.0f;
		};

		std::vector<Rotation> rotations;
		bool rotations_ready = false;
		uint32_t attack_hold_frames = 0;
		uint32_t attack_fade_frames = 0;

		bool prepared() const noexcept
		{
			return !quadrature_left.empty();
		}
	};

	PhaseSettings settings;
	PhaseCacheStats statistics;
	std::mutex entry_mutex;
	std::atomic<uint64_t> assignment_count{0};
	std::atomic<uint64_t> cached_variant_count{0};
	std::atomic<size_t> prepared_region_span{0};
	std::unordered_map<SampleKey, std::unique_ptr<Entry>, SampleKeyHash> entries;

	// Last entry resolved for each region index; notes then skip hashing the key.
	static constexpr uint64_t maximum_indexed_regions = uint64_t{1} << 20;
	std::vector<Entry*> region_entries;

	void reset_cache() noexcept
	{
		region_entries.clear();
		entries.clear();
		statistics = {};
		assignment_count.store(0, std::memory_order_relaxed);
		cached_variant_count.store(0, std::memory_order_relaxed);
		prepared_region_span.store(0, std::memory_order_relaxed);
	}

	bool analytic() const noexcept
	{
		return settings.mode == PhaseMode::Analytic && settings.strength > 0.0f;
	}

	SampleKey make_key(const SampleRegion& region, uint64_t region_id) const noexcept
	{
		SampleKey key;
		key.logical_id = region.logical_sample_id != 0 ? region.logical_sample_id : region_id + 1;
		key.left = region.pcm;
		key.right = region.pcm_right;
		key.length = region.pcm_len;
		key.sample_rate = region.sample_rate;
		key.loop_start = region.loop_start;
		key.loop_end = region.loop_end;
		key.channels = region.channels;
		key.loop_mode = region.loop_mode;
		return key;
	}

	Entry& entry_for(const SampleRegion& region, uint64_t region_id)
	{
		const SampleKey key = make_key(region, region_id);
		if (region_id < region_entries.size())
			if (Entry* indexed = region_entries[region_id]; indexed && indexed->key == key)
				return *indexed;

		Entry* result = nullptr;
		auto found = entries.find(key);
		if (found != entries.end())
			result = found->second.get();
		else
		{
			auto entry = std::make_unique<Entry>();
			entry->key = key;
			entry->rotations.resize(settings.pool_size);

			for (auto& seen : entry->analytic_variants_seen)
				seen.store(0, std::memory_order_relaxed);

			entry->attack_hold_frames = static_cast<uint32_t>(std::clamp<int64_t>(std::llround(
				settings.preserve_attack_ms * 0.001 * key.sample_rate), 0, key.length));
			if (entry->attack_hold_frames < key.length && settings.preserve_attack_ms > 0.0f)
				entry->attack_fade_frames = (std::min)(key.length - entry->attack_hold_frames,
					static_cast<uint32_t>(std::llround(key.sample_rate * 0.010)));
			result = entry.get();
			entries.emplace(key, std::move(entry));
			++statistics.cached_samples;
		}

		if (region_id < maximum_indexed_regions)
		{
			if (region_entries.size() <= region_id)
				region_entries.resize(region_id + 1, nullptr);

			region_entries[region_id] = result;
		}

		return *result;
	}

	void compute_rotation(const Entry& entry, uint64_t angle_hash, Entry::Rotation& rotation) const noexcept
	{
		const double angle = (unit_from_hash(splitmix64(angle_hash)) * 2.0 - 1.0) *
			pi * settings.strength;
		rotation.cosine = static_cast<float>(std::cos(angle));
		rotation.sine = static_cast<float>(std::sin(angle));
		rotation.scale_left = analytic_scale(rotation.cosine, rotation.sine,
			entry.original_energy_left, entry.quadrature_energy_left, entry.cross_energy_left);
		rotation.scale_right = entry.key.channels == 2 ? analytic_scale(rotation.cosine,
			rotation.sine, entry.original_energy_right, entry.quadrature_energy_right,
			entry.cross_energy_right) : rotation.scale_left;
	}

	void publish(Entry& entry, SampleQuadrature&& quadrature) noexcept
	{
		entry.quadrature_left = std::move(quadrature.left.quadrature);
		entry.quadrature_right = std::move(quadrature.right.quadrature);
		entry.original_energy_left = quadrature.left.original_energy;
		entry.quadrature_energy_left = quadrature.left.quadrature_energy;
		entry.cross_energy_left = quadrature.left.cross_energy;
		entry.original_energy_right = quadrature.right.original_energy;
		entry.quadrature_energy_right = quadrature.right.quadrature_energy;
		entry.cross_energy_right = quadrature.right.cross_energy;

		if (!settings.continuous && !entry.rotations.empty())
		{
			for (size_t variant = 0; variant < entry.rotations.size(); ++variant)
				compute_rotation(entry, hash_combine(hash_combine(settings.seed,
					static_cast<uint64_t>(variant)), 0x414e474c45ULL), entry.rotations[variant]);
			entry.rotations_ready = true;
		}

		statistics.cache_bytes += entry.quadrature_left.size() * sizeof(float) +
			entry.quadrature_right.size() * sizeof(float);
		++statistics.analytic_samples;
	}

	void ensure_analytic(Entry& entry, const SampleRegion& region)
	{
		if (entry.prepared())
			return;

		const auto started = std::chrono::steady_clock::now();
		publish(entry, build_sample_quadrature(region, {}));
		statistics.preprocessing_ms += std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - started).count();
	}

	float analytic_scale(double cosine, double sine, double original_energy,
		double quadrature_energy, double cross_energy) const noexcept
	{
		const double changed_energy = cosine * cosine * original_energy +
			sine * sine * quadrature_energy - 2.0 * cosine * sine * cross_energy;
		return static_cast<float>(changed_energy > 1e-30 ?
			std::sqrt(original_energy / changed_energy) : 1.0);
	}

	// Analytic identity is onset/channel/key, shared across sample layers.
	uint64_t event_hash(uint64_t serial, uint8_t channel, uint8_t note) const noexcept
	{
		uint64_t hash = hash_combine(settings.seed, serial);
		hash = hash_combine(hash, channel);
		hash = hash_combine(hash, note);
		return hash_combine(hash, uint64_t{0}); // Retained layer slot keeps seeded angles stable.
	}

	PhaseVoiceState make_state(const SampleRegion& region, uint64_t region_id,
		uint64_t serial, uint8_t channel, uint8_t note, bool record_assignment)
	{
		PhaseVoiceState state;
		if (!analytic())
			return state;

		if (record_assignment)
			assignment_count.fetch_add(1, std::memory_order_relaxed);

		const uint64_t identity = event_hash(serial, channel, note);

		Entry* entry_ptr = nullptr;
		if (region_id < prepared_region_span.load(std::memory_order_acquire) &&
			region_id < region_entries.size())
			entry_ptr = region_entries[region_id];
		if (!entry_ptr || !entry_ptr->prepared())
		{
			std::lock_guard lock(entry_mutex);
			entry_ptr = &entry_for(region, region_id);
			ensure_analytic(*entry_ptr, region);
		}

		Entry& entry = *entry_ptr;
		state.attack_hold_frames = entry.attack_hold_frames;
		state.attack_fade_frames = entry.attack_fade_frames;
		state.kind = PhaseVoiceState::Kind::Analytic;
		state.quadrature_left = entry.quadrature_left.data();
		state.quadrature_right = region.channels == 2 ? entry.quadrature_right.data() :
			entry.quadrature_left.data();
		auto apply = [&](const Entry::Rotation& rotation) {
			state.cosine = rotation.cosine;
			state.sine = rotation.sine;
			state.scale_left = rotation.scale_left;
			state.scale_right = rotation.scale_right;
		};

		if (settings.continuous)
		{
			Entry::Rotation rotation;
			compute_rotation(entry, identity, rotation);
			apply(rotation);
			return state;
		}

		const uint32_t variant_index = static_cast<uint32_t>(identity % settings.pool_size);
		auto& rotation = entry.rotations[variant_index];

		if (entry.analytic_variants_seen[variant_index].exchange(1, std::memory_order_relaxed) == 0)
		{
			if (!entry.rotations_ready)
				compute_rotation(entry, hash_combine(hash_combine(settings.seed, variant_index),
					0x414e474c45ULL), rotation);
			cached_variant_count.fetch_add(1, std::memory_order_relaxed);
		}

		apply(rotation);
		return state;
	}

	struct Job
	{
		Entry* entry = nullptr;
		const SampleRegion* region = nullptr;
		ContentKey content; // Set only when a disk cache is in use.
	};

	// Publishes every job found in `file` and removes it from `jobs`. A missing,
	// foreign or damaged file loads nothing (or stops at the damage); only
	// cancellation escapes.
	void load_disk_cache(const std::filesystem::path& file, const ContentKey& set_key,
		std::vector<Job>& jobs, PhasePreparationProgress& progress,
		const PhasePreparationOptions& options)
	{
		std::vector<bool> loaded(jobs.size(), false);
		auto drop_loaded = [&] {
			size_t kept = 0;

			for (size_t index = 0; index < jobs.size(); ++index)
				if (!loaded[index])
					jobs[kept++] = jobs[index];

			jobs.resize(kept);
		};

		try
		{
			std::ifstream input(file, std::ios::binary);
			if (!input)
				return;

			CacheFileHeader header{};
			if (!input.read(reinterpret_cast<char*>(&header), sizeof(header)) ||
				std::memcmp(header.magic, quadrature_cache_magic, sizeof(header.magic)) != 0 ||
				header.version != quadrature_cache_version ||
				header.set_first != set_key.first || header.set_second != set_key.second ||
				header.record_count == 0 || header.record_count > (uint64_t{1} << 20))
				return;

			std::vector<CacheFileRecord> records(static_cast<size_t>(header.record_count));
			if (!input.read(reinterpret_cast<char*>(records.data()),
				static_cast<std::streamsize>(records.size() * sizeof(CacheFileRecord))))
				return;

			// A short file means an interrupted copy; refuse it before reading PCM.
			uint64_t expected = sizeof(header) + records.size() * sizeof(CacheFileRecord);

			for (const auto& record : records)
			{
				if (record.channels < 1 || record.channels > 2)
					return;

				expected += record_payload_bytes(record);
			}

			std::error_code error;
			if (std::filesystem::file_size(file, error) != expected || error)
				return;

			std::unordered_multimap<ContentKey, size_t, ContentKeyHash> wanted;

			for (size_t index = 0; index < jobs.size(); ++index)
				wanted.emplace(jobs[index].content, index);

			uint64_t offset = sizeof(header) + records.size() * sizeof(CacheFileRecord);

			for (const auto& record : records)
			{
				check_cancel(options.stop);
				const uint64_t bytes = record_payload_bytes(record);
				const auto [first, last] = wanted.equal_range({record.key_first, record.key_second});
				std::vector<size_t> matches;

				for (auto it = first; it != last; ++it)
				{
					const SampleRegion& region = *jobs[it->second].region;
					if (!loaded[it->second] && region.pcm_len == record.length &&
						region.channels == record.channels)
						matches.push_back(it->second);
				}

				if (matches.empty())
				{
					offset += bytes;
					continue;
				}

				SampleQuadrature quadrature;
				auto read_plane = [&](ChannelQuadrature& channel) {
					channel.quadrature.resize(record.length);
					return static_cast<bool>(input.read(reinterpret_cast<char*>(channel.quadrature.data()),
						static_cast<std::streamsize>(uint64_t{record.length} * sizeof(float))));
				};

				input.seekg(static_cast<std::streamoff>(offset));
				if (!read_plane(quadrature.left) || (record.channels == 2 && !read_plane(quadrature.right)))
					return;

				offset += bytes;
				quadrature.left.original_energy = record.energies[0];
				quadrature.left.quadrature_energy = record.energies[1];
				quadrature.left.cross_energy = record.energies[2];
				quadrature.right.original_energy = record.energies[3];
				quadrature.right.quadrature_energy = record.energies[4];
				quadrature.right.cross_energy = record.energies[5];

				for (size_t match = 0; match < matches.size(); ++match)
				{
					if (match + 1 == matches.size())
						publish(*jobs[matches[match]].entry, std::move(quadrature));
					else
					{
						SampleQuadrature copy = quadrature;
						publish(*jobs[matches[match]].entry, std::move(copy));
					}

					loaded[matches[match]] = true;
					++statistics.disk_loaded_samples;
					++progress.completed;
					progress.cache_bytes = statistics.cache_bytes;
					if (options.progress)
						options.progress(progress);
				}
			}
		}
		catch (const PreparationCancelled&)
		{
			drop_loaded();
			throw;
		}
		catch (const std::exception&)
		{
			// Unreadable or out of memory: whatever did load stays, the rest is computed.
		}

		drop_loaded();
	}

	// Best effort: any failure removes the temporary file and leaves no cache.
	void write_disk_cache(const std::filesystem::path& directory, const std::filesystem::path& file,
		const ContentKey& set_key, const std::vector<std::pair<ContentKey, const Entry*>>& samples) noexcept
	{
		namespace fs = std::filesystem;
		fs::path temporary;

		try
		{
			std::error_code error;
			fs::create_directories(directory, error);
			if (error)
				return;

			std::random_device random;
			temporary = file;
			temporary += ".tmp" + hex_digest({random(), random()}).substr(0, 12);

			CacheFileHeader header{};
			std::memcpy(header.magic, quadrature_cache_magic, sizeof(header.magic));
			header.version = quadrature_cache_version;
			header.record_count = samples.size();
			header.set_first = set_key.first;
			header.set_second = set_key.second;
			std::vector<CacheFileRecord> records;
			records.reserve(samples.size());
			uint64_t total = sizeof(header) + samples.size() * sizeof(CacheFileRecord);

			for (const auto& [key, entry] : samples)
			{
				const uint32_t channels = entry->quadrature_right.empty() ? 1 : 2;
				records.push_back({key.first, key.second,
					static_cast<uint32_t>(entry->quadrature_left.size()), channels,
					{entry->original_energy_left, entry->quadrature_energy_left, entry->cross_energy_left,
						entry->original_energy_right, entry->quadrature_energy_right, entry->cross_energy_right}});
				total += record_payload_bytes(records.back());
			}

			{
				std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
				output.write(reinterpret_cast<const char*>(&header), sizeof(header));
				output.write(reinterpret_cast<const char*>(records.data()),
					static_cast<std::streamsize>(records.size() * sizeof(CacheFileRecord)));
				for (const auto& [key, entry] : samples)
					for (const auto* plane : {&entry->quadrature_left, &entry->quadrature_right})
						if (!plane->empty())
							output.write(reinterpret_cast<const char*>(plane->data()),
								static_cast<std::streamsize>(plane->size() * sizeof(float)));
				output.close();

				if (!output)
				{
					fs::remove(temporary, error);
					return;
				}
			}

			fs::rename(temporary, file, error);

			if (error)
			{
				// Another process may hold the destination open; its copy is equivalent.
				fs::remove(temporary, error);
				return;
			}

			statistics.disk_written_bytes += total;
		}
		catch (...)
		{
			std::error_code ignored;
			if (!temporary.empty())
				fs::remove(temporary, ignored);
		}
	}

	// Transforms are independent per sample, so worker scheduling cannot change
	// cached values. Progress callbacks stay on the calling thread.
	void prepare_parallel(const std::vector<Job>& jobs, size_t threads,
		PhasePreparationProgress& progress, const PhasePreparationOptions& options)
	{
		std::mutex mutex;
		std::condition_variable changed;
		std::stop_source internal;
		std::stop_callback forward(options.stop, [&internal] { internal.request_stop(); });
		const std::stop_token stop = internal.get_token();
		size_t next = 0, finished = 0, running = 0;
		std::exception_ptr failure;
		auto work = [&] {
			for (;;)
			{
				size_t job = 0;
				{
					std::lock_guard lock(mutex);
					if (failure || stop.stop_requested() || next == jobs.size())
						break;

					job = next++;
				}

				try
				{
					auto quadrature = build_sample_quadrature(*jobs[job].region, stop);
					std::lock_guard lock(mutex);
					publish(*jobs[job].entry, std::move(quadrature));
					++finished;
				}
				catch (const PreparationCancelled&)
				{
					break;
				}
				catch (...)
				{
					std::lock_guard lock(mutex);
					if (!failure)
						failure = std::current_exception();

					internal.request_stop();
					break;
				}

				changed.notify_one();
			}

			{
				std::lock_guard lock(mutex);
				--running;
			}

			changed.notify_one();
		};

		std::vector<std::jthread> workers;

		// Workers must be stopped and joined before the locals they reference go
		// away, including when a progress callback throws.
		struct JoinGuard
		{
			std::stop_source& stop;
			std::vector<std::jthread>& workers;
			~JoinGuard()
			{
				stop.request_stop();
				workers.clear();
			}
		} join_guard{internal, workers};
		workers.reserve(threads);

		for (size_t index = 0; index < threads; ++index)
		{
			{
				std::lock_guard lock(mutex);
				++running;
			}

			try
			{
				workers.emplace_back(work);
			}
			catch (...)
			{
				std::lock_guard lock(mutex);
				--running;
				if (workers.empty())
					throw;

				break;
			}
		}

		size_t reported = 0;
		std::unique_lock lock(mutex);

		for (;;)
		{
			changed.wait(lock, [&] { return reported != finished || running == 0; });

			while (reported != finished)
			{
				++reported;
				++progress.completed;
				progress.cache_bytes = statistics.cache_bytes;

				// Samples finishing after a cancellation are kept but not reported.
				if (options.progress && !stop.stop_requested())
				{
					lock.unlock();
					options.progress(progress);
					lock.lock();
				}
			}

			if (running == 0)
				break;
		}

		lock.unlock();
		workers.clear();
		if (failure)
			std::rethrow_exception(failure);
	}
};

PhaseProcessor::PhaseProcessor() : impl_(std::make_unique<Impl>()) {}

PhaseProcessor::~PhaseProcessor() = default;
PhaseProcessor::PhaseProcessor(PhaseProcessor&&) noexcept = default;
PhaseProcessor& PhaseProcessor::operator=(PhaseProcessor&&) noexcept = default;

void PhaseProcessor::configure(const PhaseSettings& requested) noexcept
{
	if (!impl_)
		return;

	PhaseSettings settings = requested;
	if (settings.mode != PhaseMode::Analytic)
		settings.mode = PhaseMode::Coherent;

	settings.strength = std::clamp(settings.strength, 0.0f, 1.0f);
	settings.pool_size = std::clamp(settings.pool_size, uint32_t{1}, uint32_t{64});
	settings.preserve_attack_ms = (std::max)(settings.preserve_attack_ms, 0.0f);
	if (settings.mode != PhaseMode::Analytic)
		settings.continuous = false;
	if (!same_settings(impl_->settings, settings))
	{
		impl_->settings = settings;
		impl_->reset_cache();
	}
}

const PhaseSettings& PhaseProcessor::settings() const noexcept
{
	static const PhaseSettings defaults;
	return impl_ ? impl_->settings : defaults;
}

void PhaseProcessor::clear() noexcept
{
	if (impl_)
		impl_->reset_cache();
}

bool PhaseProcessor::prepare(std::span<const SampleRegion> regions, const PhasePreparationOptions& options)
{
	try
	{
		check_cancel(options.stop);
		if (!impl_)
			throw std::logic_error("phase processor has no state");

		auto& state = *impl_;
		PhasePreparationProgress progress;
		progress.cache_bytes = progress.total_cache_bytes = state.statistics.cache_bytes;
		std::unordered_set<Impl::SampleKey, Impl::SampleKeyHash> seen;
		std::vector<size_t> unique_regions;
		if (state.analytic())
			for (size_t id = 0; id < regions.size(); ++id)
			{
				check_cancel(options.stop);
				const auto& region = regions[id];
				if (!region.pcm || region.pcm_len == 0 || region.channels < 1 || region.channels > 2)
					continue;

				const auto key = state.make_key(region, id);
				if (!seen.insert(key).second)
					continue;

				unique_regions.push_back(id);
				++progress.total;
				if (const auto found = state.entries.find(key);
					found != state.entries.end() && found->second->prepared())
					continue;

				const uint64_t bytes = uint64_t{region.pcm_len} * region.channels * sizeof(float);
				if (bytes > UINT64_MAX - progress.total_cache_bytes)
					throw std::length_error("phase cache size overflow");

				progress.total_cache_bytes += bytes;
			}
		if (options.progress)
			options.progress(progress);

		check_cancel(options.stop);

		// Refuse an oversized cache before allocating any transformed samples.
		if (progress.total_cache_bytes > options.maximum_cache_bytes)
			throw std::length_error("Phase cache needs " +
				std::to_string(progress.total_cache_bytes / 1048576 + (progress.total_cache_bytes % 1048576 != 0)) +
				" MiB; the limit is " + std::to_string(options.maximum_cache_bytes / 1048576) +
				" MiB. Choose Direct sampling mode or raise the cache limit. FFT working memory is extra.");

		std::vector<Impl::Job> jobs;

		for (const size_t id : unique_regions)
		{
			auto& entry = state.entry_for(regions[id], id);

			if (!entry.prepared())
			{
				jobs.push_back({&entry, &regions[id]});
				continue;
			}

			++progress.completed;
			progress.cache_bytes = state.statistics.cache_bytes;
			if (options.progress)
				options.progress(progress);
		}

		if (jobs.empty())
		{
			if (!options.stop.stop_requested())
				state.prepared_region_span.store(regions.size(), std::memory_order_release);

			return !options.stop.stop_requested();
		}

		const auto started = std::chrono::steady_clock::now();
		auto record_time = [&] {
			state.statistics.preprocessing_ms += std::chrono::duration<double, std::milli>(
				std::chrono::steady_clock::now() - started).count();
		};

		const auto& disk_directory = options.disk_cache_directory;
		std::filesystem::path disk_file;
		ContentKey set_key;
		std::vector<std::pair<ContentKey, const Impl::Entry*>> disk_samples;

		try
		{
			if (!disk_directory.empty())
			{
				// Key every unique sample by content; the set of keys names the file.
				ContentHasher set_hasher;
				set_hasher.add(quadrature_cache_version);
				std::unordered_map<const Impl::Entry*, ContentKey> keys;
				std::unordered_set<ContentKey, ContentKeyHash> recorded;

				for (const size_t id : unique_regions)
				{
					check_cancel(options.stop);
					const ContentKey key = sample_content_key(regions[id]);
					set_hasher.add(key.first);
					set_hasher.add(key.second);
					const auto* entry = &state.entry_for(regions[id], id);
					keys[entry] = key;
					if (recorded.insert(key).second)
						disk_samples.emplace_back(key, entry);
				}

				for (auto& job : jobs)
					job.content = keys[job.entry];

				set_key = set_hasher.finish();
				disk_file = disk_directory / (hex_digest(set_key) + quadrature_cache_extension);
				state.load_disk_cache(disk_file, set_key, jobs, progress, options);

				if (jobs.empty())
				{
					// Refresh the LRU position of the file that was just used.
					std::error_code ignored;
					std::filesystem::last_write_time(disk_file,
						std::filesystem::file_time_type::clock::now(), ignored);
					record_time();
					if (!options.stop.stop_requested())
						state.prepared_region_span.store(regions.size(), std::memory_order_release);

					return !options.stop.stop_requested();
				}
			}
		}
		catch (...)
		{
			record_time();
			throw;
		}

		// Longest samples first balances workers; the cache is order-independent.
		std::stable_sort(jobs.begin(), jobs.end(), [](const Impl::Job& left, const Impl::Job& right) {
			return uint64_t{left.region->pcm_len} * left.region->channels >
				uint64_t{right.region->pcm_len} * right.region->channels;
		});

		const size_t threads = (std::min)(jobs.size(),
			options.threads != 0 ? size_t{options.threads} : automatic_preparation_threads());
		try
		{
			if (threads <= 1)
				for (const auto& job : jobs)
				{
					check_cancel(options.stop);
					state.publish(*job.entry, build_sample_quadrature(*job.region, options.stop));
					++progress.completed;
					progress.cache_bytes = state.statistics.cache_bytes;
					if (options.progress)
						options.progress(progress);
				}
			else
				state.prepare_parallel(jobs, threads, progress, options);
		}
		catch (...)
		{
			record_time();
			throw;
		}

		if (options.stop.stop_requested())
		{
			record_time();
			return false;
		}

		if (!disk_directory.empty() && std::all_of(disk_samples.begin(), disk_samples.end(),
			[](const auto& sample) { return sample.second->prepared(); }))
		{
			state.write_disk_cache(disk_directory, disk_file, set_key, disk_samples);
			prune_disk_cache(disk_directory, disk_file, options.maximum_disk_cache_bytes);
		}

		record_time();
		state.prepared_region_span.store(regions.size(), std::memory_order_release);
		return true;
	}
	catch (const PreparationCancelled&)
	{
		return false;
	}
}

PhaseVoiceState PhaseProcessor::assign(const SampleRegion& region, uint64_t region_id,
	uint64_t event_serial, uint8_t channel, uint8_t note) noexcept
{
	if (!impl_)
		return {};

	try
	{
		return impl_->make_state(region, region_id, event_serial, channel, note, true);
	}
	catch (...)
	{
		++impl_->statistics.failures;
		return {};
	}
}

PhaseVoiceState PhaseProcessor::reconstruct(const SampleRegion& region, uint64_t region_id,
	uint64_t event_serial, uint8_t channel, uint8_t note) noexcept
{
	if (!impl_)
		return {};

	try
	{
		return impl_->make_state(region, region_id, event_serial, channel, note, false);
	}
	catch (...)
	{
		return {};
	}
}

PhaseCacheStats PhaseProcessor::stats() const noexcept
{
	if (!impl_)
		return {};

	PhaseCacheStats result = impl_->statistics;
	result.assignments = impl_->assignment_count.load(std::memory_order_relaxed);
	result.cached_variants = impl_->cached_variant_count.load(std::memory_order_relaxed);
	return result;
}

} // namespace safsyn
