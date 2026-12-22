#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <vector>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable: 4324) // Intentional cache-line separation of queue indices.
#endif

namespace safsyn::detail
{

// Bounded sequence-number queue: multiple producers, single consumer. A
// preempted producer can temporarily stall consumption, never the audio thread.
template<class T> class MidiQueue
{
	struct Cell
	{
		std::atomic<uint64_t> sequence{0};
		T value{};
	};

	std::unique_ptr<Cell[]> cells_;
	size_t capacity_;
	size_t mask_; // Zero selects the arbitrary-capacity fallback.

	alignas(64) std::atomic<uint64_t> write_{0};
	alignas(64) uint64_t read_ = 0;

	size_t index(uint64_t position) const noexcept
	{
		return mask_ ?
			static_cast<size_t>(position) & mask_ :
			static_cast<size_t>(position % capacity_);
	}
public:
	explicit MidiQueue(size_t capacity) :
		cells_(std::make_unique<Cell[]>(capacity)),
		capacity_(capacity),
		mask_((capacity & (capacity - 1)) == 0 ? capacity - 1 : 0)
	{
		if (capacity < 2)
			throw std::invalid_argument("MIDI queue capacity must be >= 2");

		for (size_t i = 0; i < capacity; ++i)
			cells_[i].sequence.store(i);
	}

	bool push(const T& value) noexcept
	{
		uint64_t position = write_.load(std::memory_order_relaxed);

		for (;;)
		{
			auto& cell = cells_[index(position)];

			const uint64_t sequence = cell.sequence.load(std::memory_order_acquire);

			if (sequence == position)
			{
				if (!write_.compare_exchange_weak(position, position + 1, std::memory_order_relaxed))
					continue;

				cell.value = value;
				cell.sequence.store(position + 1, std::memory_order_release);
				return true;
			}
			else if (sequence < position)
				return false;
			else
				position = write_.load(std::memory_order_relaxed);
		}
	}

	// Pushes a contiguous span: every target cell is verified free, then the
	// whole span reserves one write cursor in a single atomic exchange. The
	// caller must serialize producers (the synth lock does this); with a single
	// producer a non-empty span is accepted in full unless the queue is full.
	// Returns how many messages were queued - zero means none were, and nothing
	// is left half-pushed.
	std::size_t push_span(std::span<const T> values) noexcept
	{
		if (values.empty())
			return 0;

		uint64_t position = write_.load(std::memory_order_relaxed);

		const size_t count = values.size();

		for (size_t i = 0; i < count; ++i)
		{
			if (cells_[index(position + i)].sequence.load(std::memory_order_acquire) != position + i)
				return 0;
		}

		if (!write_.compare_exchange_strong(
			position,
			position + uint64_t{count},
			std::memory_order_relaxed,
			std::memory_order_relaxed))
			return 0;

		for (size_t i = 0; i < count; ++i)
		{
			auto& cell = cells_[index(position + i)];
			cell.value = values[i];
			cell.sequence.store(position + i + 1, std::memory_order_release);
		}

		return count;
	}

	bool pop(T& value) noexcept
	{
		auto& cell = cells_[index(read_)];
		if (cell.sequence.load(std::memory_order_acquire) != read_ + 1)
			return false;

		value = cell.value;

		cell.sequence.store(read_ + capacity_, std::memory_order_release);

		++read_;
		return true;
	}
};

// Cheap, repeated messages can fill the base allowance long before the block
// deadline. Recheck the time and the audio reserve after each extra batch.
struct LiveDispatchBudget
{
	static constexpr size_t base = 65536;
	static constexpr size_t maximum = 4 * base;
	static constexpr size_t increment = 4096;
	size_t limit = base;

	bool extend(bool ready, size_t buffered, size_t capacity, double elapsed_blocks) noexcept
	{
		if (!ready || buffered * 2 < capacity || elapsed_blocks >= 0.75 || limit >= maximum)
			return false;

		limit = (std::min)(limit + increment, maximum);
		return true;
	}
};

// Single-owner staging for timed MIDI events. Storage grows up to the existing
// pending-event limit and is reused across bursts, without per-event nodes.
template<class T> class PendingQueue
{
	static_assert(std::is_trivially_copyable_v<T>);
	std::vector<T> values_;
	size_t limit_, first_ = 0, count_ = 0;

	void grow()
	{
		std::vector<T> next((std::min)(limit_, (std::max)(size_t{16}, values_.size() * 2)));
		const size_t first_count = (std::min)(count_, values_.size() - first_);

		if (first_count)
			std::copy_n(values_.data() + first_, first_count, next.data());
		if (count_ > first_count)
			std::copy_n(values_.data(), count_ - first_count, next.data() + first_count);

		values_.swap(next);
		first_ = 0;
	}
public:
	explicit PendingQueue(size_t limit) : limit_(limit) {}

	bool empty() const noexcept
	{
		return count_ == 0;
	}

	size_t size() const noexcept
	{
		return count_;
	}

	const T& front() const noexcept
	{
		return values_[first_];
	}

	bool push_back(const T& value)
	{
		if (count_ == limit_)
			return false;

		if (count_ == values_.size())
			grow();

		size_t end = first_ + count_;
		if (end >= values_.size())
			end -= values_.size();

		values_[end] = value;
		++count_;
		return true;
	}

	void pop_front() noexcept
	{
		if (++first_ == values_.size())
			first_ = 0;

		--count_;
	}

	void clear() noexcept
	{
		first_ = count_ = 0;
	}
};

// Stereo frame ring. Read/write are exclusively owned by consumer/producer.
class AudioRing
{
	std::vector<float> audio_;
	size_t capacity_;
	alignas(64) std::atomic<uint64_t> write_{0};
	alignas(64) std::atomic<uint64_t> read_{0};
public:
	explicit AudioRing(size_t frames) : audio_(frames * 2), capacity_(frames)
	{
		if (!frames)
			throw std::invalid_argument("empty audio ring");
	}

	size_t capacity() const noexcept
	{
		return capacity_;
	}

	size_t size() const noexcept
	{
		// This is also used by the UI: independently sampled indices are only
		// telemetry, so clamp transient inconsistencies rather than underflow.
		const auto read = read_.load(std::memory_order_acquire);
		const auto write = write_.load(std::memory_order_acquire);
		return static_cast<size_t>(std::min<uint64_t>(write >= read ? write - read : 0, capacity_));
	}

	bool write(const float* source, size_t frames) noexcept
	{
		const auto write = write_.load(std::memory_order_relaxed);
		const auto read = read_.load(std::memory_order_acquire);

		if (frames > capacity_ - (write - read))
			return false;

		const size_t offset = static_cast<size_t>(write % capacity_);
		const size_t first = (std::min)(frames, capacity_ - offset);

		std::copy_n(source, first * 2, audio_.data() + offset * 2);
		std::copy_n(source + first * 2, (frames - first) * 2, audio_.data());

		write_.store(write + frames, std::memory_order_release);
		return true;
	}

	size_t read(float* target, size_t frames) noexcept
	{
		const auto read = read_.load(std::memory_order_relaxed);
		const auto write = write_.load(std::memory_order_acquire);
		const size_t count = static_cast<size_t>((std::min)(uint64_t{frames}, write - read));

		const size_t offset = static_cast<size_t>(read % capacity_);
		const size_t first = (std::min)(count, capacity_ - offset);

		std::copy_n(audio_.data() + offset * 2, first * 2, target);
		std::copy_n(audio_.data(), (count - first) * 2, target + first * 2);
		std::fill(target + count * 2, target + frames * 2, 0.0f);

		read_.store(read + count, std::memory_order_release);
		return count;
	}
};

// Overload shedding for live note events. Under pressure it drops the quietest
// note-ons and swallows the note-off that would have released each dropped
// note, so the engine receives a thinner but consistent stream. Controllers,
// programs and bends always pass. Owned by the single queue consumer.
class NoteGate
{
	// Note-ons still pending on one key, oldest first, starting at the oldest
	// dropped one: 1 reached the engine, 0 was dropped. The engine releases its
	// newest held note first, so note-offs pair with these newest-first.
	struct Key
	{
		std::vector<uint8_t> admitted;
		uint32_t dropped = 0;
	};

	std::vector<Key> keys_ = std::vector<Key>(16 * 128);
	float pressure_ = 0.0f;
	float dither_ = 0.0f;
	uint64_t shed_ = 0;
public:
	// Velocity range over which notes thin out gradually around the threshold.
	static constexpr float velocity_spread = 32.0f;

	// Zero admits every note and one admits none.
	void set_pressure(float pressure) noexcept
	{
		pressure_ = std::clamp(pressure, 0.0f, 1.0f);
	}

	uint64_t shed_notes() const noexcept
	{
		return shed_;
	}

	void clear() noexcept
	{
		for (auto& key : keys_)
		{
			key.admitted.clear();
			key.dropped = 0;
		}
	}

	// False means the message must not reach the engine.
	bool admit(uint32_t message)
	{
		const uint32_t command = message & 0xf0, channel = message & 0x0f;
		const uint32_t data1 = (message >> 8) & 0x7f, data2 = (message >> 16) & 0x7f;

		if (command == 0x90 && data2 != 0)
		{
			auto& key = keys_[channel * 128 + data1];
			bool keep = true;

			if (pressure_ > 0.0f)
			{
				// Louder notes pass first. The golden-ratio sequence spreads the
				// survivors of one velocity evenly instead of cutting them at once.
				dither_ += 0.61803398875f;
				if (dither_ >= 1.0f)
					dither_ -= 1.0f;

				keep = static_cast<float>(data2) + velocity_spread * dither_ >
					pressure_ * (127.0f + velocity_spread);
			}

			if (keep)
			{
				if (key.dropped != 0)
					key.admitted.push_back(1);

				return true;
			}

			key.admitted.push_back(0);
			++key.dropped;
			++shed_;
			return false;
		}

		if (command == 0x80 || command == 0x90)
		{
			auto& key = keys_[channel * 128 + data1];
			if (key.dropped == 0)
				return true;

			const bool reached_engine = key.admitted.back() != 0;
			key.admitted.pop_back();
			if (reached_engine)
				return true;

			--key.dropped;
			return false;
		}

		// The engine forgets its held notes here, so later note-offs are its own.
		if (command == 0xb0 && (data1 == 120 || data1 >= 123))
			for (size_t note = 0; note < 128; ++note)
			{
				auto& key = keys_[channel * 128 + note];
				key.admitted.clear();
				key.dropped = 0;
			}
		return true;
	}
};

// Places timed live events on the output stream. After every read the audio
// consumer reports how far the stream has played, as consumed frames minus
// steady-clock seconds times the rate. A late read only lowers that offset, so
// the producer follows the largest recent one, at a limited rate so that read
// jitter does not move events. An event due at time t plays at the stream
// frame of t plus a fixed delay, which covers everything the producer may
// already have rendered ahead, plus a margin. An event that lands before the
// next frame to render plays at once and widens the margin by its lateness.
// After half a second without late events the margin shrinks back slowly,
// which compresses event spacing by well under one percent.
class LiveTimeline
{
	double rate_;
	double delay_;
	double minimum_margin_;
	double maximum_margin_;
	double margin_;
	double previous_ = -std::numeric_limits<double>::infinity();
	double current_ = -std::numeric_limits<double>::infinity();
	double estimate_ = 0.0;
	double bucket_start_ = 0.0;
	double observed_at_ = 0.0;
	bool clocked_ = false;
	uint64_t last_ = 0;
	uint64_t quiet_ = 0;
	uint64_t late_ = 0;
public:
	static constexpr double bucket_seconds = 0.5;

	// Fastest the estimate follows the reports, as a share of elapsed time.
	// Clock drift between the device and the steady clock is far smaller.
	static constexpr double slew = 0.005;

	LiveTimeline(double sample_rate, double delay_frames, double minimum_margin,
		double maximum_margin) noexcept : rate_(sample_rate), delay_(delay_frames),
		minimum_margin_(minimum_margin), maximum_margin_(maximum_margin),
		margin_(minimum_margin) {}

	// Consumer report taken at `now_seconds`. A reset (the stream stalled)
	// drops the history, which assumed the stream kept playing.
	void observe(double offset, double now_seconds, bool reset) noexcept
	{
		if (!clocked_ || reset)
		{
			previous_ = -std::numeric_limits<double>::infinity();
			current_ = offset;
			estimate_ = offset;
			bucket_start_ = now_seconds;
			observed_at_ = now_seconds;
			clocked_ = true;
			return;
		}

		if (now_seconds - bucket_start_ >= bucket_seconds)
		{
			previous_ = current_;
			current_ = offset;
			bucket_start_ = now_seconds;
		}
		else
			current_ = (std::max)(current_, offset);

		const double step = slew * (now_seconds - observed_at_) * rate_;
		estimate_ += std::clamp((std::max)(previous_, current_) - estimate_, -step, step);
		observed_at_ = now_seconds;
	}

	// Frame for an event due at `due_seconds`: never before `cursor`, the next
	// frame to render, nor before an earlier event. With no report yet, the
	// event plays at once.
	uint64_t place(double due_seconds, uint64_t cursor) noexcept
	{
		const double next = static_cast<double>(cursor);
		double target = next;

		if (clocked_)
		{
			target = estimate_ + due_seconds * rate_ + delay_ + margin_;
			const double lateness = next - target;

			if (lateness > 0.0)
			{
				// Lateness beyond the largest margin is a stalled sender, not jitter
				// worth delaying everything for.
				if (lateness <= maximum_margin_)
					margin_ = (std::min)(maximum_margin_, margin_ + lateness);

				++late_;
				quiet_ = 0;
			}

			target = (std::min)(target, next + delay_ + maximum_margin_);
		}

		const uint64_t frame = (std::max)(target > next ? static_cast<uint64_t>(target) : cursor, last_);
		last_ = frame;
		return frame;
	}

	// The producer rendered `frames` more frames.
	void advance(uint64_t frames) noexcept
	{
		quiet_ += frames;
		if (quiet_ > rate_ * bucket_seconds && margin_ > minimum_margin_)
			margin_ = (std::max)(minimum_margin_, margin_ - static_cast<double>(frames) / 256.0);
	}

	// After a reset, new events are not ordered after discarded ones.
	void restart() noexcept
	{
		last_ = 0;
	}

	uint64_t late() const noexcept
	{
		return late_;
	}

	double margin_frames() const noexcept
	{
		return margin_;
	}
};

} // namespace safsyn::detail

#ifdef _MSC_VER
#pragma warning(pop)
#endif
