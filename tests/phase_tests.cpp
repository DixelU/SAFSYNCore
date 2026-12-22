#include "core.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <stdexcept>
#include <thread>
#include <vector>

namespace
{
int failures = 0;
constexpr double pi = 3.1415926535897932384626433832795;

void check(bool condition, const char* message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << '\n';
		++failures;
	}
}

safsyn::Soundfont make_bank(const std::vector<int16_t>& samples, uint32_t sample_rate,
	uint8_t channels = 1, bool loop = false, uint32_t loop_start = 0,
	uint32_t loop_end = 0)
{
	safsyn::Soundfont bank;
	bank.sfz_pcm.push_back(samples);
	safsyn::SampleRegion region;
	region.logical_sample_id = 0x5048415345ULL;
	region.pcm = bank.sfz_pcm.back().data();
	region.pcm_len = static_cast<uint32_t>(samples.size() / channels);
	region.sample_rate = sample_rate;
	region.channels = channels;
	region.root_key = 60;
	region.lo_key = 60;
	region.hi_key = 62;
	region.attack = 0.0f;
	region.hold = 0.0f;
	region.decay = 0.0f;
	region.sustain = 1.0f;
	region.release = 0.0f;

	if (loop)
	{
		region.loop_mode = safsyn::LoopMode::Forward;
		region.loop_start = loop_start;
		region.loop_end = loop_end;
	}

	bank.regions.push_back(region);
	return bank;
}

std::vector<int16_t> make_signal(size_t frames, uint8_t channels = 1)
{
	std::vector<int16_t> samples(frames * channels);

	for (size_t frame = 0; frame < frames; ++frame)
	{
		const double value = 6000.0 * std::sin(2.0 * pi * 5.0 * frame / frames) +
			2500.0 * std::sin(2.0 * pi * 11.0 * frame / frames + 0.31) +
			700.0 + (frame % 2 == 0 ? 900.0 : -900.0);
		samples[frame * channels] = static_cast<int16_t>(std::llround(value));
		if (channels == 2)
			samples[frame * 2 + 1] = samples[frame * 2];
	}

	return samples;
}

std::vector<float> render(safsyn::SynthEngine& engine, uint32_t frames,
	uint32_t first_block = 0)
{
	std::vector<float> audio(static_cast<size_t>(frames) * 2);
	if (first_block == 0 || first_block >= frames)
		engine.render_audio(audio.data(), frames);
	else
	{
		engine.render_audio(audio.data(), first_block);
		engine.render_audio(audio.data() + static_cast<size_t>(first_block) * 2,
			frames - first_block);
	}

	return audio;
}

std::vector<double> left_channel(const std::vector<float>& audio)
{
	std::vector<double> result(audio.size() / 2);

	for (size_t frame = 0; frame < result.size(); ++frame)
		result[frame] = audio[frame * 2];

	return result;
}

std::vector<double> dft_magnitudes(const std::vector<double>& input)
{
	std::vector<double> result(input.size() / 2 + 1);

	for (size_t bin = 0; bin < result.size(); ++bin)
	{
		std::complex<double> value;

		for (size_t index = 0; index < input.size(); ++index)
		{
			const double angle = -2.0 * pi * bin * index / input.size();
			value += input[index] * std::complex<double>(std::cos(angle), std::sin(angle));
		}

		result[bin] = std::abs(value);
	}

	return result;
}

// The original, simple radix-2 transform is intentionally independent of the
// production permutation/block/twiddle optimizations. Compare the complete
// quadrature, including zeros and tails, so common serial/parallel drift is caught.
void reference_fft(std::vector<std::complex<double>>& values, bool inverse)
{
	const size_t n = values.size();

	for (size_t index = 1, reverse = 0; index < n; ++index)
	{
		size_t bit = n >> 1;

		for (; reverse & bit; bit >>= 1)
			reverse ^= bit;

		reverse ^= bit;
		if (index < reverse)
			std::swap(values[index], values[reverse]);
	}

	for (size_t length = 2; length <= n; length *= 2)
	{
		const double angle = (inverse ? 2.0 : -2.0) * pi / static_cast<double>(length);
		const std::complex<double> step(std::cos(angle), std::sin(angle));

		for (size_t start = 0; start < n; start += length)
		{
			std::complex<double> factor(1.0, 0.0);

			for (size_t offset = 0; offset < length / 2; ++offset)
			{
				const auto even = values[start + offset];
				const auto odd = values[start + offset + length / 2] * factor;
				values[start + offset] = even + odd;
				values[start + offset + length / 2] = even - odd;
				factor *= step;
			}
		}
	}

	if (inverse)
		for (auto& value : values)
			value /= static_cast<double>(n);
}

void test_preparation_matches_reference_fft()
{
	for (const size_t frames : {size_t{32767}, size_t{32768}, size_t{32769}, size_t{65537}, size_t{131073}})
	{
		std::vector<int16_t> pcm(frames * 2);

		for (size_t index = 0; index < pcm.size(); ++index)
			pcm[index] = static_cast<int16_t>(static_cast<int32_t>((index * 1664525ULL) % 60001) - 30000);

		auto bank = make_bank(pcm, 48000, 2);
		safsyn::PhaseProcessor processor;
		safsyn::PhaseSettings phase;
		phase.mode = safsyn::PhaseMode::Analytic;
		processor.configure(phase);
		check(processor.prepare(bank.regions), "reference FFT fixture prepares");
		const auto state = processor.assign(bank.regions.front(), 0, 17, 0, 60);

		for (size_t channel = 0; channel < 2; ++channel)
		{
			size_t padded_size = 1;

			while (padded_size < frames * 2)
				padded_size *= 2;

			std::vector<std::complex<double>> analytic(padded_size);

			for (size_t index = 0; index < frames; ++index)
				analytic[index] = static_cast<double>(pcm[index * 2 + channel]) / 32768.0;

			reference_fft(analytic, false);

			for (size_t bin = 1; bin < padded_size / 2; ++bin)
				analytic[bin] *= 2.0;

			for (size_t bin = padded_size / 2 + 1; bin < padded_size; ++bin)
				analytic[bin] = {};

			reference_fft(analytic, true);
			const float* quadrature = channel ? state.quadrature_right : state.quadrature_left;
			bool exact = quadrature != nullptr;

			for (size_t index = 0; exact && index < frames; ++index)
				exact = std::bit_cast<uint32_t>(quadrature[index]) ==
					std::bit_cast<uint32_t>(static_cast<float>(analytic[index].imag()));
			check(exact, "large FFT quadratures exactly match the original reference arithmetic");
		}
	}
}

safsyn::PhaseSettings settings(safsyn::PhaseMode mode, uint32_t pool = 8,
	uint64_t seed = 7)
{
	safsyn::PhaseSettings result;
	result.mode = mode;
	result.pool_size = pool;
	result.seed = seed;
	return result;
}

void test_strength_zero_is_coherent()
{
	auto bank = make_bank(make_signal(96), 9600);
	safsyn::SynthEngine coherent(9600, 4), zero(9600, 4);
	coherent.set_soundfont(&bank);
	zero.set_soundfont(&bank);
	auto phase = settings(safsyn::PhaseMode::Analytic, 8);
	phase.strength = 0.0f;
	zero.set_phase_settings(phase);
	coherent.note_on(0, 60, 100);
	zero.note_on(0, 60, 100);
	check(render(coherent, 96) == render(zero, 96),
		"phase strength zero is exactly the coherent path");
	check(zero.phase_cache_stats().cache_bytes == 0,
		"strength zero constructs no phase cache");
}

void test_determinism_and_block_invariance()
{
	auto bank = make_bank(make_signal(127), 12700);
	std::vector<safsyn::PhaseSettings> cases;
	cases.push_back(settings(safsyn::PhaseMode::Analytic, 8, 99));
	auto continuous = settings(safsyn::PhaseMode::Analytic, 1, 99);
	continuous.continuous = true;
	cases.push_back(continuous);

	for (const auto& phase : cases)
	{
		safsyn::SynthEngine whole(12700, 8), split(12700, 8);
		whole.set_soundfont(&bank);
		split.set_soundfont(&bank);
		whole.set_phase_settings(phase);
		split.set_phase_settings(phase);
		whole.note_on(0, 60, 97);
		whole.note_on(0, 60, 97);
		split.note_on(0, 60, 97);
		split.note_on(0, 60, 97);
		check(render(whole, 127) == render(split, 127, 31),
			"phase output is bit-identical across render block sizes");
		check(whole.phase_cache_stats().cached_variants ==
			split.phase_cache_stats().cached_variants,
			"deterministic runs construct the same lazy variants");
	}
}

void test_pool_one_is_mutually_coherent()
{
	auto bank = make_bank(make_signal(128), 12800);
	safsyn::SynthEngine single(12800, 4), doubled(12800, 4);
	single.set_soundfont(&bank);
	doubled.set_soundfont(&bank);
	const auto phase = settings(safsyn::PhaseMode::Analytic, 1, 123);
	single.set_phase_settings(phase);
	doubled.set_phase_settings(phase);
	single.note_on(0, 60, 110);
	doubled.note_on(0, 60, 110);
	doubled.note_on(0, 60, 110);
	const auto one = render(single, 128);
	const auto two = render(doubled, 128);
	bool exact_double = true;

	for (size_t index = 0; index < one.size(); ++index)
		exact_double = exact_double && two[index] == one[index] * 2.0f;

	check(exact_double, "analytic pool size one keeps repeated triggers mutually coherent");
	check(doubled.phase_cache_stats().cached_variants == 1,
		"analytic pool one uses one transformed phase identity");
}

void test_pool_sizes_generate_distinct_variants()
{
	auto bank = make_bank(make_signal(32), 3200);
	uint64_t previous = 0;

	for (uint32_t pool : {8u, 32u, 64u})
	{
		safsyn::SynthEngine engine(3200, 1);
		engine.set_soundfont(&bank);
		engine.set_phase_settings(settings(safsyn::PhaseMode::Analytic, pool, 77));
		constexpr uint32_t message = 0x00643c90;

		for (uint32_t event = 0; event < 2048; ++event)
			engine.consume_short_messages(&message, 1, event); // Distinct onset identities.
		const auto count = engine.phase_cache_stats().cached_variants;
		check(count > previous && count <= pool,
			"larger analytic pools deterministically expose more distinct angles");
		previous = count;
	}

	check(previous == 64, "pool size 64 reaches all deterministic angles");
}

// A pool variant's rotation is computed once per sample and then reused. The
// reused values must equal a first computation, also while two samples
// alternate under one region index.
void test_pool_rotations_are_reused_exactly()
{
	auto mono = make_bank(make_signal(128), 12800);
	auto stereo = make_bank(make_signal(96, 2), 9600, 2);
	stereo.regions[0].logical_sample_id = 0x5048415346ULL;
	const auto phase = settings(safsyn::PhaseMode::Analytic, 8, 42);
	safsyn::PhaseProcessor warm;
	warm.configure(phase);
	bool exact = true;

	for (int pass = 0; pass < 2; ++pass)
		for (uint64_t onset = 0; onset < 48; ++onset)
			for (const auto* bank : {&mono, &stereo})
			{
				const auto& region = bank->regions[0];
				const auto channel = static_cast<uint8_t>(onset % 16);
				const auto note = static_cast<uint8_t>(60 + onset % 3);
				safsyn::PhaseProcessor fresh;
				fresh.configure(phase);
				const auto expected = fresh.assign(region, 0, onset, channel, note);
				const auto reused = pass == 0 ? warm.assign(region, 0, onset, channel, note) :
					warm.reconstruct(region, 0, onset, channel, note);
				exact = exact && reused.kind == safsyn::PhaseVoiceState::Kind::Analytic &&
					expected.cosine == reused.cosine && expected.sine == reused.sine &&
					expected.scale_left == reused.scale_left &&
					expected.scale_right == reused.scale_right;
			}
	check(exact && warm.stats().cached_samples == 2 && warm.stats().assignments == 96,
		"reused pool rotations equal a first computation for every sample");
}

void test_continuous_analytic_is_not_pool_quantized()
{
	auto bank = make_bank(make_signal(96), 9600);
	std::array<std::vector<float>, 3> outputs;

	for (size_t advance = 0; advance < outputs.size(); ++advance)
	{
		safsyn::SynthEngine engine(9600, 4);
		engine.set_soundfont(&bank);
		auto phase = settings(safsyn::PhaseMode::Analytic, 1, 42);
		phase.continuous = true;
		engine.set_phase_settings(phase);

		for (size_t dummy = 0; dummy < advance; ++dummy)
			render(engine, 1); // advance onset identity without starting a voice
		engine.note_on(0, 60, 100);
		outputs[advance] = render(engine, 96);
		check(engine.phase_cache_stats().cached_variants == 0,
			"continuous analytic mode does not use finite cached angles");
	}

	check(outputs[0] != outputs[1] && outputs[1] != outputs[2] && outputs[0] != outputs[2],
		"continuous analytic angles vary beyond a pool of one");
}

void test_analytic_unison_onsets()
{
	for (const auto model : {safsyn::VoiceModel::Individual, safsyn::VoiceModel::Cohorts})
	for (bool continuous : {false, true})
	{
		auto bank = make_bank(make_signal(128, 2), 12800, 2);
		safsyn::SynthEngine single(12800, 16), repeated(12800, 16), batched(12800, 16);
		auto phase = settings(safsyn::PhaseMode::Analytic, 64, 42);
		phase.continuous = continuous;

		for (auto* engine : {&single, &repeated, &batched})
		{
			engine->set_soundfont(&bank);
			engine->set_voice_model(model);
			engine->set_phase_settings(phase);
		}

		single.note_on(0, 60, 100);
		repeated.note_on(0, 60, 100);
		repeated.note_on(1, 59, 100); // unrelated serial between same-onset unisons
		repeated.note_on(0, 60, 100);
		batched.note_on_batch(0, 60, 100, 2);
		const auto one = render(single, 32);
		const auto two = render(repeated, 32);
		const auto batch = render(batched, 32);
		bool doubled = true;

		for (size_t i = 0; i < one.size(); ++i)
			doubled = doubled && std::abs(two[i] - 2.0f * one[i]) < 1e-6f
				&& std::abs(batch[i] - two[i]) < 1e-6f;
		check(doubled, "same-onset analytic unisons share phase in separate and batched dispatch");
		repeated.note_off(0, 60);
		batched.note_off(0, 60);
		const auto survivor = render(single, 32);
		const auto released = render(repeated, 32);
		const auto batch_released = render(batched, 32);
		bool matches = true;

		for (size_t i = 0; i < survivor.size(); ++i)
			matches = matches && std::abs(survivor[i] - released[i]) < 1e-6f
				&& std::abs(survivor[i] - batch_released[i]) < 1e-6f;
		check(matches, "later partial note-off reconstructs the original analytic onset phase");
	}

	for (bool continuous : {false, true})
	{
		auto bank = make_bank(make_signal(128), 12800);
		safsyn::PhaseProcessor processor;
		auto phase = settings(safsyn::PhaseMode::Analytic, 64, 42);
		phase.continuous = continuous;
		processor.configure(phase);
		const auto reference = processor.assign(bank.regions[0], 0, 0, 0, 60);
		const auto layer = processor.assign(bank.regions[0], 1, 0, 0, 60);
		check(reference.cosine == layer.cosine && reference.sine == layer.sine,
			"analytic sample layers share the same angle");
		bool other_onset = false, other_key = false, other_channel = false, negative_cosine = false;

		for (uint64_t i = 1; i < 64; ++i)
		{
			const auto onset = processor.assign(bank.regions[0], 0, i, 0, 60);
			const auto key = processor.assign(bank.regions[0], 0, 0, 0, static_cast<uint8_t>(i));
			const auto channel = processor.assign(bank.regions[0], 0, 0, static_cast<uint8_t>(i % 16), 60);
			other_onset |= onset.sine != reference.sine;
			other_key |= key.sine != reference.sine;
			other_channel |= channel.sine != reference.sine;
			negative_cosine |= onset.cosine < 0.0f;
		}

		check(other_onset && other_key && other_channel && negative_cosine,
			"analytic groups retain random full-range angles across onsets, keys and channels");
	}
}

void test_analytic_source_ticks()
{
	for (const auto model : {safsyn::VoiceModel::Individual, safsyn::VoiceModel::Cohorts})
	for (bool continuous : {false, true})
	{
		auto bank = make_bank(make_signal(128), 12800);
		auto phase = settings(safsyn::PhaseMode::Analytic, 64, 42);
		phase.continuous = continuous;
		constexpr uint32_t message = 0x00643c90;
		auto capture = [&](uint64_t tick, uint32_t delay) {
			safsyn::SynthEngine engine(12800, 16);
			engine.set_soundfont(&bank);
			engine.set_voice_model(model);
			engine.set_phase_settings(phase);
			if (delay)
				render(engine, delay);

			engine.consume_short_messages(&message, 1, tick);
			return render(engine, 128);
		};

		check(capture(42, 0) == capture(42, 17),
			"same source tick retains its angle across different render frames");
		check(capture(42, 0) != capture(43, 0),
			"different source ticks retain independent angles within one render frame");

		safsyn::SynthEngine single(12800, 16), mixed(12800, 16);

		for (auto* engine : {&single, &mixed})
		{
			engine->set_soundfont(&bank);
			engine->set_voice_model(model);
			engine->set_phase_settings(phase);
			engine->consume_short_messages(&message, 1, 42);
		}

		mixed.consume_short_messages(&message, 1, 43);
		render(single, 32);
		render(mixed, 32);
		mixed.note_off(0, 60);
		const auto expected = render(single, 32), actual = render(mixed, 32);
		bool matches = true;

		for (size_t i = 0; i < expected.size(); ++i)
			matches = matches && std::abs(expected[i] - actual[i]) < 1e-6f;

		check(matches, "partial note-off subtracts the correct source-tick phase after cohort merging");
	}
}

void test_analytic_rotation_preserves_periodic_tone()
{
	// A looped whole-cycle sine has quadrature -cos, so every rotation is the
	// same tone shifted in phase and the energy scale stays at unity.
	constexpr size_t frames = 64;
	std::vector<int16_t> samples(frames);

	for (size_t index = 0; index < frames; ++index)
		samples[index] = static_cast<int16_t>(std::llround(
			12000.0 * std::sin(2.0 * pi * 4.0 * index / frames)));
	auto bank = make_bank(samples, 6400, 1, true, 0, frames);
	safsyn::SynthEngine coherent(6400, 2), rotated(6400, 2);
	coherent.set_soundfont(&bank);
	rotated.set_soundfont(&bank);
	auto phase = settings(safsyn::PhaseMode::Analytic, 1, 3);
	phase.continuous = true;
	rotated.set_phase_settings(phase);
	coherent.note_on(0, 60, 127);
	rotated.note_on(0, 60, 127);
	const auto original = left_channel(render(coherent, 640));
	const auto changed = left_channel(render(rotated, 640));
	double original_energy = 0.0, changed_energy = 0.0, difference = 0.0;

	for (size_t index = frames; index < original.size(); ++index)
	{
		original_energy += original[index] * original[index];
		changed_energy += changed[index] * changed[index];
		difference += (changed[index] - original[index]) * (changed[index] - original[index]);
	}

	const double ratio = std::sqrt(changed_energy / original_energy);
	if (std::abs(ratio - 1.0) >= 1e-3)
		std::cerr << "Analytic periodic tone RMS ratio: " << ratio << '\n';

	check(std::abs(ratio - 1.0) < 1e-3, "analytic rotation preserves the RMS of a periodic tone");
	check(difference > original_energy * 1e-4, "analytic rotation shifts the periodic tone's phase");
	const auto original_magnitude = dft_magnitudes(std::vector<double>(original.begin() + frames,
		original.begin() + frames * 5));
	const auto changed_magnitude = dft_magnitudes(std::vector<double>(changed.begin() + frames,
		changed.begin() + frames * 5));
	const size_t peak = static_cast<size_t>(std::max_element(changed_magnitude.begin(),
		changed_magnitude.end()) - changed_magnitude.begin());
	check(peak == 16 && std::abs(changed_magnitude[peak] / original_magnitude[peak] - 1.0) < 1e-3,
		"analytic rotation keeps the tone's frequency and magnitude");
}

void test_attack_preservation()
{
	auto bank = make_bank(make_signal(64), 1000);
	safsyn::SynthEngine coherent(1000, 2), protected_phase(1000, 2);
	coherent.set_soundfont(&bank);
	protected_phase.set_soundfont(&bank);
	auto phase = settings(safsyn::PhaseMode::Analytic, 1, 9);
	phase.preserve_attack_ms = 5.0f;
	protected_phase.set_phase_settings(phase);
	coherent.note_on(0, 60, 127);
	protected_phase.note_on(0, 60, 127);
	const auto original = render(coherent, 64);
	const auto changed = render(protected_phase, 64);
	check(std::equal(original.begin(), original.begin() + 10, changed.begin()),
		"attack preservation keeps the requested prefix exactly unchanged");
	check(!std::equal(original.begin() + 30, original.end(), changed.begin() + 30),
		"phase processing resumes after the protected attack transition");
}

void test_stereo_uses_one_phase_sheet()
{
	auto bank = make_bank(make_signal(64, 2), 6400, 2);
	safsyn::SynthEngine engine(6400, 2);
	engine.set_soundfont(&bank);
	engine.set_phase_settings(settings(safsyn::PhaseMode::Analytic, 1, 54));
	engine.note_on(0, 60, 127);
	const auto audio = render(engine, 64);
	bool linked = true;
	float worst_ratio = 0.0f;

	for (size_t frame = 0; frame < 64; ++frame)
		if (std::abs(audio[frame * 2]) > 1e-6f)
		{
			worst_ratio = (std::max)(worst_ratio,
				std::abs(audio[frame * 2 + 1] / audio[frame * 2] - 1.0f));
			linked = linked && worst_ratio < 0.0002f;
		}
	if (!linked)
		std::cerr << "Stereo worst shared-sheet ratio error: " << worst_ratio << '\n';

	check(linked, "stereo partners receive the same analytic rotation");
}

void test_loop_seams_and_render_cache_stability()
{
	std::vector<int16_t> samples(64);

	for (size_t index = 0; index < samples.size(); ++index)
		samples[index] = static_cast<int16_t>(std::llround(
			10000.0 * std::sin(2.0 * pi * index / 16.0)));
	auto bank = make_bank(samples, 64, 1, true, 16, 48);

	for (const bool continuous : {false, true})
	{
		safsyn::SynthEngine engine(64, 2);
		engine.set_soundfont(&bank);
		auto phase = settings(safsyn::PhaseMode::Analytic, 1, 5);
		phase.continuous = continuous;
		engine.set_phase_settings(phase);
		engine.note_on(0, 60, 127);
		const auto before = engine.phase_cache_stats();
		const auto audio = render(engine, 144);
		const auto after = engine.phase_cache_stats();
		check(before.cache_bytes == after.cache_bytes &&
			before.cached_variants == after.cached_variants,
			"render_audio constructs no phase cache entries or angles");
		float largest_seam = 0.0f;

		for (size_t frame : {48u, 80u, 112u})
			largest_seam = (std::max)(largest_seam,
				std::abs(audio[frame * 2] - audio[(frame - 1) * 2]));
		check(largest_seam < 0.20f, "periodic phase representation keeps loop seams bounded");
	}
}

void test_voice_stealing_does_not_reassign_survivor_phases()
{
	auto bank = make_bank(make_signal(128), 12800);
	auto phase = settings(safsyn::PhaseMode::Analytic, 1, 222);
	phase.continuous = true;
	safsyn::SynthEngine stolen(12800, 2), explicit_stop(12800, 3);
	stolen.set_soundfont(&bank);
	explicit_stop.set_soundfont(&bank);
	stolen.set_phase_settings(phase);
	explicit_stop.set_phase_settings(phase);

	for (uint8_t note : {60, 61, 62})
	{
		stolen.note_on(0, note, 100);
		explicit_stop.note_on(0, note, 100);
	}

	explicit_stop.note_off(0, 61);
	check(stolen.stats().stolen_voices == 1, "voice-stealing fixture actually steals one voice");
	check(render(stolen, 96) == render(explicit_stop, 96),
		"voice stealing does not alter phases assigned to surviving events");
}

void test_modes_preserve_timing_and_voice_counts()
{
	auto bank = make_bank(make_signal(96), 9600);

	for (const auto mode : {safsyn::PhaseMode::Coherent, safsyn::PhaseMode::Analytic})
	{
		safsyn::SynthEngine engine(9600, 8);
		engine.set_soundfont(&bank);
		engine.set_phase_settings(settings(mode, 8, 19));
		engine.note_on(0, 60, 100);
		engine.note_on(0, 61, 100);
		engine.note_on(0, 62, 100);
		render(engine, 96, 17);
		check(engine.stats().started_voices == 3 && engine.stats().rendered_frames == 96,
			"phase mode preserves dispatch count and rendered timestamps");
		check(engine.phase_cache_stats().failures == 0,
			"phase preprocessing succeeds without coherent fallback");
	}
}

void test_seed_changes_only_phase_assignment()
{
	auto bank = make_bank(make_signal(96), 9600);
	safsyn::SynthEngine first(9600, 8), second(9600, 8);
	first.set_soundfont(&bank);
	second.set_soundfont(&bank);
	auto first_phase = settings(safsyn::PhaseMode::Analytic, 1, 11);
	auto second_phase = settings(safsyn::PhaseMode::Analytic, 1, 12);
	first_phase.continuous = true;
	second_phase.continuous = true;
	first.set_phase_settings(first_phase);
	second.set_phase_settings(second_phase);

	for (uint8_t note : {60, 61, 62})
	{
		first.note_on(0, note, 100);
		second.note_on(0, note, 100);
	}

	const auto first_audio = render(first, 96, 17);
	const auto second_audio = render(second, 96, 31);
	check(first.stats().started_voices == second.stats().started_voices &&
		first.stats().rendered_frames == second.stats().rendered_frames,
		"changing phase seed does not alter dispatch count or timing");
	check(first_audio != second_audio,
		"changing phase seed changes deterministic phase assignment");
}

void test_preparation_preserves_audio_and_warms_all_variants()
{
	auto bank = make_bank(make_signal(127, 2), 12700, 2, true, 19, 113);
	bank.regions.push_back(bank.regions.front()); // Same sample identity, two layers.
	std::vector<safsyn::PhaseSettings> cases;

	for (const auto mode : {safsyn::PhaseMode::Coherent, safsyn::PhaseMode::Analytic})
		cases.push_back(settings(mode, 4, 0xabc));

	auto continuous = settings(safsyn::PhaseMode::Analytic, 4, 0xabc);
	continuous.continuous = true;
	cases.push_back(continuous);

	for (auto phase : cases)
	{
		phase.preserve_attack_ms = 1;
		safsyn::SynthEngine lazy(12700, 1), prepared(12700, 1);

		for (auto* engine : {&lazy, &prepared})
		{
			engine->set_soundfont(&bank);
			engine->set_phase_settings(phase);
			engine->set_voice_model(safsyn::VoiceModel::Cohorts, 512);
			engine->set_render_threads(4);
		}

		safsyn::PhasePreparationProgress last;
		safsyn::PhasePreparationOptions preparation;
		preparation.progress = [&](const auto& progress) { last = progress; };
		check(prepared.prepare_playback(128, preparation), "preparation succeeds");
		const auto warm = prepared.phase_cache_stats();
		const bool transformed = phase.mode != safsyn::PhaseMode::Coherent;
		check(warm.cached_samples == (transformed ? 1 : 0), "preparation deduplicates shared sample layers");
		check(last.completed == last.total && last.cache_bytes == last.total_cache_bytes,
			"preparation completes the entire planned PCM cache");
		check(prepared.stats().started_voices == 0 && prepared.stats().rendered_frames == 0 && warm.assignments == 0,
			"preparation does not play dummy notes or advance the timeline");
		for (unsigned i = 0; i < 128; ++i)
			for (auto* engine : {&lazy, &prepared})
				engine->note_on_batch(static_cast<uint8_t>(i % 16), static_cast<uint8_t>(60 + i % 3),
					static_cast<uint8_t>(40 + i % 70), 3);
		check(render(lazy, 64) == render(prepared, 64), "prepared onset/parallel mix is bit-identical to lazy rendering");
		check(prepared.stats().parallel_render_calls > 0, "prepared phase fixture exercises worker mixing");

		for (unsigned ch = 0; ch < 16; ++ch)
			for (uint8_t note : {60, 61, 62})
				for (auto* engine : {&lazy, &prepared})
					engine->note_off(static_cast<uint8_t>(ch), note);

		check(render(lazy, 64) == render(prepared, 64), "prepared note-off reconstruction preserves audio");
		prepared.reset();
		prepared.note_on(0, 60, 127);
		render(prepared, 64);
		check(prepared.phase_cache_stats().cache_bytes == warm.cache_bytes &&
			prepared.phase_cache_stats().preprocessing_ms == warm.preprocessing_ms && prepared.phase_cache_stats().failures == 0,
			"notes, note-offs, and panic/reset perform no further phase preprocessing");
		check(prepared.prepare_playback(128, preparation) && prepared.phase_cache_stats().preprocessing_ms == warm.preprocessing_ms,
			"repeated preparation reuses the warm cache");
	}
}

void test_parallel_preparation_matches_serial()
{
	safsyn::Soundfont bank;
	bank.sfz_pcm.reserve(8);

	for (uint32_t index = 0; index < 6; ++index)
	{
		const uint8_t channels = index % 3 == 1 ? 2 : 1;
		const size_t frames = 700 + index * 331;
		bank.sfz_pcm.push_back(make_signal(frames, channels));
		safsyn::SampleRegion region;
		region.logical_sample_id = 0x50524550ULL + index;
		region.pcm = bank.sfz_pcm.back().data();
		region.pcm_len = static_cast<uint32_t>(frames);
		region.sample_rate = 12800;
		region.channels = channels;
		region.root_key = static_cast<uint8_t>(60 + index);
		region.lo_key = region.hi_key = static_cast<uint8_t>(60 + index);
		region.attack = region.decay = region.hold = 0.0f;
		region.sustain = 1.0f;

		if (index % 2 == 0)
		{
			region.loop_mode = safsyn::LoopMode::Forward;
			region.loop_start = 100 + index;
			region.loop_end = static_cast<uint32_t>(frames) - 3 * index; // Mostly non-power-of-two.
		}

		bank.regions.push_back(region);
	}

	auto phase = settings(safsyn::PhaseMode::Analytic, 8, 31);
	phase.continuous = true;
	safsyn::SynthEngine serial(12800, 16), parallel(12800, 16);

	for (auto* engine : {&serial, &parallel})
	{
		engine->set_voice_model(safsyn::VoiceModel::Cohorts);
		engine->set_soundfont(&bank);
		engine->set_phase_settings(phase);
	}

	const auto caller = std::this_thread::get_id();
	bool off_thread = false;
	safsyn::PhasePreparationProgress serial_last, parallel_last;
	safsyn::PhasePreparationOptions options;
	options.threads = 1;
	options.progress = [&](const auto& progress) {
		off_thread |= std::this_thread::get_id() != caller;
		serial_last = progress;
	};

	check(serial.prepare_playback(64, options), "serial preparation succeeds");
	options.threads = 4;
	options.progress = [&](const auto& progress) {
		off_thread |= std::this_thread::get_id() != caller;
		parallel_last = progress;
	};

	check(parallel.prepare_playback(64, options), "parallel preparation succeeds");
	check(!off_thread, "preparation progress is reported on the calling thread");
	check(parallel_last.completed == parallel_last.total && parallel_last.total == 6 &&
		parallel_last.cache_bytes == serial_last.cache_bytes &&
		parallel.phase_cache_stats().analytic_samples == 6,
		"parallel preparation completes every unique sample");
	for (auto* engine : {&serial, &parallel})
		for (uint8_t note = 60; note < 66; ++note)
			engine->note_on(0, note, 100);

	check(render(serial, 2048) == render(parallel, 2048),
		"parallel preparation builds a bit-identical analytic cache");
}

void test_preparation_budget_and_cancellation()
{
	auto bank = make_bank(make_signal(127), 12700);

	for (uint64_t layer = 1; layer < 4; ++layer)
	{
		auto region = bank.regions.front();
		region.logical_sample_id += layer; // Distinct samples, one transform each.
		bank.regions.push_back(region);
	}

	safsyn::PhaseProcessor processor;
	processor.configure(settings(safsyn::PhaseMode::Analytic, 4));
	safsyn::PhasePreparationOptions options;
	options.maximum_cache_bytes = 1;
	bool rejected = false;

	try
	{
		processor.prepare(bank.regions, options);
	}
	catch (const std::length_error&)
	{
		rejected = true;
	}

	check(rejected && processor.stats().cache_bytes == 0 && processor.stats().cached_samples == 0,
		"oversized phase caches fail before any cache entry or PCM allocation");
	std::stop_source stop;
	options = {};
	options.stop = stop.get_token();
	options.threads = 1;
	options.progress = [&](const auto& p)
	{
		if (p.completed == 1)
			stop.request_stop();
	};

	check(!processor.prepare(bank.regions, options), "preparation stops between samples");
	check(processor.stats().analytic_samples == 1 && processor.stats().failures == 0,
		"cancelled preparation keeps completed samples without coherent fallback");
	check(processor.prepare(bank.regions) && processor.stats().analytic_samples == 4,
		"partially prepared cache can resume safely");
	processor.clear();
	processor.configure(settings(safsyn::PhaseMode::Analytic));
	auto large = make_bank(make_signal(1048576), 48000);
	std::atomic<bool> begun{false};
	std::stop_source interrupt;
	options = {};
	options.stop = interrupt.get_token();
	options.progress = [&](const auto&) { begun.store(true); };
	std::jthread canceller([&] {
		while (!begun.load())
			std::this_thread::yield();

		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		interrupt.request_stop();
	});

	const auto started = std::chrono::steady_clock::now();
	check(!processor.prepare(large.regions, options), "long FFT preparation is cancellable inside the first sample");
	check(std::chrono::steady_clock::now() - started < std::chrono::seconds(5), "FFT cancellation is prompt");
	check(processor.stats().analytic_samples == 0 && processor.stats().cache_bytes == 0 && processor.stats().failures == 0,
		"cancelled FFT does not publish partial PCM or report a playback fallback");
}

// Every pointer, rotation and scale an assignment exposes, bit for bit.
bool same_analytic_state(safsyn::PhaseProcessor& left, safsyn::PhaseProcessor& right,
	const safsyn::Soundfont& bank)
{
	for (size_t id = 0; id < bank.regions.size(); ++id)
	{
		const auto& region = bank.regions[id];

		for (uint64_t onset = 0; onset < 16; ++onset)
		{
			const auto a = left.assign(region, id, onset, 0, 60);
			const auto b = right.assign(region, id, onset, 0, 60);
			if (a.kind != safsyn::PhaseVoiceState::Kind::Analytic || a.kind != b.kind ||
				a.cosine != b.cosine || a.sine != b.sine ||
				a.scale_left != b.scale_left || a.scale_right != b.scale_right ||
				!std::equal(a.quadrature_left, a.quadrature_left + region.pcm_len, b.quadrature_left) ||
				!std::equal(a.quadrature_right, a.quadrature_right + region.pcm_len, b.quadrature_right))
				return false;
		}
	}

	return true;
}

void test_disk_cache_round_trip()
{
	namespace fs = std::filesystem;
	const fs::path directory = fs::temp_directory_path() /
		("safsyn-phase-cache-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	auto bank = make_bank(make_signal(3001), 12000, 1, true, 100, 2900);
	bank.sfz_pcm.push_back(make_signal(2048, 2));
	auto stereo = bank.regions.front();
	stereo.logical_sample_id += 1;
	stereo.pcm = bank.sfz_pcm.back().data();
	stereo.pcm_len = 2048;
	stereo.channels = 2;
	stereo.loop_mode = safsyn::LoopMode::None;
	bank.regions.push_back(stereo);
	auto layer = bank.regions.front(); // Same PCM under another region and id.
	layer.logical_sample_id += 2;
	bank.regions.push_back(layer);
	bank.regions[0].pcm = bank.sfz_pcm.front().data();
	bank.regions[2].pcm = bank.sfz_pcm.front().data();

	safsyn::PhasePreparationOptions options;
	options.disk_cache_directory = directory;
	options.threads = 2;
	const auto phase = settings(safsyn::PhaseMode::Analytic, 8, 11);
	auto count_files = [&] {
		size_t files = 0;

		for (const auto& item : fs::directory_iterator(directory))
			files += item.path().extension() == ".safphase";

		return files;
	};

	safsyn::PhaseProcessor reference, first, second;
	reference.configure(phase);
	first.configure(phase);
	second.configure(phase);
	check(reference.prepare(bank.regions), "reference preparation without a disk cache");
	check(first.prepare(bank.regions, options) && first.stats().disk_loaded_samples == 0 &&
		first.stats().disk_written_bytes > 0 && count_files() == 1,
		"a cold preparation writes one disk cache file");
	check(second.prepare(bank.regions, options) && second.stats().disk_loaded_samples == 3 &&
		second.stats().disk_written_bytes == 0 && second.stats().analytic_samples == 3,
		"a warm preparation loads every unique sample from disk");
	check(same_analytic_state(reference, second, bank),
		"disk-loaded quadratures and rotations equal computed ones bit for bit");

	// Changed PCM must miss, not load the old quadrature.
	bank.sfz_pcm.back()[10] = static_cast<int16_t>(bank.sfz_pcm.back()[10] + 1);
	safsyn::PhaseProcessor edited, edited_reference;
	edited.configure(phase);
	edited_reference.configure(phase);
	check(edited_reference.prepare(bank.regions), "edited bank reference preparation");
	check(edited.prepare(bank.regions, options) && edited.stats().disk_loaded_samples == 0 &&
		count_files() == 2 && same_analytic_state(edited_reference, edited, bank),
		"edited sample content misses the old cache file");

	// A truncated file is ignored, recomputed and replaced. Over budget, the
	// write also drops the older file and keeps the one just written.
	for (const auto& item : fs::directory_iterator(directory))
		if (item.path().extension() == ".safphase")
			fs::resize_file(item.path(), fs::file_size(item.path()) - 4);

	options.maximum_disk_cache_bytes = 1;
	safsyn::PhaseProcessor damaged;
	damaged.configure(phase);
	check(damaged.prepare(bank.regions, options) && damaged.stats().disk_loaded_samples == 0 &&
		damaged.stats().disk_written_bytes > 0 && same_analytic_state(edited_reference, damaged, bank),
		"a damaged cache file is recomputed");
	check(count_files() == 1, "least recently used cache files are pruned");
	safsyn::PhaseProcessor reloaded;
	reloaded.configure(phase);
	check(reloaded.prepare(bank.regions, options) && reloaded.stats().disk_loaded_samples == 3 &&
		same_analytic_state(edited_reference, reloaded, bank), "the rewritten cache file loads");

	std::stop_source stop;
	stop.request_stop();
	options.stop = stop.get_token();
	safsyn::PhaseProcessor cancelled;
	cancelled.configure(phase);
	check(!cancelled.prepare(bank.regions, options) && cancelled.stats().analytic_samples == 0,
		"a cancelled preparation loads nothing");

	std::error_code ignored;
	fs::remove_all(directory, ignored);
}
} // namespace

int main()
{
	test_preparation_matches_reference_fft();
	test_analytic_unison_onsets();
	test_analytic_source_ticks();
	test_strength_zero_is_coherent();
	test_determinism_and_block_invariance();
	test_pool_one_is_mutually_coherent();
	test_pool_sizes_generate_distinct_variants();
	test_pool_rotations_are_reused_exactly();
	test_continuous_analytic_is_not_pool_quantized();
	test_analytic_rotation_preserves_periodic_tone();
	test_attack_preservation();
	test_stereo_uses_one_phase_sheet();
	test_loop_seams_and_render_cache_stability();
	test_voice_stealing_does_not_reassign_survivor_phases();
	test_modes_preserve_timing_and_voice_counts();
	test_seed_changes_only_phase_assignment();
	test_preparation_preserves_audio_and_warms_all_variants();
	test_parallel_preparation_matches_serial();
	test_preparation_budget_and_cancellation();
	test_disk_cache_round_trip();

	if (failures != 0)
	{
		std::cerr << failures << " phase test(s) failed\n";
		return 1;
	}

	std::cout << "All phase policy tests passed\n";
	return 0;
}
