#include "playback.h"
#include "playback_queue.h"
#include <deque>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace
{
void check(bool condition, const char* message)
{
	if (!condition)
		throw std::runtime_error(message);
}

template<class Condition> void await(Condition condition)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);

	while (!condition())
	{
		check(std::chrono::steady_clock::now() < deadline, "playback wait timed out");
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
}

std::shared_ptr<safsyn::Soundfont> bank()
{
	auto result = std::make_shared<safsyn::Soundfont>();
	result->sfz_pcm.emplace_back(128);

	for (size_t i = 0; i < 128; ++i)
		result->sfz_pcm[0][i] = static_cast<int16_t>(std::sin(i * 0.1) * 100);

	safsyn::SampleRegion region;
	region.pcm = result->sfz_pcm[0].data();
	region.pcm_len = 128;
	region.sample_rate = 48000;
	region.loop_mode = safsyn::LoopMode::Forward;
	region.loop_end = 128;
	region.attack = 0;
	region.release = 0.002f;
	result->regions.push_back(region);
	return result;
}

void append32(std::vector<uint8_t>& bytes, uint32_t value)
{
	for (int shift : {24, 16, 8, 0})
		bytes.push_back(static_cast<uint8_t>(value >> shift));
}

std::shared_ptr<safsyn::SmfFile> file(size_t duplicates, bool distinct = false)
{
	std::vector<uint8_t> bytes{'M','T','h','d',0,0,0,6,0,0,0,1,3,232,'M','T','r','k'};
	std::vector<uint8_t> track;

	for (size_t i = 0; i < duplicates; ++i)
	{
		track.push_back(0);
		track.push_back(static_cast<uint8_t>(0x90 | (distinct ? i / 128 : 0)));
		track.push_back(static_cast<uint8_t>(distinct ? i % 128 : 60));
		track.push_back(100);
	}

	for (size_t i = 0; i < duplicates; ++i)
	{
		track.push_back(i == 0 ? 2 : 0);
		track.push_back(static_cast<uint8_t>(0x80 | (distinct ? i / 128 : 0)));
		track.push_back(static_cast<uint8_t>(distinct ? i % 128 : 60));
		track.push_back(0);
	}

	track.insert(track.end(), {1, 0xff, 0x2f, 0});
	append32(bytes, static_cast<uint32_t>(track.size()));
	bytes.insert(bytes.end(), track.begin(), track.end());
	auto result = std::make_shared<safsyn::SmfFile>();
	check(result->load_bytes(std::move(bytes)), "fixture load");
	return result;
}

safsyn::PlaybackOptions options()
{
	safsyn::PlaybackOptions result;
	result.render_threads = 1;
	result.block_frames = 64;
	result.buffer_frames = 256;
	result.mastering = {};
	return result;
}

std::vector<float> collect(safsyn::BufferedSynth& synth)
{
	std::vector<float> output;
	std::array<float, 74> part{};
	await([&] { return synth.ready(); });
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);

	while (!synth.drained())
	{
		const auto frames = synth.read_audio(part.data(), 37);
		output.insert(output.end(), part.begin(), part.begin() + frames * 2);
		check(std::chrono::steady_clock::now() < deadline, "audio collection timed out");
		if (!frames)
			std::this_thread::yield();
	}

	check(synth.stats().error.empty(), "playback error");
	return output;
}

void queue_test(size_t capacity)
{
	safsyn::detail::MidiQueue<uint64_t> queue(capacity);
	constexpr size_t producers = 4, count = 25000;
	std::array<std::thread, producers> writers;

	for (size_t p = 0; p < producers; ++p)
		writers[p] = std::thread([&, p]
		{
			for (size_t i = 0; i < count; ++i)
				while (!queue.push(p * count + i))
					std::this_thread::yield();
		});

	std::array<size_t, producers> expected{};
	bool correct = true;

	for (size_t i = 0; i < producers * count;)
	{
		uint64_t item = 0;

		if (!queue.pop(item))
		{
			std::this_thread::yield();
			continue;
		}

		if (item >= producers * count)
			correct = false;
		else if (expected[item / count]++ != item % count)
			correct = false;

		++i;
	}

	for (auto& writer : writers)
		writer.join();

	check(correct, "concurrent MIDI producers lost, duplicated, or reordered events");
	uint64_t item = 0;
	check(!queue.pop(item), "queue should be empty");
}

void pending_queue_test()
{
	for (size_t capacity : {size_t{0}, size_t{1}, size_t{17}, size_t{127}, size_t{4096}})
	{
		safsyn::detail::PendingQueue<uint64_t> queue(capacity);
		std::deque<uint64_t> expected;
		uint32_t random = 42;

		for (uint64_t event = 0; event < 100000; ++event)
		{
			random = random * 1664525u + 1013904223u;

			if (event % 8191 == 8190)
			{
				queue.clear();
				expected.clear();
			}
			else if (random % 3 != 0 || expected.empty())
			{
				const bool room = expected.size() < capacity;
				check(queue.push_back(event) == room, "pending queue capacity changed");
				if (room)
					expected.push_back(event);
			}
			else
			{
				check(queue.front() == expected.front(), "pending queue reordered an event");
				queue.pop_front();
				expected.pop_front();
			}

			check(queue.size() == expected.size() && queue.empty() == expected.empty(),
				"pending queue wrap/growth/clear changed its size");
		}

		while (!expected.empty())
		{
			check(queue.front() == expected.front(), "pending queue tail changed");
			queue.pop_front();
			expected.pop_front();
		}
	}
}

void ring_test()
{
	safsyn::detail::AudioRing ring(127);
	std::atomic<bool> correct{true};
	constexpr size_t frames = 200000;
	std::thread writer([&] {
		std::array<float, 38> block{};

		for (size_t position = 0; position < frames;)
		{
			const size_t count = (std::min)(size_t{19}, frames - position);

			for (size_t i = 0; i < count; ++i)
			{
				block[2*i] = float(position+i);
				block[2*i+1] = -float(position+i);
			}

			if (ring.write(block.data(), count))
				position += count;
			else
				std::this_thread::yield();
		}
	});

	std::array<float, 62> block{};

	for (size_t position = 0; position < frames;)
	{
		const size_t count = ring.read(block.data(), 31);

		for (size_t i = 0; i < count; ++i)
			if (block[2*i] != float(position+i) || block[2*i+1] != -float(position+i))
				correct.store(false);

		for (size_t i = count * 2; i < block.size(); ++i)
			if (block[i] != 0)
				correct.store(false);

		position += count;
	}

	writer.join();
	check(correct.load(), "audio ring wrap/order/silence failure");
}

void file_timing_test()
{
	auto source = bank();
	auto midi = file(51911);
	auto config = options();
	config.midi_queue_capacity = 2;
	config.mastering.output_gain_db = -60;
	safsyn::BufferedSynth synth(source, config, midi);
	synth.start();
	const auto audio = collect(synth);
	const auto stats = synth.stats();
	check(stats.engine.logical_voices_started == 51911, "file burst lost note-ons");
	check(stats.scheduled_events == 51911 * 2 + 1, "file events dropped");
	check(stats.engine.cohort_capacity_steals == 0 && stats.rejected_midi_events == 0, "file burst used live queue");
	check(stats.active_voices == 0 && stats.active_cohorts == 0, "file note-offs left stuck voices");
	safsyn::SynthEngine reference(48000, 1);
	reference.set_soundfont(source.get());
	reference.set_voice_model(safsyn::VoiceModel::Cohorts, 4096);
	std::vector<float> expected(audio.size());
	reference.note_on_batch(0, 60, 100, 51911);
	reference.render_audio(expected.data(), 48);
	reference.note_off_batch(0, 60, 51911);
	reference.render_audio(expected.data() + 96, static_cast<uint32_t>(expected.size()/2 - 48));
	check(audio.size() >= 288, "release tail truncated");

	for (size_t i = 0; i < audio.size(); ++i)
		check(std::abs(audio[i] - expected[i] * 0.001f) < 1e-6f, "file event timing changed at block boundary");

	config.block_frames = 113;
	config.buffer_frames = 512;
	safsyn::BufferedSynth repartitioned(source, config, midi);
	repartitioned.start();
	const auto other = collect(repartitioned);

	for (size_t i = 0; i < (std::min)(audio.size(), other.size()); ++i)
		check(audio[i] == other[i], "scalar sample sequence changes with producer block size");
}

void live_dispatch_budget_test()
{
	using Budget = safsyn::detail::LiveDispatchBudget;
	Budget budget;
	check(budget.limit == 65536, "unexpected initial live allowance");
	check(!budget.extend(false, 4096, 4096, 0.0), "extended during initial buffering");
	check(!budget.extend(true, 2047, 4096, 0.1), "extended with a low audio reserve");
	check(!budget.extend(true, 4096, 4096, 0.75), "extended after the dispatch deadline");
	check(budget.limit == Budget::base, "a refused extension changed the allowance");
	check(budget.extend(true, 2048, 4096, 0.5), "unused block time could not absorb a burst");
	check(budget.limit == Budget::base + Budget::increment, "extension skipped the next time check");
	check(!budget.extend(true, 4096, 4096, 1.0), "a previous extension ignored the deadline");

	for (size_t i = 0; i < Budget::maximum / Budget::increment; ++i)
		budget.extend(true, 4096, 4096, 0.0);

	check(budget.limit == 262144 && !budget.extend(true, 4096, 4096, 0.0),
		"live dispatch exceeded the hard limit");

	// Fill the ring first. Free exactly one block so a spill cannot hide
	// behind a second render. A long block keeps the test off tight timers.
	auto config = options();
	config.sample_rate = 8000;
	config.block_frames = 8192;
	config.buffer_frames = 4 * config.block_frames;
	config.live_event_grid_frames = 0;
	safsyn::BufferedSynth synth(bank(), config);
	synth.start();
	auto full = [&] { return synth.stats().buffered_frames == config.buffer_frames; };
	await(full);
	std::vector<uint32_t> burst(160000, 0xfe);
	burst.back() = 0x00643c90;
	safsyn::MidiEnqueueResult result{};
	check(synth.try_enqueue_short_messages(burst, 42, {}, result) == burst.size(),
		"cheap live burst did not fit in the MIDI queue");
	std::vector<float> block(config.block_frames * 2);
	check(synth.read_audio(block.data(), config.block_frames) == config.block_frames, "read one block");
	await(full);
	synth.stop();
	const auto stats = synth.stats();
	check(stats.live_peak_block_events == burst.size() && stats.live_limited_blocks == 0 &&
		stats.scheduled_events == burst.size() && stats.active_voices == 1,
		"cheap burst did not reach the final note in one block");
}

void analytic_tick_queue_test()
{
	using Result = safsyn::MidiEnqueueResult;

	for (bool continuous : {false, true})
	{
		auto config = options();
		config.block_frames = 128;
		config.buffer_frames = 512;
		config.midi_queue_capacity = 65538;
		config.phase.mode = safsyn::PhaseMode::Analytic;
		config.phase.continuous = continuous;
		config.phase.seed = 42;
		auto source = bank();
		source->regions[0].root_key = 60;
		safsyn::BufferedSynth synth(source, config);
		check(synth.try_enqueue_short_message(0x00643c90, 42) == Result::Queued, "first unison queued");

		// Exceed the per-block dispatch limit: the second unison is consumed one
		// complete sample loop later, although both notes came from MIDI tick 42.
		for (size_t i = 0; i < 65535; ++i)
			check(synth.try_enqueue_short_message(0xfe, 42) == Result::Queued, "burst filler queued");

		check(synth.try_enqueue_short_message(0x00643c90, 42) == Result::Queued, "second unison queued");
		synth.start();
		await([&]
		{
			return synth.ready();
		});

		std::array<float, 512> audio{};
		check(synth.read_audio(audio.data(), 256) == 256, "two burst blocks rendered");
		synth.stop();
		check(synth.stats().error.empty(), "analytic queue render failed");
		check(synth.stats().live_peak_block_events == 65536 && synth.stats().live_limited_blocks == 1,
			"the startup burst must carry exactly one event into the next block");
		for (size_t i = 0; i < 256; ++i)
			check(std::abs(audio[i + 256] - 2.0f * audio[i]) < 1e-6f,
				"same-tick unisons changed phase across a live queue render boundary");

		safsyn::BufferedSynth distinct(source, config);
		check(distinct.try_enqueue_short_message(0x00643c90, 42) == Result::Queued &&
			distinct.try_enqueue_short_message(0x00643c90, 43) == Result::Queued,
			"different-tick notes queued together");
		distinct.start();
		await([&]
		{
			return distinct.ready();
		});

		std::array<float, 256> actual{}, expected{};
		check(distinct.read_audio(actual.data(), 128) == 128, "different-tick block rendered");
		distinct.stop();
		safsyn::SynthEngine reference(48000, 16);
		reference.set_soundfont(source.get());
		reference.set_phase_settings(config.phase);
		const uint32_t message = 0x00643c90;
		reference.consume_short_messages(&message, 1, 42);
		reference.consume_short_messages(&message, 1, 43);
		reference.render_audio(expected.data(), 128);

		for (size_t i = 0; i < actual.size(); ++i)
			check(std::abs(actual[i] - expected[i]) < 1e-6f,
				"queue merged different MIDI ticks into one analytic identity");

		// The built-in SMF player must retain source ticks too, even when two
		// different ticks quantize to the same scheduled sample.
		std::vector<uint8_t> bytes{'M','T','h','d',0,0,0,6,0,0,0,1,0x7d,0,'M','T','r','k'};
		const std::vector<uint8_t> track{0,0x90,60,100,1,0x90,60,100,
			0x87,0x7f,0x80,60,0,0,0x80,60,0,0,0xff,0x2f,0};
		append32(bytes, static_cast<uint32_t>(track.size()));
		bytes.insert(bytes.end(), track.begin(), track.end());
		auto midi = std::make_shared<safsyn::SmfFile>();
		check(midi->load_bytes(std::move(bytes)), "different-tick SMF loads");
		config.sample_rate = 8000;
		source->regions[0].sample_rate = 8000;
		safsyn::BufferedSynth scheduled(source, config, midi);
		scheduled.start();
		const auto file_audio = collect(scheduled);
		safsyn::SynthEngine file_reference(8000, 16);
		file_reference.set_soundfont(source.get());
		file_reference.set_phase_settings(config.phase);
		file_reference.consume_short_messages(&message, 1, 0);
		file_reference.consume_short_messages(&message, 1, 1);
		file_reference.render_audio(expected.data(), 128);
		check(file_audio.size() >= expected.size(), "different-tick SMF rendered its held notes");

		for (size_t i = 0; i < expected.size(); ++i)
			check(std::abs(file_audio[i] - expected[i]) < 1e-6f,
				"buffered SMF player merged distinct tick identities");
	}
}

void parallel_test()
{
	auto config = options();
	config.render_threads = 4;
	config.mastering.output_gain_db = -12;
	config.maximum_cohorts = 512;
	auto source = bank();
	auto midi = file(512, true);
	safsyn::BufferedSynth first(source, config, midi);
	first.start();
	const auto a = collect(first);
	safsyn::BufferedSynth second(source, config, midi);
	second.start();
	const auto b = collect(second);
	check(first.stats().render_threads == 4 && first.stats().engine.parallel_render_calls > 0, "cohort worker pool not used");
	check(first.stats().engine.cohort_capacity_steals == 0, "parallel playback stole voices within the global limit");
	check(a == b, "fixed-thread playback is not deterministic");
	config.render_threads = 1;
	safsyn::BufferedSynth scalar(source, config, midi);
	scalar.start();
	const auto c = collect(scalar);
	check(a.size() == c.size(), "parallel playback changes duration");

	for (size_t i = 0; i < a.size(); ++i)
		check(std::abs(a[i] - c[i]) < 1e-5f, "parallel audio differs from scalar");
}

void live_recovery_test()
{
	auto config = options();
	config.midi_queue_capacity = 4;
	safsyn::BufferedSynth synth(bank(), config);

	for (size_t i = 0; i < 4; ++i)
		check(synth.enqueue_short_message(0x00643c90), "queue rejected early");

	check(!synth.enqueue_short_message(0x00003c80), "full live queue did not report failure");
	synth.start();
	await([&]
	{
		return synth.ready();
	});

	std::vector<float> block(2048);
	synth.read_audio(block.data(), 1024);
	check(synth.stats().underruns > 0 && synth.stats().underrun_frames >= 768, "starvation was not reported");
	check(synth.stats().rejected_midi_events == 1, "MIDI overflow count");

	for (float sample : block)
		check(sample == 0, "overflow replayed old note-ons without note-offs");

	check(synth.enqueue_short_message(0x00643c90), "recovery rejected new event");
	await([&]
	{
		synth.read_audio(block.data(), 128);
		return synth.stats().active_voices > 0;
	});

	synth.panic();
	await([&]
	{
		synth.read_audio(block.data(), 128);
		return synth.stats().midi_recoveries > 0 && synth.stats().active_voices == 0;
	});

	synth.stop();
	check(synth.finished(), "stop did not join producer");
	check(!synth.enqueue_short_message(0x00643c90), "stopped synth accepts events");
}

void note_gate_test()
{
	constexpr uint32_t on = 0x00643c90, quiet = 0x00283c90, loud = 0x007f3c90, off = 0x00003c80;
	safsyn::detail::NoteGate gate;

	for (uint32_t message : {on, off, quiet, 0x00003c90u, 0x004001b0u, 0x000005c0u, 0x007f7fe0u})
		check(gate.admit(message), "an idle gate must pass every message");

	check(gate.shed_notes() == 0, "an idle gate counted a dropped note");

	gate.set_pressure(1);
	check(!gate.admit(loud) && !gate.admit(off), "full pressure kept a note or its note-off");
	check(gate.admit(0x004001b0) && gate.admit(0x000005c0) && gate.admit(0x007f7fe0),
		"shedding dropped a controller, program or bend");
	check(gate.shed_notes() == 1, "dropped note count");

	// Note-offs pair newest-first, as the engine releases its held notes.
	check(!gate.admit(on), "dropped A");
	gate.set_pressure(0);
	check(gate.admit(on) && gate.admit(off), "B and its note-off must both reach the engine");
	check(!gate.admit(off) && gate.admit(off), "A's note-off must be swallowed exactly once");
	check(gate.admit(on), "held C");
	gate.set_pressure(1);
	check(!gate.admit(on) && !gate.admit(0x00003c90), "D and its velocity-zero note-off stay out");
	check(gate.admit(off), "C's note-off must still reach the engine");

	// All-notes-off makes the engine forget held notes, so the gate forgets too.
	check(!gate.admit(on) && gate.admit(0x00007bb0) && gate.admit(off), "CC123 did not clear the key");
	check(!gate.admit(0x00643c91) && gate.admit(0x00007bb0) && !gate.admit(0x00003c81),
		"CC123 on one channel cleared another");
	check(!gate.admit(0x00643c91), "dropped note before a reset");
	gate.clear();
	check(gate.admit(0x00003c81), "clear() left a pending dropped note");

	// Partial pressure keeps loud notes, drops quiet ones, and thins the middle evenly.
	gate.set_pressure(0.5f);
	size_t kept = 0, longest_gap = 0, gap = 0;

	for (size_t i = 0; i < 1000; ++i)
	{
		check(gate.admit(loud) && gate.admit(off), "partial pressure dropped the loudest notes");
		check(!gate.admit(quiet) && !gate.admit(off), "partial pressure kept the quietest notes");
		const bool middle = gate.admit(0x00403c90);
		check(gate.admit(off) == middle, "a thinned note and its note-off disagree");
		kept += middle;
		gap = middle ? 0 : gap + 1;
		longest_gap = (std::max)(longest_gap, gap);
	}

	check(kept > 400 && kept < 600 && longest_gap <= 4, "equal velocities were not thinned evenly");

	// Whatever is shed, the engine sees as many note-offs as note-ons per key.
	uint32_t state = 12345;
	std::array<int, 4> held{}, sent{};

	for (size_t i = 0; i < 20000; ++i)
	{
		state = state * 1664525u + 1013904223u;
		const uint32_t key = (state >> 8) % 4;
		if (i % 97 == 0)
			gate.set_pressure(static_cast<float>((state >> 16) % 5) * 0.25f);

		const bool start = held[key] == 0 || ((state >> 20) & 1);
		const uint32_t velocity = 1 + (state >> 24) % 127;
		const bool passed = gate.admit((start ? 0x90u | (velocity << 16) : 0x80u) | ((60 + key) << 8));
		held[key] += start ? 1 : -1;
		if (passed)
			sent[key] += start ? 1 : -1;

		check(sent[key] >= 0, "a note-off reached the engine without its note-on");
	}

	gate.set_pressure(0);

	for (uint32_t key = 0; key < 4; ++key)
	{
		for (; held[key] > 0; --held[key])
			if (gate.admit(0x80u | ((60 + key) << 8)))
				--sent[key];

		check(sent[key] == 0, "shedding left a note without its note-off");
	}
}

void shedding_test()
{
	// The undrained ring keeps the producer blocked while notes queue up; reading
	// the whole ring then starts its next block with nothing buffered.
	for (const bool shed : {false, true})
	{
		// Block-start dispatch: the test steps the ring by hand, and timed events
		// would wait for a consumer that keeps reading.
		auto config = options();
		config.shed_notes = shed;
		config.live_event_grid_frames = 0;
		safsyn::BufferedSynth synth(bank(), config);
		synth.start();
		await([&]
		{
			return synth.ready() && synth.stats().buffered_frames == 256;
		});

		for (uint32_t note = 40; note < 48; ++note)
			check(synth.enqueue_short_message(0x00640090 | (note << 8)), "burst note rejected");

		std::array<float, 512> audio{};
		synth.read_audio(audio.data(), 256);
		await([&] { return synth.stats().scheduled_events == 8; });
		auto stats = synth.stats();
		check(stats.shed_notes == (shed ? 8u : 0u) && stats.active_voices == (shed ? 0u : 8u),
			"an empty ring must shed the queued burst only when shedding is enabled");
		if (!shed)
		{
			synth.stop();
			continue;
		}

		// One block of room leaves the ring three quarters full, so the gate is
		// idle: the burst's note-offs are swallowed and a new note plays.
		await([&] { return synth.stats().buffered_frames == 256; });

		for (uint32_t note = 40; note < 48; ++note)
			check(synth.enqueue_short_message(0x00000080 | (note << 8)), "burst note-off rejected");

		check(synth.enqueue_short_message(0x00643c90), "later note rejected");
		synth.read_audio(audio.data(), 64);
		await([&] { return synth.stats().scheduled_events == 17; });
		stats = synth.stats();
		check(stats.shed_notes == 8 && stats.active_voices == 1,
			"a recovered producer must play new notes and keep the burst silent");
		synth.stop();
	}
}

void live_timeline_test()
{
	// 1000 Hz, a 100-frame fixed delay, margins of 10 to 50 frames.
	safsyn::detail::LiveTimeline timeline(1000.0, 100.0, 10.0, 50.0);
	check(timeline.place(5.0, 7) == 7, "without a stream report an event must play at once");
	timeline.restart();
	timeline.observe(1000.0, 1.0, false);

	// Stream frame 1000 + 1062.5, delay 100, margin 10.
	check(timeline.place(1.0625, 2100) == 2172, "due time did not map to stream frame plus delay");
	check(timeline.place(1089.0 / 1024.0, 2100) == 2173, "frames must round down");
	check(timeline.place(1.0, 2100) == 2173, "an earlier due time reordered queued events");
	timeline.restart();
	timeline.observe(995.0, 1.0078125, false);
	check(timeline.place(1.0625, 2100) == 2172, "a late read moved the stream earlier");

	timeline.restart();
	check(timeline.place(0.875, 2010) == 2010 && timeline.late() == 1 && timeline.margin_frames() == 35.0,
		"a late event must play at once and widen the margin by its lateness");
	timeline.restart();
	check(timeline.place(1.0625, 2100) == 2197, "later events lost the wider margin");
	timeline.restart();
	check(timeline.place(0.0, 5000) == 5000 && timeline.late() == 2 && timeline.margin_frames() == 35.0,
		"a stalled sender widened the margin");
	timeline.advance(500);
	check(timeline.margin_frames() == 35.0, "the margin shrank within half a second of a late event");
	timeline.advance(256);
	check(timeline.margin_frames() == 34.0, "the margin must shrink by 1/256 of rendered frames");
	timeline.advance(100000);
	check(timeline.margin_frames() == 10.0, "the margin shrank below its minimum");

	timeline.restart();
	check(timeline.place(100.0, 2000) == 2150, "a far-future due time was not bounded");

	// An earlier read moves the stream only at 0.5% of elapsed time.
	timeline.observe(1010.0, 1.015625, false);
	timeline.restart();
	check(timeline.place(1.0625, 2100) == 2172, "one early read made the stream jump");
	timeline.observe(1010.0, 1.4, false);
	timeline.restart();
	check(timeline.place(1.0625, 2100) == 2174, "the stream estimate did not follow at the slew rate");

	timeline.restart();
	timeline.observe(900.0, 1.5, true);
	check(timeline.place(1.0625, 2000) == 2072, "a stalled stream did not replace older reports");
	timeline.observe(890.0, 2.125, false);
	timeline.restart();
	check(timeline.place(1.0625, 2000) == 2072, "the previous half second must still count");
	timeline.observe(880.0, 2.75, false);
	timeline.restart();
	check(timeline.place(1.0625, 2000) == 2069, "reports older than a second must fade out");
}

void timed_live_test()
{
	// Events queued together keep their due-time spacing inside a block: two
	// notes 5 ms apart start 240 frames apart, and a 1 ms note still sounds.
	auto config = options();
	config.block_frames = 256;
	config.buffer_frames = 2048;
	safsyn::BufferedSynth synth(bank(), config);
	synth.start();
	await([&]
	{
		return synth.ready();
	});

	std::vector<float> output;
	std::atomic<bool> done{false};
	std::thread consumer([&] {
		std::array<float, 960> part{};
		const auto started = safsyn::MidiClock::now();

		for (int period = 1; !done.load(); ++period)
		{
			while (safsyn::MidiClock::now() < started + std::chrono::milliseconds(10) * period)
				std::this_thread::yield();

			synth.read_audio(part.data(), 480);
			output.insert(output.end(), part.begin(), part.end());
		}
	});

	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	using std::chrono::milliseconds;
	const auto due = safsyn::MidiClock::now() + milliseconds(50);
	using Result = safsyn::MidiEnqueueResult;
	check(synth.try_enqueue_short_message(0x00643c90, {}, due) == Result::Queued &&
		synth.try_enqueue_short_message(0x00003c80, {}, due + milliseconds(1)) == Result::Queued &&
		synth.try_enqueue_short_message(0x00643e90, {}, due + milliseconds(5)) == Result::Queued &&
		synth.try_enqueue_short_message(0x00003e80, {}, due + milliseconds(6)) == Result::Queued,
		"timed notes rejected");
	std::this_thread::sleep_for(milliseconds(300));
	done.store(true);
	consumer.join();
	synth.stop();
	check(synth.stats().late_midi_events == 0, "events due in the future arrived late");
	std::vector<size_t> onsets;
	size_t silent = 48;

	for (size_t frame = 0; frame < output.size() / 2; ++frame)
	{
		if (output[frame * 2] == 0.0f)
		{
			++silent;
			continue;
		}

		if (silent >= 48)
			onsets.push_back(frame);

		silent = 0;
	}

	check(onsets.size() == 2, "both timed notes must sound, separately");
	const size_t gap = onsets[1] - onsets[0];
	check(gap >= 236 && gap <= 244, "timed notes lost their spacing within the block");
}

void file_sender_backpressure_test()
{
	using Result = safsyn::MidiEnqueueResult;
	auto config = options();
	config.midi_queue_capacity = 4;
	safsyn::BufferedSynth synth(bank(), config);
	check(synth.try_enqueue_short_message(0x00643c90) == Result::Queued, "file sender note rejected");
	synth.start();
	await([&]
	{
		return synth.ready();
	});

	check(synth.stats().active_voices == 1, "held carrier did not start");

	// The undrained audio ring keeps the producer blocked. Saturate the MIDI
	// queue with automation while that carrier is still held.
	for (uint32_t message : {0x000007b0u, 0x007f07b0u, 0x00400bb0u, 0x007f0ab0u})
		check(synth.try_enqueue_short_message(message) == Result::Queued, "automation rejected early");

	constexpr uint32_t bend = 0x007f7fe0;

	for (size_t i = 0; i < 32; ++i)
		check(synth.try_enqueue_short_message(bend) == Result::Full, "full queue did not request retry");

	std::array<float, 128> audio{};
	await([&] {
		synth.read_audio(audio.data(), 64);
		return synth.stats().scheduled_events == 5;
	});

	check(synth.try_enqueue_short_message(bend) == Result::Queued, "file event retry failed");
	await([&] {
		synth.read_audio(audio.data(), 64);
		return synth.stats().scheduled_events == 6;
	});

	bool heard_panned_carrier = false;

	for (size_t i = 0; i < 32; ++i)
	{
		await([&] { return synth.stats().buffered_frames >= 64; });
		synth.read_audio(audio.data(), 64);
		double left = 0, right = 0;

		for (size_t frame = 0; frame < 64; ++frame)
		{
			check(std::isfinite(audio[frame * 2]) && std::isfinite(audio[frame * 2 + 1]),
				"retried automation produced non-finite audio");
			left += std::abs(audio[frame * 2]);
			right += std::abs(audio[frame * 2 + 1]);
		}

		// CC10=127 leaves the fine-pan LSB at zero, just short of hard right.
		heard_panned_carrier |= right > 0.001 && left < right * 0.02;
	}

	const auto stats = synth.stats();
	check(heard_panned_carrier && stats.active_voices == 1,
		"queue saturation erased the held note or its later automation");
	check(stats.rejected_midi_events == 0 && stats.midi_recoveries == 0 && stats.scheduled_events == 6,
		"retrying a full queue lost, duplicated, or invalidated MIDI events");
	check(synth.try_enqueue_short_message(0x00003c80) == Result::Queued, "final note-off rejected");
	await([&]
	{
		synth.read_audio(audio.data(), 64);
		return synth.stats().active_voices == 0;
	});

	synth.request_stop();
	check(synth.try_enqueue_short_message(bend) == Result::Unavailable,
		"stopped sender must terminate retries instead of reporting full");
	synth.stop();
	safsyn::BufferedSynth scheduled(bank(), config, file(1));
	check(scheduled.try_enqueue_short_message(bend) == Result::Unavailable,
		"direct SMF playback accepted live file-sender input");
}

void phase_preparation_test()
{
	for (auto mode : {safsyn::PhaseMode::Coherent, safsyn::PhaseMode::Analytic})
	{
		auto config = options();
		config.phase.mode = mode;
		config.phase.pool_size = 4;
		auto source = bank();
		safsyn::BufferedSynth synth(source, config, file(32));
		synth.start();
		const auto audio = collect(synth);
		const auto stats = synth.stats();
		check(stats.preparation.completed == stats.preparation.total && !stats.preparing,
			"playback started without completing phase preparation");
		check(stats.phase.cache_bytes == stats.preparation.total_cache_bytes && stats.phase.failures == 0,
			"playback phase cache was not fully prepared");
		safsyn::SynthEngine reference(48000, 1);
		reference.set_soundfont(source.get());
		reference.set_voice_model(safsyn::VoiceModel::Cohorts, config.maximum_cohorts);
		reference.set_phase_settings(config.phase);
		std::vector<float> expected(audio.size());
		reference.note_on_batch(0, 60, 100, 32);
		reference.render_audio(expected.data(), 48);
		reference.note_off_batch(0, 60, 32);
		reference.render_audio(expected.data() + 96, static_cast<uint32_t>(expected.size() / 2 - 48));
		check(audio == expected, "startup preparation changed the first notes or MIDI timing");
	}

	auto config = options();
	config.phase.mode = safsyn::PhaseMode::Analytic;
	config.maximum_phase_cache_bytes = 1;
	safsyn::BufferedSynth failed(bank(), config, file(32));
	failed.start();
	await([&]
	{
		return failed.finished();
	});

	check(!failed.stats().error.empty() && failed.stats().scheduled_events == 0 && failed.stats().phase.cache_bytes == 0,
		"phase budget failure must stop before dispatching MIDI or allocating phase PCM");
	check(failed.ready() && failed.drained(), "preparation failure did not terminate cleanly");
	safsyn::BufferedSynth cancelled(bank(), options(), file(32));
	cancelled.request_stop();
	cancelled.start();
	await([&] { return cancelled.finished(); });
	check(cancelled.stats().error.empty() && cancelled.stats().scheduled_events == 0 && cancelled.drained(),
		"cancelled startup processed MIDI or reported an error");
	config = options();
	config.phase.mode = safsyn::PhaseMode::Coherent;
	config.phase.strength = NAN;
	config.phase.pool_size = 0;
	config.phase.preserve_attack_ms = NAN;
	safsyn::BufferedSynth inactive(bank(), config, file(32));
	inactive.start();
	collect(inactive);
	check(inactive.stats().phase.cache_bytes == 0, "inactive phase settings were validated or used");
}

void lifecycle_and_limiter_test()
{
	for (size_t i = 0; i < 8; ++i)
	{
		auto config = options();
		config.render_threads = 4;
		safsyn::BufferedSynth synth(bank(), config);
		synth.start();
		await([&]
		{
			return synth.ready();
		});

		synth.stop();
	}

	auto config = options();
	config.mastering = {-3, -1.0, 5.0, 100.0, true};
	safsyn::BufferedSynth loud(bank(), config, file(51911));
	loud.start();
	const auto audio = collect(loud);

	for (float sample : audio)
		check(std::isfinite(sample) && std::abs(sample) <= 0.891252f, "live limiter exceeded ceiling");

	check(loud.stats().safety_clamped_samples == 0, "limiter relied on hard clamp");
	config.maximum_cohorts = 0;
	bool rejected = false;

	try
	{
		safsyn::BufferedSynth invalid(bank(), config);
	}
	catch (const std::invalid_argument&)
	{
		rejected = true;
	}

	check(rejected, "unbounded live cohort capacity was accepted");
	std::vector<uint8_t> malformed{'M','T','h','d',0,0,0,6,0,0,0,1,3,232,
		'M','T','r','k',0,0,0,3,0,0x90,60};
	auto broken = std::make_shared<safsyn::SmfFile>();
	check(broken->load_bytes(std::move(malformed)), "malformed fixture chunk load");
	safsyn::BufferedSynth failed(bank(), options(), broken);
	failed.start();
	await([&] { return failed.finished(); });
	check(!failed.stats().error.empty() && failed.ready() && failed.drained(), "stream failure did not terminate cleanly");
}
}

int main()
{
	try
	{
		for (size_t capacity : {2, 3, 127, 128, 262144})
			queue_test(capacity);

		pending_queue_test();
		ring_test();
		file_timing_test();
		parallel_test();
		live_recovery_test();
		lifecycle_and_limiter_test();
		file_sender_backpressure_test();
		phase_preparation_test();
		note_gate_test();
		shedding_test();
		live_dispatch_budget_test();
		analytic_tick_queue_test();
		live_timeline_test();
		timed_live_test();
		std::cout << "Playback: concurrent queues, sample timing, dense bursts, workers, overflow, underruns, limiter, lifecycle passed\n";
		return 0;
	}
	catch (const std::exception& error)
	{
		std::cerr << "FAIL: " << error.what() << '\n';
		return 1;
	}
}
