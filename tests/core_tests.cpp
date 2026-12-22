#include "core.h"
#include "wav_writer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <winioctl.h>
#endif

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

void write_u16(std::ostream& stream, uint16_t value)
{
	stream.put(static_cast<char>(value & 0xff));
	stream.put(static_cast<char>((value >> 8) & 0xff));
}

void write_u32(std::ostream& stream, uint32_t value)
{
	for (int shift = 0; shift < 32; shift += 8)
		stream.put(static_cast<char>((value >> shift) & 0xff));
}

void append_u16(std::vector<uint8_t>& data, uint16_t value)
{
	data.push_back(static_cast<uint8_t>(value & 0xff));
	data.push_back(static_cast<uint8_t>((value >> 8) & 0xff));
}

void append_u32(std::vector<uint8_t>& data, uint32_t value)
{
	for (int shift = 0; shift < 32; shift += 8)
		data.push_back(static_cast<uint8_t>((value >> shift) & 0xff));
}

void append_name(std::vector<uint8_t>& data, const char* name)
{
	std::array<char, 20> field{};
	const size_t length = (std::min)(std::char_traits<char>::length(name), field.size());
	std::copy_n(name, length, field.begin());
	data.insert(data.end(), field.begin(), field.end());
}

void append_chunk(std::vector<uint8_t>& destination, const char id[5],
	const std::vector<uint8_t>& payload)
{
	destination.insert(destination.end(), id, id + 4);
	append_u32(destination, static_cast<uint32_t>(payload.size()));
	destination.insert(destination.end(), payload.begin(), payload.end());
	if (payload.size() & 1)
		destination.push_back(0);
}

void append_phdr(std::vector<uint8_t>& data, const char* name, uint16_t program,
	uint16_t bank, uint16_t bag_index)
{
	append_name(data, name);
	append_u16(data, program);
	append_u16(data, bank);
	append_u16(data, bag_index);
	append_u32(data, 0);
	append_u32(data, 0);
	append_u32(data, 0);
}

void append_bag(std::vector<uint8_t>& data, uint16_t generator_index)
{
	append_u16(data, generator_index);
	append_u16(data, 0);
}

void append_gen(std::vector<uint8_t>& data, uint16_t oper, int16_t amount)
{
	append_u16(data, oper);
	append_u16(data, static_cast<uint16_t>(amount));
}

void append_range_gen(std::vector<uint8_t>& data, uint16_t oper, uint8_t lo, uint8_t hi)
{
	append_u16(data, oper);
	append_u16(data, static_cast<uint16_t>(lo | (static_cast<uint16_t>(hi) << 8)));
}

void append_inst(std::vector<uint8_t>& data, const char* name, uint16_t bag_index)
{
	append_name(data, name);
	append_u16(data, bag_index);
}

void append_shdr(std::vector<uint8_t>& data, const char* name, uint32_t start,
	uint32_t end, uint16_t link, uint16_t type)
{
	append_name(data, name);
	append_u32(data, start);
	append_u32(data, end);
	append_u32(data, start);
	append_u32(data, end);
	append_u32(data, 1000);
	data.push_back(60);
	data.push_back(0);
	append_u16(data, link);
	append_u16(data, type);
}

// junk_size inserts an unknown top-level chunk of that size before pdta.
bool write_sf2_fixture(const std::filesystem::path& path, uint32_t junk_size = 0)
{
	// Generator IDs used by this deliberately small fixture.
	constexpr uint16_t pan = 17;
	constexpr uint16_t filter_cutoff = 8;
	constexpr uint16_t filter_q = 9;
	constexpr uint16_t attenuation = 48;
	constexpr uint16_t instrument = 41;
	constexpr uint16_t key_range = 43;
	constexpr uint16_t velocity_range = 44;
	constexpr uint16_t fine_tune = 52;
	constexpr uint16_t sample_id = 53;

	std::vector<uint8_t> smpl;
	const std::array<int16_t, 16> samples = {
		1000, 2000, 3000, 4000, -1000, -2000, -3000, -4000,
		6000, 6000, 6000, 6000, 12000, 12000, 12000, 12000};
	for (int16_t sample : samples)
		append_u16(smpl, static_cast<uint16_t>(sample));

	std::vector<uint8_t> phdr;
	append_phdr(phdr, "Layered", 0, 0, 0);
	append_phdr(phdr, "Other", 1, 0, 1);
	append_phdr(phdr, "EOP", 0, 0, 2);
	std::vector<uint8_t> pbag;
	append_bag(pbag, 0);
	append_bag(pbag, 6);
	append_bag(pbag, 7);
	std::vector<uint8_t> pgen;
	append_range_gen(pgen, key_range, 50, 70);
	append_gen(pgen, fine_tune, 10);
	append_gen(pgen, filter_cutoff, -1200);
	append_gen(pgen, filter_q, 30);
	append_gen(pgen, attenuation, 25);
	append_gen(pgen, instrument, 0);
	append_gen(pgen, instrument, 1);

	std::vector<uint8_t> inst;
	append_inst(inst, "Layers", 0);
	append_inst(inst, "OtherInst", 3);
	append_inst(inst, "EOI", 4);
	std::vector<uint8_t> ibag;
	append_bag(ibag, 0);
	append_bag(ibag, 8);
	append_bag(ibag, 16);
	append_bag(ibag, 23);
	append_bag(ibag, 24);
	std::vector<uint8_t> igen;
	append_range_gen(igen, key_range, 60, 80);
	append_range_gen(igen, velocity_range, 0, 63);
	append_gen(igen, pan, -500);
	append_gen(igen, fine_tune, 20);
	append_gen(igen, filter_cutoff, 13200);
	append_gen(igen, filter_q, 70);
	append_gen(igen, attenuation, 50);
	append_gen(igen, sample_id, 0);
	append_range_gen(igen, key_range, 60, 80);
	append_range_gen(igen, velocity_range, 0, 63);
	append_gen(igen, pan, 500);
	append_gen(igen, fine_tune, 20);
	append_gen(igen, filter_cutoff, 13200);
	append_gen(igen, filter_q, 70);
	append_gen(igen, attenuation, 50);
	append_gen(igen, sample_id, 1);
	append_range_gen(igen, key_range, 60, 80);
	append_range_gen(igen, velocity_range, 64, 127);
	append_gen(igen, fine_tune, 20);
	append_gen(igen, filter_cutoff, 13200);
	append_gen(igen, filter_q, 70);
	append_gen(igen, attenuation, 50);
	append_gen(igen, sample_id, 2);
	append_gen(igen, sample_id, 3);

	std::vector<uint8_t> shdr;
	append_shdr(shdr, "Left", 0, 4, 1, 4);
	append_shdr(shdr, "Right", 4, 8, 0, 2);
	append_shdr(shdr, "High", 8, 12, 0, 1);
	append_shdr(shdr, "Other", 12, 16, 0, 1);
	append_shdr(shdr, "EOS", 16, 16, 0, 1);

	std::vector<uint8_t> sdta = {'s', 'd', 't', 'a'};
	append_chunk(sdta, "smpl", smpl);
	std::vector<uint8_t> pdta = {'p', 'd', 't', 'a'};
	append_chunk(pdta, "phdr", phdr);
	append_chunk(pdta, "pbag", pbag);
	append_chunk(pdta, "pgen", pgen);
	append_chunk(pdta, "inst", inst);
	append_chunk(pdta, "ibag", ibag);
	append_chunk(pdta, "igen", igen);
	append_chunk(pdta, "shdr", shdr);

	std::vector<uint8_t> riff = {'s', 'f', 'b', 'k'};
	append_chunk(riff, "LIST", sdta);
	std::vector<uint8_t> tail;
	append_chunk(tail, "LIST", pdta);

	if (junk_size == 0)
	{
		riff.insert(riff.end(), tail.begin(), tail.end());
		std::ofstream stream(path, std::ios::binary);
		stream.write("RIFF", 4);
		write_u32(stream, static_cast<uint32_t>(riff.size()));
		stream.write(reinterpret_cast<const char*>(riff.data()),
			static_cast<std::streamsize>(riff.size()));
		return true;
	}

#ifdef _WIN32
	// A sparse unknown chunk between sdta and pdta: the file is as large as a
	// big piano bank without writing (or occupying) that much disk space.
	const uint64_t junk_end = 8 + riff.size() + 8 + uint64_t{junk_size} + (junk_size & 1);
	std::vector<uint8_t> head = {'R', 'I', 'F', 'F'};
	append_u32(head, static_cast<uint32_t>(junk_end - 8 + tail.size()));
	head.insert(head.end(), riff.begin(), riff.end());
	head.insert(head.end(), {'J', 'U', 'N', 'K'});
	append_u32(head, junk_size);

	const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
		FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return false;

	DWORD written = 0;
	LARGE_INTEGER tail_offset{};
	tail_offset.QuadPart = static_cast<LONGLONG>(junk_end);
	const bool ok = DeviceIoControl(file, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &written, nullptr) &&
		WriteFile(file, head.data(), static_cast<DWORD>(head.size()), &written, nullptr) &&
		SetFilePointerEx(file, tail_offset, nullptr, FILE_BEGIN) &&
		WriteFile(file, tail.data(), static_cast<DWORD>(tail.size()), &written, nullptr);
	CloseHandle(file);
	return ok;
#else
	return false;
#endif
}

void write_pcm16_wav(const std::filesystem::path& path, const std::vector<int16_t>& pcm,
	uint32_t sample_rate)
{
	std::ofstream stream(path, std::ios::binary);
	const uint32_t data_size = static_cast<uint32_t>(pcm.size() * sizeof(int16_t));
	stream.write("RIFF", 4);
	write_u32(stream, 36 + data_size);
	stream.write("WAVE", 4);
	stream.write("fmt ", 4);
	write_u32(stream, 16);
	write_u16(stream, 1);
	write_u16(stream, 1);
	write_u32(stream, sample_rate);
	write_u32(stream, sample_rate * 2);
	write_u16(stream, 2);
	write_u16(stream, 16);
	stream.write("data", 4);
	write_u32(stream, data_size);
	stream.write(reinterpret_cast<const char*>(pcm.data()), data_size);
}

safsyn::Soundfont make_constant_bank(uint32_t sample_rate = 1000)
{
	safsyn::Soundfont bank;
	bank.sfz_pcm.emplace_back(128, 16384);
	safsyn::SampleRegion region;
	region.pcm = bank.sfz_pcm.back().data();
	region.pcm_len = static_cast<uint32_t>(bank.sfz_pcm.back().size());
	region.sample_rate = sample_rate;
	region.loop_mode = safsyn::LoopMode::Forward;
	region.loop_end = region.pcm_len;
	region.attack = 0.0f;
	region.decay = 0.0f;
	region.sustain = 1.0f;
	region.release = 0.004f;
	bank.regions.push_back(region);
	return bank;
}

// Pan and volume changes on a sounding voice glide over 4 ms: four frames at 1 kHz.
constexpr uint32_t gain_ramp_frames = 4;

void finish_gain_ramp(safsyn::SynthEngine& engine)
{
	std::array<float, gain_ramp_frames * 2> audio{};
	engine.render_audio(audio.data(), gain_ramp_frames);
}

bool any_nonzero(const std::vector<float>& audio)
{
	return std::any_of(audio.begin(), audio.end(), [](float sample) { return sample != 0.0f; });
}

void test_velocity_response()
{
	auto bank = make_constant_bank();

	for (const auto model : {safsyn::VoiceModel::Individual, safsyn::VoiceModel::Cohorts})
	{
		auto render_one = [&](uint8_t velocity) {
			safsyn::SynthEngine engine(1000, 8);
			engine.set_soundfont(&bank);
			engine.set_voice_model(model);
			engine.note_on(0, 60, velocity);
			std::array<float, 2> audio{};
			engine.render_audio(audio.data(), 1);
			return audio[0];
		};

		const float full = render_one(127);

		for (const uint8_t velocity : {uint8_t{64}, uint8_t{1}})
		{
			const float actual = render_one(velocity) / full;
			const float expected = std::pow(static_cast<float>(velocity) / 127.0f, 2.0f);
			check(std::abs(actual - expected) < 1e-6f,
				"MIDI velocity follows the Kestrel velocity-squared amplitude curve");
		}
	}
}

void test_independent_instances()
{
	auto bank = make_constant_bank();
	safsyn::SynthEngine first(1000, 8);
	safsyn::SynthEngine second(1000, 8);
	first.set_soundfont(&bank);
	second.set_soundfont(&bank);
	first.note_on(0, 60, 127);
	std::vector<float> first_audio(16), second_audio(16);
	first.render_audio(first_audio.data(), 8);
	second.render_audio(second_audio.data(), 8);
	check(any_nonzero(first_audio), "first synth renders its note");
	check(!any_nonzero(second_audio), "second synth remains silent");
	check(first.active_voice_count() == 1 && second.active_voice_count() == 0,
		"synth voice state is instance-local");
}

void test_release_and_sustain()
{
	auto bank = make_constant_bank();
	safsyn::SynthEngine engine(1000, 8);
	engine.set_soundfont(&bank);
	std::array<float, 8> audio{};
	engine.note_on(0, 60, 127);
	engine.render_audio(audio.data(), 1);
	engine.control_change(0, 64, 127);
	engine.note_off(0, 60);
	engine.render_audio(audio.data(), 1);
	check(engine.active_voice_count() == 1, "sustain pedal defers release");
	engine.control_change(0, 64, 0);
	engine.render_audio(audio.data(), 4);
	check(engine.active_voice_count() == 0, "pedal-up completes the release envelope");
}

uint32_t cc72_release_frames(safsyn::VoiceModel model, uint8_t value,
	bool defer_with_sustain = false)
{
	auto bank = make_constant_bank();
	bank.regions[0].release = 0.064f;
	safsyn::SynthEngine engine(1000, 8);
	engine.set_voice_model(model);
	engine.set_soundfont(&bank);
	engine.note_on(0, 60, 127);
	std::array<float, 6> audio{};
	engine.render_audio(audio.data(), 1);

	if (defer_with_sustain)
	{
		engine.control_change(0, 64, 127);
		engine.note_off(0, 60);
		engine.control_change(0, 72, value);
		engine.render_audio(audio.data(), 3);
		check(engine.active_voice_count() == 1,
			"CC64 continues to defer release after a CC72 change");
		engine.control_change(0, 64, 0);
	}
	else
	{
		engine.control_change(0, 72, value);
		engine.note_off(0, 60);
	}

	uint32_t frames = 0;

	while (engine.active_voice_count() != 0 && frames < 16000)
	{
		engine.render_audio(audio.data(), 1);
		++frames;
	}

	return frames;
}

void test_release_time_controller()
{
	for (const auto model : {safsyn::VoiceModel::Individual, safsyn::VoiceModel::Cohorts})
	{
		safsyn::SynthEngine defaults(1000, 8);
		check(defaults.controller_value(0, 72) == 64 &&
			defaults.controller_value(15, 72) == 64,
			"CC72 defaults to its neutral value on every channel");
		defaults.control_change(0, 72, 47);
		defaults.control_change(0, 121, 0);
		check(defaults.controller_value(0, 72) == 64,
			"CC121 restores the neutral CC72 release-time value");

		check(cc72_release_frames(model, 0) == 4,
			"CC72 value 0 respects the four-millisecond release floor");
		const auto neutral = cc72_release_frames(model, 64);
		check(neutral >= 64 && neutral <= 65,
			"CC72 value 64 preserves the SoundFont release duration");
		const auto longest = cc72_release_frames(model, 127);
		check(longest >= 15066 && longest <= 15069,
			"CC72 value 127 adds 15.00282 seconds to the base release");
		check(cc72_release_frames(model, 47, true) == 15,
			"Hypernova CC72 value 47 applies when CC64 unlatches the note");
	}
}

void test_controller_contract()
{
	auto bank = make_constant_bank();
	{
		safsyn::SynthEngine engine(1000, 8);
		engine.control_change(0, 91, 37);
		engine.control_change(0, 93, 81);
		engine.control_change(1, 91, 99);
		check(engine.controller_value(0, 91) == 37 &&
			engine.controller_value(0, 93) == 81 &&
			engine.controller_value(1, 91) == 99 &&
			engine.controller_value(1, 93) == 0,
			"every CC is retained independently for every MIDI channel");
		engine.control_change(0, 121, 0);
		check(engine.controller_value(0, 91) == 0 &&
			engine.controller_value(0, 93) == 0 &&
			engine.controller_value(1, 91) == 99,
			"CC121 resets only the addressed channel's complete controller table");
	}

	{
		safsyn::SynthEngine engine(1000, 8);
		engine.set_soundfont(&bank);
		engine.note_on(0, 60, 127);
		std::array<float, 2> baseline{}, changed{};
		engine.render_audio(baseline.data(), 1);
		engine.control_change(0, 7, 64);
		engine.control_change(0, 39, 127);
		finish_gain_ramp(engine);
		engine.render_audio(changed.data(), 1);
		const double expected_volume_ratio = std::pow((8319.0 / 16383.0) / (100.0 / 127.0), 2.0);
		check(std::abs(changed[0] / baseline[0] - expected_volume_ratio) < 1e-5,
			"CC7/39 form a 14-bit volume pair on an already-active voice");
		const float volume_only = changed[0];
		engine.control_change(0, 11, 64);
		engine.control_change(0, 43, 127);
		finish_gain_ramp(engine);
		engine.render_audio(changed.data(), 1);
		check(std::abs(changed[0] / volume_only - std::pow(8319.0 / 16383.0, 2.0)) < 1e-5,
			"CC11/43 form a 14-bit expression pair on an already-active voice");
		engine.control_change(0, 10, 127);
		engine.control_change(0, 42, 127);
		finish_gain_ramp(engine);
		engine.render_audio(changed.data(), 1);
		check(std::abs(changed[0]) < std::abs(changed[1]) * 1e-5f,
			"CC10/42 apply full-resolution pan to active voices");
	}

	{
		safsyn::SynthEngine engine(1000, 8);
		engine.set_soundfont(&bank);
		engine.note_on(0, 60, 127);
		std::array<float, 2> before{}, after{};
		engine.render_audio(before.data(), 1);
		engine.set_master_volume(8192);
		finish_gain_ramp(engine);
		engine.render_audio(after.data(), 1);
		check(std::abs(after[0] / before[0] - 8192.0 / 16383.0) < 1e-5,
			"universal 14-bit master volume affects active voices");
		engine.control_change(0, 7, 0);
		finish_gain_ramp(engine);
		engine.render_audio(after.data(), 1);
		check(after[0] == 0.0f && after[1] == 0.0f,
			"zero channel volume silences an active voice");
		engine.control_change(0, 121, 0);
		finish_gain_ramp(engine);
		engine.render_audio(after.data(), 1);
		check(after[0] != 0.0f || after[1] != 0.0f,
			"CC121 restores the controller defaults without stopping held notes");
	}

	for (const uint8_t value : {uint8_t{0}, uint8_t{127}})
	{
		safsyn::SynthEngine engine(1000, 8);
		engine.set_soundfont(&bank);
		engine.note_on(0, 60, 127);
		engine.control_change(0, 64, 127);
		engine.control_change(0, 120, value);
		std::array<float, 2> audio{};
		engine.render_audio(audio.data(), 1);
		check(engine.active_voice_count() == 0 && audio[0] == 0.0f && audio[1] == 0.0f,
			"CC120 hard-silences the channel regardless of its data byte");
	}

	for (const uint8_t controller : {uint8_t{123}, uint8_t{124}, uint8_t{125},
		uint8_t{126}, uint8_t{127}})
	{
		safsyn::SynthEngine engine(1000, 8);
		engine.set_soundfont(&bank);
		engine.note_on(0, 60, 127);
		engine.control_change(0, controller, 0);
		check(engine.active_voice_count() == 1,
			"All Notes Off channel-mode CCs enter release instead of hard-killing");
		std::array<float, 8> audio{};
		engine.render_audio(audio.data(), 4);
		check(engine.active_voice_count() == 0,
			"All Notes Off channel-mode CCs complete the release envelope");
	}

	{
		safsyn::SynthEngine engine(1000, 8);
		engine.set_soundfont(&bank);
		engine.note_on(0, 60, 127);
		engine.control_change(0, 64, 127);
		engine.control_change(0, 123, 0);
		check(engine.active_voice_count() == 1,
			"All Notes Off honors sustain pedal state");
		engine.control_change(0, 64, 0);
		std::array<float, 8> audio{};
		engine.render_audio(audio.data(), 4);
		check(engine.active_voice_count() == 0,
			"pedal-up releases notes deferred by All Notes Off");
	}
}

void test_exponential_release()
{
	for (const auto model : {safsyn::VoiceModel::Individual, safsyn::VoiceModel::Cohorts})
	{
		auto bank = make_constant_bank();
		bank.regions[0].release = 0.064f;
		safsyn::SynthEngine engine(1000, 8);
		engine.set_soundfont(&bank);
		engine.set_voice_model(model);
		engine.note_on(0, 60, 127);
		std::array<float, 32> audio{};
		engine.render_audio(audio.data(), 1);
		const float held = audio[0];
		engine.note_off(0, 60);
		engine.render_audio(audio.data(), 16);
		check(std::abs(audio[30] / held - 0.05623413f) < 1e-6f,
			"one quarter of a release attenuates by 25 dB");
		engine.render_audio(audio.data(), 16);
		check(std::abs(audio[30] / held - 0.00316228f) < 1e-7f,
			"half of a release attenuates by 50 dB instead of halving amplitude");
		const float releasing = audio[30];
		engine.control_change(0, 72, 0);
		engine.render_audio(audio.data(), 1);
		check(std::abs(audio[0] / releasing - 0.05623413f) < 1e-6f,
			"CC72 retimes an already-releasing voice without restarting its envelope");
		engine.render_audio(audio.data(), 4);
		check(engine.active_voice_count() == 0,
			"release retires when its envelope reaches the absolute -100 dB floor");

		engine.set_soundfont(nullptr);
		bank.regions[0].exclusive_class = 1;
		engine.set_soundfont(&bank);
		engine.reset();
		engine.note_on(0, 60, 127);
		engine.render_audio(audio.data(), 1);
		engine.note_on(0, 61, 127);
		engine.control_change(0, 72, 127);
		engine.render_audio(audio.data(), 6);
		check(engine.active_voice_count() == 1,
			"CC72 does not lengthen the explicit exclusive-class choke fade");
	}
}

void test_controller_amplitude_curves()
{
	auto bank = make_constant_bank();

	for (const auto model : {safsyn::VoiceModel::Individual, safsyn::VoiceModel::Cohorts})
	{
		safsyn::SynthEngine engine(1000, 8);
		engine.set_soundfont(&bank);
		engine.set_voice_model(model);
		engine.control_change(0, 7, 127);
		engine.note_on(0, 60, 127);
		auto sample = [&] {
			finish_gain_ramp(engine);
			std::array<float, 2> audio{};
			engine.render_audio(audio.data(), 1);
			return audio[0];
		};

		const float full = sample();

		for (const uint8_t msb : {uint8_t{7}, uint8_t{11}})
		{
			const auto lsb = static_cast<uint8_t>(msb + 32);

			for (const uint8_t value : {uint8_t{0}, uint8_t{1}, uint8_t{64}, uint8_t{127}})
			{
				engine.control_change(0, msb, value);
				check(std::abs(sample() / full - std::pow(value / 127.0f, 2.0f)) < 1e-6f,
					"volume and expression use squared 7-bit values with exact endpoints");
			}

			engine.control_change(0, msb, 64);
			engine.control_change(0, lsb, 127);
			check(std::abs(sample() / full - std::pow(8319.0f / 16383.0f, 2.0f)) < 1e-6f,
				"fine volume and expression square the complete 14-bit value");
			engine.control_change(0, msb, 64);
			check(engine.controller_value(0, lsb) == 0 &&
				std::abs(sample() / full - 0.2539525f) < 1e-6f,
				"a new volume or expression MSB clears the preceding fine value");
			engine.control_change(0, msb, 127);
		}
	}
}

void test_lowpass_controllers()
{
	constexpr uint32_t rate = 16000;
	auto bank = make_constant_bank(rate);
	auto& pcm = bank.sfz_pcm[0];
	pcm.resize(2048);

	for (size_t frame = 0; frame < 1024; ++frame)
	{
		pcm[frame * 2] = static_cast<int16_t>(12000.0 * std::sin(2.0 * 3.141592653589793 * frame / 128.0));
		pcm[frame * 2 + 1] = static_cast<int16_t>(12000.0 * std::sin(2.0 * 3.141592653589793 * frame / 4.0));
	}

	auto& region = bank.regions[0];
	region.pcm = pcm.data();
	region.pcm_len = region.loop_end = 1024;
	region.channels = 2;
	region.filter_cutoff_cents = 8300.0f; // Approximately 988 Hz.
	for (const auto model : {safsyn::VoiceModel::Individual, safsyn::VoiceModel::Cohorts})
	{
		safsyn::SynthEngine filtered(rate, 8), bypass(rate, 8);

		for (auto* engine : {&filtered, &bypass})
		{
			engine->set_soundfont(&bank);
			engine->set_voice_model(model);
		}

		bypass.control_change(0, 74, 127);
		filtered.note_on(0, 60, 127);
		bypass.note_on(0, 60, 127);
		auto energy = [&](safsyn::SynthEngine& engine) {
			std::array<float, 1024> audio{};
			engine.render_audio(audio.data(), 512);
			std::array<double, 2> rms{};

			for (size_t frame = 256; frame < 512; ++frame)
				for (size_t channel = 0; channel < 2; ++channel)
				{
					const double value = audio[frame * 2 + channel];
					check(std::isfinite(value), "filter output remains finite");
					rms[channel] += value * value;
				}
			for (auto& value : rms)
				value = std::sqrt(value / 256.0);

			return rms;
		};

		const auto full = energy(bypass);
		const auto lowpass = energy(filtered);
		check(lowpass[0] / full[0] > 0.98 && lowpass[0] / full[0] < 1.01 &&
			lowpass[1] / full[1] < 0.05,
			"SF2 low-pass preserves low frequencies and rejects highs independently in stereo");
		filtered.control_change(0, 71, 127);
		const auto resonant = energy(filtered);
		check(resonant[0] < lowpass[0] * 0.5,
			"CC71 applies the reference resonance gain compensation to active notes");
		filtered.control_change(0, 74, 127);
		const auto opened = energy(filtered);
		check(std::abs(opened[0] / full[0] - 1.0) < 1e-5 &&
			std::abs(opened[1] / full[1] - 1.0) < 1e-5,
			"CC74 opens an active note's filter through the bypass transition");
		filtered.control_change(0, 121, 0);
		const auto reset = energy(filtered);
		check(filtered.controller_value(0, 71) == 64 && filtered.controller_value(0, 74) == 64 &&
			std::abs(reset[0] / lowpass[0] - 1.0) < 1e-5 &&
			std::abs(reset[1] / lowpass[1] - 1.0) < 1e-5,
			"CC121 restores neutral filter controllers on a held note");
	}
}

void test_stereo_center_gain()
{
	auto mono = make_constant_bank();
	auto stereo = make_constant_bank();
	stereo.regions[0].channels = 2;
	stereo.regions[0].pcm_len = stereo.regions[0].loop_end = 64;

	for (const auto model : {safsyn::VoiceModel::Individual, safsyn::VoiceModel::Cohorts})
	{
		auto sample = [&](const safsyn::Soundfont& bank, uint8_t pan) {
			safsyn::SynthEngine engine(1000, 8);
			engine.set_soundfont(&bank);
			engine.set_voice_model(model);
			engine.control_change(0, 7, 127);
			engine.control_change(0, 10, pan);
			engine.note_on(0, 60, 127);
			std::array<float, 2> audio{};
			engine.render_audio(audio.data(), 1);
			return audio;
		};

		const auto mono_center = sample(mono, 64);
		const auto stereo_center = sample(stereo, 64);
		const auto stereo_left = sample(stereo, 0);
		check(std::abs(mono_center[0] - 0.35355339f) < 1e-6f &&
			std::abs(mono_center[1] - 0.35355339f) < 1e-6f,
			"mono center panning retains the constant-power split");
		check(std::abs(stereo_center[0] - 0.5f) < 1e-6f &&
			std::abs(stereo_center[1] - 0.5f) < 1e-6f,
			"stereo center panning retains unity gain per source channel");
		check(std::abs(stereo_left[0] - 0.70710678f) < 1e-6f && stereo_left[1] == 0.0f,
			"stereo pan endpoints preserve the normalized constant-power law");
	}
}

// Fast pan automation used to step a held note's gains on every CC, a click
// train at the controller rate. Changes now glide linearly over 4 ms, while
// notes started after a change begin at the new gains.
void test_controller_gain_ramps()
{
	constexpr uint32_t rate = 48000;
	constexpr uint32_t ramp = 192;
	constexpr uint32_t tail = 8;

	struct Change
	{
		uint8_t controller;
		uint8_t value;
	};

	constexpr std::array<Change, 4> changes{{{10, 127}, {7, 30}, {11, 100}, {10, 20}}};
	auto bank = make_constant_bank(rate);
	std::vector<float> glides[2];

	for (const auto model : {safsyn::VoiceModel::Individual, safsyn::VoiceModel::Cohorts})
	{
		auto& glide = glides[model == safsyn::VoiceModel::Cohorts];
		safsyn::SynthEngine engine(rate, 8);
		engine.set_soundfont(&bank);
		engine.set_voice_model(model);
		engine.note_on(0, 60, 127);
		std::array<float, 2> steady{};
		engine.render_audio(steady.data(), 1);

		for (size_t applied = 1; applied <= changes.size(); ++applied)
		{
			const auto& change = changes[applied - 1];
			engine.control_change(0, change.controller, change.value);
			std::vector<float> audio(static_cast<size_t>(ramp + tail) * 2);
			engine.render_audio(audio.data(), ramp + tail);
			glide.insert(glide.end(), audio.begin(), audio.end());

			safsyn::SynthEngine fresh(rate, 8);
			fresh.set_soundfont(&bank);
			fresh.set_voice_model(model);

			for (size_t index = 0; index < applied; ++index)
				fresh.control_change(0, changes[index].controller, changes[index].value);

			fresh.note_on(0, 60, 127);
			std::array<float, tail * 2> settled{};
			fresh.render_audio(settled.data(), tail);

			for (size_t channel = 0; channel < 2; ++channel)
			{
				const float start = steady[channel];
				const float end = settled[channel];
				const float largest_step = std::abs(end - start) / ramp * 1.001f + 1e-9f;
				bool bounded = std::abs(audio[channel] - start) <= 1e-6f;

				for (uint32_t frame = 1; frame < ramp + tail; ++frame)
					bounded &= std::abs(audio[frame * 2 + channel] -
						audio[(frame - 1) * 2 + channel]) <= largest_step;
				check(bounded,
					"a pan or volume change on a held note starts at its old gain without a step");
				check(std::abs(audio[(ramp / 2) * 2 + channel] - (start + end) * 0.5f) <=
					std::abs(end - start) * 0.01f,
					"a pan or volume change glides linearly over 4 ms");
				bool landed = true;

				for (uint32_t frame = 0; frame < tail; ++frame)
					landed &= audio[(ramp + frame) * 2 + channel] == settled[frame * 2 + channel];

				check(landed,
					"a finished glide lands exactly on the gain a new note would start with");
				steady[channel] = end;
			}
		}
	}

	check(glides[0] == glides[1], "individual voices and cohorts glide identically");
}

void test_rapid_gain_changes()
{
	for (auto model : {safsyn::VoiceModel::Individual, safsyn::VoiceModel::Cohorts})
	for (uint32_t block : {1u, 17u, 64u})
	{
		auto bank = make_constant_bank(48000);
		safsyn::SynthEngine engine(48000, 8);
		engine.set_soundfont(&bank);
		engine.set_voice_model(model);
		engine.note_on(0, 60, 127);
		std::array<float, 128> audio{};
		engine.render_audio(audio.data(), 64);
		auto previous = std::array{audio[126], audio[127]};
		auto bounded = true;

		for (uint32_t event = 0; event < 100; ++event)
		{
			engine.control_change(0, 10, event % 2 ? 0 : 127);
			engine.control_change(0, 42, event % 2 ? 0 : 127);
			engine.control_change(0, 7, event % 3 ? 127 : 30);
			engine.control_change(0, 11, event % 5 ? 100 : 127);
			engine.set_master_volume(event % 7 ? 16383 : 0);
			engine.render_audio(audio.data(), block);

			for (uint32_t frame = 0; frame < block; ++frame)
				for (size_t channel = 0; channel < 2; ++channel)
				{
					auto value = audio[frame * 2 + channel];
					bounded &= std::isfinite(value) && std::abs(value - previous[channel]) <= 0.5f / 192 + 1e-6f;
					previous[channel] = value;
				}
		}

		check(bounded, "rapid pan, fine-pan and gain changes retarget an unfinished ramp without steps");
		engine.control_change(0, 10, 64);
		engine.control_change(0, 42, 0);
		engine.control_change(0, 7, 127);
		engine.control_change(0, 11, 127);
		engine.set_master_volume(16383);
		std::array<float, 512> settled{};
		engine.render_audio(settled.data(), 256);
		check(std::all_of(settled.end() - 16, settled.end(), [](float value) -> bool
			{
				return std::abs(value - 0.35355339f) < 1e-6f;
			}),
			"an interrupted gain ramp settles to the final controller values");
	}
}

void test_rpn_pitch_bend_sensitivity()
{
	safsyn::Soundfont bank;
	bank.sfz_pcm.emplace_back(64);

	for (size_t index = 0; index < bank.sfz_pcm.back().size(); ++index)
		bank.sfz_pcm.back()[index] = static_cast<int16_t>(index * 400);

	safsyn::SampleRegion region;
	region.pcm = bank.sfz_pcm.back().data();
	region.pcm_len = static_cast<uint32_t>(bank.sfz_pcm.back().size());
	region.sample_rate = 1000;
	region.root_key = 60;
	region.attack = 0.0f;
	region.decay = 0.0f;
	region.sustain = 1.0f;
	region.release = 0.0f;
	bank.regions.push_back(region);

	for (const auto model : {safsyn::VoiceModel::Individual, safsyn::VoiceModel::Cohorts})
	{
		safsyn::SynthEngine engine(1000, 8), reference(1000, 8);
		engine.set_soundfont(&bank);
		engine.set_voice_model(model);
		reference.set_soundfont(&bank);
		reference.set_voice_model(model);
		engine.note_on(0, 60, 127);
		reference.note_on(0, 60, 127);
		std::array<float, 6 * 2> discarded{};
		engine.render_audio(discarded.data(), 4);
		reference.render_audio(discarded.data(), 6);

		// Make a non-centered bend active first, then change its range. The held
		// voice must be retuned by Data Entry without another pitch-bend event.
		engine.set_pitch_bend(0, 16383);
		engine.control_change(0, 101, 0);
		engine.control_change(0, 100, 0);
		engine.control_change(0, 6, 12);
		std::array<float, 4> bent{};
		std::array<float, 2> expected{};
		engine.render_audio(bent.data(), 2);
		reference.render_audio(expected.data(), 1);
		check(std::abs(bent[2] - expected[0]) < 1e-6f,
			"RPN 0 Data Entry retunes a held voice to the configured 12-semitone range");
		check(engine.pitch_bend_value(0) == 16383 &&
			engine.pitch_bend_range_semitones(0) == 12.0f &&
			engine.pitch_bend_range_semitones(1) == 2.0f,
			"pitch-bend value and sensitivity remain isolated per channel");

		engine.control_change(0, 99, 1);
		engine.control_change(0, 98, 2);
		engine.control_change(0, 6, 5);
		check(engine.pitch_bend_range_semitones(0) == 12.0f,
			"NRPN Data Entry does not overwrite the selected RPN pitch range");
		engine.control_change(0, 101, 0);
		engine.control_change(0, 100, 0);
		engine.control_change(0, 6, 12);
		engine.control_change(0, 38, 50);
		check(std::abs(engine.pitch_bend_range_semitones(0) - 12.5f) < 1e-6f,
			"RPN 0 retains independent semitone and cent Data Entry components");
		engine.control_change(0, 121, 0);
		check(engine.pitch_bend_value(0) == 8192 &&
			engine.pitch_bend_range_semitones(0) == 2.0f &&
			engine.controller_value(0, 100) == 127 &&
			engine.controller_value(0, 101) == 127,
			"CC121 restores bend center, default sensitivity, and null parameter selection");
	}
}

void test_determinism_and_block_invariance()
{
	auto bank = make_constant_bank();
	safsyn::SynthEngine whole(1000, 8), split(1000, 8);
	whole.set_soundfont(&bank);
	split.set_soundfont(&bank);
	whole.note_on(0, 64, 93);
	split.note_on(0, 64, 93);
	std::vector<float> a(128), b(128);
	whole.render_audio(a.data(), 64);
	split.render_audio(b.data(), 17);
	split.render_audio(b.data() + 34, 47);
	check(a == b, "coherent render is bit-identical across block boundaries");
}

void test_interpolation_pitch_and_stereo()
{
	safsyn::Soundfont bank;
	bank.sfz_pcm.push_back({0, 0, 32767, -32768, 0, 0, -32768, 32767});
	safsyn::SampleRegion region;
	region.pcm = bank.sfz_pcm.back().data();
	region.pcm_len = 4;
	region.channels = 2;
	region.sample_rate = 1000;
	region.root_key = 60;
	region.attack = 0.0f;
	region.decay = 0.0f;
	region.sustain = 1.0f;
	region.release = 0.0f;
	bank.regions.push_back(region);

	safsyn::SynthEngine root_note(2000, 2), octave_up(2000, 2);
	root_note.set_soundfont(&bank);
	octave_up.set_soundfont(&bank);
	root_note.note_on(0, 60, 127);
	octave_up.note_on(0, 72, 127);
	std::array<float, 8> root_audio{}, octave_audio{};
	root_note.render_audio(root_audio.data(), 4);
	octave_up.render_audio(octave_audio.data(), 4);
	check(root_audio[2] > 0.0f && root_audio[3] < 0.0f,
		"stereo channels are interpolated independently");
	check(root_audio[4] > root_audio[2], "half-rate playback uses linear interpolation");
	check(std::abs(octave_audio[2] - root_audio[4]) < 0.00001f,
		"one octave raises the playback increment by two");
}

void test_batched_note_range()
{
	auto bank = make_constant_bank();
	safsyn::SynthEngine engine(1000, 8);
	engine.set_soundfont(&bank);
	engine.set_voice_model(safsyn::VoiceModel::Cohorts);

	// Include the highest pitch and channel, and a zero-velocity note-on.
	constexpr std::array<uint32_t, 6> messages{
		0x007f4090, 0x007f0091, 0x007f7f9f, 0x00013f9f, 0x007f7f9f, 0x00007f8f};
	engine.consume_short_messages(messages.data(), messages.size());
	std::array<float, 16> audio{};
	engine.render_audio(audio.data(), 8);
	check(engine.active_voice_count() == 4, "batched high note-off releases one duplicate");

	constexpr std::array<uint32_t, 4> releases{
		0x00004080, 0x00000081, 0x00007f9f, 0x00003f8f};
	engine.consume_short_messages(releases.data(), releases.size());
	engine.render_audio(audio.data(), 8);
	check(engine.active_voice_count() == 0, "batched notes retain their channel and pitch");
}

void test_midi_batch_order()
{
	for (auto model : {safsyn::VoiceModel::Individual, safsyn::VoiceModel::Cohorts})
	{
		auto bank = make_constant_bank();
		bank.regions.front().release = 0.0f;
		safsyn::SynthEngine engine(1000, 8);
		engine.set_voice_model(model, 8);
		engine.set_soundfont(&bank);
		constexpr std::array<uint32_t, 2> silence{0x007f3c90, 0x000078b0};
		engine.consume_short_messages(silence.data(), silence.size());
		check(engine.active_voice_count() == 0, "CC120 silences earlier onsets in its batch");

		// A, B, A followed by one release must leave A and B, not A and A.
		constexpr std::array<uint32_t, 4> velocities{
			0x007f3c90, 0x00013c90, 0x007f3c90, 0x00003c80};
		engine.consume_short_messages(velocities.data(), velocities.size());
		std::array<float, 16> batched{}, scalar{};
		engine.render_audio(batched.data(), 8);
		engine.reset();

		for (uint32_t message : velocities)
			engine.consume_short_message(message);

		engine.render_audio(scalar.data(), 8);
		check(batched == scalar && batched.front() != 0.0f,
			"separated equal velocities retain newest-first note-off order");
	}
}

void test_voice_stealing_and_midi_messages()
{
	auto bank = make_constant_bank();
	safsyn::SynthEngine engine(1000, 2);
	engine.set_soundfont(&bank);
	engine.consume_short_message(0x00643c90); // note 60, velocity 100
	engine.note_on(0, 62, 100);
	engine.note_on(0, 64, 100);
	check(engine.active_voice_count() == 2, "voice capacity is enforced");
	check(engine.stats().stolen_voices == 1, "voice capacity performs one deterministic steal");
	engine.consume_short_message(0x00004080); // note 64 off
	std::vector<float> release(16);
	engine.render_audio(release.data(), 8);
	check(engine.active_voice_count() == 1, "packed MIDI note-off reaches the engine");

	for (const auto model : {safsyn::VoiceModel::Individual, safsyn::VoiceModel::Cohorts})
	{
		safsyn::SynthEngine prioritized(1000, 2);
		prioritized.set_soundfont(&bank);
		prioritized.set_voice_model(model, 2);
		prioritized.note_on(0, 60, 127);
		prioritized.note_on(0, 61, 1);
		std::array<float, 2> establish_envelopes{};
		prioritized.render_audio(establish_envelopes.data(), 1);
		prioritized.note_on(0, 62, 127);
		prioritized.note_off(0, 60);
		std::array<float, 8> release_quiet_test{};
		prioritized.render_audio(release_quiet_test.data(), 4);
		check(prioritized.active_voice_count() == 1,
			"capacity stealing discards the least-audible voice before a louder held voice");

		safsyn::SynthEngine long_held(1000, 2);
		long_held.set_soundfont(&bank);
		long_held.set_voice_model(model, 2);
		long_held.note_on(0, 60, 100);
		long_held.note_on(0, 61, 100);
		long_held.render_audio(establish_envelopes.data(), 1);
		long_held.note_on(0, 62, 100);
		long_held.note_off(0, 60);
		std::array<float, 8> release_tie_test{};
		long_held.render_audio(release_tie_test.data(), 4);
		check(long_held.active_voice_count() == 1,
			"equal-audibility stealing preserves the older long-held voice");

		safsyn::SynthEngine reserved(1000, 32);
		reserved.set_soundfont(&bank);
		reserved.set_voice_model(model, 32);

		for (uint8_t note = 0; note < 32; ++note)
			reserved.note_on(0, note, 100);

		reserved.note_on(1, 64, 1);
		reserved.note_on(1, 65, 127);
		std::array<float, 2> establish_reserve_levels{};
		reserved.render_audio(establish_reserve_levels.data(), 1);
		reserved.note_on(1, 64, 127);
		check(reserved.stats().channel_reserve_steals == 2 &&
			reserved.stats().channel_scoped_steals == 1 &&
			reserved.stats().global_fallback_steals == 0,
			"an under-reserve channel borrows from an over-reserve channel then self-recycles");
		if (model == safsyn::VoiceModel::Cohorts)
			check(reserved.stats().steal_searches == 3 &&
				reserved.stats().steal_candidate_visits <= 99 &&
				reserved.stats().maximum_steal_probe <= 33,
				"cohort victim selection remains bounded independently of pool capacity");
		reserved.control_change(0, 120, 0);
		check(reserved.active_voice_count() == 2,
			"the per-channel reserve survives another channel's dense allocation");
		reserved.note_off(1, 65);
		std::array<float, 10> protected_key_release{};
		reserved.render_audio(protected_key_release.data(), 5);
		check(reserved.active_voice_count() == 2,
			"same-channel stealing protects an existing carrier of the requested key");

		safsyn::SynthEngine fallback(1000, 2);
		fallback.set_soundfont(&bank);
		fallback.set_voice_model(model, 2);
		fallback.note_on(0, 60, 100);
		fallback.note_on(0, 61, 100);
		fallback.note_on(1, 62, 100);
		check(fallback.stats().global_fallback_steals == 1,
			"a previously empty channel uses the global fallback when the cap is below 16");
	}
}

void test_channel_preset_selection_and_stress_mode()
{
	safsyn::Soundfont bank;
	bank.sfz_pcm.emplace_back(32, 16384);
	safsyn::SampleRegion region;
	region.pcm = bank.sfz_pcm.back().data();
	region.pcm_len = 32;
	region.sample_rate = 1000;
	region.attack = 0.0f;
	region.decay = 0.0f;
	region.sustain = 1.0f;
	region.release = 0.0f;
	bank.regions.push_back(region);
	region.preset_program = 1;
	bank.regions.push_back(region);
	region.preset_program = 0;
	region.preset_bank = 130;
	bank.regions.push_back(region);

	safsyn::SynthEngine engine(1000, 8);
	engine.set_soundfont(&bank);
	engine.note_on(0, 60, 100);
	check(engine.stats().started_voices == 1, "default bank/program excludes unrelated presets");
	engine.reset();
	engine.consume_short_message(0x000001c0); // channel 0, program 1
	engine.note_on(0, 60, 100);
	check(engine.stats().started_voices == 1, "packed MIDI program change selects another preset");
	engine.reset();
	engine.control_change(0, 0, 1);
	engine.control_change(0, 32, 2);
	engine.note_on(0, 60, 100);
	check(engine.stats().started_voices == 1, "MIDI bank MSB/LSB selects bank 130");
	engine.reset();
	engine.set_all_regions_mode(true);
	engine.note_on(0, 60, 100);
	check(engine.stats().started_voices == 3,
		"explicit all-regions mode retains the flattened stress behavior");
}

void test_sf2_preset_loader(const std::filesystem::path& directory)
{
	std::filesystem::create_directories(directory);
	const auto sf2_path = directory / "preset-fixture.sf2";
	write_sf2_fixture(sf2_path);
	safsyn::Soundfont bank;
	check(safsyn::load_sf2(sf2_path.string().c_str(), bank), "SF2 preset fixture loads");
	check(bank.presets.size() == 2 && bank.presets[0].bank == 0 &&
		bank.presets[0].program == 0 && bank.presets[1].program == 1,
		"SF2 phdr bank/program identity is preserved");
	check(bank.regions.size() == 3,
		"linked stereo headers collapse to one logical region");
	check(bank.stress_regions.size() == 3 && bank.stress_regions[0].channels == 1,
		"SF2 loader retains a separate mono seed-loader stress view");
	if (bank.regions.size() != 3)
		return;

	const auto low = std::find_if(bank.regions.begin(), bank.regions.end(),
		[](const safsyn::SampleRegion& item) {
			return item.preset_program == 0 && item.lo_vel == 0;
		});
	const auto high = std::find_if(bank.regions.begin(), bank.regions.end(),
		[](const safsyn::SampleRegion& item) {
			return item.preset_program == 0 && item.lo_vel == 64;
		});
	check(low != bank.regions.end() && high != bank.regions.end(),
		"SF2 velocity layers remain distinct");
	if (low == bank.regions.end() || high == bank.regions.end())
		return;

	check(low->lo_key == 60 && low->hi_key == 70,
		"preset and instrument key ranges are intersected");
	check(low->fine_tune == 30,
		"preset and instrument tuning generators are combined");
	check(low->filter_cutoff_cents == 12000.0f && low->filter_resonance_cb == 100.0f &&
		high->filter_cutoff_cents == 12000.0f && high->filter_resonance_cb == 100.0f,
		"preset and instrument filter generators combine for stereo and mono regions");
	check(std::abs(low->attenuation - 0.7079458f) < 1e-6f &&
		std::abs(high->attenuation - 0.7079458f) < 1e-6f,
		"SF2 attenuation 75 uses the reference -3 dB amplitude");
	check(bank.stress_regions[0].filter_cutoff_cents == 13200.0f &&
		bank.stress_regions[0].filter_resonance_cb == 70.0f &&
		std::abs(bank.stress_regions[0].attenuation - 0.7943282f) < 1e-6f,
		"the seed-loader view applies instrument filter and attenuation generators");
	check(bank.regions.back().filter_cutoff_cents == 13500.0f &&
		bank.regions.back().filter_resonance_cb == 0.0f && bank.regions.back().attenuation == 1.0f,
		"absent filter and attenuation generators retain their neutral defaults");
	check(low->channels == 2 && low->pcm_len == 4 && low->pcm_right &&
		low->pcm[0] == 1000 && low->pcm_right[0] == -1000,
		"linked left/right samples are reconstructed as one planar stereo region");

	safsyn::SynthEngine selected(1000, 8);
	selected.set_soundfont(&bank);
	selected.note_on(0, 59, 40);
	check(selected.stats().started_voices == 0, "notes outside the intersected key range do not trigger");
	selected.note_on(0, 60, 40);
	check(selected.stats().started_voices == 1,
		"low velocity triggers one stereo layer from the selected preset");
	std::array<float, 2> stereo{};
	selected.render_audio(stereo.data(), 1);
	check(stereo[0] > 0.0f && stereo[1] < 0.0f,
		"one logical SF2 stereo voice renders independent left and right samples");

	safsyn::SynthEngine high_velocity(1000, 8);
	high_velocity.set_soundfont(&bank);
	high_velocity.note_on(0, 60, 100);
	check(high_velocity.stats().started_voices == 1,
		"high velocity selects only the expected layer");

	safsyn::SynthEngine other_preset(1000, 8);
	other_preset.set_soundfont(&bank);
	other_preset.program_change(0, 1);
	other_preset.note_on(0, 60, 100);
	check(other_preset.stats().started_voices == 1,
		"program change triggers the other preset without layering preset zero");

	safsyn::SynthEngine first(1000, 8), second(1000, 8);
	first.set_soundfont(&bank);
	second.set_soundfont(&bank);
	first.note_on(0, 60, 40);
	second.note_on(0, 60, 40);
	std::vector<float> a(16), b(16);
	first.render_audio(a.data(), 8);
	second.render_audio(b.data(), 3);
	second.render_audio(b.data() + 6, 5);
	check(a == b, "selected-preset SF2 renders are deterministic across block sizes");
}

// Piano banks above 2 GiB failed with "vector too long": the file was sized
// through ftell, whose long is 32 bits on Windows.
void test_sf2_beyond_2gib(const std::filesystem::path& directory)
{
	std::filesystem::create_directories(directory);
	const auto sf2_path = directory / "beyond-2gib.sf2";

	if (!write_sf2_fixture(sf2_path, 0x88000000u))
	{
		std::filesystem::remove(sf2_path);
		std::cout << "SKIP: sparse files are unavailable for the >2 GiB SF2 test\n";
		return;
	}

	check(std::filesystem::file_size(sf2_path) > 0x80000000ull, "fixture exceeds 2 GiB");
	safsyn::Soundfont bank;

	try
	{
		check(safsyn::load_sf2(sf2_path.string().c_str(), bank), "SF2 larger than 2 GiB loads");
	}
	catch (const std::exception& error)
	{
		std::cerr << "load_sf2 threw: " << error.what() << '\n';
		check(false, "SF2 larger than 2 GiB loads without throwing");
	}

	check(bank.presets.size() == 2 && bank.regions.size() == 3 && bank.pcm_pool.size() == 16 &&
		bank.pcm_pool.front() == 1000 && bank.pcm_pool.back() == 12000,
		"SF2 beyond 2 GiB keeps its presets, regions, and samples");
	std::filesystem::remove(sf2_path);
}

void test_sfz_loader(const std::filesystem::path& directory)
{
	std::filesystem::create_directories(directory);
	const auto sample_path = directory / "fixture.wav";
	const auto sfz_path = directory / "fixture.sfz";
	write_pcm16_wav(sample_path, {0, 8192, 16384, 8192, 0, -8192, -16384, -8192}, 8000);
	{
		std::ofstream sfz(sfz_path);
		sfz << "<group> ampeg_attack=0 ampeg_release=0.01\n"
			"<region> sample=fixture.wav key=60 loop_mode=loop_continuous "
			"loop_start=0 loop_end=8\n";
	}

	safsyn::Soundfont bank;
	check(safsyn::load_sfz(sfz_path.string().c_str(), bank), "SFZ fixture loads");
	check(bank.regions.size() == 1 && bank.regions[0].root_key == 60,
		"SFZ region mapping is retained");
	if (!bank.regions.empty())
	{
		safsyn::SynthEngine engine(8000, 4);
		engine.set_soundfont(&bank);
		engine.note_on(0, 60, 127);
		std::vector<float> audio(32);
		engine.render_audio(audio.data(), 16);
		check(any_nonzero(audio), "loaded SFZ region renders audio");
	}

	const auto preset_directory = directory / "presets";
	const auto sample_directory = directory / "samples";
	std::filesystem::create_directories(preset_directory);
	std::filesystem::create_directories(sample_directory);
	const auto shared_sample_path = sample_directory / "shared.wav";
	const auto default_path_sfz = preset_directory / "default-path.sfz";
	write_pcm16_wav(shared_sample_path,
		{0, 8192, 16384, 8192, 0, -8192, -16384, -8192}, 8000);
	{
		std::ofstream sfz(default_path_sfz);
		sfz << "<control> default_path=..\\samples\\\n"
			"<group> ampeg_attack=0\n"
			"<region> sample=shared.wav key=60\n"
			"<region> sample=shared.wav key=61\n";
	}

	safsyn::Soundfont default_path_bank;
	check(safsyn::load_sfz(default_path_sfz.string().c_str(), default_path_bank),
		"SFZ control default_path resolves sample files");
	check(default_path_bank.regions.size() == 2 && default_path_bank.sfz_pcm.size() == 1,
		"SFZ regions reuse one decoded copy of a shared sample");
	if (default_path_bank.regions.size() == 2)
		check(default_path_bank.regions[0].pcm == default_path_bank.regions[1].pcm,
			"SFZ shared-sample regions reference the same PCM storage");
}

void test_float_wav(const std::filesystem::path& directory)
{
	std::filesystem::create_directories(directory);
	const auto path = directory / "float.wav";
	const std::array<float, 4> samples = {0.25f, -0.25f, 0.5f, -0.5f};
	check(safsyn::write_float_wav(path.string().c_str(), samples.data(), 2, 48000),
		"float WAV writer succeeds");
	std::ifstream stream(path, std::ios::binary);
	std::array<char, 44> header{};
	stream.read(header.data(), header.size());
	check(stream.gcount() == 44, "float WAV header has canonical size");
	check(std::string(header.data(), 4) == "RIFF" && std::string(header.data() + 8, 4) == "WAVE",
		"float WAV has RIFF/WAVE identifiers");
	check(static_cast<unsigned char>(header[20]) == 3 && static_cast<unsigned char>(header[22]) == 2,
		"float WAV uses IEEE-float stereo format");
}
}

int main(int argc, char** argv)
{
	const std::filesystem::path test_directory = argc > 1 ? argv[1] : "test-data";
	test_velocity_response();
	test_independent_instances();
	test_release_and_sustain();
	test_release_time_controller();
	test_exponential_release();
	test_controller_amplitude_curves();
	test_lowpass_controllers();
	test_stereo_center_gain();
	test_controller_gain_ramps();
	test_rapid_gain_changes();
	test_controller_contract();
	test_rpn_pitch_bend_sensitivity();
	test_determinism_and_block_invariance();
	test_interpolation_pitch_and_stereo();
	test_batched_note_range();
	test_midi_batch_order();
	test_voice_stealing_and_midi_messages();
	test_channel_preset_selection_and_stress_mode();
	test_sf2_preset_loader(test_directory);
	test_sf2_beyond_2gib(test_directory);
	test_sfz_loader(test_directory);
	test_float_wav(test_directory);

	if (failures != 0)
	{
		std::cerr << failures << " test(s) failed\n";
		return 1;
	}

	std::cout << "All coherent engine tests passed\n";
	return 0;
}