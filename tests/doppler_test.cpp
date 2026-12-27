// Checks the Doppler DSP: pitch, steadiness, jumps, tails. Run via tests/run_tests.sh.
#include "Doppler.h"
#include "RadioFx.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <random>
#include <vector>

static int fails = 0;
static void check(bool ok, const char *msg) { std::printf("%s %s\n", ok ? "  ok  " : "  FAIL", msg); fails += !ok; }
static constexpr double kPi = 3.14159265358979, kFs = 48000;
static constexpr int kBlock = 480;

// Position updates as they really arrive: the game client reports 20x/s, the server samples that on its
// 30 fps frames about 15x/s, and the network adds jitter. Velocity is estimated like the plugin does.
struct Feed {
	std::function< void(double, float *) > path;
	std::vector< std::pair< double, vr::MotionSample > > out;
	Feed(std::function< void(double, float *) > p, double seconds) : path(p) {
		std::mt19937 rng(1); std::uniform_real_distribution< double > jit(0, 0.015);
		float slow[3]; path(-5, slow); double last = -5;
		for (int k = -74; k / 15.0 < seconds; ++k) {
			const double frame = k / 15.0, sent = std::floor(k * 4 / 3.0 + 1e-6) / 20, at = frame + 0.03 + jit(rng);
			vr::MotionSample s; path(sent, s.pos);
			const float dt = float(at - last), e = std::exp(-dt / 0.5f); last = at;
			for (int i = 0; i < 3; ++i) { slow[i] = s.pos[i] + (slow[i] - s.pos[i]) * e; s.vel[i] = (s.pos[i] - slow[i]) / (dt * e / (1 - e)); }
			s.time = at; s.epoch = 1; out.push_back({ at, s });
		}
	}
	vr::MotionSample at(double t) const {
		size_t i = 0; while (i + 1 < out.size() && out[i + 1].first <= t) ++i;
		vr::MotionSample s = out[i].second; s.age = float(t - out[i].first); return s;
	}
};

static std::vector< float > render(const Feed &f, double seconds, vr::DopplerParams p, double hz = 1000) {
	vr::DopplerVoice v; std::vector< float > out;
	for (long b = 0; b < long(seconds * kFs / kBlock); ++b) {
		float pcm[kBlock];
		for (int i = 0; i < kBlock; ++i) pcm[i] = float(0.5 * std::sin(2 * kPi * hz * (b * kBlock + i) / kFs));
		v.process(pcm, kBlock, 1, uint32_t(kFs), f.at(b * kBlock / kFs), p);
		out.insert(out.end(), pcm, pcm + kBlock);
	}
	return out;
}
// Pitch in cents relative to 1 kHz, per 20 ms, from the phase advance (sampled every 2 ms to unwrap it).
static std::vector< double > pitch(const std::vector< float > &x) {
	std::vector< double > ph, c; const int W = 960, H = 96;
	for (size_t s = 0; s + W <= x.size(); s += H) {
		double re = 0, im = 0;
		for (int i = 0; i < W; ++i) { const double h = 0.5 - 0.5 * std::cos(2 * kPi * i / W), a = 2 * kPi * 1000 * (s + i) / kFs; re += h * x[s + i] * std::cos(a); im -= h * x[s + i] * std::sin(a); }
		const double p = std::atan2(im, re); ph.push_back(ph.empty() ? p : ph.back() + std::remainder(p - ph.back(), 2 * kPi));
	}
	for (size_t i = W / H; i < ph.size(); i += W / H) c.push_back(1200 * std::log2(1 + (ph[i] - ph[i - W / H]) / (2 * kPi) * kFs / W / 1000));
	return c;
}
static float maxStep(const std::vector< float > &x, size_t from = 0) { float m = 0; for (size_t i = from + 1; i < x.size(); ++i) m = std::max(m, std::fabs(x[i] - x[i - 1])); return m; }

int main() {
	const vr::DopplerParams wide{ 1, 1000, 2000 }, normal{ 1, 30, 60 };
	std::printf("doppler, jittery position updates:\n");
	for (float v : { 7.f, 25.f, -7.f, -25.f }) {
		// moving straight at (v > 0) or away from the listener; measured while within 3-35 m (further out the 150 ms limit fades the shift)
		const double T = std::min(4.0, 32.0 / std::fabs(v)); const float d0 = v > 0 ? 35 : 3;
		Feed f([=](double t, float *p) { p[0] = d0 - v * float(t); p[1] = p[2] = 0; }, T);
		auto c = pitch(render(f, T, wide)); double sum = 0, lo = 1e9, hi = -1e9; size_t n = 0;
		for (size_t i = 9; i < c.size(); ++i, ++n) { sum += c[i]; lo = std::min(lo, c[i]); hi = std::max(hi, c[i]); }
		const double want = 1200 * std::log2(1 + v / 343); char m[160];
		std::snprintf(m, sizeof m, "%+.0f m/s: %.1f cents (expected %.1f), wobble %.1f..%.1f", v, sum / n, want, lo, hi);
		check(std::fabs(sum / n - want) < 4 && hi - lo < 4 + std::fabs(want) * 0.2, m);
	}
	{ // 60 m/s closing would run into the listener quickly: 0.5 s
		Feed f([](double t, float *p) { p[0] = 35 - 60 * float(t); p[1] = p[2] = 0; }, 0.5);
		auto c = pitch(render(f, 0.5, wide)); double s = 0; for (size_t i = 9; i < 21; ++i) s += c[i] / 12;
		char m[96]; std::snprintf(m, sizeof m, "+60 m/s: %.1f cents (expected %.1f)", s, 1200 * std::log2(1 + 60 / 343.)); check(std::fabs(s - 1200 * std::log2(1 + 60 / 343.)) < 15, m);
	}
	{ // passing by at 5 m: the pitch must cross zero when they pass
		Feed f([](double t, float *p) { p[0] = 25 * float(t - 2); p[1] = 0; p[2] = 5; }, 4);
		auto c = pitch(render(f, 4, wide)); size_t z = 40; while (z < c.size() && c[z] > 0) ++z;
		char m[96]; std::snprintf(m, sizeof m, "passing by at 2.00 s: pitch crosses at %.2f s", (z + 1) * 0.02); check(std::fabs((z + 1) * 0.02 - 2.0) < 0.2, m);
	}
	{
		Feed f([](double, float *p) { p[0] = 20; p[1] = p[2] = 0; }, 2); auto c = pitch(render(f, 2, normal));
		double w = 0; for (size_t i = 9; i < c.size(); ++i) w = std::max(w, std::fabs(c[i])); check(w < 0.01, "standing still: no pitch change");
		Feed g([](double t, float *p) { p[0] = 70 + 25 * float(t); p[1] = p[2] = 0; }, 2); c = pitch(render(g, 2, normal));
		w = 0; for (size_t i = 9; i < c.size(); ++i) w = std::max(w, std::fabs(c[i])); check(w < 0.01, "full radio: no pitch change");
	}
	std::printf("delay curve:\n");
	{
		bool mono = true, smooth = true, capped = true;
		for (float s : { 1.f, 2.f, 3.f }) for (auto r : { std::pair< float, float >{ 30, 60 }, { 0, 0 }, { 40, 40 }, { 300, 600 }, { 10, 900 } }) {
			float last = 0;
			for (float d = 0; d < 1000; d += 0.05f) { const float x = vr::dopplerDelay(d, r.first, r.second, s); mono &= x >= last - 1e-6f; smooth &= x - last < 0.05f * s / 343 * 1.02f + 2e-6f; capped &= x <= 0.1501f; last = x; }
		}
		check(mono && smooth && capped, "never decreasing, never faster than sound allows, at most 150 ms, for all distances and strengths");
		check(std::fabs(vr::dopplerDelay(30, 30, 60, 1) - 30 / 343.f) < 1e-6f && std::fabs(vr::dopplerDelay(500, 30, 60, 1) - 45 / 343.f) < 1e-5f, "87 ms at 30 m, 131 ms for radio");
	}
	std::printf("jumps and transmission ends:\n");
	{
		vr::DopplerVoice v; vr::MotionSample m; m.pos[0] = 40; m.epoch = 1; m.time = 1; std::vector< float > out;
		for (int b = 0; b < 100; ++b) { if (b == 50) { m.pos[0] = 3; m.epoch = 2; m.time = 2; } float pcm[kBlock]; for (int i = 0; i < kBlock; ++i) pcm[i] = float(0.5 * std::sin(2 * kPi * 300 * (b * kBlock + i) / kFs)); v.process(pcm, kBlock, 1, 48000, m, normal); out.insert(out.end(), pcm, pcm + kBlock); }
		check(maxStep(out, 9600) < 0.5f * 2 * kPi * 300 / kFs * 1.3f, "teleport: no click");
	}
	{ // whatever goes in must come out, unchanged, through the tail
		vr::DopplerVoice v; vr::MotionSample m; m.pos[0] = 200; m.epoch = m.time = 1; std::mt19937 rng(2); double in = 0, out = 0; int tail = 0;
		for (int b = 0; b < 30; ++b) { float pcm[kBlock]; for (int i = 0; i < kBlock; ++i) { pcm[i] = float(0.3 * std::sin(2 * kPi * 500 * (b * kBlock + i) / kFs)); in += pcm[i] * pcm[i]; } v.process(pcm, kBlock, 1, 48000, m, normal); for (float x : pcm) out += x * x; }
		while (v.hasTail() && tail < 100) { float pcm[kBlock]; v.processTail(pcm, kBlock); ++tail; for (float x : pcm) out += x * x; }
		char t[96]; std::snprintf(t, sizeof t, "tail of a far voice: %d ms, energy kept %.4f", tail * 10, out / in); check(tail == 14 && std::fabs(out / in - 1) < 0.002, t);
	}
	{ // the probe recovers gain and ear delay, with somebody else talking too
		std::mt19937 rng(3); std::normal_distribution< float > nd(0, 0.1f); vr::MixProbe p; std::vector< float > v(kBlock + 20), mix(kBlock * 2);
		float lp = 0; for (int b = 0; b < 50; ++b) {
			for (int i = 0; i < 20; ++i) v[i] = v[kBlock + i];
			for (int i = 20; i < kBlock + 20; ++i) v[i] = lp += 0.3f * (nd(rng) - lp);
			for (int i = 0; i < kBlock; ++i) { mix[2 * i] = 0.8f * v[i + 17] + 0.1f * nd(rng); mix[2 * i + 1] = 0.25f * v[i + 3] + 0.1f * nd(rng); }
			p.observe(v.data(), 1, mix.data(), 2, kBlock, 48000);
		}
		std::fill(mix.begin(), mix.end(), 0.f); p.add(v.data(), 1, mix.data(), 2, kBlock); double e = 0, r = 0;
		for (int i = 0; i < kBlock; ++i) { const double l = 0.8 * v[i + 17], q = 0.25 * v[i + 3]; e += std::pow(mix[2 * i] - l, 2) + std::pow(mix[2 * i + 1] - q, 2); r += l * l + q * q; }
		char t[96]; std::snprintf(t, sizeof t, "tail volume and panning learned from the mix: error %.1f dB", 10 * std::log10(e / r)); check(e / r < 0.01, t);
	}
	std::printf("%s (%d failures)\n", fails ? "FAILED" : "ALL PASSED", fails);
	return fails != 0;
}
