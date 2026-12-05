#include "backend/sysinfo/spectrum.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <memory>
#include <numbers>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include "backend/sysinfo/source.hpp"
#include "utils/log.hpp"

using namespace std;

namespace {

using SysInfo::Spectrum::k_bands;

constexpr size_t k_fft_size{1024};
constexpr size_t k_hop{512};
constexpr float  k_rate{48000.f};

// Band edges in Hz, log spaced; band i covers [edge i, edge i + 1).
constexpr array<float, k_bands + 1> k_edges{40.f, 140.f, 400.f, 1200.f, 3500.f, 10000.f};
// Highs carry less energy in music; lift them so every bar moves.
constexpr array<float, k_bands>     k_tilt_db{0.f, 2.f, 5.f, 8.f, 12.f};
constexpr float                     k_floor_db{-62.f};
constexpr float                     k_ceil_db{-14.f};
constexpr float                     k_release{0.88f};    // per analysis frame
constexpr float                     k_stale_decay{0.8f}; // per get_levels call without new audio
constexpr auto                      k_stale_after{chrono::milliseconds{120}};

struct State {
	pw_stream*                        stream_{};
	array<float, k_fft_size>          ring_{};
	size_t                            write_pos_{};
	size_t                            pending_{};
	array<float, k_fft_size>          window_{};
	array<complex<float>, k_fft_size> bins_{};
	array<float, k_bands>             levels_{};
	chrono::steady_clock::time_point  last_frame_{};
};

unique_ptr<State> state;

void fft(array<complex<float>, k_fft_size>& a) {
	for(size_t i{1}, j{}; i < k_fft_size; ++i) {
		size_t bit{k_fft_size >> 1};
		for(; j & bit; bit >>= 1)
			j ^= bit;
		j ^= bit;
		if(i < j)
			swap(a[i], a[j]);
	}
	for(size_t len{2}; len <= k_fft_size; len <<= 1) {
		const float          angle{-2.f * numbers::pi_v<float> / static_cast<float>(len)};
		const complex<float> step{cos(angle), sin(angle)};
		for(size_t i{}; i < k_fft_size; i += len) {
			complex<float> w{1.f, 0.f};
			for(size_t k{}; k < len / 2; ++k) {
				const complex<float> u{a[i + k]};
				const complex<float> v{a[i + k + len / 2] * w};
				a[i + k]           = u + v;
				a[i + k + len / 2] = u - v;
				w                  *= step;
			}
		}
	}
}

void analyze(State& s) {
	auto& bins{s.bins_};
	for(size_t i{}; i < k_fft_size; ++i)
		bins[i] = s.ring_[(s.write_pos_ + i) % k_fft_size] * s.window_[i]; // oldest sample first
	fft(bins);

	const float bin_hz{k_rate / static_cast<float>(k_fft_size)};
	// The Hann window halves the amplitude and a real signal splits it between +f and -f.
	const float norm{4.f / static_cast<float>(k_fft_size)};
	for(size_t b{}; b < k_bands; ++b) {
		const size_t lo{max<size_t>(1, static_cast<size_t>(k_edges[b] / bin_hz))};
		const size_t hi{max(lo + 1, static_cast<size_t>(k_edges[b + 1] / bin_hz))};
		float        peak{};
		for(size_t i{lo}; i < hi && i < k_fft_size / 2; ++i)
			peak = max(peak, abs(bins[i]) * norm);
		const float db{20.f * log10(peak + 1e-9f) + k_tilt_db[b]};
		const float v{clamp((db - k_floor_db) / (k_ceil_db - k_floor_db), 0.f, 1.f)};
		// Rise at once, fall slowly.
		float& level{s.levels_[b]};
		level = v > level ? v : max(v, level * k_release);
	}
	s.last_frame_ = chrono::steady_clock::now();
}

// Runs on the loop that SysInfo::Pipewire::dispatch iterates, so no locking is needed.
void on_process(void* data) {
	State&     s{*static_cast<State*>(data)};
	pw_buffer* buffer{pw_stream_dequeue_buffer(s.stream_)};
	if(!buffer)
		return;
	const spa_data& d{buffer->buffer->datas[0]};
	if(d.data && d.chunk) {
		const auto*  bytes{static_cast<const uint8_t*>(d.data) + d.chunk->offset};
		const auto*  samples{reinterpret_cast<const float*>(bytes)};
		const size_t count{d.chunk->size / sizeof(float)};
		for(size_t i{}; i < count; ++i) {
			s.ring_[s.write_pos_] = samples[i];
			s.write_pos_          = (s.write_pos_ + 1) % k_fft_size;
			if(++s.pending_ >= k_hop) {
				s.pending_ = 0;
				analyze(s);
			}
		}
	}
	pw_stream_queue_buffer(s.stream_, buffer);
}

void on_state_changed(void*, pw_stream_state, pw_stream_state current, const char* error) {
	if(current == PW_STREAM_STATE_ERROR)
		Log::logger(Log::LogLevel::Warning, "SysInfo: spectrum stream error: {}", error ? error : "unknown");
}

const pw_stream_events k_events{[] {
	pw_stream_events e{};
	e.version       = PW_VERSION_STREAM_EVENTS;
	e.state_changed = on_state_changed;
	e.process       = on_process;
	return e;
}(),};

}

namespace SysInfo::Spectrum {

void start() {
	if(state)
		return;
	pw_loop* const loop{Pipewire::get_loop()};
	if(!loop)
		return;

	auto s{make_unique<State>()};
	for(size_t i{}; i < k_fft_size; ++i)
		s->window_[i] = 0.5f - 0.5f * cos(
			2.f * numbers::pi_v<float> * static_cast<float>(i) / static_cast<float>(k_fft_size)
			);

	// The shared context only has the protocol modules; new_simple builds a full one for this stream.
	s->stream_ = pw_stream_new_simple(loop,
		"tide-island-spectrum",
		pw_properties_new(PW_KEY_MEDIA_TYPE,
			"Audio",
			PW_KEY_MEDIA_CATEGORY,
			"Capture",
			PW_KEY_MEDIA_ROLE,
			"Music",
			PW_KEY_STREAM_CAPTURE_SINK,
			"true",
			PW_KEY_NODE_LATENCY,
			"512/48000",
			nullptr),
		&k_events,
		s.get());

	if(!s->stream_) {
		Log::logger(Log::LogLevel::Warning, "SysInfo: cannot create spectrum stream");
		return;
	}

	array<uint8_t, 256> storage{};
	spa_pod_builder     builder{};
	spa_pod_builder_init(&builder, storage.data(), storage.size());
	spa_audio_info_raw info{};
	info.format      = SPA_AUDIO_FORMAT_F32;
	info.rate        = static_cast<uint32_t>(k_rate);
	info.channels    = 1;
	info.position[0] = SPA_AUDIO_CHANNEL_MONO;
	const spa_pod* params[1]{spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info)};

	const auto flags{static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS)};
	if(pw_stream_connect(s->stream_, PW_DIRECTION_INPUT, PW_ID_ANY, flags, params, 1) < 0) {
		Log::logger(Log::LogLevel::Warning, "SysInfo: cannot connect spectrum stream");
		pw_stream_destroy(s->stream_);
		return;
	}
	state = std::move(s);
}

void stop() {
	if(!state)
		return;
	pw_stream_destroy(state->stream_);
	state.reset();
}

bool is_active() {
	return state != nullptr;
}

array<float, k_bands> get_levels() {
	if(!state)
		return {};
	// A suspended sink delivers nothing, so fade out instead of freezing on the last frame.
	if(chrono::steady_clock::now() - state->last_frame_ > k_stale_after)
		for(float& v : state->levels_)
			v *= k_stale_decay;
	return state->levels_;
}

}
