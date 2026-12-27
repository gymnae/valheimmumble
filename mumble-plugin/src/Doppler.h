// Doppler effect for a single incoming voice, done the way air does it: the voice is delayed by
// distance / speed of sound. While the distance changes the delay changes, and that *is* the pitch
// shift - no separate pitch shifter, and nothing that can drift.
//
// A radio transmission has no Doppler shift, so the delay stops growing where the radio effect takes over.
#pragma once

#include <cstdint>
#include <vector>

namespace vr {

constexpr float kSpeedOfSound    = 343.f;  // m/s
constexpr float kMaxDopplerDelay = 0.150f; // s
constexpr float kMaxDoppler      = 3.f;    // strongest exaggeration

// Delay in seconds for a voice at `distance` meters. `start`/`full` are the radio distances, `strength`
// scales the effect (1 = realistic). Smooth in distance, constant beyond `full`, at most kMaxDopplerDelay.
float dopplerDelay(float distance, float start, float full, float strength);

// Speaker position and velocity relative to the listener, from one position update.
struct MotionSample {
	float pos[3] = {};
	float vel[3] = {};
	double time  = 0;    // when the update arrived; a new value means a new update
	float age    = 0;    // seconds since `time`
	uint64_t epoch = 0;  // changes when the motion is discontinuous (teleport, respawn, other server)
};

// Turns the stepped, jittery position updates into a smooth position. Raw steps would make voices warble.
// It filters the position, not the distance, so the pitch glide of someone passing by isn't blurred.
class MotionSmoother {
public:
	void reset(const MotionSample &s);
	void update(const MotionSample &s); // cheap if nothing is new
	void advance(float dt);
	float distance() const;

private:
	MotionSample m_last;
	float m_interval = 1.f / 15.f; // typical time between updates
	float m_rampLeft = 0.f;
	float m_slope[3] = {}, m_target[3] = {}, m_pos[3] = {}, m_vel[3] = {};
};

struct DopplerParams {
	float strength = 1.f;
	float start    = 30.f;
	float full     = 60.f;
};

class DopplerVoice {
public:
	// A new transmission: forget old audio and start at the right delay.
	void restart() { m_fresh = true; }
	// Processes interleaved PCM in place.
	void process(float *pcm, uint32_t frames, uint16_t channels, uint32_t rate, const MotionSample &motion,
				 const DopplerParams &p);
	// After the transmission ended: produces the next `frames` of what is still in the air.
	void processTail(float *pcm, uint32_t frames);
	// Whether real audio is still waiting to be heard.
	bool hasTail() const { return !m_fresh && m_silent < static_cast< double >(m_delay) + 4; }

private:
	void run(float *pcm, uint32_t frames);
	float read(uint16_t c, double delay) const;

	std::vector< float > m_line; // ring buffer, interleaved
	uint32_t m_mask = 0;         // frames - 1
	uint64_t m_pos  = 0;         // next frame to write
	uint16_t m_ch   = 0;
	uint32_t m_rate = 0;
	bool m_fresh    = true;
	double m_delay  = 0;     // frames
	double m_oldDelay = 0;   // the tap being faded out after a jump
	uint32_t m_fadeLeft = 0, m_fadeTotal = 1;
	uint64_t m_silent = 0;   // frames since the last real input
	MotionSmoother m_motion;
	uint64_t m_epoch = 0;
	DopplerParams m_params;
};

// Learns how loud, and with which interaural delay, Mumble mixes one voice into each output channel, by
// correlating the voice with the finished mix. That covers everything we can't ask Mumble for (output and
// per-user volume, panning, bloom, ...), so a tail played by us sounds like the voice Mumble just played.
class MixProbe {
public:
	static constexpr uint32_t kOffsets = 21; // Mumble reads up to 20 samples ahead (INTERAURAL_DELAY)

	void reset();
	// `voice` holds frames * voiceCh samples plus kOffsets - 1 more.
	void observe(const float *voice, uint16_t voiceCh, const float *mix, uint16_t mixCh, uint32_t frames, float rate);
	void add(const float *voice, uint16_t voiceCh, float *mix, uint16_t mixCh, uint32_t frames) const;

private:
	static constexpr int kMaxOut = 8;
	float m_corr[kMaxOut][kOffsets] = {};
	float m_energy = 0.f;
};

} // namespace vr
