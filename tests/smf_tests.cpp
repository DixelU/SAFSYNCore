#include "core.h"
#include "smf.h"
#include "smf_renderer.h"
#include "wav_writer.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace
{
int failures = 0;

struct ProgressCapture
{
	uint64_t previous_frame = 0;
	uint64_t final_frame = 0;
	uint64_t cancel_after_frame = 0;
	uint64_t cancel_after_preparation = 0;
	uint64_t preparation_completed = 0;
	uint64_t preparation_total = 0;
	bool preparation_valid = true;
	bool saw_preparation_start = false;
	bool saw_preparation_complete = false;
	bool monotonic = true;
	bool saw_events = false;
	bool saw_tail = false;
	bool saw_finalizing = false;
	bool saw_complete = false;
	uint32_t calls = 0;
};

bool capture_progress(const safsyn::SmfRenderProgress& progress, void* user_data) noexcept
{
	auto& capture = *static_cast<ProgressCapture*>(user_data);
	++capture.calls;
	capture.monotonic = capture.monotonic && progress.frames_rendered >= capture.previous_frame;
	capture.previous_frame = progress.frames_rendered;
	capture.final_frame = progress.frames_rendered;
	if (progress.stage == safsyn::SmfRenderProgressStage::Preparing &&
		progress.preparation.total != 0)
	{
		const auto& preparation = progress.preparation;
		capture.preparation_valid = capture.preparation_valid &&
			preparation.completed >= capture.preparation_completed &&
			preparation.completed <= preparation.total &&
			(capture.preparation_total == 0 || capture.preparation_total == preparation.total) &&
			progress.frames_rendered == 0 && progress.scheduled_events == 0;
		capture.preparation_completed = preparation.completed;
		capture.preparation_total = preparation.total;
		capture.saw_preparation_start = capture.saw_preparation_start || preparation.completed == 0;
		capture.saw_preparation_complete = capture.saw_preparation_complete ||
			preparation.completed == preparation.total;
		if (capture.cancel_after_preparation != 0 &&
			preparation.completed >= capture.cancel_after_preparation)
			return false;
	}

	capture.saw_events = capture.saw_events ||
		progress.stage == safsyn::SmfRenderProgressStage::RenderingEvents;
	capture.saw_tail = capture.saw_tail ||
		progress.stage == safsyn::SmfRenderProgressStage::RenderingTail;
	capture.saw_finalizing = capture.saw_finalizing ||
		progress.stage == safsyn::SmfRenderProgressStage::Finalizing;
	capture.saw_complete = capture.saw_complete ||
		progress.stage == safsyn::SmfRenderProgressStage::Complete;
	return capture.cancel_after_frame == 0 ||
		progress.frames_rendered < capture.cancel_after_frame;
}

void check(bool condition, const char* message)
{
	if (!condition)
	{
		std::cerr << "FAIL: " << message << '\n';
		++failures;
	}
}

void append_be16(std::vector<uint8_t>& out, uint16_t value)
{
	out.push_back(static_cast<uint8_t>(value >> 8));
	out.push_back(static_cast<uint8_t>(value));
}

void append_be32(std::vector<uint8_t>& out, uint32_t value)
{
	out.push_back(static_cast<uint8_t>(value >> 24));
	out.push_back(static_cast<uint8_t>(value >> 16));
	out.push_back(static_cast<uint8_t>(value >> 8));
	out.push_back(static_cast<uint8_t>(value));
}

void append_vlq(std::vector<uint8_t>& out, uint32_t value)
{
	uint8_t bytes[4] = {};
	size_t count = 0;
	bytes[count++] = static_cast<uint8_t>(value & 0x7fU);

	while ((value >>= 7) != 0)
		bytes[count++] = static_cast<uint8_t>((value & 0x7fU) | 0x80U);

	while (count != 0)
		out.push_back(bytes[--count]);
}

void append_eot(std::vector<uint8_t>& track, uint32_t delta = 0)
{
	append_vlq(track, delta);
	track.insert(track.end(), {0xff, 0x2f, 0x00});
}

std::vector<uint8_t> make_smf(uint16_t format, uint16_t division,
	const std::vector<std::vector<uint8_t>>& tracks)
{
	std::vector<uint8_t> file = {'M', 'T', 'h', 'd'};
	append_be32(file, 6);
	append_be16(file, format);
	append_be16(file, static_cast<uint16_t>(tracks.size()));
	append_be16(file, division);

	for (const auto& track : tracks)
	{
		file.insert(file.end(), {'M', 'T', 'r', 'k'});
		append_be32(file, static_cast<uint32_t>(track.size()));
		file.insert(file.end(), track.begin(), track.end());
	}

	return file;
}

std::vector<uint8_t> running_status_fixture()
{
	std::vector<uint8_t> track;
	track.insert(track.end(), {0x00, 0xff, 0x51, 0x03, 0x07, 0xa1, 0x20});
	track.insert(track.end(), {0x00, 0xb0, 0x00, 0x01});
	track.insert(track.end(), {0x00, 0x20, 0x02}); // running CC status
	track.insert(track.end(), {0x00, 0xc0, 0x05});
	track.insert(track.end(), {0x00, 0x90, 0x3c, 0x64});
	track.insert(track.end(), {0x00, 0x40, 0x6e}); // running note-on status
	append_vlq(track, 480);
	track.insert(track.end(), {0x3c, 0x00});
	track.insert(track.end(), {0x00, 0x40, 0x00});
	append_eot(track);
	return make_smf(0, 480, {track});
}

std::vector<uint8_t> read_file(const std::filesystem::path& path)
{
	std::ifstream stream(path, std::ios::binary | std::ios::ate);
	if (!stream)
		return {};

	const auto size = stream.tellg();
	if (size < 0)
		return {};

	std::vector<uint8_t> bytes(static_cast<size_t>(size));
	stream.seekg(0);
	if (!bytes.empty())
		stream.read(reinterpret_cast<char*>(bytes.data()),
			static_cast<std::streamsize>(bytes.size()));
	return bytes;
}

uint32_t read_le32(const std::vector<uint8_t>& bytes, size_t offset)
{
	return static_cast<uint32_t>(bytes[offset]) |
		(static_cast<uint32_t>(bytes[offset + 1]) << 8) |
		(static_cast<uint32_t>(bytes[offset + 2]) << 16) |
		(static_cast<uint32_t>(bytes[offset + 3]) << 24);
}

uint64_t read_le64(const std::vector<uint8_t>& bytes, size_t offset)
{
	uint64_t result = 0;

	for (size_t index = 0; index < 8; ++index)
		result |= static_cast<uint64_t>(bytes[offset + index]) << (index * 8);

	return result;
}

safsyn::Soundfont make_bank(uint32_t sample_rate)
{
	safsyn::Soundfont bank;
	bank.sfz_pcm.emplace_back(sample_rate);
	auto& pcm = bank.sfz_pcm.back();

	for (uint32_t frame = 0; frame < sample_rate; ++frame)
		pcm[frame] = static_cast<int16_t>((frame % 32 < 16 ? 1 : -1) * 8000);

	safsyn::SampleRegion region;
	region.logical_sample_id = 0x534d4654455354ULL;
	region.pcm = pcm.data();
	region.pcm_len = static_cast<uint32_t>(pcm.size());
	region.sample_rate = sample_rate;
	region.root_key = 60;
	region.loop_mode = safsyn::LoopMode::Forward;
	region.loop_start = 0;
	region.loop_end = region.pcm_len;
	region.attack = 0.0f;
	region.decay = 0.0f;
	region.sustain = 1.0f;
	region.release = 0.01f;
	bank.regions.push_back(region);
	return bank;
}

struct TimedEventSource
{
	std::vector<safsyn::TimedMidiEvent> events;
	size_t cursor = 0;
};

bool next_timed_event(safsyn::TimedMidiEvent& event, void* user_data) noexcept
{
	auto& source = *static_cast<TimedEventSource*>(user_data);
	if (source.cursor == source.events.size())
		return false;

	event = source.events[source.cursor++];
	return true;
}

struct PcmCapture
{
	std::vector<float> samples;
};

bool capture_pcm(const float* audio, uint32_t frames, uint64_t,
	void* user_data) noexcept
{
	auto& capture = *static_cast<PcmCapture*>(user_data);
	capture.samples.insert(capture.samples.end(), audio,
		audio + static_cast<size_t>(frames) * 2);
	return true;
}

void test_timed_source_declared_duration()
{
	constexpr uint32_t sample_rate = 1000;
	auto bank = make_bank(sample_rate);
	TimedEventSource source{{{
		0, safsyn::TimedMidiEventKind::ShortMessage,
		0x90U | (60U << 8) | (100U << 16), 0}}};
	safsyn::SmfRenderOptions options;
	options.sample_rate = sample_rate;
	options.block_frames = 64;
	PcmCapture pcm;
	safsyn::SmfRenderResult result;
	check(safsyn::render_timed_midi_pcm(500, bank, next_timed_event, &source,
		options, result, capture_pcm, &pcm) && result.frames_written == 500,
		"timed MIDI source renders its complete declared duration");
	float ending_energy = 0.0f;

	for (size_t index = 400 * 2; index < pcm.samples.size(); ++index)
		ending_energy += std::abs(pcm.samples[index]);

	check(ending_energy > 0.0f,
		"voices remain active until the declared duration when the event stream ends early");
}

std::vector<uint8_t> render_fixture_midi(bool sustain)
{
	std::vector<uint8_t> track = {0x00, 0x90, 0x3c, 0x64};
	if (sustain)
		track.insert(track.end(), {0x00, 0xb0, 0x40, 0x7f});

	append_vlq(track, 100);
	track.insert(track.end(), {0x80, 0x3c, 0x40});

	if (sustain)
	{
		append_vlq(track, 50);
		track.insert(track.end(), {0xb0, 0x40, 0x00});
	}

	append_eot(track);
	return make_smf(0, 100, {track});
}

std::vector<uint8_t> mass_duplicate_fixture(uint32_t count)
{
	std::vector<uint8_t> track;
	track.reserve(static_cast<size_t>(count) * 8 + 16);

	for (uint32_t index = 0; index < count; ++index)
		track.insert(track.end(), {0x00, 0x90, 0x3c, 0x64});

	append_vlq(track, 100);
	track.insert(track.end(), {0x80, 0x3c, 0x40});

	for (uint32_t index = 1; index < count; ++index)
		track.insert(track.end(), {0x00, 0x80, 0x3c, 0x40});

	append_eot(track);
	return make_smf(0, 100, {track});
}

std::vector<uint8_t> master_volume_fixture()
{
	std::vector<uint8_t> track = {0x00, 0x90, 0x3c, 0x64};
	append_vlq(track, 10);
	track.insert(track.end(), {0xf0, 0x07, 0x7f, 0x7f, 0x04, 0x01, 0x00, 0x20, 0xf7});
	append_vlq(track, 10);
	track.insert(track.end(), {0x80, 0x3c, 0x40});
	append_eot(track);
	return make_smf(0, 100, {track});
}

void test_mapped_input(const std::filesystem::path& directory)
{
	std::filesystem::create_directories(directory);
	const auto path = directory / u8"mapped-\u266b.mid";
	const auto bytes = master_volume_fixture();
	{
		std::ofstream output(path, std::ios::binary);
		output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
	}

	safsyn::SmfFile file;
	check(file.load(path) && file.input_bytes() == bytes.size(), "wide file path maps all SMF bytes");
	auto copy = file;
	check(file.load_bytes(running_status_fixture()), "a mapped file can be reloaded from memory");
	safsyn::MergedSmfStream stream(copy);
	safsyn::SmfEvent event;
	bool decoded = false;

	while (stream.next(event))
	{
		uint16_t volume = 0;
		if (safsyn::decode_universal_master_volume(copy, event, volume))
			decoded = volume == 4096;
	}

	check(stream.good() && decoded, "a copy keeps the mapping and SysEx payload alive after reload");
	check(!file.load(directory / "absent-midi-file.mid") && !file.valid() && file.input_bytes() == 0,
		"a failed reload releases the old input");
}

void test_type0_running_status_and_usage()
{
	safsyn::SmfFile file;
	check(file.load_bytes(running_status_fixture()), "type-0 running-status fixture loads");
	safsyn::SmfAnalysis analysis;
	safsyn::SmfAnalysisOptions options;
	options.sample_rate = 48000;
	options.controller_trace_frames = 1;
	options.controller_trace_limit = 16;
	check(safsyn::analyze_smf(file, options, analysis), "type-0 fixture analyzes");
	check(analysis.header.format == 0 && analysis.header.track_count == 1 &&
		analysis.header.ppqn == 480, "type-0 header and PPQN are retained");
	check(analysis.channel_events == 7 && analysis.note_ons == 2 &&
		analysis.note_offs == 2 && analysis.tempo_changes == 1,
		"running channel events and tempo are counted");
	check(analysis.duration_frames == 24000,
		"one 480-tick quarter note schedules at exactly 24000 samples");
	check(analysis.maximum_events_same_tick == 6 && analysis.maximum_events_same_sample == 6,
		"simultaneous tick and output-sample event counts are measured");
	check(analysis.bank_program_usage.size() == 1 &&
		analysis.bank_program_usage[0].bank == 130 &&
		analysis.bank_program_usage[0].program == 5 &&
		analysis.bank_program_usage[0].note_ons == 2,
		"bank MSB/LSB and program usage follow merged channel state");
	check(analysis.controller_trace.size() == 2 &&
		analysis.controller_trace[0].controller == 0 &&
		analysis.controller_trace[1].controller == 32,
		"bounded analysis traces arbitrary per-channel CC state, including bank controls");
}

void test_type1_merge_and_tempo_changes()
{
	std::vector<uint8_t> tempo_track = {
		0x00, 0xff, 0x51, 0x03, 0x07, 0xa1, 0x20,
		0x00, 0xff, 0x01, 0x01, 'x'};
	append_vlq(tempo_track, 480);
	tempo_track.insert(tempo_track.end(), {0xff, 0x51, 0x03, 0x03, 0xd0, 0x90});
	append_eot(tempo_track, 480);
	std::vector<uint8_t> notes = {0x00, 0x90, 0x3c, 0x64};
	append_vlq(notes, 960);
	notes.insert(notes.end(), {0x80, 0x3c, 0x40});
	append_eot(notes);
	safsyn::SmfFile file;
	check(file.load_bytes(make_smf(1, 480, {tempo_track, notes})), "type-1 fixture loads");
	safsyn::MergedSmfStream merged(file);
	std::array<safsyn::SmfEvent, 3> first{};
	check(merged.next(first[0]) && merged.next(first[1]) && merged.next(first[2]),
		"type-1 heap yields initial events");
	check(first[0].track == 0 && first[0].ordinal == 0 && first[1].track == 0 &&
		first[1].ordinal == 1 && first[2].track == 1,
		"same-tick merge is ordered by track then track-local ordinal");
	safsyn::SmfAnalysis analysis;
	safsyn::SmfAnalysisOptions options;
	options.sample_rate = 48000;
	check(safsyn::analyze_smf(file, options, analysis), "type-1 tempo fixture analyzes");
	check(analysis.tempo_changes == 2 && analysis.duration_frames == 36000,
		"tempo changes apply after their tick without floating drift");
}

void test_smpte_timing()
{
	std::vector<uint8_t> track;
	append_vlq(track, 3000);
	track.insert(track.end(), {0x90, 0x3c, 0x64});
	append_eot(track);
	safsyn::SmfFile file;
	const uint16_t division = static_cast<uint16_t>((static_cast<uint16_t>(0xe3) << 8) | 100);
	check(file.load_bytes(make_smf(0, division, {track})), "SMPTE drop-frame fixture loads");
	safsyn::SmfAnalysis analysis;
	safsyn::SmfAnalysisOptions options;
	options.sample_rate = 48000;
	check(safsyn::analyze_smf(file, options, analysis), "SMPTE fixture analyzes");
	check(analysis.header.smpte && analysis.header.smpte_code == -29 &&
		analysis.duration_frames == 48048,
		"SMPTE -29 uses the exact 30000/1001 frame rate");
}

void test_remainder_preservation()
{
	constexpr uint32_t event_count = 10000;
	std::vector<uint8_t> track = {0x01, 0xb0, 0x01, 0x00};

	for (uint32_t index = 1; index < event_count; ++index)
		track.insert(track.end(), {0x01, 0x01, 0x00});

	append_eot(track);
	safsyn::SmfFile file;
	check(file.load_bytes(make_smf(0, 1001, {track})), "long PPQN fixture loads");
	safsyn::SmfAnalysis analysis;
	safsyn::SmfAnalysisOptions options;
	options.sample_rate = 48000;
	check(safsyn::analyze_smf(file, options, analysis), "long PPQN fixture analyzes");
	const uint64_t expected = static_cast<uint64_t>(event_count) * 500000ULL * 48000ULL /
		(1001ULL * 1000000ULL);
	check(analysis.duration_frames == expected,
		"rational remainder prevents accumulated scheduling drift");
	check(analysis.channel_events == event_count && analysis.parser_state_bytes < 4096,
		"event count does not expand per-track parser state");
}

void test_skipped_meta_sysex_and_malformed_inputs()
{
	std::vector<uint8_t> track = {
		0x00, 0xf0, 0x03, 0x01, 0x02, 0xf7,
		0x00, 0xff, 0x7f, 0x02, 0xaa, 0xbb,
		0x00, 0x90, 0x3c, 0x64};
	append_eot(track);
	safsyn::SmfFile valid;
	check(valid.load_bytes(make_smf(0, 480, {track})), "SysEx/unknown-meta fixture loads");
	safsyn::SmfAnalysis analysis;
	check(safsyn::analyze_smf(valid, {}, analysis) && analysis.sysex_events == 1 &&
		analysis.meta_events == 2 && analysis.note_ons == 1,
		"SysEx and unknown meta payloads are safely skipped");

	safsyn::SmfFile type2;
	check(!type2.load_bytes(make_smf(2, 480, {{0x00, 0xff, 0x2f, 0x00}})),
		"SMF type 2 is explicitly rejected");

	std::vector<uint8_t> bad_vlq = {0x81, 0x80, 0x80, 0x80, 0x00, 0xff, 0x2f, 0x00};
	safsyn::SmfFile malformed;
	check(malformed.load_bytes(make_smf(0, 480, {bad_vlq})),
		"malformed VLQ remains a track-level diagnostic");
	check(!safsyn::analyze_smf(malformed, {}, analysis),
		"a continuation bit in the fourth VLQ byte is rejected");

	std::vector<uint8_t> bad_meta = {0x00, 0xff, 0x01, 0x05, 0xaa};
	safsyn::SmfFile truncated_event;
	check(truncated_event.load_bytes(make_smf(0, 480, {bad_meta})),
		"truncated meta fixture has structurally valid chunks");
	check(!safsyn::analyze_smf(truncated_event, {}, analysis),
		"truncated meta payload is diagnosed during streaming parse");

	auto bad_chunk = make_smf(0, 480, {{0x00}});
	bad_chunk[18] = 0x10; // declared MTrk length 16, actual payload length 1
	safsyn::SmfFile truncated_chunk;
	check(!truncated_chunk.load_bytes(std::move(bad_chunk)),
		"truncated track chunk is rejected before event parsing");
}

void test_sysex_payload_and_master_dispatch(const std::filesystem::path& directory)
{
	std::filesystem::create_directories(directory);
	safsyn::SmfFile file;
	check(file.load_bytes(master_volume_fixture()), "universal master-volume fixture loads");
	safsyn::MergedSmfStream merged(file);
	safsyn::SmfEvent event;
	bool decoded = false;

	while (merged.next(event))
		if (event.kind == safsyn::SmfEventKind::SystemExclusive)
		{
			uint16_t value = 0;
			decoded = file.payload_data(event) != nullptr &&
				safsyn::decode_universal_master_volume(file, event, value) && value == 4096;
		}
	check(merged.good() && decoded,
		"SysEx payload offsets retain and decode Universal Master Volume");
	safsyn::SmfAnalysisOptions analysis_options;
	analysis_options.sample_rate = 1000;
	analysis_options.tail_frames = 20;
	safsyn::SmfAnalysis analysis;
	check(safsyn::analyze_smf(file, analysis_options, analysis) &&
		analysis.sysex_events == 1 && analysis.universal_master_volume_events == 1,
		"SMF analysis identifies retained Universal Master Volume events");
	auto bank = make_bank(1000);
	safsyn::SmfRenderOptions options;
	options.sample_rate = 1000;
	options.tail_frames = 20;
	const auto path = directory / "master-volume.wav";
	safsyn::SmfRenderResult result;
	check(safsyn::render_smf_stream(file, analysis, bank, path.string().c_str(),
		options, result) && result.dispatched_sysex_events == 1 &&
		result.master_volume_events == 1 && result.dispatched_channel_events == 2,
		"streamed rendering dispatches Universal Master Volume in stable event order");
}

void test_streamed_wav_headers(const std::filesystem::path& directory)
{
	std::filesystem::create_directories(directory);
	const std::array<float, 4> samples = {0.25f, -0.25f, 0.5f, -0.5f};
	const auto riff_path = directory / "stream-riff.wav";
	safsyn::FloatWavWriter riff;
	check(riff.open(riff_path.string().c_str(), 48000, 2) &&
		riff.write(samples.data(), 1) && riff.write(samples.data() + 2, 1) && riff.close(),
		"streamed RIFF writer accepts multiple blocks and finalizes");
	const auto riff_bytes = read_file(riff_path);
	check(riff_bytes.size() == 60 && std::string(riff_bytes.begin(), riff_bytes.begin() + 4) == "RIFF" &&
		read_le32(riff_bytes, 4) == 52 && read_le32(riff_bytes, 40) == 16,
		"streamed RIFF header contains final file and data sizes");

	const auto rf64_path = directory / "stream-rf64.wav";
	safsyn::FloatWavWriter rf64;
	const uint64_t large_prediction =
		(static_cast<uint64_t>((std::numeric_limits<uint32_t>::max)()) - 36ULL) / 8ULL + 1ULL;
	check(rf64.open(rf64_path.string().c_str(), 48000, large_prediction) &&
		rf64.container() == safsyn::WavContainer::Rf64 &&
		rf64.write(samples.data(), 2) && rf64.close(),
		"large predicted output selects RF64 without allocating it");
	const auto rf64_bytes = read_file(rf64_path);
	check(rf64_bytes.size() == 96 && std::string(rf64_bytes.begin(), rf64_bytes.begin() + 4) == "RF64" &&
		read_le32(rf64_bytes, 4) == (std::numeric_limits<uint32_t>::max)() &&
		read_le64(rf64_bytes, 20) == 88 && read_le64(rf64_bytes, 28) == 16 &&
		read_le64(rf64_bytes, 36) == 2 && read_le32(rf64_bytes, 76) ==
		(std::numeric_limits<uint32_t>::max)(),
		"RF64 ds64 and sentinel sizes are finalized from actual frames");
}

void test_analytic_ticks_before_frame_quantization()
{
	// At this PPQ/sample rate, ticks 0 and 1 both schedule onto frame 0.
	std::vector<uint8_t> track{0, 0x90, 60, 100, 1, 0x90, 60, 100};
	append_eot(track, 1023);
	safsyn::SmfFile file;
	check(file.load_bytes(make_smf(0, 32000, {track})), "sub-sample tick fixture loads");
	safsyn::SmfAnalysisOptions analysis_options;
	analysis_options.sample_rate = 8000;
	safsyn::SmfAnalysis analysis;
	check(safsyn::analyze_smf(file, analysis_options, analysis), "sub-sample tick fixture analyzes");
	auto bank = make_bank(8000);

	for (bool continuous : {false, true})
	{
		safsyn::SmfRenderOptions options;
		options.sample_rate = 8000;
		options.phase.mode = safsyn::PhaseMode::Analytic;
		options.phase.continuous = continuous;
		options.phase.seed = 42;
		PcmCapture pcm;
		safsyn::SmfRenderResult result;
		check(safsyn::render_smf_pcm(file, analysis, bank, options, result, capture_pcm, &pcm),
			"sub-sample tick fixture renders");
		safsyn::SynthEngine reference(8000, 16);
		reference.set_soundfont(&bank);
		reference.set_phase_settings(options.phase);
		const uint32_t message = 0x00643c90;
		reference.consume_short_messages(&message, 1, 0);
		reference.consume_short_messages(&message, 1, 1);
		std::vector<float> expected(256);
		reference.render_audio(expected.data(), 128);
		bool matches = pcm.samples.size() == expected.size();

		for (size_t i = 0; matches && i < expected.size(); ++i)
			matches = std::abs(pcm.samples[i] - expected[i]) < 1e-6f;

		check(matches, "SMF preserves different analytic tick identities that round to one audio frame");
	}
}

void test_streamed_render_determinism(const std::filesystem::path& directory)
{
	std::filesystem::create_directories(directory);
	safsyn::SmfFile file;
	check(file.load_bytes(render_fixture_midi(false)), "render fixture loads");
	safsyn::SmfAnalysisOptions analysis_options;
	analysis_options.sample_rate = 1000;
	analysis_options.tail_frames = 100;
	safsyn::SmfAnalysis analysis;
	check(safsyn::analyze_smf(file, analysis_options, analysis), "render fixture analyzes");
	auto bank = make_bank(1000);

	for (const bool analytic : {false, true})
	{
		safsyn::SmfRenderOptions first_options;
		first_options.sample_rate = 1000;
		first_options.tail_frames = 100;
		first_options.block_frames = 1;

		if (analytic)
		{
			first_options.phase.mode = safsyn::PhaseMode::Analytic;
			first_options.phase.continuous = true;
			first_options.phase.seed = 17;
		}

		auto second_options = first_options;
		second_options.block_frames = 37;
		const auto first_path = directory / (analytic ? "analytic-a.wav" : "coherent-a.wav");
		const auto second_path = directory / (analytic ? "analytic-b.wav" : "coherent-b.wav");
		safsyn::SmfRenderResult first_result, second_result;
		check(safsyn::render_smf_stream(file, analysis, bank, first_path.string().c_str(),
			first_options, first_result) &&
			safsyn::render_smf_stream(file, analysis, bank, second_path.string().c_str(),
				second_options, second_result),
			"SMF render succeeds at two block sizes");
		check(read_file(first_path) == read_file(second_path),
			"identical SMF renders are bit-identical across block sizes");
		check(first_result.frames_written == 600 && first_result.engine.started_voices == 1 &&
			first_result.dispatched_channel_events == 2,
			"streamed renderer preserves frame and triggered-event counts");
	}

	safsyn::SmfRenderOptions mastered_options;
	mastered_options.sample_rate = 1000;
	mastered_options.tail_frames = 100;
	mastered_options.block_frames = 1;
	mastered_options.mastering.output_gain_db = 30.0;
	mastered_options.mastering.limiter_enabled = true;
	mastered_options.mastering.limiter_ceiling_db = -6.020599913279624;
	mastered_options.mastering.limiter_lookahead_ms = 5.0;
	mastered_options.mastering.limiter_release_ms = 20.0;
	auto mastered_blocked_options = mastered_options;
	mastered_blocked_options.block_frames = 37;
	const auto mastered_a_path = directory / "mastered-a.wav";
	const auto mastered_b_path = directory / "mastered-b.wav";
	safsyn::SmfRenderResult mastered_a, mastered_b;
	check(safsyn::render_smf_stream(file, analysis, bank, mastered_a_path.string().c_str(),
		mastered_options, mastered_a) &&
		safsyn::render_smf_stream(file, analysis, bank, mastered_b_path.string().c_str(),
			mastered_blocked_options, mastered_b) &&
		read_file(mastered_a_path) == read_file(mastered_b_path),
		"post-mix gain and lookahead limiting are block-invariant in streamed SMF output");
	check(mastered_a.frames_written == 600 && mastered_a.raw_metric_samples == 1200 &&
		mastered_a.metric_samples == 1200 && mastered_a.raw_peak > 0.0f &&
		mastered_a.peak <= 0.500001f && mastered_a.mastering.lookahead_frames == 5 &&
		mastered_a.mastering.limited_frames != 0,
		"mastered SMF reports separate raw/output metrics without changing frame count");

	safsyn::SmfFile sustain_file;
	check(sustain_file.load_bytes(render_fixture_midi(true)), "sustain fixture loads");
	check(safsyn::analyze_smf(sustain_file, analysis_options, analysis), "sustain fixture analyzes");
	safsyn::SmfRenderOptions sustain_options;
	sustain_options.sample_rate = 1000;
	sustain_options.tail_frames = 100;
	const auto sustain_path = directory / "sustain.wav";
	safsyn::SmfRenderResult sustain_result;
	check(safsyn::render_smf_stream(sustain_file, analysis, bank,
		sustain_path.string().c_str(), sustain_options, sustain_result) &&
		sustain_result.dispatched_channel_events == 4 && sustain_result.peak > 0.0f,
		"sustain, note-off, pedal-up, and release tail route through the engine");

	std::vector<uint8_t> unfinished_track = {0x00, 0x90, 0x3c, 0x64};
	append_eot(unfinished_track, 100);
	safsyn::SmfFile unfinished;
	check(unfinished.load_bytes(make_smf(0, 100, {unfinished_track})),
		"unfinished-note fixture loads");
	check(safsyn::analyze_smf(unfinished, analysis_options, analysis),
		"unfinished-note fixture analyzes");
	const auto unfinished_path = directory / "unfinished-note.wav";
	safsyn::SmfRenderResult unfinished_result;
	check(safsyn::render_smf_stream(unfinished, analysis, bank,
		unfinished_path.string().c_str(), sustain_options, unfinished_result) &&
		unfinished_result.active_voices_at_end == 0,
		"notes left active at end-of-track are safely released into the tail");

	safsyn::SmfFile routed;
	check(routed.load_bytes(running_status_fixture()), "bank/program render fixture loads");
	safsyn::SmfAnalysisOptions routed_analysis_options;
	routed_analysis_options.sample_rate = 48000;
	routed_analysis_options.tail_frames = 32;
	check(safsyn::analyze_smf(routed, routed_analysis_options, analysis),
		"bank/program render fixture analyzes");
	bank.regions[0].preset_bank = 130;
	bank.regions[0].preset_program = 5;
	safsyn::SmfRenderOptions routed_options;
	routed_options.sample_rate = 48000;
	routed_options.tail_frames = 32;
	const auto routed_path = directory / "bank-program.wav";
	safsyn::SmfRenderResult routed_result;
	check(safsyn::render_smf_stream(routed, analysis, bank,
		routed_path.string().c_str(), routed_options, routed_result) &&
		routed_result.engine.started_voices == 2,
		"SMF bank select and program change route through the existing engine API");
}

void test_cohort_histogram_and_mass_dispatch(const std::filesystem::path& directory)
{
	constexpr uint32_t event_count = 51911;
	safsyn::SmfFile file;
	check(file.load_bytes(mass_duplicate_fixture(event_count)),
		"51,911-event same-sample cohort fixture loads");
	safsyn::SmfAnalysisOptions analysis_options;
	analysis_options.sample_rate = 1000;
	analysis_options.tail_frames = 20;
	safsyn::SmfAnalysis analysis;
	check(safsyn::analyze_smf(file, analysis_options, analysis),
		"51,911-event cohort fixture analyzes");
	check(analysis.note_on_groups == 1 && analysis.note_off_groups == 1 &&
		analysis.largest_identical_note_on_group == event_count &&
		analysis.largest_identical_note_off_group == event_count &&
		analysis.estimated_peak_active_logical_notes == event_count &&
		analysis.estimated_peak_same_onset_cohorts == 1 &&
		analysis.estimated_same_onset_compression_ratio == event_count,
		"analysis measures exact note groups, logical peak, and same-onset compression");
	check(analysis.note_on_group_histogram.size() == 1 &&
		analysis.note_on_group_histogram[0].group_size == event_count &&
		analysis.note_on_group_histogram[0].groups == 1 &&
		analysis.note_on_group_histogram[0].events == event_count,
		"note-on group histogram retains group, run, and covered-event counts");

	auto bank = make_bank(1000);
	safsyn::SmfRenderOptions options;
	options.sample_rate = 1000;
	options.tail_frames = 20;
	options.block_frames = 17;
	const auto path = directory / "mass-cohort.wav";
	safsyn::SmfRenderResult result;
	check(safsyn::render_smf_stream(file, analysis, bank, path.string().c_str(),
		options, result), "51,911-event cohort fixture renders");
	check(result.engine.logical_voices_started == event_count &&
		result.engine.peak_active_logical_voices == event_count &&
		result.engine.peak_active_cohorts == 1 &&
		result.engine.logical_voices_merged == event_count - 1 &&
		result.engine.maximum_cohort_multiplicity == event_count &&
		result.engine.cohort_capacity_steals == 0 && result.engine.stolen_voices == 0,
		"same-sample SMF batching represents 51,911 identities in one onset cohort");
}

void test_tail_drain(const std::filesystem::path& directory)
{
	std::vector<uint8_t> track = {0x00, 0x90, 0x3c, 0x64};
	append_eot(track, 100);
	safsyn::SmfFile file;
	check(file.load_bytes(make_smf(0, 100, {track})), "tail-drain fixture loads");
	safsyn::SmfAnalysisOptions analysis_options;
	analysis_options.sample_rate = 1000;
	analysis_options.tail_frames = 100;
	safsyn::SmfAnalysis analysis;
	check(safsyn::analyze_smf(file, analysis_options, analysis),
		"tail-drain fixture analyzes");
	auto bank = make_bank(1000);
	safsyn::SmfRenderOptions options;
	options.sample_rate = 1000;
	options.drain_tail = true;
	options.maximum_tail_frames = 100;
	options.block_frames = 37;
	const auto drained_path = directory / "tail-drained.wav";
	safsyn::SmfRenderResult drained;

	// The float exponential coefficient crosses the -100 dB floor on frame 11.
	check(safsyn::render_smf_stream(file, analysis, bank, drained_path.string().c_str(),
		options, drained) && drained.active_voices_at_end == 0 &&
		!drained.tail_ceiling_reached && drained.tail_frames_written == 11,
		"tail drain stops exactly when the final logical voice becomes inactive");

	options.maximum_tail_frames = 5;
	const auto bounded_path = directory / "tail-bounded.wav";
	safsyn::SmfRenderResult bounded;
	check(safsyn::render_smf_stream(file, analysis, bank, bounded_path.string().c_str(),
		options, bounded) && bounded.active_voices_at_end != 0 &&
		bounded.tail_ceiling_reached && bounded.tail_frames_written == 5,
		"tail drain reports an explicit maximum-tail ceiling");
}

void test_stolen_tail_drain()
{
	for (uint32_t block : {1u, 37u})
	{
		auto bank = make_bank(1000);
		bank.regions[0].lo_key = bank.regions[0].hi_key = 60;
		auto silent = bank.regions[0];
		silent.lo_key = silent.hi_key = 64;
		silent.attenuation = 0.0f;
		silent.release = 0.0f;
		bank.regions.push_back(silent);
		TimedEventSource source{{
			{0, safsyn::TimedMidiEventKind::ShortMessage, 0x00643c90, 0},
			{16, safsyn::TimedMidiEventKind::ShortMessage, 0x00644090, 0},
			{16, safsyn::TimedMidiEventKind::ShortMessage, 0x00004080, 0}}};
		safsyn::SmfRenderOptions options;
		options.sample_rate = 1000;
		options.maximum_cohorts = 1;
		options.drain_tail = true;
		options.maximum_tail_frames = 100;
		options.block_frames = block;
		PcmCapture pcm;
		safsyn::SmfRenderResult result;
		check(safsyn::render_timed_midi_pcm(17, bank, next_timed_event, &source,
			options, result, capture_pcm, &pcm) && result.tail_frames_written > 0 &&
			result.active_voices_at_end == 0 && !result.tail_ceiling_reached &&
			result.engine.cohort_capacity_steals == 1,
			"PCM rendering drains stolen audio after the last logical note ends");
	}
}

void test_render_progress_and_cancellation(const std::filesystem::path& directory)
{
	safsyn::SmfFile file;
	check(file.load_bytes(render_fixture_midi(false)), "progress fixture loads");
	safsyn::SmfAnalysisOptions analysis_options;
	analysis_options.sample_rate = 1000;
	analysis_options.tail_frames = 100;
	safsyn::SmfAnalysis analysis;
	check(safsyn::analyze_smf(file, analysis_options, analysis),
		"progress fixture analyzes");
	auto bank = make_bank(1000);

	safsyn::SmfRenderOptions options;
	options.sample_rate = 1000;
	options.tail_frames = 100;
	options.block_frames = 37;
	ProgressCapture completed_progress;
	options.progress_callback = capture_progress;
	options.progress_user_data = &completed_progress;
	const auto completed_path = directory / "progress-complete.wav";
	safsyn::SmfRenderResult completed;
	check(safsyn::render_smf_stream(file, analysis, bank,
		completed_path.string().c_str(), options, completed),
		"render with progress callback succeeds");
	check(completed_progress.calls > 3 && completed_progress.monotonic &&
		completed_progress.saw_events && completed_progress.saw_tail &&
		completed_progress.saw_finalizing && completed_progress.saw_complete &&
		completed_progress.final_frame == completed.frames_written,
		"render progress reports monotonic stages through completion");

	ProgressCapture cancelled_progress;
	cancelled_progress.cancel_after_frame = 50;
	options.block_frames = 10;
	options.progress_user_data = &cancelled_progress;
	const auto cancelled_path = directory / "progress-cancelled.wav";
	safsyn::SmfRenderResult cancelled;
	check(!safsyn::render_smf_stream(file, analysis, bank,
		cancelled_path.string().c_str(), options, cancelled) && cancelled.cancelled &&
		cancelled.frames_written == 50 && cancelled.diagnostics.empty(),
		"progress callback can cancel a render at a block boundary");
	const auto cancelled_bytes = read_file(cancelled_path);
	check(cancelled_bytes.size() == 44 + cancelled.frames_written * 8 &&
		read_le32(cancelled_bytes, 40) == cancelled.frames_written * 8,
		"cancelled render is finalized as a valid partial WAV");

	// Preparation uses unique sample transforms, independently of audio frames
	// and runtime cohorts. Two layers sharing PCM still need just one transform.
	bank.regions.push_back(bank.regions.front());
	options.phase.pool_size = 4;
	options.phase.mode = safsyn::PhaseMode::Analytic;
	{
		ProgressCapture prepared_progress;
		options.progress_user_data = &prepared_progress;
		safsyn::SmfRenderResult prepared;
		check(safsyn::render_smf_stream(file, analysis, bank,
			completed_path.string().c_str(), options, prepared) &&
			prepared_progress.preparation_valid && prepared_progress.saw_preparation_start &&
			prepared_progress.saw_preparation_complete && prepared_progress.saw_events &&
			prepared_progress.preparation_total == 1,
			"render forwards counted sample preparation before advancing audio or events");
	}

	// Distinct samples are prepared concurrently; cancelling at the first
	// completion must stop reporting and never start the timeline.
	for (uint64_t layer = 1; layer <= 2; ++layer)
	{
		auto region = bank.regions.front();
		region.logical_sample_id = bank.regions.front().logical_sample_id + layer;
		bank.regions.push_back(region);
	}

	ProgressCapture preparation_cancelled_progress;
	preparation_cancelled_progress.cancel_after_preparation = 1;
	options.progress_user_data = &preparation_cancelled_progress;
	safsyn::SmfRenderResult preparation_cancelled;
	check(!safsyn::render_smf_stream(file, analysis, bank,
		cancelled_path.string().c_str(), options, preparation_cancelled) &&
		preparation_cancelled.cancelled && preparation_cancelled.frames_written == 0 &&
		preparation_cancelled.scheduled_events == 0 && preparation_cancelled.diagnostics.empty() &&
		preparation_cancelled.phase.analytic_samples >= 1 &&
		preparation_cancelled.phase.failures == 0 &&
		preparation_cancelled_progress.preparation_valid &&
		preparation_cancelled_progress.preparation_total == 3 &&
		preparation_cancelled_progress.preparation_completed == 1 &&
		!preparation_cancelled_progress.saw_events,
		"preparation progress cancellation stops after one sample without starting the timeline");
	const auto preparation_cancelled_bytes = read_file(cancelled_path);
	check(preparation_cancelled_bytes.size() == 44 &&
		read_le32(preparation_cancelled_bytes, 40) == 0,
		"cancelling sample preparation finalizes an empty valid WAV");
}
} // namespace

int main(int argc, char** argv)
{
	const std::filesystem::path directory = argc > 1 ? argv[1] : "smf-test-data";
	test_mapped_input(directory);
	test_type0_running_status_and_usage();
	test_type1_merge_and_tempo_changes();
	test_smpte_timing();
	test_remainder_preservation();
	test_skipped_meta_sysex_and_malformed_inputs();
	test_sysex_payload_and_master_dispatch(directory);
	test_timed_source_declared_duration();
	test_streamed_wav_headers(directory);
	test_streamed_render_determinism(directory);
	test_analytic_ticks_before_frame_quantization();
	test_cohort_histogram_and_mass_dispatch(directory);
	test_tail_drain(directory);
	test_stolen_tail_drain();
	test_render_progress_and_cancellation(directory);

	if (failures != 0)
	{
		std::cerr << failures << " SMF test(s) failed\n";
		return 1;
	}

	std::cout << "All streaming SMF tests passed\n";
	return 0;
}