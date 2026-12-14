#include "core.h"
#include "scoped_denormals.h"
#include "cohort_engine.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <unordered_map>

namespace safsyn
{
struct RegionIndex
{
	using Keys = std::array<std::vector<size_t>, 128>;
	std::unordered_map<uint32_t, Keys> presets;
	Keys all_regions;
	std::vector<size_t> empty;

	explicit RegionIndex(const Soundfont& bank)
	{
		for (size_t id = 0; id < bank.regions.size(); ++id)
		{
			const auto& region = bank.regions[id];
			auto& keys = presets[(uint32_t{region.preset_bank} << 16) | region.preset_program];
			for (unsigned note = region.lo_key; note <= region.hi_key && note < 128; ++note)
				keys[note].push_back(id);
		}
		const auto& flattened = bank.stress_regions.empty() ? bank.regions : bank.stress_regions;
		for (size_t id = 0; id < flattened.size(); ++id)
			for (unsigned note = flattened[id].lo_key; note <= flattened[id].hi_key && note < 128; ++note)
				all_regions[note].push_back(id);
	}
};

namespace
{
constexpr double pi = 3.1415926535897932384626433832795;

float pcm_to_float(int16_t sample) noexcept
{
	return static_cast<float>(sample) / 32768.0f;
}

const std::array<float, 128>& velocity_amplitudes() noexcept
{
	static const auto amplitudes = [] {
		std::array<float, 128> result{};
		for (size_t velocity = 1; velocity < result.size(); ++velocity)
		{
			const float normalized = static_cast<float>(velocity) / 127.0f;
			result[velocity] = normalized * normalized;
		}
		return result;
	}();
	return amplitudes;
}

float controller_amplitude(uint8_t msb, uint8_t lsb) noexcept
{
	const float normalized = lsb == 0 ? msb / 127.0f :
		static_cast<float>((msb << 7) | lsb) / 16383.0f;
	return normalized * normalized;
}
}

SynthEngine::SynthEngine(uint32_t sample_rate, size_t voice_capacity)
	: voices_((std::max)(voice_capacity, size_t{1})),
	  cohort_engine_(std::make_unique<CohortEngine>()),
	  sample_rate_((std::max)(sample_rate, uint32_t{1}))
{
	reset();
}

SynthEngine::~SynthEngine() = default;
SynthEngine::SynthEngine(SynthEngine&&) noexcept = default;
SynthEngine& SynthEngine::operator=(SynthEngine&&) noexcept = default;

size_t SynthEngine::active_voice_count() const noexcept
{
	if (voice_model_ == VoiceModel::Cohorts)
		return cohort_engine_ ? cohort_engine_->active_logical_voices() : 0;
	return static_cast<size_t>(std::count_if(voices_.begin(), voices_.end(),
		[](const Voice& voice) { return voice.active(); }));
}

size_t SynthEngine::active_cohort_count() const noexcept
{
	return voice_model_ == VoiceModel::Cohorts && cohort_engine_
		? cohort_engine_->active_cohorts() : active_voice_count();
}

auto SynthEngine::has_active_audio() const noexcept -> bool
{
	if (this->voice_model_ == VoiceModel::Cohorts)
		return this->cohort_engine_ && this->cohort_engine_->has_active_audio();

	return this->active_voice_count() != 0;
}

void SynthEngine::set_soundfont(const Soundfont* soundfont) noexcept
{
	silence_all();
	phase_processor_.clear();
	soundfont_ = soundfont;
	region_index_.reset();
	for (auto& cache : gain_cache_) cache.clear();
	for (auto& cache : filter_cache_) cache.clear();
	for (size_t channel = 0; channel < pending_note_ons_.size(); ++channel)
	{
		auto& counts = pending_note_ons_[channel];
		for (uint16_t key : pending_note_touched_[channel]) counts[key] = 0;
		pending_note_touched_[channel].clear();
	}
	if (soundfont)
		try { region_index_ = std::make_unique<RegionIndex>(*soundfont); }
		catch (...) { /* Preserve playback via the reference scan if preparation fails. */ }
}

const std::vector<size_t>* SynthEngine::region_candidates(uint16_t bank, uint8_t program,
	uint8_t note) const noexcept
{
	if (!region_index_ || note >= 128) return nullptr;
	if (all_regions_mode_) return &region_index_->all_regions[note];
	const auto found = region_index_->presets.find((uint32_t{bank} << 16) | program);
	return found == region_index_->presets.end() ? &region_index_->empty : &found->second[note];
}

void SynthEngine::set_phase_settings(const PhaseSettings& settings) noexcept
{
	silence_all();
	phase_processor_.configure(settings);
}

bool SynthEngine::prepare_playback(uint32_t maximum_block_frames, const PhasePreparationOptions& options)
{
	if (options.stop.stop_requested()) return false;
	if (!soundfont_) return true;
	const auto& regions = all_regions_mode_ && !soundfont_->stress_regions.empty() ?
		soundfont_->stress_regions : soundfont_->regions;
	if (!phase_processor_.prepare(regions, options)) return false;
	if (voice_model_ == VoiceModel::Cohorts && cohort_engine_)
		cohort_engine_->reserve_playback(*this, maximum_block_frames, regions.size());
	return !options.stop.stop_requested();
}

void SynthEngine::set_voice_model(VoiceModel model, size_t maximum_cohorts) noexcept
{
	silence_all();
	voice_model_ = model;
	maximum_cohorts_ = maximum_cohorts;
	if (cohort_engine_)
		cohort_engine_->configure(*this, maximum_cohorts_);
}

void SynthEngine::reset() noexcept
{
	silence_all();
	for (auto& channel : channels_)
		channel = ChannelState{};
	master_volume_ = 1.0f;
	next_serial_ = 1;
	midi_tick_.reset();
	stats_ = {};
	for (auto& cache : gain_cache_) cache.clear();
	for (auto& cache : filter_cache_) cache.clear();
	for (size_t channel = 0; channel < pending_note_ons_.size(); ++channel)
	{
		auto& counts = pending_note_ons_[channel];
		for (uint16_t key : pending_note_touched_[channel]) counts[key] = 0;
		pending_note_touched_[channel].clear();
	}
}

void SynthEngine::silence_all() noexcept
{
	for (auto& voice : voices_)
		voice = Voice{};
	if (cohort_engine_)
		cohort_engine_->clear(*this);
}

SynthEngine::Voice* SynthEngine::allocate_voice(uint8_t request_channel,
	uint8_t request_note) noexcept
{
	for (auto& voice : voices_)
		if (!voice.active())
			return &voice;

	std::array<size_t, 16> channel_counts{};
	for (const auto& voice : voices_)
		if (voice.active())
			++channel_counts[voice.channel];
	const size_t channel_reserve = voices_.size() / channel_counts.size();
	++stats_.steal_searches;
	stats_.steal_candidate_visits += voices_.size();
	stats_.maximum_steal_probe = (std::max)(stats_.maximum_steal_probe,
		static_cast<uint32_t>((std::min)(voices_.size(),
			static_cast<size_t>((std::numeric_limits<uint32_t>::max)()))));

	auto estimated_level = [&](const Voice& voice) {
		const auto& channel = channels_[voice.channel];
		return voice.env * channel.volume * channel.expression * master_volume_ *
			(std::max)(std::abs(voice.gain_l), std::abs(voice.gain_r));
	};
	auto prefer = [&](const Voice* current, const Voice& challenger) {
		if (!current)
			return true;
		const bool challenger_releasing = challenger.stage == Voice::Stage::Release;
		const bool current_releasing = current->stage == Voice::Stage::Release;
		const float challenger_level = estimated_level(challenger);
		const float current_level = estimated_level(*current);
		return (challenger_releasing && !current_releasing) ||
			(challenger_releasing == current_releasing &&
				(challenger_level < current_level ||
					(challenger_level == current_level &&
						challenger.serial > current->serial)));
	};
	Voice* same_channel = nullptr;
	Voice* same_channel_different_key = nullptr;
	Voice* over_reserve = nullptr;
	Voice* global = nullptr;
	Voice* global_different_key = nullptr;
	for (auto& voice : voices_)
	{
		const bool same_key = voice.channel == request_channel && voice.note == request_note;
		if (prefer(global, voice))
			global = &voice;
		if (!same_key && prefer(global_different_key, voice))
			global_different_key = &voice;
		if (voice.channel == request_channel)
		{
			if (prefer(same_channel, voice))
				same_channel = &voice;
			if (!same_key && prefer(same_channel_different_key, voice))
				same_channel_different_key = &voice;
		}
		if (channel_counts[voice.channel] > channel_reserve &&
			prefer(over_reserve, voice))
			over_reserve = &voice;
	}

	Voice* candidate = nullptr;
	if (channel_counts[request_channel] != 0 &&
		channel_counts[request_channel] >= channel_reserve)
	{
		candidate = same_channel_different_key ? same_channel_different_key : same_channel;
		if (candidate)
			++stats_.channel_scoped_steals;
	}
	else if (channel_counts[request_channel] < channel_reserve && over_reserve)
	{
		candidate = over_reserve;
		++stats_.channel_reserve_steals;
	}
	if (!candidate)
	{
		candidate = global_different_key ? global_different_key : global;
		++stats_.global_fallback_steals;
	}
	++stats_.stolen_voices;
	return candidate;
}

double SynthEngine::compute_base_increment(const SampleRegion& region,
	uint8_t note) const noexcept
{
	const double tracked_cents =
		(static_cast<int>(note) - static_cast<int>(region.root_key)) *
		static_cast<double>(region.scale_tuning);
	const double cents = tracked_cents + region.coarse_tune * 100.0 + region.fine_tune;
	return std::pow(2.0, cents / 1200.0) *
		(static_cast<double>(region.sample_rate) / sample_rate_);
}

void SynthEngine::compute_gains(const SampleRegion& region, uint8_t channel,
	uint8_t velocity, float& left, float& right) const noexcept
{
	const uint64_t key = (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&region)) << 32) |
		static_cast<uint64_t>(velocity);
	auto& channel_cache = gain_cache_[channel];
	auto found = channel_cache.find(key);
	if (found != channel_cache.end())
	{
		left = found->second[0];
		right = found->second[1];
		return;
	}

	const float combined_pan = std::clamp(region.pan + channels_[channel].pan,
		-1.0f, 1.0f);
	const double angle = (static_cast<double>(combined_pan) + 1.0) * pi * 0.25;
	// A stereo region already supplies distinct left/right signals. Compensate
	// the mono pan law's -3 dB center so linked samples retain their native level.
	const float stereo_gain = region.channels == 2 ? 1.4142135623730951f : 1.0f;
	const float base_gain = region.attenuation * velocity_amplitudes()[velocity] * stereo_gain;
	left = base_gain * static_cast<float>(std::cos(angle));
	right = base_gain * static_cast<float>(std::sin(angle));
	try { channel_cache.emplace(key, std::array<float, 2>{left, right}); }
	catch (...) {}
}

void SynthEngine::begin_envelope(Voice& voice) noexcept
{
	voice.env = 0.0f;
	voice.hold_samples_left = static_cast<uint32_t>(
		std::max(0.0, std::round(static_cast<double>(voice.region->hold) * sample_rate_)));
	if (voice.region->attack > 0.0f)
	{
		voice.stage = Voice::Stage::Attack;
		voice.env_inc = 1.0f / (voice.region->attack * sample_rate_);
	}
	else if (voice.hold_samples_left > 0)
	{
		voice.stage = Voice::Stage::Hold;
		voice.env = 1.0f;
	}
	else if (voice.region->decay > 0.0f && voice.region->sustain < 1.0f)
	{
		voice.stage = Voice::Stage::Decay;
		voice.env = 1.0f;
		voice.env_inc = (voice.region->sustain - 1.0f) /
			(voice.region->decay * sample_rate_);
	}
	else
	{
		voice.stage = Voice::Stage::Sustain;
		voice.env = voice.region->sustain;
	}
}

// A note-off during the attack lets the attack reach full level before the
// release starts, as BASSMIDI does; chokes do not. Matches the cohort engine.
void SynthEngine::begin_release(Voice& voice, float seconds_override,
	bool finish_attack) noexcept
{
	if (!voice.active() || voice.stage == Voice::Stage::Release)
		return;
	const float seconds = seconds_override >= 0.0f
		? seconds_override : release_seconds(*voice.region, voice.channel);
	voice.note_off_pending = false;
	const bool attacking = finish_attack && voice.stage == Voice::Stage::Attack;
	if (seconds <= 0.0f || (voice.env <= 0.0f && !attacking))
	{
		voice = Voice{};
		return;
	}
	voice.stage = Voice::Stage::Release;
	voice.release_coefficient = release_coefficient(seconds);
	voice.release_override = seconds_override >= 0.0f;
	voice.finish_attack = attacking;
}

float SynthEngine::release_seconds(const SampleRegion& region, uint8_t channel) const noexcept
{
	if (channel >= 16)
		return region.release;

	// Kestrel-compatible response: halve time every eight steps below neutral,
	// add time above neutral, and retain the reference's four-millisecond floor.
	const float offset = static_cast<float>(channels_[channel].controllers[72]) - 64.0f;
	const float seconds = offset <= 0.0f ? region.release * std::exp2(offset / 8.0f) :
		region.release + 0.00006f * offset * offset * offset;
	return (std::max)(seconds, (std::min)(0.004f, region.release));
}

float SynthEngine::release_coefficient(float seconds) const noexcept
{
	const float frames = (std::max)(1.0f, seconds * sample_rate_);
	return std::pow(10.0f, -5.0f / frames);
}

detail::FilterCoefficients SynthEngine::filter_coefficients(const SampleRegion& region,
	uint8_t channel) const noexcept
{
	const uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&region));
	auto& channel_cache = filter_cache_[channel];
	auto found = channel_cache.find(key);
	if (found != channel_cache.end())
		return found->second;

	const auto& cc = channels_[channel].controllers;
	const float cents = region.filter_cutoff_cents + (static_cast<int>(cc[74]) - 64) * 75.0f;
	const float frequency = 8.176f * std::exp2(cents / 1200.0f);
	if (cents >= 13500.0f || frequency <= 20.0f || frequency >= sample_rate_ * 0.49f)
		return {};
	const float resonance = region.filter_resonance_cb +
		(std::max)(0, static_cast<int>(cc[71]) - 64) * (240.0f / 63.0f);
	const float q = std::pow(10.0f, (resonance / 10.0f - 3.01f) / 20.0f);
	const float gain = std::sqrt(0.7071067811865475f / q);
	const float angle = static_cast<float>(2.0 * pi) * frequency / sample_rate_;
	const float cosine = std::cos(angle);
	const float alpha = std::sin(angle) / (2.0f * q);
	const float divisor = 1.0f + alpha;
	const float b0 = gain * (1.0f - cosine) * 0.5f / divisor;
	detail::FilterCoefficients result{b0, 2.0f * b0, -2.0f * cosine / divisor,
		(1.0f - alpha) / divisor, true};
	try { channel_cache.emplace(key, result); }
	catch (...) {}
	return result;
}

void SynthEngine::update_channel_filters(uint8_t channel) noexcept
{
	if (voice_model_ == VoiceModel::Cohorts)
	{
		if (cohort_engine_)
			cohort_engine_->update_channel_filters(*this, channel);
		return;
	}
	for (auto& voice : voices_)
		if (voice.active() && voice.channel == channel &&
			voice.filter.set(filter_coefficients(*voice.region, channel)))
			voice.filter_state = {};
}

void SynthEngine::update_channel_releases(uint8_t channel) noexcept
{
	if (voice_model_ == VoiceModel::Cohorts)
	{
		if (cohort_engine_)
			cohort_engine_->update_channel_releases(*this, channel);
		return;
	}
	for (auto& voice : voices_)
		if (voice.stage == Voice::Stage::Release && voice.channel == channel &&
			!voice.release_override)
			voice.release_coefficient = release_coefficient(release_seconds(*voice.region, channel));
}

float SynthEngine::advance_envelope(Voice& voice) noexcept
{
	switch (voice.stage)
	{
	case Voice::Stage::Off:
		return 0.0f;
	case Voice::Stage::Attack:
		voice.env += voice.env_inc;
		if (voice.env >= 1.0f)
		{
			voice.env = 1.0f;
			if (voice.hold_samples_left > 0)
				voice.stage = Voice::Stage::Hold;
			else if (voice.region->decay > 0.0f && voice.region->sustain < 1.0f)
			{
				voice.stage = Voice::Stage::Decay;
				voice.env_inc = (voice.region->sustain - 1.0f) /
					(voice.region->decay * sample_rate_);
			}
			else
				voice.stage = Voice::Stage::Sustain;
		}
		break;
	case Voice::Stage::Hold:
		if (voice.hold_samples_left > 0)
			--voice.hold_samples_left;
		if (voice.hold_samples_left == 0)
		{
			if (voice.region->decay > 0.0f && voice.region->sustain < 1.0f)
			{
				voice.stage = Voice::Stage::Decay;
				voice.env_inc = (voice.region->sustain - 1.0f) /
					(voice.region->decay * sample_rate_);
			}
			else
				voice.stage = Voice::Stage::Sustain;
		}
		break;
	case Voice::Stage::Decay:
		voice.env += voice.env_inc;
		if (voice.env <= voice.region->sustain)
		{
			voice.stage = Voice::Stage::Sustain;
			voice.env = voice.region->sustain;
		}
		break;
	case Voice::Stage::Sustain:
		voice.env = voice.region->sustain;
		break;
	case Voice::Stage::Release:
		if (voice.finish_attack)
		{
			// The same steps the attack would have taken, then the release.
			voice.env += voice.env_inc;
			if (voice.env >= 1.0f)
			{
				voice.env = 1.0f;
				voice.finish_attack = false;
			}
			break;
		}
		voice.env *= voice.release_coefficient;
		if (voice.env <= 1.0e-5f)
		{
			voice = Voice{};
			return 0.0f;
		}
		break;
	}
	return voice.env;
}

void SynthEngine::note_on(uint8_t channel, uint8_t note, uint8_t velocity) noexcept
{
	if (voice_model_ == VoiceModel::Cohorts)
	{
		if (velocity == 0)
			note_off_batch(channel, note, 1);
		else if (cohort_engine_)
			cohort_engine_->note_on_batch(*this, channel, note, velocity, 1);
		return;
	}
	if (velocity == 0)
	{
		note_off(channel, note);
		return;
	}
	if (!soundfont_ || channel >= 16 || note >= 128)
		return;

	const uint64_t serial = next_serial_++;
	const auto& channel_state = channels_[channel];
	const uint16_t selected_bank = static_cast<uint16_t>(
		(static_cast<uint16_t>(channel_state.controllers[0]) << 7) |
		channel_state.controllers[32]);
	const auto& render_regions = all_regions_mode_ && !soundfont_->stress_regions.empty()
		? soundfont_->stress_regions : soundfont_->regions;
	for (size_t region_id = 0; region_id < render_regions.size(); ++region_id)
	{
		const auto& region = render_regions[region_id];
		if (!region.pcm || region.pcm_len == 0 || region.channels < 1 || region.channels > 2 ||
			(!all_regions_mode_ && (region.preset_bank != selected_bank ||
				region.preset_program != channel_state.program)) ||
			note < region.lo_key || note > region.hi_key ||
			velocity < region.lo_vel || velocity > region.hi_vel)
			continue;

		if (region.exclusive_class != 0)
			for (auto& existing : voices_)
				if (existing.active() && existing.channel == channel && existing.region &&
					existing.region->exclusive_class == region.exclusive_class)
					begin_release(existing, 0.005f);

		Voice* voice = allocate_voice(channel, note);
		*voice = Voice{};
		voice->region = &region;
		voice->note = note;
		voice->velocity = velocity;
		voice->channel = channel;
		voice->base_inc = compute_base_increment(region, note);
		voice->serial = serial;
		// Analytic unisons share an onset identity; serials still govern voice lifetime.
		const uint64_t phase_identity = phase_settings().mode == PhaseMode::Analytic
			? midi_tick_.value_or(stats_.rendered_frames) : serial;
		voice->phase = phase_processor_.assign(region, region_id, phase_identity, channel, note);
		compute_gains(region, channel, velocity, voice->gain_l, voice->gain_r);
		voice->filter.set(filter_coefficients(region, channel), true);
		begin_envelope(*voice);
		++stats_.started_voices;
		++stats_.logical_voices_started;
		stats_.average_cohort_multiplicity = 1.0;
		stats_.maximum_cohort_multiplicity = 1;
	}
	stats_.peak_active_voices = (std::max)(stats_.peak_active_voices, active_voice_count());
	stats_.peak_active_logical_voices = stats_.peak_active_voices;
}

void SynthEngine::note_on_batch(uint8_t channel, uint8_t note, uint8_t velocity,
	uint64_t count) noexcept
{
	if (count == 0)
		return;
	if (voice_model_ == VoiceModel::Cohorts)
	{
		if (velocity == 0)
			note_off_batch(channel, note, count);
		else if (cohort_engine_)
			cohort_engine_->note_on_batch(*this, channel, note, velocity, count);
		return;
	}
	for (uint64_t index = 0; index < count; ++index)
		note_on(channel, note, velocity);
}

void SynthEngine::note_off(uint8_t channel, uint8_t note) noexcept
{
	if (voice_model_ == VoiceModel::Cohorts)
	{
		if (cohort_engine_)
			cohort_engine_->note_off_batch(*this, channel, note, 1);
		return;
	}
	if (channel >= 16)
		return;
	uint64_t newest_serial = 0;
	for (const auto& voice : voices_)
		if (voice.active() && voice.stage != Voice::Stage::Release && !voice.note_off_pending &&
			voice.channel == channel && voice.note == note)
			newest_serial = (std::max)(newest_serial, voice.serial);
	if (newest_serial == 0)
		return;

	for (auto& voice : voices_)
	{
		if (!voice.active() || voice.channel != channel || voice.note != note ||
			voice.serial != newest_serial)
			continue;
		if (voice.region->loop_mode == LoopMode::OneShot)
			continue;
		if (channels_[channel].sustain_pedal)
			voice.note_off_pending = true;
		else
			begin_release(voice, -1.0f, true);
	}
}

void SynthEngine::note_off_batch(uint8_t channel, uint8_t note, uint64_t count) noexcept
{
	if (count == 0)
		return;
	if (voice_model_ == VoiceModel::Cohorts)
	{
		if (cohort_engine_)
			cohort_engine_->note_off_batch(*this, channel, note, count);
		return;
	}
	for (uint64_t index = 0; index < count; ++index)
		note_off(channel, note);
}

uint32_t SynthEngine::gain_ramp_frames() const noexcept
{
	return static_cast<uint32_t>(std::lround(sample_rate_ * 0.004));
}

void SynthEngine::update_channel_voice_gains(uint8_t channel, float previous_amplitude,
	bool pan_changed) noexcept
{
	if (voice_model_ == VoiceModel::Cohorts)
	{
		if (cohort_engine_)
			cohort_engine_->update_channel_gains(*this, channel, previous_amplitude, pan_changed);
		return;
	}
	const float amplitude = channel_amplitude(channel);
	const uint32_t frames = gain_ramp_frames();
	for (auto& voice : voices_)
		if (voice.active() && voice.channel == channel)
		{
			const std::array<float, 2> from{voice.gain_l * previous_amplitude,
				voice.gain_r * previous_amplitude};
			if (pan_changed)
				compute_gains(*voice.region, channel, voice.velocity, voice.gain_l, voice.gain_r);
			voice.gain_ramp.set(from, {voice.gain_l * amplitude, voice.gain_r * amplitude}, frames);
		}
}

void SynthEngine::set_render_threads(size_t threads) noexcept
{
	if (cohort_engine_)
		cohort_engine_->set_render_threads(threads);
}

size_t SynthEngine::render_threads() const noexcept
{
	return cohort_engine_ ? cohort_engine_->render_threads() : 1;
}

void SynthEngine::update_channel_pitch_bend(uint8_t channel) noexcept
{
	auto& state = channels_[channel];
	const int displacement = static_cast<int>(state.pitch_bend_value) - 8192;
	const float normalized = displacement < 0
		? displacement / 8192.0f
		: displacement / 8191.0f;
	state.pitch_bend_semitones = normalized * state.pitch_bend_range_semitones;
	state.pitch_bend_ratio = std::pow(2.0,
		static_cast<double>(state.pitch_bend_semitones) / 12.0);
}

void SynthEngine::all_notes_off(uint8_t channel) noexcept
{
	if (voice_model_ == VoiceModel::Cohorts)
	{
		if (cohort_engine_)
			cohort_engine_->all_notes_off(*this, channel);
		return;
	}
	for (auto& voice : voices_)
		if (voice.active() && voice.channel == channel &&
			voice.region->loop_mode != LoopMode::OneShot &&
			voice.stage != Voice::Stage::Release && !voice.note_off_pending)
		{
			if (channels_[channel].sustain_pedal)
				voice.note_off_pending = true;
			else
				begin_release(voice, -1.0f, true);
		}
}

void SynthEngine::all_sound_off(uint8_t channel) noexcept
{
	if (voice_model_ == VoiceModel::Cohorts)
	{
		if (cohort_engine_)
			cohort_engine_->all_sound_off(*this, channel);
		return;
	}
	for (auto& voice : voices_)
		if (voice.active() && voice.channel == channel)
			voice = Voice{};
}

void SynthEngine::control_change(uint8_t channel, uint8_t controller, uint8_t value) noexcept
{
	if (channel >= 16 || controller >= 128)
		return;
	value = (std::min)(value, uint8_t{127});
	if (voice_model_ == VoiceModel::Cohorts && cohort_engine_)
		cohort_engine_->invalidate_onset_merges(channel);
	auto& state = channels_[channel];
	const float previous_amplitude = channel_amplitude(channel);
	const float previous_pan = state.pan;
	state.controllers[controller] = value;
	switch (controller)
	{
	case 0:
		break;
	case 7:
		state.controllers[39] = 0;
		state.volume = controller_amplitude(state.controllers[7], 0);
		break;
	case 10:
	{
		const int pan14 = (state.controllers[10] << 7) | state.controllers[42];
		state.pan = pan14 < 8192 ? (pan14 - 8192) / 8192.0f :
			(pan14 - 8192) / 8191.0f;
		gain_cache_[channel].clear();
		break;
	}
	case 11:
		state.controllers[43] = 0;
		state.expression = controller_amplitude(state.controllers[11], 0);
		break;
	case 32:
		break;
	case 39:
		state.volume = controller_amplitude(state.controllers[7], state.controllers[39]);
		break;
	case 42:
	{
		const int pan14 = (state.controllers[10] << 7) | state.controllers[42];
		state.pan = pan14 < 8192 ? (pan14 - 8192) / 8192.0f :
			(pan14 - 8192) / 8191.0f;
		gain_cache_[channel].clear();
		break;
	}
	case 43:
		state.expression = controller_amplitude(state.controllers[11], state.controllers[43]);
		break;
	case 64:
	{
		const bool was_down = state.sustain_pedal;
		state.sustain_pedal = value >= 64;
		if (was_down && !state.sustain_pedal)
		{
			if (voice_model_ == VoiceModel::Cohorts)
			{
				if (cohort_engine_)
					cohort_engine_->release_sustained(*this, channel);
			}
			else
				for (auto& voice : voices_)
					if (voice.active() && voice.channel == channel && voice.note_off_pending)
						begin_release(voice, -1.0f, true);
		}
		break;
	}
	case 71:
	case 74:
		update_channel_filters(channel);
		filter_cache_[channel].clear();
		break;
	case 72:
		update_channel_releases(channel);
		break;
	case 98:
	case 99:
		state.parameter_selection = ChannelState::ParameterSelection::Nrpn;
		break;
	case 100:
	case 101:
		state.parameter_selection = state.controllers[100] == 127 &&
			state.controllers[101] == 127
			? ChannelState::ParameterSelection::None
			: ChannelState::ParameterSelection::Rpn;
		break;
	case 6:
	case 38:
		if (state.parameter_selection == ChannelState::ParameterSelection::Rpn &&
			state.controllers[101] == 0 && state.controllers[100] == 0)
		{
			state.pitch_bend_range_semitones = state.controllers[6] +
				state.controllers[38] / 100.0f;
			update_channel_pitch_bend(channel);
		}
		break;
	case 120:
		all_sound_off(channel);
		break;
	case 121:
	{
		const bool release_pending = state.sustain_pedal;
		const uint8_t bank_msb = state.controllers[0];
		const uint8_t bank_lsb = state.controllers[32];
		const uint8_t program = state.program;
		state = ChannelState{};
		state.controllers[0] = bank_msb;
		state.controllers[32] = bank_lsb;
		state.program = program;
		if (release_pending)
		{
			if (voice_model_ == VoiceModel::Cohorts)
			{
				if (cohort_engine_)
					cohort_engine_->release_sustained(*this, channel);
			}
			else
				for (auto& voice : voices_)
					if (voice.active() && voice.channel == channel && voice.note_off_pending)
						begin_release(voice, -1.0f, true);
		}
		update_channel_filters(channel);
		update_channel_releases(channel);
		break;
	}
	case 123:
	case 124:
	case 125:
	case 126:
	case 127:
		all_notes_off(channel);
		break;
	default:
		break;
	}
	const bool pan_changed = state.pan != previous_pan;
	if (pan_changed || channel_amplitude(channel) != previous_amplitude)
		update_channel_voice_gains(channel, previous_amplitude, pan_changed);
}

uint8_t SynthEngine::controller_value(uint8_t channel, uint8_t controller) const noexcept
{
	return channel < 16 && controller < 128 ? channels_[channel].controllers[controller] : 0;
}

void SynthEngine::set_master_volume(uint16_t value14) noexcept
{
	value14 = (std::min)(value14, uint16_t{16383});
	std::array<float, 16> previous_amplitudes{};
	for (uint8_t channel = 0; channel < 16; ++channel)
		previous_amplitudes[channel] = channel_amplitude(channel);
	master_volume_ = static_cast<float>(value14) / 16383.0f;
	if (voice_model_ == VoiceModel::Cohorts && cohort_engine_)
		cohort_engine_->invalidate_all_onset_merges();
	for (uint8_t channel = 0; channel < 16; ++channel)
		if (channel_amplitude(channel) != previous_amplitudes[channel])
			update_channel_voice_gains(channel, previous_amplitudes[channel], false);
}

void SynthEngine::program_change(uint8_t channel, uint8_t program) noexcept
{
	if (channel < 16)
	{
		if (voice_model_ == VoiceModel::Cohorts && cohort_engine_)
			cohort_engine_->invalidate_onset_merges(channel);
		channels_[channel].program = static_cast<uint8_t>((std::min)(program, uint8_t{127}));
	}
}

void SynthEngine::set_pitch_bend(uint8_t channel, uint16_t value14) noexcept
{
	if (channel >= 16)
		return;
	if (voice_model_ == VoiceModel::Cohorts && cohort_engine_)
		cohort_engine_->invalidate_onset_merges(channel);
	channels_[channel].pitch_bend_value = (std::min)(value14, uint16_t{16383});
	update_channel_pitch_bend(channel);
}

uint16_t SynthEngine::pitch_bend_value(uint8_t channel) const noexcept
{
	return channel < 16 ? channels_[channel].pitch_bend_value : 8192;
}

float SynthEngine::pitch_bend_range_semitones(uint8_t channel) const noexcept
{
	return channel < 16 ? channels_[channel].pitch_bend_range_semitones : 2.0f;
}

void SynthEngine::consume_short_message(uint32_t message) noexcept
{
	const uint8_t status = static_cast<uint8_t>(message & 0xff);
	const uint8_t data1 = static_cast<uint8_t>((message >> 8) & 0x7f);
	const uint8_t data2 = static_cast<uint8_t>((message >> 16) & 0x7f);
	const uint8_t channel = status & 0x0f;

	switch (status & 0xf0)
	{
	case 0x80:
		note_off(channel, data1);
		break;
	case 0x90:
		if (data2 == 0) note_off(channel, data1);
		else note_on(channel, data1, data2);
		break;
	case 0xb0:
		control_change(channel, data1, data2);
		break;
	case 0xc0:
		program_change(channel, data1);
		break;
	case 0xe0:
		set_pitch_bend(channel, static_cast<uint16_t>((data2 << 7) | data1));
		break;
	default:
		break;
	}
}

void SynthEngine::flush_pending_note_ons(uint8_t channel, uint8_t note) noexcept
{
	auto& counts = pending_note_ons_[channel];
	auto& touched = pending_note_touched_[channel];
	if (touched.empty())
		return;
	if (note == 0xff)
	{
		for (uint16_t key : touched)
			if (const uint64_t count = counts[key])
			{
				counts[key] = 0;
				note_on_batch(channel, static_cast<uint8_t>(key >> 8),
				static_cast<uint8_t>(key & 0xff), count);
			}
		touched.clear();
	}
	else
	{
		for (size_t read = 0; read < touched.size(); )
		{
			const uint16_t key = touched[read];
			if (static_cast<uint8_t>(key >> 8) == note)
			{
				if (const uint64_t count = counts[key])
			{
				counts[key] = 0;
				note_on_batch(channel, static_cast<uint8_t>(key >> 8),
					static_cast<uint8_t>(key & 0xff), count);
			}
			touched.erase(touched.begin() + read);
			}
			else
				++read;
		}
	}
}

void SynthEngine::consume_short_messages(
	const uint32_t* messages,
	size_t count,
	std::optional<uint64_t> tick) noexcept
{
	if (!messages || count == 0)
		return;

	midi_tick_ = tick;
	for (size_t index = 0; index < count;)
	{
		const uint32_t message = messages[index];
		const uint8_t status = static_cast<uint8_t>(message & 0xff);
		const uint8_t data1 = static_cast<uint8_t>((message >> 8) & 0x7f);
		const uint8_t data2 = static_cast<uint8_t>((message >> 16) & 0x7f);
		const uint8_t command = status & 0xf0;
		const uint8_t channel = status & 0x0f;
		const bool note_on_message = command == 0x90 && data2 != 0;
		const bool note_off_message = command == 0x80 || (command == 0x90 && data2 == 0);

		if (note_on_message)
		{
			// Buffer for batch merging. Flushed on note-off for the same note,
			// channel-state-changing control changes, or at the end of the block.
			const uint16_t key = (static_cast<uint16_t>(data1) << 8) | data2;
			auto& counts = pending_note_ons_[channel];
		if (counts[key]++ == 0)
			pending_note_touched_[channel].push_back(key);
			++index;
			continue;
		}

		if (!note_on_message && !note_off_message)
		{
			// Flush buffered note-ons before channel-state-changing controls so
			// they render with the previous channel state.
			if (command == 0xb0) // control change
			{
				switch (data1)
				{
				case 7: case 10: case 11: case 39: case 42: case 43:
				case 71: case 74:
					flush_pending_note_ons(channel);
					break;
				}
			}
			else if (command == 0xc0 || command == 0xe0) // program change, pitch bend
				flush_pending_note_ons(channel);

			consume_short_message(message);
			++index;
			continue;
		}

		// Note-off: flush any buffered note-ons for this note first, so they
		// are allocated before being released.
		if (note_off_message)
			flush_pending_note_ons(channel, data1);

		size_t end = index + 1;
		while (end < count)
		{
			const uint32_t next = messages[end];
			const uint8_t next_status = static_cast<uint8_t>(next & 0xff);
			const uint8_t next_data1 = static_cast<uint8_t>((next >> 8) & 0x7f);
			const uint8_t next_data2 = static_cast<uint8_t>((next >> 16) & 0x7f);
			const uint8_t next_command = next_status & 0xf0;
			const bool next_note_on = next_command == 0x90 && next_data2 != 0;
			const bool next_note_off = next_command == 0x80 ||
				(next_command == 0x90 && next_data2 == 0);
			if ((next_status & 0x0f) != channel || next_data1 != data1 ||
				next_note_on != note_on_message || next_note_off != note_off_message ||
				(note_on_message && next_data2 != data2))
				break;
			++end;
		}
		const uint64_t run = end - index;
		note_off_batch(channel, data1, run);
		index = end;
	}

	// Flush any remaining buffered note-ons before returning.
	for (uint8_t channel = 0; channel < 16; ++channel)
		flush_pending_note_ons(channel);

	midi_tick_.reset();
}

void SynthEngine::render_audio(float* out, uint32_t frames) noexcept
{
	if (!out || frames == 0)
		return;
	const detail::ScopedNoDenormals no_denormals;
	if (voice_model_ == VoiceModel::Cohorts)
	{
		if (cohort_engine_)
			cohort_engine_->render_audio(*this, out, frames);
		else
			std::fill(out, out + static_cast<size_t>(frames) * 2, 0.0f);
		return;
	}
	std::fill(out, out + static_cast<size_t>(frames) * 2, 0.0f);

	for (auto& voice : voices_)
	{
		if (!voice.active() || !voice.region)
			continue;
		const SampleRegion& region = *voice.region;
		const ChannelState& channel = channels_[voice.channel];
		const double increment = voice.base_inc * channel.pitch_bend_ratio;
		const bool looping = region.loop_mode == LoopMode::Forward ||
			region.loop_mode == LoopMode::PingPong ||
			(region.loop_mode == LoopMode::Sustain && voice.stage != Voice::Stage::Release);
		const bool valid_loop = looping && region.loop_start < region.loop_end &&
			region.loop_end <= region.pcm_len && region.loop_end - region.loop_start >= 2;

		for (uint32_t frame = 0; frame < frames && voice.active(); ++frame)
		{
			if (voice.pos < 0.0 || voice.pos >= region.pcm_len)
			{
				voice = Voice{};
				break;
			}
			const float envelope = advance_envelope(voice);
			if (!voice.active())
				break;

			const uint32_t index0 = static_cast<uint32_t>(voice.pos);
			uint32_t index1 = (std::min)(index0 + 1, region.pcm_len - 1);
			if (valid_loop && voice.loop_dir_fwd && index1 >= region.loop_end)
				index1 = region.loop_start;
			const float fraction = static_cast<float>(voice.pos - index0);
			const size_t offset0 = region.pcm_right ? index0 :
				static_cast<size_t>(index0) * region.channels;
			const size_t offset1 = region.pcm_right ? index1 :
				static_cast<size_t>(index1) * region.channels;
			float source_l0 = pcm_to_float(region.pcm[offset0]);
			float source_l1 = pcm_to_float(region.pcm[offset1]);
			if (voice.phase.kind != PhaseVoiceState::Kind::Coherent)
			{
				source_l0 = voice.phase.apply(source_l0, index0, false);
				source_l1 = voice.phase.apply(source_l1, index1, false);
			}
			const float sample_l = source_l0 + (source_l1 - source_l0) * fraction;
			float sample_r = sample_l;
			if (region.channels == 2)
			{
				float source_r0 = pcm_to_float(region.pcm_right ?
					region.pcm_right[index0] : region.pcm[offset0 + 1]);
				float source_r1 = pcm_to_float(region.pcm_right ?
					region.pcm_right[index1] : region.pcm[offset1 + 1]);
				if (voice.phase.kind != PhaseVoiceState::Kind::Coherent)
				{
					source_r0 = voice.phase.apply(source_r0, index0, true);
					source_r1 = voice.phase.apply(source_r1, index1, true);
				}
				sample_r = source_r0 + (source_r1 - source_r0) * fraction;
			}

			float filtered_l = sample_l * envelope;
			float filtered_r = sample_r * envelope;
			if (voice.filter.active())
			{
				filtered_l = voice.filter_state.process(filtered_l, 0, voice.filter);
				filtered_r = voice.filter_state.process(filtered_r, 1, voice.filter);
			}
			voice.filter.advance();
			if (voice.gain_ramp.active())
			{
				out[static_cast<size_t>(frame) * 2] += filtered_l * voice.gain_ramp.current[0];
				out[static_cast<size_t>(frame) * 2 + 1] += filtered_r * voice.gain_ramp.current[1];
				voice.gain_ramp.advance();
			}
			else
			{
				const float amplitude = channel.volume * channel.expression * master_volume_;
				out[static_cast<size_t>(frame) * 2] += filtered_l * voice.gain_l * amplitude;
				out[static_cast<size_t>(frame) * 2 + 1] += filtered_r * voice.gain_r * amplitude;
			}

			voice.pos += voice.loop_dir_fwd ? increment : -increment;
			if (valid_loop && (region.loop_mode == LoopMode::Forward ||
				region.loop_mode == LoopMode::Sustain) && voice.pos >= region.loop_end)
			{
				const double length = region.loop_end - region.loop_start;
				voice.pos = region.loop_start + std::fmod(voice.pos - region.loop_start, length);
			}
			else if (valid_loop && region.loop_mode == LoopMode::PingPong)
			{
				const double start = region.loop_start;
				const double span = static_cast<double>(region.loop_end - 1) - start;
				const double period = span * 2.0;
				double phase = std::fmod(voice.pos - start, period);
				if (phase < 0.0) phase += period;
				voice.loop_dir_fwd = phase <= span;
				voice.pos = start + (voice.loop_dir_fwd ? phase : period - phase);
			}
			else if (!valid_loop && voice.pos >= region.pcm_len)
				voice = Voice{};
		}
	}
	stats_.rendered_frames += frames;
}

} // namespace safsyn
