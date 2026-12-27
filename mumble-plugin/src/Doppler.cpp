#include "Doppler.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace vr {

namespace {
	constexpr float kFollow   = 6.f;  // rad/s, how tightly the smoothed position follows (critically damped)
	constexpr float kRamp     = 1.5f;  // each update is spread over this many update intervals
	constexpr double kMaxUp   = 0.26;  // +4 semitones: the most the delay may shrink per second of audio
	constexpr double kMaxDown = 0.206; // -4 semitones
	constexpr float kJumpSec  = 0.040f; // a delay this far off is a jump, not motion: crossfade instead of chirping
	constexpr float kFadeSec  = 0.020f;
	constexpr uint32_t kChunk = 240; // frames between motion updates
	constexpr double kMinDelay = 2;  // frames, needed by the interpolation
} // namespace

float dopplerDelay(float distance, float start, float full, float strength) {
	if (!(strength > 0.f) || !(distance > 0.f)) {
		return 0.f;
	}
	strength = std::min(strength, kMaxDoppler);
	start    = std::max(start, 0.f);
	full     = std::max(full, start);
	// The delay ends up at the one for (start + full) / 2. Keep that within the limit by moving the fade closer.
	const float farthest = kMaxDopplerDelay * kSpeedOfSound / strength;
	if (0.5f * (start + full) > farthest) {
		start = std::min(start, 0.7f * farthest);
		full  = 2.f * farthest - start;
	}
	float d = distance;
	if (distance > start) {
		// Integral of (1 - radioAmount()): the shift fades out exactly as the radio fades in.
		const float w = full - start;
		const float t = w > 0.f ? std::min((distance - start) / w, 1.f) : 0.f;
		d             = start + w * (t - t * t * t + 0.5f * t * t * t * t);
	}
	return strength * d / kSpeedOfSound;
}

// ---- motion ------------------------------------------------------------------------------------

void MotionSmoother::reset(const MotionSample &s) {
	// They have moved on since the update; ignoring that would sound like catching up, i.e. a wrong pitch.
	const float age = std::clamp(s.age, 0.f, kRamp * m_interval);
	m_last          = s;
	m_rampLeft      = kRamp * m_interval - age;
	for (int i = 0; i < 3; ++i) {
		m_pos[i]    = s.pos[i] + s.vel[i] * age;
		m_vel[i]    = s.vel[i];
		m_slope[i]  = s.vel[i];
		m_target[i] = m_pos[i] + s.vel[i] * 2.f / kFollow;
	}
}

void MotionSmoother::update(const MotionSample &s) {
	if (s.time == m_last.time) {
		return;
	}
	const float gap = std::clamp(static_cast< float >(s.time - m_last.time), 0.f, 0.6f);
	m_interval      = std::clamp(m_interval + 0.1f * (gap - m_interval), 0.02f, 0.6f);
	m_last          = s;
	m_rampLeft      = kRamp * m_interval;
	for (int i = 0; i < 3; ++i) {
		// Aim ahead by the lag of the smoothing, so someone passing by is heard passing when they do.
		const float aim = s.pos[i] + s.vel[i] * (m_rampLeft + 2.f / kFollow);
		m_slope[i]      = (aim - m_target[i]) / m_rampLeft;
	}
}

void MotionSmoother::advance(float dt) {
	const float ramp = std::min(dt, m_rampLeft);
	m_rampLeft -= ramp;
	const float e = std::exp(-kFollow * dt);
	for (int i = 0; i < 3; ++i) {
		m_target[i] += m_slope[i] * ramp;
		const float j0 = m_pos[i] - m_target[i];
		const float j1 = m_vel[i] + j0 * kFollow;
		m_pos[i]       = m_target[i] + (j0 + j1 * dt) * e;
		m_vel[i]       = (m_vel[i] - j1 * kFollow * dt) * e;
	}
}

float MotionSmoother::distance() const {
	return std::sqrt(m_pos[0] * m_pos[0] + m_pos[1] * m_pos[1] + m_pos[2] * m_pos[2]);
}

// ---- delay line --------------------------------------------------------------------------------

float DopplerVoice::read(uint16_t c, double delay) const {
	// 4-point Hermite interpolation between frames x1 and x2.
	const double whole = std::floor(delay);
	const float f      = 1.f - static_cast< float >(delay - whole);
	const uint64_t i   = m_pos - static_cast< uint64_t >(whole) - 1; // m_pos is the frame just written
	const auto at      = [&](uint64_t frame) { return m_line[(frame & m_mask) * m_ch + c]; };
	const float x0 = at(i - 1), x1 = at(i), x2 = at(i + 1), x3 = at(i + 2);
	const float c1 = 0.5f * (x2 - x0);
	const float c2 = x0 - 2.5f * x1 + 2.f * x2 - 0.5f * x3;
	const float c3 = 0.5f * (x3 - x0) + 1.5f * (x1 - x2);
	return ((c3 * f + c2) * f + c1) * f + x1;
}

void DopplerVoice::run(float *pcm, uint32_t frames) {
	const double fs = m_rate;
	while (frames > 0) {
		const uint32_t n = std::min(frames, kChunk);
		m_motion.advance(static_cast< float >(n / fs));
		const double want =
			kMinDelay + fs * dopplerDelay(m_motion.distance(), m_params.start, m_params.full, m_params.strength);
		if (std::fabs(want - m_delay) > kJumpSec * fs && m_fadeLeft == 0) {
			m_oldDelay = m_delay;
			m_delay    = want;
			m_fadeLeft = m_fadeTotal = std::max(1u, static_cast< uint32_t >(kFadeSec * fs));
		}
		const double step = std::clamp((want - m_delay) / n, -kMaxUp, kMaxDown);
		for (uint32_t i = 0; i < n; ++i) {
			for (uint16_t c = 0; c < m_ch; ++c) {
				m_line[(m_pos & m_mask) * m_ch + c] = pcm[i * m_ch + c];
			}
			m_delay += step;
			const float old = static_cast< float >(m_fadeLeft) / static_cast< float >(m_fadeTotal);
			for (uint16_t c = 0; c < m_ch; ++c) {
				float y = read(c, m_delay);
				if (m_fadeLeft > 0) {
					y += old * (read(c, m_oldDelay) - y);
				}
				pcm[i * m_ch + c] = y;
			}
			if (m_fadeLeft > 0) {
				--m_fadeLeft;
			}
			++m_pos;
		}
		pcm += static_cast< size_t >(n) * m_ch;
		frames -= n;
	}
}

void DopplerVoice::process(float *pcm, uint32_t frames, uint16_t channels, uint32_t rate, const MotionSample &motion,
						   const DopplerParams &p) {
	if (frames == 0 || channels == 0 || rate == 0) {
		return;
	}
	m_params = p;
	if (channels != m_ch || rate != m_rate) {
		uint32_t size = 1;
		while (size < 1.5f * kMaxDopplerDelay * static_cast< float >(rate) + 8) {
			size *= 2;
		}
		m_line.assign(static_cast< size_t >(size) * channels, 0.f);
		m_mask  = size - 1;
		m_ch    = channels;
		m_rate  = rate;
		m_fresh = true;
	}
	if (m_fresh) {
		m_fresh = false;
		std::fill(m_line.begin(), m_line.end(), 0.f);
		m_pos = m_mask + 1ull; // so that looking back never goes below 0
		m_motion.reset(motion);
		m_epoch    = motion.epoch;
		m_fadeLeft = 0;
		m_delay    = kMinDelay + rate * static_cast< double >(dopplerDelay(m_motion.distance(), p.start, p.full, p.strength));
	} else if (motion.epoch != m_epoch) {
		m_epoch = motion.epoch;
		m_motion.reset(motion);
	} else {
		m_motion.update(motion);
	}
	m_silent = 0;
	run(pcm, frames);
}

void DopplerVoice::processTail(float *pcm, uint32_t frames) {
	std::fill(pcm, pcm + static_cast< size_t >(frames) * m_ch, 0.f);
	run(pcm, frames);
	m_silent += frames;
}

// ---- mix probe ---------------------------------------------------------------------------------

namespace {
	// The sample Mumble mixes for frame i at interaural offset o (stereo voices are mixed down).
	inline float voiceAt(const float *v, uint16_t ch, uint32_t i, uint32_t o) {
		return ch == 2 ? 0.5f * (v[2 * i + o] + v[2 * i + o + 1]) : v[i * ch + o];
	}
} // namespace

void MixProbe::reset() {
	std::memset(m_corr, 0, sizeof(m_corr));
	m_energy = 0.f;
}

void MixProbe::observe(const float *voice, uint16_t voiceCh, const float *mix, uint16_t mixCh, uint32_t frames,
					   float rate) {
	const float keep = std::exp(-static_cast< float >(frames) / (0.1f * rate));
	float energy     = 0.f;
	for (uint32_t i = 0; i < frames; ++i) {
		const float v = voiceAt(voice, voiceCh, i, 0);
		energy += v * v;
	}
	m_energy = m_energy * keep + energy;
	for (int c = 0; c < std::min< int >(mixCh, kMaxOut); ++c) {
		for (uint32_t o = 0; o < kOffsets; ++o) {
			float sum = 0.f;
			for (uint32_t i = 0; i < frames; ++i) {
				sum += mix[i * mixCh + c] * voiceAt(voice, voiceCh, i, o);
			}
			m_corr[c][o] = m_corr[c][o] * keep + sum;
		}
	}
}

void MixProbe::add(const float *voice, uint16_t voiceCh, float *mix, uint16_t mixCh, uint32_t frames) const {
	if (m_energy < 1e-9f) {
		return; // nothing was audible, so there is nothing to finish
	}
	for (int c = 0; c < std::min< int >(mixCh, kMaxOut); ++c) {
		const float *best = std::max_element(m_corr[c], m_corr[c] + kOffsets);
		const float gain  = std::clamp(*best / m_energy, 0.f, 4.f);
		const auto o      = static_cast< uint32_t >(best - m_corr[c]);
		for (uint32_t i = 0; i < frames; ++i) {
			mix[i * mixCh + c] += gain * voiceAt(voice, voiceCh, i, o);
		}
	}
}

} // namespace vr
