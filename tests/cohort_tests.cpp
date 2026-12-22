#include "core.h"
#include "cpu_features.h"
#include "scoped_denormals.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <vector>

namespace
{
int failures = 0;

void check(bool condition, const char* message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << '\n';
		++failures;
	}
}

safsyn::Soundfont make_bank(uint32_t sample_rate, bool stereo = false,
	float attack = 0.0f, float release = 0.02f)
{
	safsyn::Soundfont bank;
	const uint32_t frames = 257;
	bank.sfz_pcm.emplace_back(static_cast<size_t>(frames) * (stereo ? 2 : 1));
	auto& pcm = bank.sfz_pcm.back();

	for (uint32_t frame = 0; frame < frames; ++frame)
	{
		const double phase = 2.0 * 3.14159265358979323846 * frame / 31.0;
		pcm[static_cast<size_t>(frame) * (stereo ? 2 : 1)] =
			static_cast<int16_t>(std::sin(phase) * 12000.0);
		if (stereo)
			pcm[static_cast<size_t>(frame) * 2 + 1] =
				static_cast<int16_t>(std::cos(phase * 0.73) * 9000.0);
	}

	safsyn::SampleRegion region;
	region.logical_sample_id = stereo ? 0x53544552454fULL : 0x4d4f4e4fULL;
	region.pcm = pcm.data();
	region.pcm_len = frames;
	region.sample_rate = sample_rate;
	region.channels = stereo ? 2 : 1;
	region.root_key = 60;
	region.loop_mode = safsyn::LoopMode::Forward;
	region.loop_start = 0;
	region.loop_end = frames;
	region.attack = attack;
	region.decay = 0.015f;
	region.sustain = 0.72f;
	region.release = release;
	bank.regions.push_back(region);
	return bank;
}

safsyn::Soundfont make_linked_stereo_bank(uint32_t sample_rate)
{
	safsyn::Soundfont bank;
	constexpr uint32_t frames = 257;
	bank.sfz_pcm.emplace_back(frames);
	bank.sfz_pcm.emplace_back(frames);

	for (uint32_t frame = 0; frame < frames; ++frame)
	{
		bank.sfz_pcm[0][frame] = static_cast<int16_t>(
			std::sin(frame * 0.19) * 11000.0);
		bank.sfz_pcm[1][frame] = static_cast<int16_t>(
			std::cos(frame * 0.13) * 7000.0);
	}

	safsyn::SampleRegion region;
	region.logical_sample_id = 0x4c494e4b4544ULL;
	region.pcm = bank.sfz_pcm[0].data();
	region.pcm_right = bank.sfz_pcm[1].data();
	region.pcm_len = frames;
	region.sample_rate = sample_rate;
	region.channels = 2;
	region.root_key = 60;
	region.loop_mode = safsyn::LoopMode::Forward;
	region.loop_start = 0;
	region.loop_end = frames;
	region.attack = 0.0f;
	region.sustain = 1.0f;
	region.release = 0.02f;
	bank.regions.push_back(region);
	return bank;
}

std::vector<float> render(safsyn::SynthEngine& engine, uint32_t frames,
	uint32_t block = 0)
{
	std::vector<float> audio(static_cast<size_t>(frames) * 2);
	if (block == 0)
		block = frames;

	uint32_t cursor = 0;

	while (cursor < frames)
	{
		const uint32_t count = (std::min)(block, frames - cursor);
		engine.render_audio(audio.data() + static_cast<size_t>(cursor) * 2, count);
		cursor += count;
	}

	return audio;
}

bool close_audio(const std::vector<float>& left, const std::vector<float>& right,
	double absolute = 2e-4, double relative = 2e-5)
{
	if (left.size() != right.size())
		return false;

	for (size_t index = 0; index < left.size(); ++index)
	{
		const double difference = std::abs(static_cast<double>(left[index]) - right[index]);
		const double scale = (std::max)(std::abs(static_cast<double>(left[index])),
			std::abs(static_cast<double>(right[index])));
		if (difference > absolute + relative * scale)
			return false;
	}

	return true;
}

void print_largest_error(const std::vector<float>& left, const std::vector<float>& right)
{
	size_t largest_index = 0;
	double largest = 0.0;

	for (size_t index = 0; index < (std::min)(left.size(), right.size()); ++index)
	{
		const double difference = std::abs(static_cast<double>(left[index]) - right[index]);

		if (difference > largest)
		{
			largest = difference;
			largest_index = index;
		}
	}

	std::cerr << "largest lifecycle error index=" << largest_index << " reference="
		<< left[largest_index] << " cohort=" << right[largest_index]
		<< " absolute=" << largest << '\n';
}

void configure_pair(safsyn::SynthEngine& reference, safsyn::SynthEngine& cohorts,
	const safsyn::Soundfont& bank, const safsyn::PhaseSettings& phase = {})
{
	reference.set_soundfont(&bank);
	reference.set_phase_settings(phase);
	cohorts.set_voice_model(safsyn::VoiceModel::Cohorts);
	cohorts.set_soundfont(&bank);
	cohorts.set_phase_settings(phase);
}

void test_duplicate_equivalence(safsyn::PhaseSettings phase, bool stereo,
	const char* message)
{
	constexpr uint32_t copies = 1000;
	auto bank = make_bank(4000, stereo);
	safsyn::SynthEngine reference(4000, copies + 8);
	safsyn::SynthEngine cohorts(4000, 8);
	configure_pair(reference, cohorts, bank, phase);

	for (uint32_t index = 0; index < copies; ++index)
		reference.note_on(0, 60, 100);

	cohorts.note_on_batch(0, 60, 100, copies);
	const auto expected = render(reference, 160);
	const auto actual = render(cohorts, 160);
	check(close_audio(expected, actual), message);
	check(cohorts.stats().logical_voices_started == copies &&
		cohorts.stats().logical_voices_merged == copies - 1 &&
		cohorts.stats().peak_active_logical_voices == copies &&
		cohorts.stats().peak_active_cohorts == 1 &&
		cohorts.stats().maximum_cohort_multiplicity == copies,
		"duplicate batch reports one physical cohort and all logical identities");
}

void test_coherent_and_phase_duplicates()
{
	test_duplicate_equivalence({}, false,
		"coherent cohort multiplicity matches generously sized individual voices");
	safsyn::PhaseSettings finite;
	finite.mode = safsyn::PhaseMode::Analytic;
	finite.pool_size = 32;
	finite.seed = 17;
	test_duplicate_equivalence(finite, false,
		"finite analytic coefficient sums match individual event phases");
	safsyn::PhaseSettings continuous = finite;
	continuous.continuous = true;
	continuous.preserve_attack_ms = 8.0f;
	test_duplicate_equivalence(continuous, true,
		"continuous stereo analytic sums and protected attacks match individual voices");
}

void test_singleton_bit_exact_modes()
{
	auto bank = make_bank(3200, true);
	std::vector<safsyn::PhaseSettings> phases;

	for (const auto mode : {safsyn::PhaseMode::Coherent, safsyn::PhaseMode::Analytic,
		safsyn::PhaseMode::Analytic})
	{
		safsyn::PhaseSettings phase;
		phase.mode = mode;
		phase.seed = 44;
		phase.pool_size = 8;
		phases.push_back(phase);
	}

	phases[2].continuous = true;

	for (const auto& phase : phases)
	{
		safsyn::SynthEngine reference(3200, 4), cohort(3200, 4);
		configure_pair(reference, cohort, bank, phase);
		reference.note_on(0, 60, 99);
		cohort.note_on(0, 60, 99);
		const auto expected = render(reference, 96);
		const auto actual = render(cohort, 96);
		check(expected == actual,
			"an unmerged cohort preserves the exact individual phase arithmetic path");
	}
}

std::vector<float> lifecycle_render(safsyn::SynthEngine& engine, bool batched)
{
	std::vector<float> audio;
	auto append = [&](uint32_t frames, uint32_t block = 0) {
		auto part = render(engine, frames, block);
		audio.insert(audio.end(), part.begin(), part.end());
	};

	if (batched)
		engine.note_on_batch(0, 60, 110, 12);
	else
		for (uint32_t index = 0; index < 12; ++index)
			engine.note_on(0, 60, 110);

	append(7);
	if (batched)
		engine.note_off_batch(0, 60, 3);
	else
		for (uint32_t index = 0; index < 3; ++index)
			engine.note_off(0, 60);

	append(9);
	engine.control_change(0, 64, 127);
	if (batched)
		engine.note_off_batch(0, 60, 4);
	else
		for (uint32_t index = 0; index < 4; ++index)
			engine.note_off(0, 60);

	append(5);
	engine.control_change(0, 101, 0);
	engine.control_change(0, 100, 0);
	engine.control_change(0, 6, 12);
	engine.set_pitch_bend(0, 10240);
	engine.control_change(0, 10, 35);
	engine.control_change(0, 7, 103);
	engine.control_change(0, 11, 89);
	append(11);
	engine.control_change(0, 72, 47);
	engine.control_change(0, 64, 0);
	append(35);
	if (batched)
		engine.note_off_batch(0, 60, 5);
	else
		for (uint32_t index = 0; index < 5; ++index)
			engine.note_off(0, 60);

	append(100);
	return audio;
}

void test_lifecycle_split_and_controls()
{
	auto bank = make_bank(2000, true, 0.02f, 0.025f);
	safsyn::PhaseSettings phase;
	phase.mode = safsyn::PhaseMode::Analytic;
	phase.continuous = true;
	phase.seed = 1234;
	phase.preserve_attack_ms = 12.0f;
	safsyn::SynthEngine reference(2000, 32);
	safsyn::SynthEngine cohorts(2000, 4);
	configure_pair(reference, cohorts, bank, phase);
	const auto expected = lifecycle_render(reference, false);
	const auto actual = lifecycle_render(cohorts, true);
	const bool equivalent = close_audio(expected, actual, 3e-4, 3e-5);
	if (!equivalent)
		print_largest_error(expected, actual);

	check(equivalent, "attack/decay note-offs, sustain and CC72 release, pitch, pan, volume, and expression match");
	check(cohorts.stats().cohort_splits != 0 && cohorts.stats().cohorts_created > 1,
		"individual note-offs split release cohorts from sustaining multiplicity");
}

void test_sustained_note_off_matching()
{
	for (const auto mode : {safsyn::PhaseMode::Coherent, safsyn::PhaseMode::Analytic})
	{
		auto bank = make_bank(2000, true, 0.0f, 0.012f);
		safsyn::PhaseSettings phase;
		phase.mode = mode;
		safsyn::SynthEngine reference(2000, 1024), cohorts(2000, 4);
		configure_pair(reference, cohorts, bank, phase);
		auto both = [&](auto operation)
		{
			operation(reference);
			operation(cohorts);
		};

		auto compare = [&](uint32_t frames) {
			check(close_audio(render(reference, frames), render(cohorts, frames), 4e-4, 5e-5),
				"held-note matching past sustained batches preserves audio and LIFO release order");
			check(reference.active_voice_count() == cohorts.active_voice_count(),
				"held-note matching preserves sustained and released voice counts");
		};

		both([](auto& engine) {
			engine.control_change(0, 64, 127);

			// Separate logical batches, with different gains to expose a wrong
			// note-off match even when cohorts share one onset frame.
			for (unsigned i = 0; i < 96; ++i)
				engine.note_on(0, 60, static_cast<uint8_t>(40 + i % 80));

			for (unsigned i = 0; i < 64; ++i)
				engine.note_off(0, 60);

			engine.note_on(0, 60, 119);
			engine.note_off_batch(0, 60, 9);
			engine.note_on_batch(0, 62, 88, 7);
			engine.note_off_batch(0, 62, 3);
			engine.note_on(0, 62, 99);
			engine.note_off_batch(0, 62, 2);
			engine.note_off_batch(0, 62, 4);
		});

		compare(32);
		both([](auto& engine) { engine.control_change(0, 64, 0); });
		compare(80); // pedal-up prunes the released suffix
		both([](auto& engine) {
			// A burst on another key must leave the older held notes intact.
			for (unsigned i = 0; i < 40; ++i)
				engine.note_on(0, 67, 77);

			engine.note_off_batch(0, 60, 24);
			engine.note_off_batch(0, 67, 40);
		});

		compare(80);
		both([](auto& engine) {
			engine.control_change(0, 64, 127);

			for (unsigned i = 0; i < 80; ++i)
				engine.note_on(0, 60, 70);

			engine.control_change(0, 123, 0);

			for (unsigned i = 0; i < 24; ++i)
			{
				engine.note_on(0, 60, 95);
				engine.note_off_batch(0, 60, 2); // includes an unmatched note-off
			}

			engine.control_change(0, 64, 0);
		});

		compare(80);
		both([](auto& engine) {
			engine.control_change(0, 64, 127);
			engine.note_on(0, 60, 72);
			engine.note_off(0, 60);
			engine.control_change(0, 120, 0);
			engine.note_on(0, 60, 84);
			engine.note_off(0, 60);
			engine.control_change(0, 64, 0);
		});

		compare(80);
		check(cohorts.active_voice_count() == 0,
			"sustain, All Notes Off and All Sound Off leave no unmatched held voices");
	}
}

// A note-off during the attack lets the attack finish before the release, as
// BASSMIDI does. Live dispatch can deliver a short note's on and off on the
// same frame, and such a note must still sound.
void test_note_stack_reuse()
{
	auto bank = make_bank(48000, false, 0.0f, 0.0f);
	auto layer = bank.regions.front();
	layer.lo_vel = 100;
	bank.regions.push_back(layer);
	safsyn::SynthEngine engine(48000, 1);
	engine.set_voice_model(safsyn::VoiceModel::Cohorts, 0);
	engine.set_soundfont(&bank);

	// Fill every channel/key pair, then reuse those stacks on different keys.
	for (int pass = 0; pass < 2; ++pass)
	{
		for (uint8_t channel = 0; channel < 16; ++channel)
			for (uint8_t note = 0; note < 128; ++note)
			{
				engine.note_on(channel, note, 90);
				engine.note_on(channel, note, 110);
			}
		check(engine.active_voice_count() == 16 * 128 * 3, "all keys retain both onsets");

		for (uint8_t channel = 0; channel < 16; ++channel)
		{
			engine.control_change(channel, 64, 127);

			for (uint8_t note = 0; note < 128; ++note)
				engine.note_off(channel, note);

			engine.control_change(channel, 64, 0);
		}

		check(engine.active_voice_count() == 16 * 128, "pedal-up releases both layers of the newer onset");

		for (uint8_t channel = 0; channel < 16; ++channel)
			engine.control_change(channel, 123, 0);

		check(engine.active_voice_count() == 0, "all notes off drains every stack");
	}
}

void test_note_off_during_attack()
{
	auto bank = make_bank(4000, false, 0.01f, 0.02f);
	auto peak = [](const std::vector<float>& audio) {
		float result = 0.0f;

		for (const float sample : audio)
			result = (std::max)(result, std::abs(sample));

		return result;
	};

	safsyn::SynthEngine held(4000, 4);
	held.set_soundfont(&bank);
	held.note_on(0, 60, 100);
	const float full = peak(render(held, 200));

	for (const uint32_t length : {0u, 1u, 20u})
	{
		safsyn::SynthEngine reference(4000, 4), cohorts(4000, 4);
		configure_pair(reference, cohorts, bank);
		auto play = [length](safsyn::SynthEngine& engine) {
			engine.note_on(0, 60, 100);
			auto audio = render(engine, length);
			engine.note_off(0, 60);
			const auto rest = render(engine, 200 - length);
			audio.insert(audio.end(), rest.begin(), rest.end());
			return audio;
		};

		const auto expected = play(reference);
		const auto actual = play(cohorts);
		check(close_audio(expected, actual),
			"a note released during its attack matches across voice models");
		check(peak(expected) > 0.95f * full && peak(actual) > 0.95f * full,
			"a note released during its attack still reaches full level");
		check(reference.active_voice_count() == 0 && cohorts.active_voice_count() == 0,
			"a note released during its attack ends after its release");
	}
}

void test_controller_contract_equivalence()
{
	auto bank = make_bank(2000, true, 0.0f, 0.004f);
	safsyn::SynthEngine reference(2000, 64), cohorts(2000, 4);
	configure_pair(reference, cohorts, bank);
	std::vector<float> expected, actual;
	auto append = [&](uint32_t frames) {
		auto reference_part = render(reference, frames);
		auto cohort_part = render(cohorts, frames);
		expected.insert(expected.end(), reference_part.begin(), reference_part.end());
		actual.insert(actual.end(), cohort_part.begin(), cohort_part.end());
	};

	for (uint32_t index = 0; index < 12; ++index)
		reference.note_on(0, 60, 110);

	cohorts.note_on_batch(0, 60, 110, 12);
	reference.control_change(0, 7, 73);
	cohorts.control_change(0, 7, 73);
	reference.control_change(0, 39, 91);
	cohorts.control_change(0, 39, 91);
	reference.control_change(0, 11, 88);
	cohorts.control_change(0, 11, 88);
	reference.control_change(0, 43, 27);
	cohorts.control_change(0, 43, 27);
	reference.control_change(0, 10, 100);
	cohorts.control_change(0, 10, 100);
	reference.control_change(0, 42, 11);
	cohorts.control_change(0, 42, 11);
	reference.set_master_volume(12000);
	cohorts.set_master_volume(12000);
	append(17);
	reference.control_change(0, 64, 127);
	cohorts.control_change(0, 64, 127);
	reference.control_change(0, 123, 0);
	cohorts.control_change(0, 123, 0);
	append(9);
	reference.control_change(0, 64, 0);
	cohorts.control_change(0, 64, 0);
	append(12);

	for (uint32_t index = 0; index < 7; ++index)
		reference.note_on(0, 64, 100);

	cohorts.note_on_batch(0, 64, 100, 7);
	append(3);
	reference.control_change(0, 120, 0);
	cohorts.control_change(0, 120, 0);
	append(5);
	check(close_audio(expected, actual) && reference.active_voice_count() == 0 &&
		cohorts.active_voice_count() == 0 && cohorts.active_cohort_count() == 0,
		"14-bit controllers, master volume, sustained All Notes Off, and CC120 match cohorts");
}

std::vector<float> filtered_lifecycle(safsyn::SynthEngine& engine, uint32_t copies,
	uint32_t block)
{
	std::vector<float> audio;
	auto append = [&](uint32_t frames) {
		const auto part = render(engine, frames, block);
		audio.insert(audio.end(), part.begin(), part.end());
	};

	engine.note_on_batch(0, 60, 110, copies);
	append(37);

	// Separate calls at one frame exercise cached release-cohort merging.
	for (uint32_t index = 0; index < copies / 3; ++index)
		engine.note_off(0, 60);

	engine.control_change(0, 74, 60);
	engine.control_change(0, 71, 69);
	append(7);
	engine.control_change(0, 74, 127);
	append(11);
	engine.control_change(0, 74, 48); // Reverse an unfinished bypass ramp.
	append(137);
	engine.control_change(0, 64, 127);
	engine.note_off_batch(0, 60, copies - copies / 3);
	append(41);
	engine.control_change(0, 72, 55);
	engine.control_change(0, 64, 0);
	append(120);
	engine.control_change(0, 121, 0);
	append(512);
	engine.control_change(0, 71, 127);
	engine.control_change(0, 74, 0);
	append(1200);
	check(engine.active_voice_count() == 0,
		"filtered voices retire after sustained and split releases");
	engine.control_change(0, 121, 0);
	engine.note_on(0, 60, 110);
	append(71);
	return audio;
}

void test_filtered_phase_splits()
{
	for (const bool stereo : {false, true})
		for (const auto mode : {safsyn::PhaseMode::Coherent, safsyn::PhaseMode::Analytic})
			for (const uint32_t copies : {1u, 31u})
			{
				auto bank = make_bank(16000, stereo, 0.005f, 0.08f);
				bank.regions[0].filter_cutoff_cents = 8300.0f;
				bank.regions[0].filter_resonance_cb = 40.0f;
				safsyn::PhaseSettings phase;
				phase.mode = mode;
				phase.seed = 44;
				phase.pool_size = 8;
				phase.continuous = true;
				phase.preserve_attack_ms = 2.0f;
				safsyn::SynthEngine reference(16000, 64), cohorts(16000, 4), split(16000, 4);
				configure_pair(reference, cohorts, bank, phase);
				split.set_voice_model(safsyn::VoiceModel::Cohorts);
				split.set_soundfont(&bank);
				split.set_phase_settings(phase);
				const auto expected = filtered_lifecycle(reference, copies, 0);
				const auto actual = filtered_lifecycle(cohorts, copies, 0);
				const auto blocked = filtered_lifecycle(split, copies, 7);
				const bool equivalent = close_audio(expected, actual);
				if (!equivalent)
					print_largest_error(expected, actual);

				check(equivalent,
					"filter histories survive phase cancellation, protected attacks, and partial note-offs");
				check(actual == blocked,
					"filter automation and release output are bit-identical across render block sizes");
				check(std::all_of(actual.begin(), actual.end(), [](float x) { return std::isfinite(x); }),
					"rapid filter automation remains finite in every phase mode");
			}
}

void test_linked_stereo_and_one_shot()
{
	auto linked = make_linked_stereo_bank(3000);
	safsyn::PhaseSettings phase;
	phase.mode = safsyn::PhaseMode::Analytic;
	phase.continuous = true;
	phase.seed = 808;
	safsyn::SynthEngine reference(3000, 520), cohorts(3000, 4);
	configure_pair(reference, cohorts, linked, phase);

	for (uint32_t index = 0; index < 500; ++index)
		reference.note_on(0, 60, 101);

	cohorts.note_on_batch(0, 60, 101, 500);
	check(close_audio(render(reference, 96), render(cohorts, 96)),
		"linked planar stereo samples retain independent analytic coefficient sums");

	auto one_shot = make_bank(1000);
	one_shot.regions[0].loop_mode = safsyn::LoopMode::OneShot;
	safsyn::SynthEngine one_reference(1000, 16), one_cohorts(1000, 2);
	configure_pair(one_reference, one_cohorts, one_shot);

	for (uint32_t index = 0; index < 5; ++index)
		one_reference.note_on(0, 60, 100);

	one_cohorts.note_on_batch(0, 60, 100, 5);
	auto before_reference = render(one_reference, 8);
	auto before_cohorts = render(one_cohorts, 8);

	for (uint32_t index = 0; index < 5; ++index)
		one_reference.note_off(0, 60);

	one_cohorts.note_off_batch(0, 60, 5);
	auto after_reference = render(one_reference, 80);
	auto after_cohorts = render(one_cohorts, 80);
	before_reference.insert(before_reference.end(), after_reference.begin(), after_reference.end());
	before_cohorts.insert(before_cohorts.end(), after_cohorts.begin(), after_cohorts.end());
	check(close_audio(before_reference, before_cohorts),
		"one-shot cohorts ignore note-off and continue sample playback like individual voices");

	auto layered = make_bank(1000);
	layered.regions[0].hi_vel = 100;
	auto one_shot_region = layered.regions[0];
	one_shot_region.logical_sample_id = 0x4f4e4553484f54ULL;
	one_shot_region.lo_vel = 101;
	one_shot_region.hi_vel = 127;
	one_shot_region.loop_mode = safsyn::LoopMode::OneShot;
	layered.regions.push_back(one_shot_region);
	safsyn::SynthEngine layered_reference(1000, 8), layered_cohorts(1000, 2);
	configure_pair(layered_reference, layered_cohorts, layered);
	layered_reference.note_on(0, 60, 90);
	layered_cohorts.note_on(0, 60, 90);
	layered_reference.note_on(0, 60, 120);
	layered_cohorts.note_on(0, 60, 120);
	auto layered_expected = render(layered_reference, 8);
	auto layered_actual = render(layered_cohorts, 8);
	layered_reference.note_off(0, 60);
	layered_reference.note_off(0, 60);
	layered_cohorts.note_off_batch(0, 60, 2);
	auto blocked_expected = render(layered_reference, 16);
	auto blocked_actual = render(layered_cohorts, 16);
	layered_expected.insert(layered_expected.end(), blocked_expected.begin(), blocked_expected.end());
	layered_actual.insert(layered_actual.end(), blocked_actual.begin(), blocked_actual.end());
	auto expired_expected = render(layered_reference, 260);
	auto expired_actual = render(layered_cohorts, 260);
	layered_expected.insert(layered_expected.end(), expired_expected.begin(), expired_expected.end());
	layered_actual.insert(layered_actual.end(), expired_actual.begin(), expired_actual.end());
	layered_reference.note_off(0, 60);
	layered_cohorts.note_off(0, 60);
	auto released_expected = render(layered_reference, 40);
	auto released_actual = render(layered_cohorts, 40);
	layered_expected.insert(layered_expected.end(), released_expected.begin(), released_expected.end());
	layered_actual.insert(layered_actual.end(), released_actual.begin(), released_actual.end());
	check(close_audio(layered_expected, layered_actual),
		"newer one-shot identities block older same-note LIFO releases until sample completion");

	for (auto* engine : {&layered_reference, &layered_cohorts})
	{
		engine->reset();
		engine->control_change(0, 64, 127);
		engine->note_on(0, 60, 80); // older held note
		engine->note_on(0, 60, 95);
		engine->note_off(0, 60); // retained sustained gap
		engine->note_on(0, 60, 120); // one-shot above the gap
		engine->note_off_batch(0, 60, 3);
	}

	check(close_audio(render(layered_reference, 8), render(layered_cohorts, 8)),
		"one-shot above a sustained gap still blocks the older held note");
	for (auto* engine : {&layered_reference, &layered_cohorts})
		engine->control_change(0, 64, 0);

	check(close_audio(render(layered_reference, 280), render(layered_cohorts, 280)),
		"pedal-up and one-shot completion preserve held-note matching across a sustained gap");
	for (auto* engine : {&layered_reference, &layered_cohorts})
		engine->note_off(0, 60);

	check(close_audio(render(layered_reference, 40), render(layered_cohorts, 40)) &&
		layered_cohorts.active_voice_count() == 0,
		"a completed one-shot resumes the older held prefix after the sustained suffix retires");
}

void test_cross_run_merging_and_dynamic_growth()
{
	auto bank = make_bank(1000);
	safsyn::SynthEngine merged(1000, 2);
	merged.set_voice_model(safsyn::VoiceModel::Cohorts);
	merged.set_soundfont(&bank);
	merged.note_on_batch(0, 60, 100, 3);
	merged.note_on_batch(0, 61, 100, 2);
	merged.note_on_batch(0, 60, 100, 4);
	check(merged.active_voice_count() == 9 && merged.active_cohort_count() == 2 &&
		merged.stats().logical_voices_merged == 7,
		"compatible cohorts merge across interleaved same-sample note runs");
	merged.note_off_batch(0, 60, 7);
	check(merged.active_cohort_count() == 2 && merged.stats().cohort_merges >= 8,
		"simultaneous releases from separate logical batches join one exact release cohort");

	safsyn::SynthEngine dynamic(1000, 1);
	dynamic.set_voice_model(safsyn::VoiceModel::Cohorts);
	dynamic.set_soundfont(&bank);

	for (uint32_t index = 0; index < 1024; ++index)
	{
		dynamic.control_change(0, 1, static_cast<uint8_t>(index & 0x7f));
		dynamic.note_on(0, static_cast<uint8_t>(index & 0x7f),
			static_cast<uint8_t>(64 + (index & 0x3f)));
	}

	check(dynamic.active_cohort_count() == 1024 && dynamic.active_voice_count() == 1024 &&
		dynamic.stats().stolen_voices == 0 && dynamic.stats().cohort_capacity_steals == 0,
		"offline cohorts grow beyond the constructor reserve without implicit stealing");
}

void test_onset_controller_changes()
{
	for (auto mode : {safsyn::PhaseMode::Coherent, safsyn::PhaseMode::Analytic})
	for (uint8_t controller : {7, 39, 10, 42, 11, 43})
	{
		auto bank = make_bank(48000);
		safsyn::SynthEngine reference(48000, 16), cohorts(48000, 16);
		cohorts.set_voice_model(safsyn::VoiceModel::Cohorts, 16);

		for (auto *engine : {&reference, &cohorts})
		{
			engine->set_soundfont(&bank);
			safsyn::PhaseSettings phase;
			phase.mode = mode;
			engine->set_phase_settings(phase);
			engine->note_on(0, 60, 100);
			engine->control_change(0, controller, 20);
			engine->note_on(0, 60, 100);
		}

		check(close_audio(render(reference, 256), render(cohorts, 256), 1e-6, 1e-6),
			"same-frame notes across gain controllers retain their distinct gain histories");
	}
}

void test_deferred_attacks()
{
	// The uncapped engine initializes every voice immediately. A finite limit
	// enables deferral, with enough room here to compare the same slot order.
	auto bank = make_bank(48000, true, 0.003f, 0.04f);
	bank.regions.front().filter_cutoff_cents = 8400.0f;
	safsyn::SynthEngine eager, limited;
	eager.set_voice_model(safsyn::VoiceModel::Cohorts);
	limited.set_voice_model(safsyn::VoiceModel::Cohorts, 32);

	for (auto* engine : {&eager, &limited})
		engine->set_soundfont(&bank);

	for (uint8_t controller : {10, 42, 71, 72, 74, 121, 7, 11})
	{
		for (auto* engine : {&eager, &limited})
		{
			engine->reset();
			engine->control_change(0, 10, 34);
			engine->control_change(0, 74, 70);
			engine->note_on_batch(0, 60, 90, 4);
			engine->note_on(0, 64, 127);
			engine->note_on(0, 60, 90);
			engine->note_off(0, 64); // Whole release before the attack runs.
			engine->note_off_batch(0, 60, 2); // Split a merged onset.
			engine->note_on(0, 67, 80);
			engine->control_change(0, controller, 100);
			engine->note_on(0, 67, 80);
			engine->note_on(1, 62, 95);
			engine->control_change(1, 120, 0);
		}

		check(render(eager, 512) == render(limited, 512) &&
			eager.active_voice_count() == limited.active_voice_count() &&
			eager.active_cohort_count() == limited.active_cohort_count(),
			"deferred attacks preserve splits, channel controls and pre-render releases");
	}

	limited.set_voice_model(safsyn::VoiceModel::Cohorts, 1);
	limited.reset();
	limited.note_on_batch(0, 60, 120, 3);
	limited.note_off_batch(0, 60, 3);
	limited.note_on(0, 62, 100);
	limited.note_on(0, 64, 70);
	limited.note_off(0, 62); // The stolen note still owns this note-off.
	check(limited.stats().cohort_capacity_steals == 2 && limited.stats().stolen_voices == 4 &&
		limited.active_voice_count() == 1 && limited.active_cohort_count() == 1,
		"pre-render steals retain logical counts and invalidate old handles");
	eager.reset();
	eager.note_on(0, 64, 70);
	check(render(eager, 512) == render(limited, 512),
		"a reused deferred slot plays only the survivor without a steal fade");
}

void test_repeated_exclusive_notes()
{
	auto bank = make_bank(48000, false, 0.002f);
	bank.regions.front().exclusive_class = 1;
	safsyn::SynthEngine single, batched;

	for (auto* engine : {&single, &batched})
	{
		engine->set_voice_model(safsyn::VoiceModel::Cohorts, 2);
		engine->set_soundfont(&bank);
	}

	// Each silent attack chokes its predecessor and reuses its slot.
	for (int i = 0; i < 8; ++i)
		single.note_on(0, 60, 100);

	batched.note_on_batch(0, 60, 100, 8);
	check(batched.stats().cohorts_created == 8 && batched.stats().stolen_voices == 0 &&
		batched.active_voice_count() == 1 && render(single, 64) == render(batched, 64),
		"an exclusive batch chokes before every onset in MIDI order");
	batched.note_off_batch(0, 60, 8);
	single.note_off(0, 60);
	check(batched.stats().cohorts_created == 9 && render(single, 256) == render(batched, 256),
		"only the surviving attack enters release after slot reuse");
}

void test_midi_runs_at_capacity()
{
	// A full release in one operation would skip the first split and its
	// associated steal. Exercise both direct releases and pedal-up.
	for (bool layered : {false, true})
	for (bool sustain : {false, true})
	{
		auto bank = make_bank(48000, true, 0.001f);

		if (layered)
		{
			auto layer = bank.regions.front();
			layer.attenuation = 0.5f;
			bank.regions.push_back(layer);
		}

		safsyn::SynthEngine reference, batched;

		for (auto* engine : {&reference, &batched})
		{
			engine->set_voice_model(safsyn::VoiceModel::Cohorts, 2);
			engine->set_soundfont(&bank);
			if (sustain)
				engine->control_change(0, 64, 127);
		}

		constexpr std::array<uint32_t, 10> messages{
			0x00504291, 0x007f3c90, 0x007f3c90, 0x007f3c90, 0x007f3c90,
			0x00003c80, 0x00003c80, 0x00003c80, 0x00003c80, 0x000040b0};
		for (uint32_t message : messages)
			reference.consume_short_message(message);

		batched.consume_short_messages(messages.data(), messages.size());
		check(reference.stats().cohort_capacity_steals != 0 &&
			reference.stats().cohort_capacity_steals == batched.stats().cohort_capacity_steals &&
			reference.stats().cohort_splits == batched.stats().cohort_splits &&
			reference.stats().stolen_voices == batched.stats().stolen_voices &&
			reference.active_voice_count() == batched.active_voice_count() &&
			render(reference, 256) == render(batched, 256),
			"bounded MIDI runs preserve scalar admission, release splits and channel order");
	}
}

void test_block_and_seed_determinism()
{
	auto bank = make_bank(3200, true);
	safsyn::PhaseSettings phase;
	phase.mode = safsyn::PhaseMode::Analytic;
	phase.continuous = true;
	phase.seed = 55;
	safsyn::SynthEngine whole(3200, 4), split(3200, 4), repeat(3200, 4);

	for (auto* engine : {&whole, &split, &repeat})
	{
		engine->set_voice_model(safsyn::VoiceModel::Cohorts);
		engine->set_soundfont(&bank);
		engine->set_phase_settings(phase);
		engine->note_on_batch(0, 60, 100, 257);
	}

	const auto a = render(whole, 193);
	const auto b = render(split, 193, 7);
	const auto c = render(repeat, 193);
	check(a == b && a == c,
		"cohort output is bit-identical across block sizes and repeated deterministic seeds");
}

void test_safety_limit_stealing()
{
	auto bank = make_bank(1000);
	safsyn::SynthEngine first(1000, 2), second(1000, 2);

	for (auto* engine : {&first, &second})
	{
		engine->set_voice_model(safsyn::VoiceModel::Cohorts, 1);
		engine->set_soundfont(&bank);
		engine->note_on_batch(0, 60, 100, 8);
		engine->note_on_batch(0, 64, 100, 5);
	}

	const auto first_audio = render(first, 32);
	const auto second_audio = render(second, 32);
	check(first_audio == second_audio && first.stats().cohort_capacity_steals == 1 &&
		first.stats().stolen_voices == 8 && first.active_cohort_count() == 1 &&
		first.active_voice_count() == 5,
		"explicit cohort ceiling steals deterministically and accounts logical multiplicity");
}

void test_stolen_tails()
{
	for (size_t threads : {1u, 4u})
	for (unsigned action = 0; action < 3; ++action)
	{
		auto bank = make_bank(48000);
		std::fill(bank.sfz_pcm[0].begin(), bank.sfz_pcm[0].end(), int16_t{16384});
		bank.regions[0].decay = 0.0f;
		bank.regions[0].sustain = 1.0f;
		bank.regions[0].lo_key = bank.regions[0].hi_key = 60;
		auto silent = bank.regions[0];
		silent.lo_key = silent.hi_key = 64;
		silent.attenuation = 0.0f;
		silent.release = 0.0f;
		bank.regions.push_back(silent);
		const unsigned capacity = threads == 1 ? 1 : 2;
		safsyn::SynthEngine engine(48000, capacity);
		engine.set_voice_model(safsyn::VoiceModel::Cohorts, capacity);
		engine.set_render_threads(threads);
		engine.set_soundfont(&bank);

		for (unsigned voice = 0; voice < capacity; ++voice)
			engine.note_on(0, 60, static_cast<uint8_t>(127 - voice));

		auto before = render(engine, 64);

		for (unsigned voice = 0; voice < capacity; ++voice)
			engine.note_on(0, 64, static_cast<uint8_t>(127 - voice));
		if (action == 0)
			engine.control_change(0, 120, 0);
		if (action == 1)
		{
			engine.control_change(0, 7, 0);
			engine.note_off_batch(0, 64, capacity);
			check(engine.active_voice_count() == 0 && engine.active_cohort_count() == 0 && engine.has_active_audio(),
				"audio draining includes stolen tails after the last logical voice ends");
		}

		if (action == 2)
			engine.reset();

		auto after = render(engine, 1024, 17);

		if (action == 1)
		{
			check(std::abs(after[0] - before.back()) < before.back() * 0.04f && after[0] > 0.0f,
				"stealing fades an audible victim without a cut or a channel-volume jump");
			check(!engine.has_active_audio(), "stolen tails drain completely");
			check(std::all_of(after.end() - 64, after.end(), [](float value) -> bool { return value == 0.0f; }),
				"stolen tails finish and reclaim their slots");
		}
		else
			check(engine.active_voice_count() == 0 &&
				std::all_of(after.begin(), after.end(), [](float value) -> bool { return value == 0.0f; }),
				"all-sound-off and reset silence stolen tails as well as counted voices");
	}
}

void test_overlapping_stolen_tails()
{
	auto bank = make_bank(48000);
	std::fill(bank.sfz_pcm[0].begin(), bank.sfz_pcm[0].end(), int16_t{16384});
	bank.regions[0].lo_key = bank.regions[0].hi_key = 60;
	bank.regions[0].decay = 0.0f;
	bank.regions[0].sustain = 1.0f;
	auto silent = bank.regions[0];
	bank.sfz_pcm.emplace_back(257, 0);
	silent.pcm = bank.sfz_pcm[1].data();
	silent.lo_key = silent.hi_key = 64;
	bank.regions.push_back(silent);
	safsyn::SynthEngine engine(48000, 512);
	engine.set_voice_model(safsyn::VoiceModel::Cohorts, 512);
	engine.set_render_threads(4);
	engine.set_soundfont(&bank);
	engine.prepare_playback(64);

	for (unsigned note = 0; note < 512; ++note)
	{
		engine.control_change(0, 1, static_cast<uint8_t>(note & 127));
		engine.note_on(0, 60, 40);
	}

	auto before = render(engine, 64);

	for (unsigned note = 0; note < 512; ++note)
	{
		engine.control_change(0, 1, static_cast<uint8_t>(note & 127));
		engine.note_on(0, 64, 127);
	}

	auto after = render(engine, 1024, 17);
	check(engine.stats().cohort_capacity_steals == 512 &&
		std::abs(after[0] - before.back()) < before.back() * 0.04f,
		"all 512 overlapping stolen releases remain audible without a secondary tail limit");
	check(std::all_of(after.end() - 64, after.end(), [](float value) -> bool { return value == 0.0f; }),
		"overlapping release audio drains without repeating after the buffer wraps");
}

void test_parallel_stolen_tails()
{
	for (auto mode : {safsyn::PhaseMode::Coherent, safsyn::PhaseMode::Analytic})
	{
		auto bank = make_bank(48000, true);
		bank.regions[0].hi_key = 126;
		auto silent = bank.regions[0];
		silent.lo_key = silent.hi_key = 127;
		silent.attenuation = 0.0f;
		bank.regions.push_back(silent);
		safsyn::SynthEngine scalar(48000, 254), parallel(48000, 254);
		parallel.set_render_threads(4);

		for (auto *engine : {&scalar, &parallel})
		{
			engine->set_voice_model(safsyn::VoiceModel::Cohorts, 254);
			engine->set_soundfont(&bank);
			safsyn::PhaseSettings phase;
			phase.mode = mode;
			engine->set_phase_settings(phase);
			engine->prepare_playback(256);

			for (uint8_t channel = 0; channel < 2; ++channel)
				for (uint8_t note = 0; note < 127; ++note)
					engine->note_on(channel, note, 80);

			render(*engine, 256);
			auto steal_range = [&](uint8_t first, uint8_t end) {
				for (uint8_t channel = 0; channel < 2; ++channel)
					for (uint8_t note = first; note < end; ++note)
					{
						engine->control_change(channel, 1, note);
						engine->note_on(channel, 127, 127);
					}
			};

			steal_range(0, 64);
			render(*engine, 17);
			steal_range(64, 127);
			engine->control_change(0, 120, 0);
			engine->control_change(1, 7, 0);
			engine->set_pitch_bend(1, 16000);
			engine->set_master_volume(4096);
		}

		const auto expected = render(scalar, 512, 37);
		check(expected == render(parallel, 512, 37) &&
			std::any_of(expected.begin(), expected.end(), [](float sample) { return sample != 0.0f; }) &&
			std::all_of(expected.end() - 128, expected.end(), [](float sample) { return sample == 0.0f; }) &&
			parallel.stats().parallel_render_calls != 0 &&
			parallel.stats().cohort_capacity_steals == 254 &&
			parallel.active_voice_count() == scalar.active_voice_count(),
			"queued releases preserve samples across controller changes and channel-specific All Sound Off");
		for (auto *engine : {&scalar, &parallel})
			engine->control_change(1, 120, 0);

		check(!scalar.has_active_audio() && !parallel.has_active_audio(),
			"parallel tail retirement leaves consistent channel lists");
	}
}

void test_steal_state_changes()
{
	{
		auto bank = make_bank(1000);
		safsyn::SynthEngine engine(1000, 3);
		engine.set_voice_model(safsyn::VoiceModel::Cohorts, 3);
		engine.set_soundfont(&bank);
		engine.control_change(0, 11, 0);
		engine.control_change(0, 64, 127);
		engine.note_on_batch(0, 60, 100, 2);
		engine.note_on_batch(0, 61, 127, 3);
		engine.note_on(0, 62, 100);
		engine.note_on(0, 63, 40); // Steals 62 and caches the muted levels.
		engine.note_off(0, 60);
		engine.control_change(0, 121, 0); // Splits 60 with expression restored.
		check(engine.stats().stolen_voices == 2 && engine.stats().cohort_capacity_steals == 2,
			"reset controllers ranks the quiet note before the loud group during pedal-up");
	}

	// Multiplicities identify the victim without depending on sample rounding:
	// A has one voice, B two, and every other candidate eight.
	for (auto mode : {safsyn::PhaseMode::Coherent, safsyn::PhaseMode::Analytic})
	for (size_t threads : {1u, 4u})
	for (unsigned scenario = 0; scenario < 5; ++scenario)
	{
		auto bank = make_bank(1000);
		auto prototype = bank.regions.front();
		prototype.decay = 0;
		prototype.sustain = 1;
		auto a = prototype, b = prototype, others = prototype, incoming = prototype;
		a.lo_key = a.hi_key = 60;
		b.lo_key = b.hi_key = 64;
		b.attenuation = 0.1f;
		others.lo_key = 65;
		others.hi_key = 126;
		incoming.lo_key = incoming.hi_key = 127;
		if (scenario == 0)
			a.attack = 0.1f;
		if (scenario == 1)
		{
			a.pan = -1.0f;
			b.attenuation = 0.6f;
		}

		if (scenario == 2)
			b.attenuation = 0.6f;
		if (scenario == 3)
			a.exclusive_class = incoming.exclusive_class = 7;

		bank.regions = {a, b, others, incoming};
		safsyn::SynthEngine engine(1000, 32);
		engine.set_voice_model(safsyn::VoiceModel::Cohorts, 32);
		engine.set_render_threads(threads);
		engine.set_soundfont(&bank);
		safsyn::PhaseSettings phase;
		phase.mode = mode;
		engine.set_phase_settings(phase);
		engine.prepare_playback(256);
		engine.note_on(0, 60, 100);
		engine.note_on_batch(0, 64, 100, 2);

		for (uint8_t note = 65; note < 95; ++note)
			engine.note_on_batch(0, note, 100, 8);

		uint64_t expected = 0;

		switch (scenario)
		{
		case 0:
			render(engine, 256);
			expected = 2;
			break; // A has finished its attack.
		case 1:
			engine.control_change(0, 10, 127);
			expected = 1;
			break; // Panning changes maximum gain.
		case 2:
			engine.note_on_batch(0, 60, 100, 7);
			expected = 2;
			break; // Same-onset merge makes A louder.
		case 3:
			expected = 1;
			break; // Incoming exclusive-class note chokes A before choosing a victim.
		case 4:
			engine.set_master_volume(0);
			expected = 8;
			break; // Tied zero levels prefer the newest.
		}

		engine.note_on(0, 127, 100);
		check(engine.stats().cohort_capacity_steals == 1 && engine.stats().stolen_voices == expected,
			"stealing observes rendered envelopes, gain changes, merges, chokes and master volume");
		if (scenario == 0 && threads > 1)
			check(engine.stats().parallel_render_calls != 0, "steal envelope fixture exercises worker handoff");
	}
}

// Three banks of three programs with overlapping key and velocity layers, plus
// a reversed stress view whose levels differ from the preset view.
safsyn::Soundfont make_layered_bank()
{
	auto bank = make_bank(4000);
	const auto prototype = bank.regions.front();
	bank.regions.clear();

	for (uint16_t i = 0; i < 36; ++i)
	{
		auto region = prototype;
		region.preset_bank = static_cast<uint16_t>((i / 12) * 128);
		region.preset_program = static_cast<uint16_t>((i / 4) % 3);
		region.lo_key = static_cast<uint8_t>(40 + i % 4);
		region.hi_key = static_cast<uint8_t>(70 - i % 4);
		region.lo_vel = static_cast<uint8_t>(i % 4 * 20);
		region.hi_vel = static_cast<uint8_t>(127 - i % 4 * 10);
		region.attenuation = 0.1f + i * 0.01f;
		bank.regions.push_back(region);
	}

	bank.stress_regions = bank.regions;
	std::reverse(bank.stress_regions.begin(), bank.stress_regions.end());

	for (auto& region : bank.stress_regions)
		region.attenuation *= 0.3f;

	return bank;
}

void test_prepared_region_index()
{
	auto bank = make_layered_bank();
	safsyn::SynthEngine reference(4000, 256), indexed(4000, 256);
	indexed.set_voice_model(safsyn::VoiceModel::Cohorts, 256);

	for (auto* engine : {&reference, &indexed})
		engine->set_soundfont(&bank);

	for (bool all : {false, true})
		for (uint16_t selected_bank : {0, 128, 256, 999})
			for (uint8_t program : {0, 1, 2, 127})
				for (uint8_t velocity : {10, 70, 127})
				{
					for (auto* engine : {&reference, &indexed})
					{
						engine->reset();
						engine->set_all_regions_mode(all);
						engine->control_change(0, 0, static_cast<uint8_t>(selected_bank >> 7));
						engine->control_change(0, 32, static_cast<uint8_t>(selected_bank & 127));
						engine->program_change(0, program);

						for (uint8_t note : {20, 41, 60, 70, 100})
							engine->note_on(0, note, velocity);
					}

					check(reference.stats().started_voices == indexed.stats().started_voices &&
						close_audio(render(reference, 32), render(indexed, 32)),
						"prepared preset/key lookup preserves velocity layers and stress-region order");
				}
	auto replacement = make_bank(4000, true);

	for (auto* engine : {&reference, &indexed})
	{
		engine->reset();
		engine->set_all_regions_mode(false);
		engine->set_soundfont(&replacement);
		engine->note_on(0, 60, 100);
	}

	check(close_audio(render(reference, 32), render(indexed, 32)),
		"soundbank replacement rebuilds prepared region pointers");
}

// The cohort engine remembers the layers of each preset/key/velocity. Without
// a reset between notes, program changes on several channels, the stress mode
// and a replaced bank must keep selecting the individual reference's regions.
void test_region_match_reuse()
{
	auto bank = make_layered_bank();
	safsyn::SynthEngine reference(4000, 256), remembered(4000, 256);
	remembered.set_voice_model(safsyn::VoiceModel::Cohorts, 256);

	for (auto* engine : {&reference, &remembered})
		engine->set_soundfont(&bank);

	auto silence = [&](uint8_t channel) {
		for (auto* engine : {&reference, &remembered})
			engine->control_change(channel, 120, 0);
	};

	for (int pass = 0; pass < 2; ++pass)
		for (bool all : {false, true})
			for (uint16_t selected_bank : {0, 128, 256, 999})
				for (uint8_t program : {0, 1, 2, 127})
					for (uint8_t velocity : {10, 70, 127})
					{
						const uint8_t channel = static_cast<uint8_t>((program + velocity) % 3);

						for (auto* engine : {&reference, &remembered})
						{
							engine->set_all_regions_mode(all);
							engine->control_change(channel, 0, static_cast<uint8_t>(selected_bank >> 7));
							engine->control_change(channel, 32, static_cast<uint8_t>(selected_bank & 127));
							engine->program_change(channel, program);

							for (uint8_t note : {20, 41, 60, 70, 100})
								engine->note_on(channel, note, velocity);
						}

						check(reference.stats().started_voices == remembered.stats().started_voices &&
							close_audio(render(reference, 32), render(remembered, 32)),
							"remembered preset/key/velocity layers follow program, bank and mode changes");
						silence(channel);
					}
	auto replacement = make_bank(4000, true);

	for (auto* engine : {&reference, &remembered})
	{
		engine->set_all_regions_mode(false);
		engine->control_change(0, 0, 0);
		engine->control_change(0, 32, 0);
		engine->program_change(0, 0);
		engine->set_soundfont(&replacement);
		engine->note_on(0, 60, 100);
	}

	check(reference.stats().started_voices == remembered.stats().started_voices &&
		close_audio(render(reference, 32), render(remembered, 32)),
		"a replaced bank drops the remembered layers");
}

void test_parallel_cohort_render(bool filtered = false)
{
	constexpr uint32_t cohort_count = 1024;
	auto bank = make_bank(4000, true);
	if (filtered)
		bank.regions[0].filter_cutoff_cents = 7200.0f;

	safsyn::SynthEngine scalar(4000, cohort_count), parallel(4000, cohort_count),
		repeat(4000, cohort_count);
	for (auto* engine : {&scalar, &parallel, &repeat})
	{
		engine->set_voice_model(safsyn::VoiceModel::Cohorts, cohort_count);
		engine->set_soundfont(&bank);
	}

	parallel.set_render_threads(4);
	repeat.set_render_threads(4);

	for (uint32_t index = 0; index < cohort_count; ++index)
	{
		for (auto* engine : {&scalar, &parallel, &repeat})
		{
			engine->control_change(0, 1, static_cast<uint8_t>(index & 0x7f));
			engine->note_on(0, static_cast<uint8_t>(index & 0x7f),
				static_cast<uint8_t>(64 + (index & 0x3f)));
		}
	}

	if (filtered)
		for (auto* engine : {&scalar, &parallel, &repeat})
			engine->control_change(0, 74, 48);

	const auto expected = render(scalar, 27, 9);
	const auto actual = render(parallel, 27, 9);
	const auto repeated = render(repeat, 27, 9);
	check(close_audio(expected, actual) && actual == repeated &&
		parallel.render_threads() == 4 &&
		parallel.stats().parallel_render_calls == 3 &&
		parallel.stats().parallel_rendered_frames == 27,
		"persistent threaded cohort rendering matches scalar output within tolerance");
	scalar.control_change(0, 120, 0);
	parallel.control_change(0, 120, 0);
	repeat.control_change(0, 120, 0);
	check(scalar.active_voice_count() == 0 && parallel.active_voice_count() == 0 &&
		repeat.active_voice_count() == 0,
		"threaded rendering retires and clears cohorts on the serial owner thread");
}

void test_coherent_vector_boundaries()
{
	for (int layout = 0; layout < 3; ++layout)
	for (auto loop : {safsyn::LoopMode::None, safsyn::LoopMode::Forward,
		safsyn::LoopMode::Sustain, safsyn::LoopMode::PingPong})
	for (uint32_t block : {4u, 5u, 7u, 8u, 9u, 15u, 16u, 17u, 31u, 64u})
	{
		auto bank = layout == 2 ? make_linked_stereo_bank(4000) : make_bank(4000, layout == 1);
		auto& region = bank.regions[0];
		region.loop_mode = loop;
		region.loop_start = 5;
		region.loop_end = 43;
		region.attack = 0.001f;
		region.hold = 0.001f;
		region.decay = 0.001f;
		region.sustain = 0.73f;
		region.release = 0.006f;
		region.fine_tune = 19;
		safsyn::SynthEngine reference(4000, 16), singles(4000, 16), vectorized(4000, 16);

		for (auto* engine : {&reference, &singles, &vectorized})
		{
			if (engine != &reference)
				engine->set_voice_model(safsyn::VoiceModel::Cohorts, 16);

			engine->set_soundfont(&bank);
			engine->set_master_volume(11001);
			engine->control_change(0, 7, 83);
			engine->control_change(0, 11, 91);

			for (uint8_t note : {uint8_t{48}, uint8_t{61}, uint8_t{83}, uint8_t{127}})
				engine->note_on(0, note, 91);
		}

		for (uint32_t segment = 0; segment < 3; ++segment)
		{
			if (segment == 1)
				for (auto* engine : {&reference, &singles, &vectorized})
				{
					engine->set_pitch_bend(0, 10201);

					// Gain ramps run scalar and hand back to SIMD mid-block.
					engine->control_change(0, 10, 30);
					engine->control_change(0, 7, 120);
				}
			if (segment == 2)
				for (auto* engine : {&reference, &singles, &vectorized})
					engine->control_change(0, 123, 0);

			const auto expected = render(reference, 137, 1);
			const auto scalar = render(singles, 137, 1);
			const auto actual = render(vectorized, 137, block);
			check(expected == scalar && scalar == actual,
				"coherent SIMD keeps exact samples across layouts, loop/envelope boundaries and tails");
			check(reference.active_voice_count() == vectorized.active_voice_count(),
				"coherent SIMD keeps exact sample retirement timing");
		}
	}
}

// Analytic singles/groups and filtered cohorts use SIMD kernels on blocks of
// four or more frames. One-frame calls always take the scalar kernel, so both
// must agree bit-for-bit through envelopes, splits, filter ramps and tails.
void test_phase_vector_boundaries()
{
	for (int layout = 0; layout < 3; ++layout)
	for (auto loop : {safsyn::LoopMode::None, safsyn::LoopMode::Forward,
		safsyn::LoopMode::Sustain, safsyn::LoopMode::PingPong})
	for (const bool filtered : {false, true})
	for (const float attack_ms : {0.0f, 3.0f})
	for (uint32_t block : {4u, 7u, 8u, 9u, 15u, 16u, 17u, 31u, 64u})
	{
		auto bank = layout == 2 ? make_linked_stereo_bank(4000) : make_bank(4000, layout == 1);
		auto& region = bank.regions[0];
		region.loop_mode = loop;
		region.loop_start = 5;
		region.loop_end = 43;
		region.attack = 0.001f;
		region.hold = 0.001f;
		region.decay = 0.001f;
		region.sustain = 0.73f;
		region.release = 0.006f;
		region.fine_tune = 19;

		if (filtered)
		{
			region.filter_cutoff_cents = 7600.0f;
			region.filter_resonance_cb = 30.0f;
		}

		safsyn::PhaseSettings phase;
		phase.mode = safsyn::PhaseMode::Analytic;
		phase.seed = 71;
		phase.pool_size = 16;
		phase.preserve_attack_ms = attack_ms;
		safsyn::SynthEngine reference(4000, 32), singles(4000, 16), vectorized(4000, 16);

		for (auto* engine : {&reference, &singles, &vectorized})
		{
			if (engine != &reference)
				engine->set_voice_model(safsyn::VoiceModel::Cohorts, 16);

			engine->set_soundfont(&bank);
			engine->set_phase_settings(phase);
			engine->set_master_volume(11001);
			engine->control_change(0, 7, 83);
			engine->control_change(0, 11, 91);

			for (uint8_t note : {uint8_t{48}, uint8_t{61}, uint8_t{83}, uint8_t{127}})
				engine->note_on(0, note, 91);

			engine->note_on_batch(0, 70, 91, 5); // One grouped cohort.
		}

		std::vector<float> expected, scalar, actual;

		for (uint32_t segment = 0; segment < 5; ++segment)
		{
			for (auto* engine : {&reference, &singles, &vectorized})
			{
				if (segment == 1)
				{
					engine->set_pitch_bend(0, 10201);
					engine->control_change(0, 10, 30); // Gain ramps hand back to SIMD.
					engine->control_change(0, 7, 120);
				}

				if (segment == 2)
					engine->note_off_batch(0, 70, 2); // Split the group.
				if (segment == 3)
				{
					engine->control_change(0, 74, filtered ? 40 : 90);
					engine->set_master_volume(9000);
				}

				if (segment == 4)
				{
					engine->control_change(0, 74, 127); // Filtered cohorts ramp to bypass.
					engine->control_change(0, 123, 0);
				}
			}

			const auto reference_part = render(reference, 137, 1);
			const auto scalar_part = render(singles, 137, 1);
			const auto vector_part = render(vectorized, 137, block);
			expected.insert(expected.end(), reference_part.begin(), reference_part.end());
			scalar.insert(scalar.end(), scalar_part.begin(), scalar_part.end());
			actual.insert(actual.end(), vector_part.begin(), vector_part.end());
			check(singles.active_voice_count() == vectorized.active_voice_count(),
				"phase SIMD keeps exact cohort retirement timing");
		}

		check(scalar == actual,
			"analytic and filtered SIMD keep exact samples across layouts, groups, filters and tails");
		check(close_audio(expected, actual, 3e-4, 3e-5),
			"vectorized analytic cohorts still match individual voices within tolerance");
	}
}

void test_worker_handoff_lifecycle()
{
	constexpr uint32_t count = 1024;
	auto bank = make_linked_stereo_bank(4000);
	safsyn::SynthEngine scalar(4000, count), parallel(4000, count), repeat(4000, count);

	for (auto* engine : {&scalar, &parallel, &repeat})
	{
		engine->set_voice_model(safsyn::VoiceModel::Cohorts, count);
		engine->set_soundfont(&bank);
	}

	for (size_t threads : {2u, 5u, 16u})
	for (auto mode : {safsyn::PhaseMode::Coherent, safsyn::PhaseMode::Analytic})
	{
		parallel.set_render_threads(threads);
		repeat.set_render_threads(threads);

		for (auto* engine : {&scalar, &parallel, &repeat})
		{
			engine->reset();
			safsyn::PhaseSettings phase;
			phase.mode = mode;
			engine->set_phase_settings(phase);
			engine->prepare_playback(9);

			for (uint32_t i = 0; i < count; ++i)
			{
				engine->control_change(0, 1, static_cast<uint8_t>(i & 127));
				engine->note_on(0, static_cast<uint8_t>(40 + i % 48), 87);
			}
		}

		for (uint32_t job = 0; job < 80; ++job)
		{
			// Alternate scalar fallback and worker jobs; grow beyond preparation,
			// exercise odd SIMD tails, then let parked workers wake again.
			const uint32_t frames = std::array{1u, 9u, 65u, 13u}[job % 4];
			if (job == 40)
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			if (job == 60)
				for (auto* engine : {&scalar, &parallel, &repeat})
					engine->control_change(0, 123, 0);

			const auto expected = render(scalar, frames);
			const auto actual = render(parallel, frames);
			const auto repeated = render(repeat, frames);
			check(actual == repeated && close_audio(expected, actual),
				"worker generations publish complete, deterministic audio across reuse and resize");
			check(scalar.active_voice_count() == parallel.active_voice_count() &&
				parallel.active_voice_count() == repeat.active_voice_count(),
				"worker retirement is visible before the next owner event");
		}

		check(parallel.stats().parallel_render_calls > 0 && parallel.active_voice_count() == 0,
			"handoff stress exercises workers and drains all release cohorts");
	}

	parallel.set_render_threads(1);
	repeat.set_render_threads(1);
}

void test_wide_group_runs()
{
	for (int layout = 0; layout < 3; ++layout)
	for (auto mode : {safsyn::PhaseMode::Coherent, safsyn::PhaseMode::Analytic})
	for (uint32_t block : {16u, 17u, 31u, 65u, 256u})
	{
		auto bank = layout == 2 ? make_linked_stereo_bank(4000) : make_bank(4000, layout == 1);
		auto& region = bank.regions[0];
		region.attack = 0.003f;
		region.hold = 0.002f;
		region.decay = 0.01f;
		region.sustain = 0.71f;
		region.release = 0.1f;
		region.fine_tune = 19;
		safsyn::SynthEngine scalar(4000, 16), vectorized(4000, 16);

		for (auto* engine : {&scalar, &vectorized})
		{
			engine->set_voice_model(safsyn::VoiceModel::Cohorts, 16);
			engine->set_soundfont(&bank);
			safsyn::PhaseSettings phase;
			phase.mode = mode;
			engine->set_phase_settings(phase);
			engine->note_on_batch(0, 60, 91, 257);
		}

		for (unsigned segment = 0; segment < 4; ++segment)
		{
			for (auto* engine : {&scalar, &vectorized})
			{
				if (segment == 1)
					engine->note_off_batch(0, 60, 31);
				if (segment == 2)
					engine->set_pitch_bend(0, 10001);
				if (segment == 3)
					engine->control_change(0, 123, 0);
			}

			check(render(scalar, 1031, 1) == render(vectorized, 1031, block),
				"wide group kernels preserve exact envelopes, phase splits, wrapping and odd tails");
			check(scalar.active_voice_count() == vectorized.active_voice_count(),
				"wide group kernels preserve retirement timing");
		}
	}
}

void test_filter_silence_and_float_environment()
{
#if defined(_M_X64) || defined(__SSE2__) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
	const unsigned saved = _mm_getcsr();

	// Start without FTZ/DAZ even if the test runner enabled them. Workers must
	// establish their own scope, and rendering must restore this caller state.
	const unsigned caller = saved & ~0x8040u;

	for (size_t threads : {1u, 4u})
	for (auto model : {safsyn::VoiceModel::Individual, safsyn::VoiceModel::Cohorts})
	{
		auto bank = make_bank(48000);
		auto& pcm = bank.sfz_pcm[0];
		pcm.assign(8192, 0);
		pcm[0] = 16000;
		auto& region = bank.regions[0];
		region.pcm = pcm.data();
		region.pcm_len = static_cast<uint32_t>(pcm.size());
		region.loop_mode = safsyn::LoopMode::None;
		region.attack = 0;
		region.decay = 0;
		region.sustain = 1;
		region.filter_cutoff_cents = 8000;
		safsyn::SynthEngine engine(48000, 64);
		engine.set_voice_model(model, 64);
		engine.set_render_threads(threads);
		engine.set_soundfont(&bank);

		for (uint8_t i = 0; i < 64; ++i)
		{
			engine.control_change(0, 1, i);
			engine.note_on(0, 60, 100);
		}

		_mm_setcsr(caller);
		const auto audio = render(engine, 4096, 256);
		check(_mm_getcsr() == caller, "mixing restores the caller's floating-point control and status");
		check(std::any_of(audio.begin(), audio.begin() + 256, [](float x) { return x != 0.0f; }),
			"denormal fixture starts with an audible impulse");
		check(std::all_of(audio.end() - 512, audio.end(), [](float x) { return x == 0.0f; }),
			"silent recursive filter tails settle to zero on owner and worker threads");
		check(std::none_of(audio.begin(), audio.end(), [](float x) { return std::fpclassify(x) == FP_SUBNORMAL; }),
			"mixing does not emit subnormal samples");
		if (model == safsyn::VoiceModel::Cohorts && threads > 1)
			check(engine.stats().parallel_render_calls > 0, "silent-tail regression exercises render workers");
	}

	_mm_setcsr(saved);
#endif
}

// More mixer threads than most machines have processors: workers that wake
// after the chunks have run out are withdrawn, and which thread mixed which
// chunk must still not reach the audio.
void test_oversubscribed_handoff()
{
	constexpr uint32_t count = 2048;
	auto bank = make_linked_stereo_bank(4000);
	safsyn::SynthEngine scalar(4000, count), parallel(4000, count), repeat(4000, count);

	for (auto* engine : {&scalar, &parallel, &repeat})
	{
		engine->set_voice_model(safsyn::VoiceModel::Cohorts, count);
		engine->set_soundfont(&bank);
		engine->prepare_playback(300);

		for (uint32_t i = 0; i < count; ++i)
		{
			engine->control_change(0, 1, static_cast<uint8_t>(i & 127));
			engine->note_on(0, static_cast<uint8_t>(40 + i % 48), 87);
		}
	}

	parallel.set_render_threads(64);
	repeat.set_render_threads(64);

	for (uint32_t job = 0; job < 48; ++job)
	{
		if (job == 32)
			for (auto* engine : {&scalar, &parallel, &repeat})
				engine->control_change(0, 123, 0);

		const uint32_t frames = job % 3 == 0 ? 300 : 40;
		const auto expected = render(scalar, frames);
		const auto actual = render(parallel, frames);
		check(actual == render(repeat, frames) && close_audio(expected, actual),
			"oversubscribed workers still publish deterministic audio");
		check(scalar.active_voice_count() == parallel.active_voice_count() &&
			parallel.active_voice_count() == repeat.active_voice_count(),
			"oversubscribed workers retire the same cohorts");
	}

	check(parallel.render_threads() == 64 && parallel.stats().parallel_render_calls > 32 &&
		parallel.active_voice_count() == 0,
		"oversubscription stress uses the pool and drains its release cohorts");
}
}

void test_bounded_parallel_dispatch()
{
	auto bank = make_bank(4000, true, 0.001f, 1.0f);

	for (auto mode : {safsyn::PhaseMode::Coherent, safsyn::PhaseMode::Analytic})
	{
		safsyn::SynthEngine scalar(4000), parallel(4000);

		for (auto* engine : {&scalar, &parallel})
		{
			engine->set_voice_model(safsyn::VoiceModel::Cohorts, 64);

			if (engine == &parallel)
			{
				engine->set_render_threads(4);
				engine->set_parallel_dispatch(true);
			}

			engine->set_soundfont(&bank);
			safsyn::PhaseSettings phase;
			phase.mode = mode;
			engine->set_phase_settings(phase);
			engine->prepare_playback(256);
			engine->begin_dispatch_batch();

			// Repeated short notes on one key have overlapping piano tails.
			// The key must be able to use more than one worker's share.
			const uint32_t melody[] = {0x7f4890, 0x004880};

			for (uint64_t tick = 0; tick < 20; ++tick)
			{
				engine->consume_short_messages(melody, 2, tick);
				render(*engine, 8);
			}

			check(engine->active_cohort_count() == 20 && engine->stats().cohort_capacity_steals == 0,
				"repeated notes can use the entire shared cohort pool");

			// Fill the pool with quiet releases, then force real steals.
			for (uint32_t note = 0; note < 64; ++note)
			{
				const uint32_t quiet[] = {0x0a0090 | (note << 8), 0x80 | (note << 8)};
				engine->consume_short_messages(quiet, 2, 20);
			}

			engine->finish_dispatch_batch();
			check(engine->active_cohort_count() == 64 && engine->stats().cohort_capacity_steals == 20,
				"only onsets beyond the global limit steal a cohort");
		}

		check(close_audio(render(scalar, 256), render(parallel, 256)),
			"quiet traffic preserves the same melody tails at the limit across thread counts");
		check(!parallel.parallel_dispatch() && parallel.render_threads() == 4 &&
			parallel.stats().parallel_render_calls != 0,
			"bounded playback still mixes on worker threads");
		parallel.set_voice_model(safsyn::VoiceModel::Cohorts);
		check(parallel.parallel_dispatch() && parallel.render_threads() == 4,
			"removing the ceiling restores the requested parallel dispatch");
	}
}

void test_parallel_dispatch()
{
	for (auto mode : {safsyn::PhaseMode::Coherent, safsyn::PhaseMode::Analytic})
	{
		auto bank = make_linked_stereo_bank(4000);
		auto& region = bank.regions[0];
		region.filter_cutoff_cents = 7600.0f;
		region.filter_resonance_cb = 30.0f;
		region.attack = 0.001f;
		region.hold = 0.0005f;
		region.decay = 0.01f;
		region.sustain = 0.7f;
		region.release = 0.02f;
		safsyn::SynthEngine scalar(4000, 512), parallel(4000, 512), repeat(4000, 512);

		for (auto* engine : {&scalar, &parallel, &repeat})
		{
			engine->set_voice_model(safsyn::VoiceModel::Cohorts);
			engine->set_soundfont(&bank);
			safsyn::PhaseSettings phase;
			phase.mode = mode;
			phase.seed = 29;
			engine->set_phase_settings(phase);
			engine->prepare_playback(64);
		}

		parallel.set_render_threads(4);
		parallel.set_parallel_dispatch(true);
		repeat.set_render_threads(4);
		repeat.set_parallel_dispatch(true);
		auto feed = [&](safsyn::SynthEngine& engine, bool batched)
		{
			if (batched)
				engine.begin_dispatch_batch();

			for (uint8_t note = 40; note < 96; ++note)
			{
				const uint32_t message = 0x90u | (uint32_t{note} << 8) | (uint32_t{88} << 16);
				engine.consume_short_messages(&message, 1, note);
			}

			const uint32_t duplicate = 0x90u | (uint32_t{60} << 8) | (uint32_t{88} << 16);
			const uint32_t duplicates[4] = {duplicate, duplicate, duplicate, duplicate};
			engine.consume_short_messages(duplicates, 4, 1000);
			const uint32_t filter = 0xB0u | (74u << 8) | (48u << 16);
			engine.consume_short_messages(&filter, 1, 1001);

			for (uint8_t note = 96; note < 112; ++note)
			{
				const uint32_t message = 0x90u | (uint32_t{note} << 8) | (uint32_t{100} << 16);
				engine.consume_short_messages(&message, 1, 1002);
			}

			if (batched)
				engine.finish_dispatch_batch();
			if (batched)
				engine.begin_dispatch_batch();

			for (uint8_t note = 48; note < 80; ++note)
			{
				const uint32_t message = 0x80u | (uint32_t{note} << 8);
				engine.consume_short_messages(&message, 1, 2000u + note);
			}

			if (batched)
				engine.finish_dispatch_batch();

			engine.control_change(0, 10, 40);
			engine.note_on(0, 45, 70);
			engine.note_off(0, 45);
		};

		feed(parallel, true);
		feed(repeat, false);
		feed(scalar, false);
		const auto expected = render(scalar, 300, 37);
		const auto actual = render(parallel, 300, 37);
		const auto repeated = render(repeat, 300, 37);
		check(actual == repeated, "parallel dispatch stays bit-deterministic for fixed shards");
		check(close_audio(expected, actual, 3e-4, 3e-5),
			"parallel dispatch batches match scalar output within tolerance");
		check(parallel.parallel_dispatch() && parallel.stats().parallel_render_calls > 0 &&
			parallel.active_voice_count() == scalar.active_voice_count() &&
			parallel.active_cohort_count() == scalar.active_cohort_count(),
			"parallel dispatch preserves logical voices and cohorts when capacity is sufficient");
		for (auto* engine : {&scalar, &parallel, &repeat})
			engine->control_change(0, 120, 0);

		render(parallel, 1024, 17);
		render(scalar, 1024, 17);
		render(repeat, 1024, 17);
		check(parallel.active_voice_count() == 0 && parallel.active_cohort_count() == 0 &&
			scalar.active_voice_count() == 0 && repeat.active_voice_count() == 0,
			"parallel dispatch retires and drains cohorts after all sound off");
	}
}

int main()
{
	test_coherent_and_phase_duplicates();
	test_singleton_bit_exact_modes();
	test_lifecycle_split_and_controls();
	test_sustained_note_off_matching();
	test_note_stack_reuse();
	test_note_off_during_attack();
	test_controller_contract_equivalence();
	test_filtered_phase_splits();
	test_linked_stereo_and_one_shot();
	test_cross_run_merging_and_dynamic_growth();
	test_onset_controller_changes();
	test_deferred_attacks();
	test_repeated_exclusive_notes();
	test_midi_runs_at_capacity();
	test_block_and_seed_determinism();
	test_safety_limit_stealing();
	test_stolen_tails();
	test_overlapping_stolen_tails();
	test_parallel_stolen_tails();
	test_steal_state_changes();
	test_parallel_cohort_render();
	test_parallel_cohort_render(true);
	test_bounded_parallel_dispatch();
	test_parallel_dispatch();
	test_coherent_vector_boundaries();
	test_phase_vector_boundaries();
	test_wide_group_runs();
	test_filter_silence_and_float_environment();
	test_worker_handoff_lifecycle();
	test_oversubscribed_handoff();
	test_prepared_region_index();
	test_region_match_reuse();

	if (failures != 0)
	{
		std::cerr << failures << " cohort test(s) failed\n";
		return 1;
	}

	std::cout << "All logical-voice cohort tests passed (AVX2 groups: "
		<< (safsyn::detail::avx2_available() && !std::getenv("SAFSYN_DISABLE_AVX2") ? "enabled" : "disabled")
		<< ")\n";
	return 0;
}