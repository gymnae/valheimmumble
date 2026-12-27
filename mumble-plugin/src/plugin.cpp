// Valheim positional audio + distance radio effect for Mumble (plugin API 1.2, Mumble >= 1.5).
//
// Players run vanilla Valheim. A BepInEx mod on the Valheim *server* streams every player's position
// over TCP; this plugin connects to it, feeds the local player's position to Mumble, and uses the
// other players' positions for the radio effect. Players are matched by name (Mumble name ==
// character name, or an override in the ini that is announced to the other plugins).
//
// Threads:
//   * net thread    – starts and stops one connection thread per configured Valheim server.
//   * connection threads – TCP connection to one server mod, parses its snapshots.
//   * worker thread – Mumble API calls (user names, channel description, settings, name announcements).
//                     API calls from here block, but time out after 800 ms inside Mumble -> no deadlock.
//   * Mumble audio threads – fetchPositionalData (input+output), onAudioSourceFetched (output).
//   * Mumble main thread   – onReceiveData and connection callbacks.

#include "MumblePlugin.h"

#include "Doppler.h"
#include "Hotkey.h"
#include "Protocol.h"
#include "RadioFx.h"
#include "Settings.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#	ifndef NOMINMAX
#		define NOMINMAX
#	endif
#	include <winsock2.h>
#	include <ws2tcpip.h>
using socket_t                       = SOCKET;
static constexpr socket_t kBadSocket = INVALID_SOCKET;
static constexpr int kSendFlags     = 0;
static void closeSocket(socket_t s) { closesocket(s); }
static bool lastErrorIsTimeout() {
	const int e = WSAGetLastError();
	return e == WSAETIMEDOUT || e == WSAEWOULDBLOCK;
}
static void setNonBlocking(socket_t s, bool on) {
	u_long v = on ? 1 : 0;
	ioctlsocket(s, FIONBIO, &v);
}
#else
#	include <cerrno>
#	include <fcntl.h>
#	include <netdb.h>
#	include <netinet/in.h>
#	include <netinet/tcp.h>
#	include <sys/select.h>
#	include <signal.h>
#	include <sys/socket.h>
#	include <sys/time.h>
#	include <unistd.h>
using socket_t                       = int;
static constexpr socket_t kBadSocket = -1;
// A send() on a socket the server closed must not raise SIGPIPE: that would kill Mumble itself.
#	ifdef MSG_NOSIGNAL
static constexpr int kSendFlags = MSG_NOSIGNAL;
#	else
static constexpr int kSendFlags = 0; // macOS: SO_NOSIGPIPE is set on the socket instead
#	endif
static void closeSocket(socket_t s) { close(s); }
static bool lastErrorIsTimeout() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
static void setNonBlocking(socket_t s, bool on) {
	const int flags = fcntl(s, F_GETFL, 0);
	fcntl(s, F_SETFL, on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
}
#endif

using Clock = std::chrono::steady_clock;

namespace {

constexpr auto kSnapshotTimeout  = std::chrono::seconds(3);
constexpr auto kReconnectDelay   = std::chrono::seconds(3);
constexpr auto kMumbleInterval   = std::chrono::seconds(1);
constexpr auto kSettingsInterval = std::chrono::seconds(2);
constexpr auto kAnnounceInterval = std::chrono::seconds(5);
constexpr auto kAskedTimeout     = std::chrono::seconds(10);
constexpr int kConnectTimeoutMs  = 3000;

MumbleAPI g_api;
mumble_plugin_id_t g_id = 0;
bool g_apiValid         = false;

// ---- latest snapshot from each Valheim server (written by its connection thread) ----
struct PlayerTrack : vr::PlayerPose {
	float slowPos[3] = {}; // position low-passed over kVelocityTau; its lag gives the velocity
	float vel[3]     = {}; // m/s
	uint64_t epoch   = 0;  // changes when the player jumps instead of moving
};
constexpr float kVelocityTau = 0.5f;

struct SnapshotState {
	std::string context;
	vr::RadioConfig radio;
	std::unordered_map< std::string, PlayerTrack > players; // key: normalized character name
	Clock::time_point time;
	bool valid = false;
	// The name we were found under in the last snapshot (empty: not on this server), and since when.
	// Kept while the connection is down, so a reconnect doesn't look like us joining again.
	std::string selfName;
	Clock::time_point selfSince;
};
struct Connection {
	explicit Connection(const vr::Endpoint &e) : ep(e) {}
	const vr::Endpoint ep;
	std::atomic< bool > stop{ false }, done{ false };
	std::thread thread;
	SnapshotState snap; // guarded by g_snapMtx
};
std::mutex g_snapMtx;                                      // may be held while taking g_idMtx, never the reverse
std::vector< std::shared_ptr< Connection > > g_connections; // guarded by g_snapMtx

// ---- identities and settings (written by worker / main thread) ----
struct MyName {
	std::string key; // normalized
	std::string display;
};
struct Identity {
	// The names to look for ourselves under, best first: the one from the ini, then the Mumble name. A player's
	// character may be called differently from one game to the next.
	std::vector< MyName > myNames;
	std::unordered_map< mumble_userid_t, std::string > mumbleNames; // normalized Mumble names
	std::unordered_map< mumble_userid_t, std::string > announced;   // normalized announced character names
	vr::RadioOverrides overrides;
	vr::Hotkey toggleRadio;
	std::vector< vr::Endpoint > endpoints; // effective servers
};
std::mutex g_idMtx;
Identity g_ident;

// ---- Mumble positional-audio settings (written by worker) ----
struct PaSettings {
	bool valid        = false;
	float minDistance = 1.f;
	float maxDistance = 15.f;
	float minVolume   = 1.f;
};
std::mutex g_paMtx;
PaSettings g_pa;

// ---- audio-thread-only state ----
std::unordered_map< mumble_userid_t, vr::RadioVoice > g_voices;

// With positional audio, Mumble delays one ear by up to INTERAURAL_DELAY samples and reads that far
// past the block it hands us (AudioOutput::mix). Its buffer always holds that many extra valid samples
// (AudioOutputSpeech::prepareSampleBuffer), which it then shifts to the front of the next block. So we
// process them too, in place, and skip them next time - otherwise each ear gets a sliver of raw voice
// spliced in every block, which sounds like a harsh, doubled effect.
constexpr uint32_t kMumbleLookahead = 20; // samples (floats), = Mumble's INTERAURAL_DELAY at 48 kHz
struct Lookahead {
	uint32_t done = 0; // frames at the start of the next block that we already processed
	double last   = -1;
};
std::unordered_map< mumble_userid_t, Lookahead > g_lookahead;
// Doppler: the delayed voice, and what is needed to finish it after Mumble has dropped the speaker.
struct AirVoice {
	vr::DopplerVoice doppler;
	vr::MixProbe probe;
	std::vector< float > block; // the last block (plus lookahead) as handed to Mumble
	bool fetched      = false;  // Mumble played this voice in the current mix
	bool tailStarted  = false;
	uint16_t channels = 1;
	uint32_t rate     = 48000;
	float wet = 0.f, comp = 1.f;
	vr::RadioParams params;
};
static_assert(vr::MixProbe::kOffsets == kMumbleLookahead + 1);
std::unordered_map< mumble_userid_t, AirVoice > g_air;
std::atomic< bool > g_resetVoices{ false };

// ---- strings handed to Mumble from fetchPositionalData (serialized by Mumble's lock) ----
std::string g_ctxOut, g_idOut;

std::atomic< Clock::rep > g_askedAt{ 0 }; // when Mumble last asked for our position

std::atomic< bool > g_stop{ false };
std::thread g_netThread, g_workerThread, g_hotkeyThread;

// ---- the player's radio switch ----
std::atomic< bool > g_radioOn{ true };
std::atomic< int > g_beep{ 0 }; // a beep to play: 1 = switched on, -1 = switched off

double nowSeconds() {
	return std::chrono::duration< double >(Clock::now().time_since_epoch()).count();
}

void logMsg(const std::string &msg) {
	if (g_apiValid) {
		g_api.log(g_id, ("Valheim Radio: " + msg).c_str());
	}
}

// Messages produced on threads that must not call the API are queued and logged by the worker.
std::mutex g_logMtx;
std::vector< std::string > g_logQueue;
void queueLog(std::string msg) {
	std::lock_guard< std::mutex > lock(g_logMtx);
	g_logQueue.push_back(std::move(msg));
}

bool snapFresh(const SnapshotState &snap, Clock::time_point now) {
	return snap.valid && now - snap.time < kSnapshotTimeout;
}

std::string addrLabel(const vr::Endpoint &ep) {
	return ep.host + ":" + std::to_string(ep.port);
}

// The first of our names that is on this server, or null.
template< typename Players > const MyName *findMe(const Players &players, const std::vector< MyName > &names) {
	for (const MyName &n : names) {
		if (players.count(n.key) != 0) {
			return &n;
		}
	}
	return nullptr;
}

std::vector< MyName > myNames() {
	std::lock_guard< std::mutex > lock(g_idMtx);
	return g_ident.myNames;
}

// The server the local player is on, or null. A server that lost our connection may list us for a
// while after we joined another one, so the server we appeared on last wins. Caller holds g_snapMtx.
const Connection *activeConnection(Clock::time_point now, const std::vector< MyName > &names) {
	const Connection *best = nullptr;
	for (const auto &c : g_connections) {
		if (snapFresh(c->snap, now) && findMe(c->snap.players, names)
			&& (!best || c->snap.selfSince > best->snap.selfSince)) {
			best = c.get();
		}
	}
	return best;
}

// Mirrors AudioOutput::calcGain()'s distance term so we can undo it for radio voices.
float mumbleAttenuation(float d, const PaSettings &s) {
	if (d < 0.01f || s.minVolume > 0.99f || d < s.minDistance) {
		return 1.f;
	}
	if (d >= s.maxDistance) {
		return s.minVolume;
	}
	const float mvol = std::max(s.minVolume, 0.005f);
	const float drel = (d - s.minDistance) / (s.maxDistance - s.minDistance);
	return std::pow(10.f, std::log10(mvol) * drel);
}

// The volume we want a voice to have at distance d (used with KeepVolume): full volume up to Mumble's
// Minimum Distance, then a gentle fade (linear in dB) down to RadioVolume at the radio start distance,
// and RadioVolume from there on, however far away. Mumble's own fade is divided out (see comp below),
// so this curve applies whatever the listener's Maximum Distance / Minimum Volume are.
float desiredGain(float d, const vr::RadioConfig &cfg, const PaSettings &s) {
	const float nearDist = std::max(s.minDistance, 0.f);
	const float vol  = std::max(cfg.radioVolume, 0.005f);
	if (d <= nearDist) {
		return 1.f;
	}
	if (d >= cfg.start || cfg.start <= nearDist) {
		return vol;
	}
	return std::pow(10.f, std::log10(vol) * (d - nearDist) / (cfg.start - nearDist));
}

// ================================================================================================
// Network thread
// ================================================================================================

std::string addrToString(const addrinfo *ai) {
	char host[64] = "?";
	getnameinfo(ai->ai_addr, static_cast< socklen_t >(ai->ai_addrlen), host, sizeof(host), nullptr, 0, NI_NUMERICHOST);
	return ai->ai_family == AF_INET6 ? std::string("[") + host + "]" : std::string(host);
}

// Tries every address the host resolves to (IPv6 and IPv4), starting with the one at index
// `rotate` (modulo the count). `used` gets the address that worked; `detail` lists each
// address's outcome for the log when none did.
socket_t connectTcp(const vr::Endpoint &ep, size_t rotate, const std::atomic< bool > &stop, std::string &used,
					std::string &detail) {
	used.clear();
	detail.clear();
	addrinfo hints{};
	hints.ai_family   = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	addrinfo *res     = nullptr;
	const std::string port = std::to_string(ep.port);
	if (getaddrinfo(ep.host.c_str(), port.c_str(), &hints, &res) != 0 || !res) {
		detail = "cannot resolve host name";
		return kBadSocket;
	}
	std::vector< addrinfo * > addrs;
	for (addrinfo *ai = res; ai; ai = ai->ai_next) {
		addrs.push_back(ai);
	}
	socket_t result = kBadSocket;
	for (size_t i = 0; i < addrs.size() && result == kBadSocket && !stop.load(); ++i) {
		addrinfo *ai = addrs[(rotate + i) % addrs.size()];
		const std::string name = addrToString(ai);
		socket_t s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (s == kBadSocket) {
			detail += (detail.empty() ? "" : ", ") + name + " unsupported";
			continue;
		}
		setNonBlocking(s, true);
		connect(s, ai->ai_addr, static_cast< int >(ai->ai_addrlen));
		fd_set wfds;
		FD_ZERO(&wfds);
		FD_SET(s, &wfds);
		timeval tv{ kConnectTimeoutMs / 1000, (kConnectTimeoutMs % 1000) * 1000 };
		int err         = -1;
		socklen_t errLen = sizeof(err);
		const int ready = select(static_cast< int >(s) + 1, nullptr, &wfds, nullptr, &tv);
		if (ready == 1 && getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast< char * >(&err), &errLen) == 0 && err == 0) {
			setNonBlocking(s, false);
			result = s;
			used   = name;
		} else {
			closeSocket(s);
			detail += (detail.empty() ? "" : ", ") + name + (ready == 1 ? " refused" : " timed out");
		}
	}
	freeaddrinfo(res);
	if (result != kBadSocket) {
		int one = 1;
		setsockopt(result, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast< const char * >(&one), sizeof(one));
#ifdef _WIN32
		DWORD tv = 250;
		setsockopt(result, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast< const char * >(&tv), sizeof(tv));
#else
		timeval tv{ 0, 250000 };
		setsockopt(result, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#	ifdef SO_NOSIGPIPE
		setsockopt(result, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#	endif
#endif
	}
	return result;
}

bool sendAll(socket_t s, const std::vector< uint8_t > &data) {
	size_t off = 0;
	while (off < data.size()) {
		const int n = static_cast< int >(
			send(s, reinterpret_cast< const char * >(data.data() + off), static_cast< int >(data.size() - off), kSendFlags));
		if (n <= 0) {
			return false;
		}
		off += static_cast< size_t >(n);
	}
	return true;
}

// Carries a player's velocity over from the previous snapshot, `dt` seconds ago.
void trackMotion(PlayerTrack &p, const PlayerTrack *prev, float dt) {
	static std::atomic< uint64_t > epochs{ 0 };
	bool jumped = !prev;
	if (prev) {
		const float dx = p.pos[0] - prev->pos[0], dy = p.pos[1] - prev->pos[1], dz = p.pos[2] - prev->pos[2];
		jumped = std::sqrt(dx * dx + dy * dy + dz * dz) > std::max(15.f, 120.f * dt); // teleport, respawn
	}
	if (jumped) {
		p.epoch = ++epochs;
		std::memcpy(p.slowPos, p.pos, sizeof(p.slowPos));
		return;
	}
	p.epoch       = prev->epoch;
	const float e = std::exp(-dt / kVelocityTau);
	// How far slowPos trails behind at 1 m/s. (Deriving the velocity from that, not from two positions,
	// keeps it sane when delayed snapshots arrive back to back.)
	const float lag = dt > 1e-3f ? dt * e / (1.f - e) : kVelocityTau;
	for (int i = 0; i < 3; ++i) {
		p.slowPos[i] = p.pos[i] + (prev->slowPos[i] - p.pos[i]) * e;
		p.vel[i]     = dt < 1.f ? (p.pos[i] - p.slowPos[i]) / lag : 0.f;
	}
}

void storeSnapshot(SnapshotState &state, vr::Snapshot &&snap) {
	std::unordered_map< std::string, PlayerTrack > players;
	for (auto &p : snap.players) {
		static_cast< vr::PlayerPose & >(players[vr::normalizeName(p.name)]) = p.pose;
	}
	const std::vector< MyName > names = myNames();
	const MyName *found               = findMe(players, names);
	const std::string me              = found ? found->key : "";
	std::lock_guard< std::mutex > lock(g_snapMtx);
	const auto now = Clock::now();
	const float dt = std::chrono::duration< float >(now - state.time).count();
	for (auto &entry : players) {
		const auto prev = state.players.find(entry.first);
		trackMotion(entry.second, prev == state.players.end() ? nullptr : &prev->second, dt);
	}
	state.context = std::move(snap.context);
	state.radio   = snap.radio;
	state.players = std::move(players);
	state.time    = now;
	state.valid   = true;
	if (me != state.selfName) {
		state.selfName  = me;
		state.selfSince = state.time;
	}
}

// Keeps one server connected until conn.stop is set.
void connectionLoop(Connection &conn) {
	const vr::Endpoint &current = conn.ep;
	socket_t s = kBadSocket;
	std::vector< uint8_t > rx;
	auto nextAttempt = Clock::now();
	std::string lastError;
	std::string usedAddr;
	size_t rotate = 0; // which resolved address to try first
	bool gotData = false;
	uint8_t buf[8192];

	auto disconnect = [&](const std::string &why) {
		if (s != kBadSocket) {
			closeSocket(s);
			s = kBadSocket;
			queueLog("disconnected from " + addrLabel(current) + " via " + usedAddr + " (" + why + ")");
		}
		std::lock_guard< std::mutex > lock(g_snapMtx);
		conn.snap.valid = false;
	};

	while (!conn.stop.load()) {
		if (s == kBadSocket) {
			if (Clock::now() < nextAttempt) {
				std::this_thread::sleep_for(std::chrono::milliseconds(200));
				continue;
			}
			nextAttempt = Clock::now() + kReconnectDelay;
			std::string detail;
			s = connectTcp(current, rotate, conn.stop, usedAddr, detail);
			if (s != kBadSocket && !sendAll(s, vr::makeHello(current.key))) {
				closeSocket(s);
				s      = kBadSocket;
				detail = usedAddr + " closed the connection";
				++rotate;
			}
			if (s == kBadSocket) {
				const std::string err = "cannot reach Valheim server at " + addrLabel(current) + " (" + detail + ")";
				if (err != lastError && !conn.stop.load()) {
					queueLog(err + " (retrying)");
					lastError = err;
				}
				continue;
			}
			lastError.clear();
			rx.clear();
			gotData = false;
			queueLog("connected to Valheim server " + addrLabel(current) + " via " + usedAddr);
		}

		const int n = static_cast< int >(recv(s, reinterpret_cast< char * >(buf), sizeof(buf), 0));
		if (n == 0) {
			if (!gotData) {
				// Closed before the first snapshot: a wrong key, or something other than the mod
				// accepted the connection (e.g. a Docker/router proxy on IPv6 with nothing behind it).
				// Start with the host's next address next time.
				++rotate;
				disconnect("closed before any data - wrong key, or nothing behind this address/port?");
			} else {
				disconnect("server closed the connection");
			}
			continue;
		}
		if (n < 0) {
			if (!lastErrorIsTimeout()) {
				disconnect("network error");
			}
			continue;
		}
		gotData = true;
		rx.insert(rx.end(), buf, buf + n);
		size_t off = 0;
		while (rx.size() - off >= 4) {
			uint32_t len;
			std::memcpy(&len, rx.data() + off, 4);
			if (len > vr::kMaxFrame) {
				off = rx.size();
				disconnect("protocol error");
				break;
			}
			if (rx.size() - off - 4 < len) {
				break;
			}
			vr::Snapshot snap;
			if (vr::parseSnapshot(rx.data() + off + 4, len, snap)) {
				storeSnapshot(conn.snap, std::move(snap));
			}
			off += 4 + len;
		}
		rx.erase(rx.begin(), rx.begin() + static_cast< std::ptrdiff_t >(std::min(off, rx.size())));
	}
	if (s != kBadSocket && !g_stop.load()) {
		disconnect("server address changed");
	} else if (s != kBadSocket) {
		closeSocket(s);
	}
	conn.done = true;
}

// Matches the running connections to the configured servers.
void netLoop() {
	std::vector< std::shared_ptr< Connection > > active, retired;
	std::vector< vr::Endpoint > current;
	while (!g_stop.load()) {
		std::vector< vr::Endpoint > want;
		{
			std::lock_guard< std::mutex > lock(g_idMtx);
			want = g_ident.endpoints;
		}
		if (want != current) {
			current = want;
			std::vector< std::shared_ptr< Connection > > next;
			for (const vr::Endpoint &ep : want) {
				auto it = std::find_if(active.begin(), active.end(), [&](const auto &c) { return c && c->ep == ep; });
				if (it != active.end()) {
					next.push_back(std::move(*it)); // unchanged: keep it connected
				} else {
					next.push_back(std::make_shared< Connection >(ep));
				}
			}
			for (auto &c : active) {
				if (c) {
					c->stop = true;
					retired.push_back(std::move(c));
				}
			}
			active = std::move(next);
			{
				std::lock_guard< std::mutex > lock(g_snapMtx);
				g_connections = active;
			}
			for (auto &c : active) {
				if (!c->thread.joinable()) {
					c->thread = std::thread([conn = c.get()] { connectionLoop(*conn); });
				}
			}
		}
		// A retired connection may still be busy connecting: don't hold up the others for it.
		for (auto it = retired.begin(); it != retired.end();) {
			if ((*it)->done.load()) {
				(*it)->thread.join();
				it = retired.erase(it);
			} else {
				++it;
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	{
		std::lock_guard< std::mutex > lock(g_snapMtx);
		g_connections.clear();
	}
	retired.insert(retired.end(), active.begin(), active.end());
	for (auto &c : retired) {
		c->stop = true;
	}
	for (auto &c : retired) {
		c->thread.join();
	}
}

// ================================================================================================
// Worker thread (all Mumble API calls)
// ================================================================================================

std::string takeString(const char *s) {
	std::string out = s ? s : "";
	if (s) {
		g_api.freeMemory(g_id, s);
	}
	return out;
}

std::string apiUserName(mumble_connection_t conn, mumble_userid_t uid) {
	const char *name = nullptr;
	if (g_api.getUserName(g_id, conn, uid, &name) != MUMBLE_STATUS_OK) {
		return {};
	}
	return takeString(name);
}

// Looks for tags in a channel's description. `status` describes what was found, for the log.
std::vector< vr::Endpoint > apiChannelTags(mumble_connection_t conn, mumble_channelid_t channel, std::string &status) {
	std::string name;
	const char *n = nullptr;
	if (g_api.getChannelName(g_id, conn, channel, &n) == MUMBLE_STATUS_OK) {
		name = takeString(n);
	}
	const std::string label = channel == 0 ? "root channel \"" + name + "\"" : "channel \"" + name + "\"";
	const char *desc = nullptr;
	if (g_api.getChannelDescription(g_id, conn, channel, &desc) != MUMBLE_STATUS_OK) {
		status = label + ": description not available";
		return {};
	}
	const std::string text = takeString(desc);
	auto tags              = vr::findChannelTags(text);
	if (text.empty()) {
		status = label + ": description empty or not downloaded yet";
	} else if (tags.empty()) {
		status = label + ": description has no valid valheim-radio= tag";
	}
	return tags;
}

void refreshPaSettings() {
	auto get = [](mumble_settings_key_t key, float &out) {
		double v = 0;
		if (g_api.getMumbleSetting_double(g_id, key, &v) != MUMBLE_STATUS_OK) {
			return false;
		}
		out = static_cast< float >(v);
		return true;
	};
	PaSettings s;
	s.valid = get(MUMBLE_SK_AUDIO_OUTPUT_PA_MINIMUM_DISTANCE, s.minDistance)
			  && get(MUMBLE_SK_AUDIO_OUTPUT_PA_MAXIMUM_DISTANCE, s.maxDistance)
			  && get(MUMBLE_SK_AUDIO_OUTPUT_PA_MINIMUM_VOLUME, s.minVolume) && s.maxDistance > s.minDistance;
	if (s.valid) {
		std::lock_guard< std::mutex > lock(g_paMtx);
		g_pa = s;
	}
}

// Logs Mumble's positional-audio settings whenever they (or the radio config) change, with a warning
// if they keep far voices from being heard as radio.
void checkPaSettings(const vr::RadioOverrides &overrides) {
	static std::string last;
	PaSettings pa;
	{
		std::lock_guard< std::mutex > lock(g_paMtx);
		pa = g_pa;
	}
	vr::RadioConfig cfg;
	{
		const std::vector< MyName > names = myNames();
		const auto now                    = Clock::now();
		std::lock_guard< std::mutex > lock(g_snapMtx);
		const Connection *server = activeConnection(now, names);
		if (!server && g_connections.size() == 1 && snapFresh(g_connections[0]->snap, now)) {
			server = g_connections[0].get(); // the only server: no need to wait until we're in the game
		}
		if (!server) {
			return;
		}
		cfg = server->snap.radio;
	}
	overrides.applyTo(cfg);
	if (!pa.valid || !cfg.enabled) {
		return;
	}
	char buf[512];
	std::snprintf(buf, sizeof(buf),
				  "Mumble positional audio: minimum distance %.1f m, maximum distance %.1f m, minimum volume %.0f%%; "
				  "radio from %.0f m (full at %.0f m) at %.0f%% volume%s",
				  pa.minDistance, pa.maxDistance, pa.minVolume * 100.f, cfg.start, cfg.full, cfg.radioVolume * 100.f,
				  cfg.keepVolume ? ", volume curve set by the plugin" : ", Mumble's volume curve (KeepVolume off)");
	std::string msg = buf;
	if (cfg.keepVolume && pa.minVolume < 0.02f) {
		msg += ". WARNING: Minimum Volume is 0 - Mumble mutes voices beyond the maximum distance, so they can't "
			   "become radio. Set Minimum Volume to 30% or more.";
	} else if (cfg.keepVolume && cfg.radioVolume / std::max(pa.minVolume, 1e-3f) > std::max(cfg.maxBoost, 1.f)) {
		std::snprintf(buf, sizeof(buf),
					  ". WARNING: Minimum Volume is too low for the radio volume (needs %.1fx boost, MaxBoost is %.1f) - "
					  "far voices will be quieter. Raise Minimum Volume.",
					  cfg.radioVolume / std::max(pa.minVolume, 1e-3f), cfg.maxBoost);
		msg += buf;
	}
	if (msg != last) {
		last = msg;
		logMsg(msg);
	}
}

// Warns if two servers use the same context: Mumble would then place players on different servers in
// one world. Happens when a server's config file is copied to another server.
void checkContexts() {
	static std::string last;
	std::string msg;
	{
		std::lock_guard< std::mutex > lock(g_snapMtx);
		const auto now = Clock::now();
		for (size_t i = 0; i < g_connections.size(); ++i) {
			for (size_t j = i + 1; j < g_connections.size() && msg.empty(); ++j) {
				const Connection &a = *g_connections[i], &b = *g_connections[j];
				if (snapFresh(a.snap, now) && snapFresh(b.snap, now) && a.snap.context == b.snap.context) {
					msg = "WARNING: the Valheim servers " + addrLabel(a.ep) + " and " + addrLabel(b.ep)
						  + " use the same Context. Clear \"Context\" in one server mod's config and restart that "
							"server, or players on different servers hear each other in 3D";
				}
			}
		}
	}
	if (!msg.empty() && msg != last) {
		last = msg;
		logMsg(msg);
	}
}

struct MumbleView {
	bool connected = false;
	mumble_connection_t conn{};
	mumble_userid_t self{};
	std::string selfName;
	std::vector< mumble_userid_t > others;
	std::unordered_map< mumble_userid_t, std::string > names;
	std::vector< vr::Endpoint > tags;
	std::string tagStatus; // why no tag was found
};

MumbleView readMumble() {
	MumbleView v;
	bool synced = false;
	if (g_api.getActiveServerConnection(g_id, &v.conn) != MUMBLE_STATUS_OK
		|| g_api.isConnectionSynchronized(g_id, v.conn, &synced) != MUMBLE_STATUS_OK || !synced
		|| g_api.getLocalUserID(g_id, v.conn, &v.self) != MUMBLE_STATUS_OK) {
		return v;
	}
	v.connected = true;
	v.selfName  = apiUserName(v.conn, v.self);

	mumble_channelid_t channel;
	if (g_api.getChannelOfUser(g_id, v.conn, v.self, &channel) != MUMBLE_STATUS_OK) {
		return v;
	}
	mumble_userid_t *users = nullptr;
	size_t count           = 0;
	if (g_api.getUsersInChannel(g_id, v.conn, channel, &users, &count) == MUMBLE_STATUS_OK) {
		for (size_t i = 0; i < count; ++i) {
			if (users[i] != v.self) {
				v.others.push_back(users[i]);
			}
		}
		g_api.freeMemory(g_id, users);
	}
	for (mumble_userid_t uid : v.others) {
		v.names[uid] = vr::normalizeName(apiUserName(v.conn, uid));
	}
	std::string status;
	v.tags = apiChannelTags(v.conn, channel, status);
	v.tagStatus = status;
	if (v.tags.empty() && channel != 0) {
		v.tags = apiChannelTags(v.conn, 0, status); // root channel
		v.tagStatus += "; " + status;
	}
	return v;
}

void workerLoop() {
	vr::SettingsFile file;
	vr::LocalSettings local;
	auto nextMumble = Clock::now(), nextSettings = Clock::now(), nextAnnounce = Clock::now();
	std::set< std::string > lastThere, named; // who is in the game while we aren't; whom we have told about
	auto thereSince = Clock::now(), foundSince = Clock::now();
	bool notAsked = false; // told that Mumble doesn't want our position
	std::string announcedName;
	std::string linkedTo; // address of the server we were last found on, empty if none
	std::string lastNoServer;
	MumbleView view;

	while (!g_stop.load()) {
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		const auto now = Clock::now();

		std::vector< std::string > logs;
		{
			std::lock_guard< std::mutex > lock(g_logMtx);
			logs.swap(g_logQueue);
		}
		for (const auto &m : logs) {
			logMsg(m);
		}

		bool settingsChanged = false;
		if (now >= nextSettings) {
			nextSettings = now + kSettingsInterval;
			refreshPaSettings();
			settingsChanged = file.poll(local);
			checkPaSettings(local.radio);
			if (settingsChanged && !local.badHotkey.empty()) {
				logMsg("unknown key \"" + local.badHotkey + "\" for toggleRadio in valheim_radio.ini, e.g. use F8 or Ctrl+Shift+R");
			}
			checkContexts();
		}
		if (now >= nextMumble || settingsChanged) {
			nextMumble = now + kMumbleInterval;
			view       = readMumble();

			std::vector< MyName > names;
			auto addName = [&](const std::string &name) {
				const std::string key = vr::normalizeName(name);
				if (!key.empty() && std::none_of(names.begin(), names.end(), [&](const MyName &n) { return n.key == key; })) {
					names.push_back({ key, name });
				}
			};
			for (const std::string &name : local.characterNames) {
				addName(name);
			}
			addName(view.selfName);
			std::vector< vr::Endpoint > servers;
			if (!local.servers.empty()) {
				servers = local.servers;
			} else if (view.connected) {
				servers = view.tags;
			}
			// Say why we're not connecting, instead of staying silent.
			std::string noServer;
			if (view.connected && servers.empty()) {
				noServer = "no Valheim server address found (" + view.tagStatus
						   + "). Mumble only sends channel descriptions longer than about 128 bytes (HTML "
							 "included) once you open them: keep the description short, open it once, or set "
							 "the address in valheim_radio.ini";
			}
			if (noServer != lastNoServer) {
				if (!noServer.empty()) {
					queueLog(noServer);
				}
				lastNoServer = noServer;
			}
			std::lock_guard< std::mutex > lock(g_idMtx);
			if (servers != g_ident.endpoints && !servers.empty()) {
				std::string list;
				for (const vr::Endpoint &ep : servers) {
					list += (list.empty() ? "" : ", ") + addrLabel(ep);
				}
				queueLog((servers.size() == 1 ? "using Valheim server " : "using whichever Valheim server you are on: ")
						 + list + (!local.servers.empty() ? " (from valheim_radio.ini)" : " (from channel description)"));
			}
			g_ident.endpoints     = std::move(servers);
			g_ident.myNames       = std::move(names);
			g_ident.mumbleNames   = view.names;
			g_ident.overrides     = local.radio;
			g_ident.toggleRadio   = local.toggleRadio;
			if (!view.connected) {
				g_ident.announced.clear();
			}
		}

		const std::vector< MyName > names = myNames();
		std::string server, me;
		std::set< std::string > there; // everybody in the game, if we aren't
		bool several = false;
		{
			std::lock_guard< std::mutex > lock(g_snapMtx);
			several = g_connections.size() > 1;
			if (const Connection *c = activeConnection(now, names)) {
				server = addrLabel(c->ep);
				me     = findMe(c->snap.players, names)->display;
			} else {
				for (const auto &conn : g_connections) {
					if (snapFresh(conn->snap, now)) {
						for (const auto &p : conn->snap.players) {
							there.insert(p.first);
						}
					}
				}
			}
		}
		// Tell the others our name if it differs from our Mumble name: the one we are in the game with, else our first.
		// At once when it changes, because until then they look for the old one.
		if (view.connected && !local.characterNames.empty() && !names.empty() && !view.others.empty()) {
			const std::string &mine = me.empty() ? names[0].display : me;
			if (mine != announcedName || now >= nextAnnounce) {
				announcedName  = mine;
				nextAnnounce   = now + kAnnounceInterval;
				const auto msg = vr::makeNameAnnouncement(mine);
				g_api.sendData(g_id, view.conn, view.others.data(), view.others.size(), msg.data(), msg.size(),
							   vr::kNameDataID);
			}
		}
		if (server != linkedTo) {
			logMsg(!server.empty() ? "found you (\"" + me + "\") in the game" + (several ? " on " + server : "")
								   : "you are not in the game any more");
			linkedTo   = server;
			foundSince = now;
			notAsked   = false;
			named.clear();
		}

		// Without this, a wrong name looks like a working connection on which nothing happens. Wait until the
		// names have settled, and speak up again only when somebody new is there.
		if (there != lastThere) {
			lastThere  = there;
			thereSince = now;
		}
		if (!names.empty() && now - thereSince > std::chrono::seconds(3)
			&& !std::includes(named.begin(), named.end(), there.begin(), there.end())) {
			named.insert(there.begin(), there.end());
			std::string mine, others;
			for (const MyName &n : names) {
				mine += (mine.empty() ? "\"" : " or \"") + n.display + "\"";
			}
			for (const std::string &n : there) {
				others += (others.empty() ? "\"" : ", \"") + n + "\"";
			}
			logMsg("nobody in the game is called " + mine + ". There are: " + others
				   + ". If you are one of them, set that name in valheim_radio.ini");
		}

		// Mumble asks about every second while no plugin is linked, and all the time once we are.
		if (!server.empty() && !notAsked && now - foundSince > kAskedTimeout
			&& now.time_since_epoch().count() - g_askedAt.load() > Clock::duration(kAskedTimeout).count()) {
			notAsked = true;
			logMsg("WARNING: Mumble doesn't ask for your position, so there is no direction. In Settings > Plugins, turn on "
				   "\"Link to Game and transmit position\", tick \"Positional audio\" for Valheim and untick it for the "
				   "other plugins, such as Link");
		}
	}
}

// ================================================================================================
// Hotkey
// ================================================================================================

// While Mumble has focus, a press is seen twice: by us and as Mumble's key event. Only the first counts.
enum class KeySource { Keyboard, MumbleEvent };
void toggleRadio(KeySource source) {
	static std::mutex mtx;
	static KeySource lastSource;
	static Clock::time_point last;
	const auto now = Clock::now();
	std::lock_guard< std::mutex > lock(mtx);
	if (source != lastSource && last != Clock::time_point() && now - last < std::chrono::milliseconds(400)) {
		return;
	}
	lastSource    = source;
	last          = now;
	const bool on = !g_radioOn.load();
	g_radioOn     = on;
	g_beep        = on ? 1 : -1;
	queueLog(on ? "radio switched on" : "radio switched off - you only hear players nearby");
}

void hotkeyLoop() {
#ifndef _WIN32
	// Writing to an X server that is gone must not kill Mumble.
	sigset_t pipe;
	sigemptyset(&pipe);
	sigaddset(&pipe, SIGPIPE);
	pthread_sigmask(SIG_BLOCK, &pipe, nullptr);
#endif
	std::unique_ptr< vr::KeyState > keys; // not created, and the keyboard never read, without a hotkey
	vr::Hotkey current;
	bool warned  = false;
	bool wasDown = true; // a key already held when we start doesn't count
	while (!g_stop) {
		vr::Hotkey wanted;
		{
			std::lock_guard< std::mutex > lock(g_idMtx);
			wanted = g_ident.toggleRadio;
		}
		if (wanted != current) {
			current = wanted;
			wasDown = true;
		}
		if (!current) {
			keys.reset();
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			continue;
		}
		if (!keys) {
			keys = std::make_unique< vr::KeyState >();
		}
		const std::optional< bool > state = keys->down(current);
		if (!state && !warned) {
			warned = true;
			queueLog("can't see the keyboard (no X11 or XWayland?), so the radio hotkey only works while Mumble has focus");
		}
		const bool down = state.value_or(false);
		if (down && !wasDown) {
			toggleRadio(KeySource::Keyboard);
		}
		wasDown = down;
		std::this_thread::sleep_for(std::chrono::milliseconds(30));
	}
}

// Audio thread: mixes the pending beep into the output. Returns whether it changed anything.
bool mixBeep(float *mix, uint32_t frames, uint16_t channels, uint32_t rate) {
	static uint32_t left = 0, total = 1;
	static float freq = 0.f, phase = 0.f;
	if (const int beep = g_beep.exchange(0)) {
		left = total = std::max(1u, rate / 8);
		freq         = beep > 0 ? 1040.f : 520.f;
		phase        = 0.f;
	}
	if (left == 0 || rate == 0) {
		return false;
	}
	const float edge = static_cast< float >(rate) * 0.01f; // 10 ms fade in and out
	for (uint32_t i = 0; i < frames && left > 0; ++i, --left) {
		const float env = std::min({ 1.f, static_cast< float >(total - left) / edge, static_cast< float >(left) / edge });
		phase += 6.2831853f * freq / static_cast< float >(rate);
		for (uint16_t c = 0; c < channels; ++c) {
			mix[i * channels + c] += 0.08f * env * std::sin(phase);
		}
	}
	return true;
}

// Looks up the local player's pose; returns the snapshot of the server they're on, or null.
// Caller holds g_snapMtx.
const SnapshotState *findSelf(Clock::time_point now, PlayerTrack &out, std::string *name = nullptr) {
	const std::vector< MyName > names = myNames();
	const Connection *c               = activeConnection(now, names);
	if (!c) {
		return nullptr;
	}
	const MyName *me = findMe(c->snap.players, names);
	out              = c->snap.players.at(me->key);
	if (name) {
		*name = me->display;
	}
	return &c->snap;
}

// Audio thread: once per speaker, after ~3 s of talking, logs how much audio Mumble hands us per second
// of real time. 1.0x is expected; 2.0x means each piece of audio is processed twice (e.g. two copies
// of the plugin, or Mumble calling us twice), which doubles the radio effect.
void measureAudioRate(mumble_userid_t uid, const std::string &name, uint32_t frames, uint16_t channels,
					  uint32_t rate) {
	struct Meter {
		double last = -1, talkTime = 0, frames = 0;
		bool done   = false;
	};
	static std::unordered_map< mumble_userid_t, Meter > meters;
	Meter &m = meters[uid];
	if (m.done || rate == 0) {
		return;
	}
	const double now = nowSeconds();
	if (m.last >= 0 && now - m.last < 0.1) { // continuous speech only
		m.talkTime += now - m.last;
		m.frames += frames;
	}
	m.last = now;
	if (m.talkTime >= 3.0) {
		m.done = true;
		char buf[200];
		const double ratio = m.frames / (m.talkTime * rate);
		std::snprintf(buf, sizeof(buf), "audio from \"%s\": %.2fx real time, %u channel(s), %u Hz%s", name.c_str(),
					  ratio, static_cast< unsigned >(channels), static_cast< unsigned >(rate),
					  ratio > 1.5 ? " - WARNING: audio is processed more than once (two copies of the plugin "
									"installed?), the radio effect is doubled"
								  : "");
		queueLog(buf);
	}
}

// Audio thread: logs (via the worker) when a speaker's state changes, so a missing radio effect can be
// traced to name matching or distance.
void reportSpeaker(mumble_userid_t uid, const std::string &name, bool matched, float distance,
				   const vr::RadioConfig &cfg) {
	static std::unordered_map< mumble_userid_t, int > states; // 1 unmatched, 2 direct, 3 radio
	int &st = states[uid];
	int next;
	if (!matched) {
		next = 1;
	} else if (distance > cfg.start) {
		next = 3;
	} else if (st == 3 && distance > cfg.start - 3.f) {
		next = 3; // hysteresis
	} else {
		next = 2;
	}
	if (next == st) {
		return;
	}
	st = next;
	char buf[96];
	std::snprintf(buf, sizeof(buf), "%.0f m away", distance);
	if (next == 1) {
		queueLog("hearing Mumble user \"" + name + "\" but no game character on your server has that name - no radio effect for "
				 "them (their character name must equal their Mumble name, or they set it in their valheim_radio.ini)");
	} else if (next == 2) {
		queueLog("hearing \"" + name + "\", " + buf + " - direct voice");
	} else {
		queueLog("hearing \"" + name + "\", " + buf + " - radio" + (cfg.enabled ? "" : " (but radio is disabled)"));
	}
}

} // namespace

// ================================================================================================
// Mumble plugin interface
// ================================================================================================

static MumbleStringWrapper wrap(const char *s) {
	MumbleStringWrapper w;
	w.data           = s;
	w.size           = std::strlen(s);
	w.needsReleasing = false;
	return w;
}

mumble_error_t mumble_init(mumble_plugin_id_t id) {
	g_id = id;
#ifdef _WIN32
	WSADATA wsa;
	WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
	g_stop         = false;
	g_netThread    = std::thread(netLoop);
	g_workerThread = std::thread(workerLoop);
	g_hotkeyThread = std::thread(hotkeyLoop);
	logMsg("settings file: " + vr::settingsPath());
	return MUMBLE_STATUS_OK;
}

void mumble_shutdown() {
	g_stop = true;
	if (g_netThread.joinable()) {
		g_netThread.join();
	}
	if (g_workerThread.joinable()) {
		g_workerThread.join();
	}
	if (g_hotkeyThread.joinable()) {
		g_hotkeyThread.join();
	}
#ifdef _WIN32
	WSACleanup();
#endif
}

MumbleStringWrapper mumble_getName() { return wrap("Valheim"); }
MumbleStringWrapper mumble_getAuthor() { return wrap("valheimmumble"); }
MumbleStringWrapper mumble_getDescription() {
	return wrap("Positional audio for Valheim with a vanilla game client (needs the server-side BepInEx mod). "
				"Players beyond a configurable distance sound like they are talking over a radio.");
}
mumble_version_t mumble_getAPIVersion() { return MUMBLE_PLUGIN_API_VERSION; }
mumble_version_t mumble_getVersion() { return { 2, 3, 0 }; }

void mumble_registerAPIFunctions(void *apiStruct) {
	g_api      = MUMBLE_API_CAST(apiStruct);
	g_apiValid = true;
}

void mumble_releaseResource(const void *) {}

uint32_t mumble_getFeatures() { return MUMBLE_FEATURE_POSITIONAL | MUMBLE_FEATURE_AUDIO; }

uint32_t mumble_deactivateFeatures(uint32_t features) { return features; }

// ---- positional data --------------------------------------------------------------------------

uint8_t mumble_initPositionalData(const char *const *, const uint64_t *, size_t) {
	// The game runs vanilla, so we don't look for its process: we're linked whenever the server
	// reports our character.
	g_askedAt = Clock::now().time_since_epoch().count();
	std::lock_guard< std::mutex > lock(g_snapMtx);
	PlayerTrack me;
	return findSelf(Clock::now(), me) ? MUMBLE_PDEC_OK : MUMBLE_PDEC_ERROR_TEMP;
}

bool mumble_fetchPositionalData(float *avatarPos, float *avatarDir, float *avatarAxis, float *cameraPos,
								float *cameraDir, float *cameraAxis, const char **context, const char **identity) {
	g_askedAt = Clock::now().time_since_epoch().count();
	std::lock_guard< std::mutex > lock(g_snapMtx);
	PlayerTrack me;
	const SnapshotState *snap = findSelf(Clock::now(), me, &g_idOut);
	if (!snap) {
		for (float *v : { avatarPos, avatarDir, avatarAxis, cameraPos, cameraDir, cameraAxis }) {
			v[0] = v[1] = v[2] = 0.f;
		}
		g_ctxOut.clear();
		g_idOut.clear();
		*context  = g_ctxOut.c_str();
		*identity = g_idOut.c_str();
		return false;
	}
	// The server doesn't know the camera, so the listener is the character's head, facing its look direction.
	const float up[3] = { 0.f, 1.f, 0.f };
	std::memcpy(avatarPos, me.pos, 12);
	std::memcpy(avatarDir, me.dir, 12);
	std::memcpy(avatarAxis, up, 12);
	std::memcpy(cameraPos, me.pos, 12);
	std::memcpy(cameraDir, me.dir, 12);
	std::memcpy(cameraAxis, up, 12);
	g_ctxOut  = snap->context;
	*context  = g_ctxOut.c_str();
	*identity = g_idOut.c_str();
	return true;
}

void mumble_shutdownPositionalData() {}

MumbleStringWrapper mumble_getPositionalDataContextPrefix() { return wrap("Valheim"); }

// ---- name announcements ------------------------------------------------------------------------

bool mumble_onReceiveData(mumble_connection_t, mumble_userid_t sender, const uint8_t *data, size_t dataLength,
						  const char *dataID) {
	if (!dataID || std::strcmp(dataID, vr::kNameDataID) != 0) {
		return false;
	}
	std::string name;
	if (vr::parseNameAnnouncement(data, dataLength, name)) {
		std::lock_guard< std::mutex > lock(g_idMtx);
		g_ident.announced[sender] = vr::normalizeName(name);
	}
	return true;
}

// Only while Mumble has focus, and only if the user allows it for this plugin. Useful on Wayland, where
// hotkeyLoop() can't see the keyboard while a native Wayland window has focus.
void mumble_onKeyEvent(uint32_t keyCode, bool wasPress) {
	static vr::KeyEvents events; // Mumble's main thread only
	vr::Hotkey hotkey;
	{
		std::lock_guard< std::mutex > lock(g_idMtx);
		hotkey = g_ident.toggleRadio;
	}
	if (events.event(hotkey, keyCode, wasPress)) {
		toggleRadio(KeySource::MumbleEvent);
	}
}

void mumble_onUserRemoved(mumble_connection_t, mumble_userid_t userID) {
	std::lock_guard< std::mutex > lock(g_idMtx);
	g_ident.announced.erase(userID);
}

void mumble_onServerDisconnected(mumble_connection_t) {
	{
		std::lock_guard< std::mutex > lock(g_idMtx);
		g_ident.announced.clear();
		g_ident.mumbleNames.clear();
	}
	g_resetVoices = true;
}

// ---- the radio effect --------------------------------------------------------------------------

bool mumble_onAudioSourceFetched(float *pcm, uint32_t sampleCount, uint16_t channelCount, uint32_t sampleRate,
								 bool isSpeech, mumble_userid_t userID) {
	if (!isSpeech) {
		return false;
	}
	if (g_resetVoices.exchange(false)) {
		g_voices.clear();
		g_lookahead.clear();
		g_air.clear();
	}
	const auto now = Clock::now();

	std::string speakerName, mumbleName; // the announced one first, like our own
	vr::RadioOverrides overrides;
	{
		std::lock_guard< std::mutex > lock(g_idMtx);
		if (auto m = g_ident.mumbleNames.find(userID); m != g_ident.mumbleNames.end()) {
			mumbleName = m->second;
		}
		auto a      = g_ident.announced.find(userID);
		speakerName = a != g_ident.announced.end() ? a->second : mumbleName;
		overrides = g_ident.overrides;
	}

	vr::RadioConfig cfg;
	float wet = 0.f, distance = 0.f;
	bool matched = false;
	vr::MotionSample motion;
	{
		std::lock_guard< std::mutex > lock(g_snapMtx);
		PlayerTrack me;
		const SnapshotState *snap = findSelf(now, me);
		if (!snap) {
			g_lookahead.erase(userID);
			g_air.erase(userID);
			return false;
		}
		cfg = snap->radio;
		overrides.applyTo(cfg);
		auto it = speakerName.empty() ? snap->players.end() : snap->players.find(speakerName);
		if (it == snap->players.end() && !mumbleName.empty()) {
			it = snap->players.find(mumbleName);
			if (it != snap->players.end()) {
				speakerName = mumbleName;
			}
		}
		if (it != snap->players.end()) {
			const float dx = it->second.pos[0] - me.pos[0];
			const float dy = it->second.pos[1] - me.pos[1];
			const float dz = it->second.pos[2] - me.pos[2];
			distance       = std::sqrt(dx * dx + dy * dy + dz * dz);
			wet            = vr::radioAmount(distance, cfg.start, std::max(cfg.full, cfg.start));
			matched        = true;
			for (int i = 0; i < 3; ++i) {
				motion.pos[i] = it->second.pos[i] - me.pos[i];
				motion.vel[i] = it->second.vel[i] - me.vel[i];
			}
			motion.time  = std::chrono::duration< double >(snap->time.time_since_epoch()).count();
			motion.age   = std::chrono::duration< float >(now - snap->time).count();
			motion.epoch = it->second.epoch * 1000003u + me.epoch;
		}
	}
	reportSpeaker(userID, speakerName, matched, distance, cfg);
	measureAudioRate(userID, speakerName.empty() ? "#" + std::to_string(userID) : speakerName, sampleCount,
					 channelCount, sampleRate);
	if (!cfg.enabled) {
		g_lookahead.erase(userID);
		g_air.erase(userID);
		return false;
	}

	// With KeepVolume the plugin owns the distance fade: undo Mumble's attenuation and apply ours.
	float comp        = 1.f;
	bool ownsVolume   = false;
	if (cfg.keepVolume && matched) {
		PaSettings pa;
		{
			std::lock_guard< std::mutex > lock(g_paMtx);
			pa = g_pa;
		}
		if (pa.valid) {
			const float att = mumbleAttenuation(distance, pa);
			comp = std::clamp(desiredGain(distance, cfg, pa) / std::max(att, 1e-4f), 0.f, std::max(cfg.maxBoost, 1.f));
			ownsVolume = std::fabs(comp - 1.f) > 1e-3f;
		}
	}

	// Radio switched off: far voices stay clean and fade to silence where they would have become radio.
	if (wet > 0.f && !g_radioOn) {
		comp *= 1.f - wet;
		wet        = 0.f;
		ownsVolume = true;
	}

	// Which part of the block (plus Mumble's lookahead) still needs processing.
	Lookahead &la         = g_lookahead[userID];
	const double nowSec   = nowSeconds();
	const double frameSec = sampleRate ? static_cast< double >(sampleCount) / sampleRate : 0.01;
	const bool newBuffer  = la.last < 0 || nowSec - la.last > std::max(0.05, 3 * frameSec + 0.02);
	AirVoice *air         = nullptr;
	if (matched && cfg.doppler > 0.f && channelCount <= 2) {
		air = &g_air[userID];
		if (!air->doppler.hasTail() || (newBuffer && !air->tailStarted)) {
			air->doppler.restart();
			air->probe.reset();
		}
	} else {
		g_air.erase(userID);
	}
	if (newBuffer || (air && air->tailStarted)) {
		la.done = 0; // a new buffer: nothing in it has been processed yet
	}
	la.last                  = nowSec;
	const uint32_t ahead     = channelCount ? kMumbleLookahead / channelCount : 0;
	const uint32_t skip      = std::min(la.done, sampleCount);
	const uint32_t todo      = sampleCount + ahead - skip;
	float *const start       = pcm + static_cast< size_t >(skip) * channelCount;

	auto vit = g_voices.find(userID);
	if (!air && !ownsVolume && wet <= 0.f && (vit == g_voices.end() || vit->second.currentWet() < 1e-4f)) {
		// Close by, nothing to change and not fading out of radio mode: leave the audio untouched.
		if (vit != g_voices.end()) {
			vit->second.process(start, todo, channelCount, sampleRate, 0.f, 1.f, nowSec, {});
		}
		la.done = 0;
		return false;
	}

	vr::RadioParams params;
	params.noise   = cfg.noise;
	params.drive   = cfg.drive;
	params.crackle = cfg.crackle;
	params.squelch = cfg.squelch;
	if (!g_radioOn) {
		params.smoothingSec = 0.08f; // a switch, not a change of distance
	}
	if (air) {
		air->doppler.process(start, todo, channelCount, sampleRate, motion, { cfg.doppler, cfg.start, cfg.full });
	}
	g_voices[userID].process(start, todo, channelCount, sampleRate, wet, comp, nowSec, params);
	la.done = ahead;
	if (air) {
		air->block.assign(pcm, pcm + static_cast< size_t >(sampleCount + ahead) * channelCount);
		air->fetched     = true;
		air->tailStarted = false;
		air->channels    = channelCount;
		air->rate        = sampleRate;
		air->wet         = wet;
		air->comp        = comp;
		air->params      = params;
	}
	return true;
}

// Called once per mix, after every voice was fetched, also when nobody talks. Mumble drops a voice as soon
// as its transmission ends; with Doppler its last syllable is still on its way then, so we play the rest.
bool mumble_onAudioOutputAboutToPlay(float *mix, uint32_t frames, uint16_t channels, uint32_t rate) {
	bool modified = false;
	for (auto &entry : g_air) {
		AirVoice &air = entry.second;
		if (air.fetched) {
			air.fetched = false;
			if (rate == air.rate
				&& air.block.size() == static_cast< size_t >(frames) * air.channels + kMumbleLookahead) {
				air.probe.observe(air.block.data(), air.channels, mix, channels, frames, static_cast< float >(rate));
			}
			continue;
		}
		if (!air.doppler.hasTail() || rate != air.rate || air.block.size() < kMumbleLookahead) {
			continue;
		}
		// Same layout as Mumble's buffer: the already processed lookahead of the previous block comes first.
		air.tailStarted = true;
		float lookahead[kMumbleLookahead];
		std::copy(air.block.end() - kMumbleLookahead, air.block.end(), lookahead);
		air.block.resize(static_cast< size_t >(frames) * air.channels + kMumbleLookahead);
		std::copy(lookahead, lookahead + kMumbleLookahead, air.block.begin());
		float *const fresh = air.block.data() + kMumbleLookahead;
		air.doppler.processTail(fresh, frames);
		g_voices[entry.first].process(fresh, frames, air.channels, rate, air.wet, air.comp, nowSeconds(), air.params);
		air.probe.add(air.block.data(), air.channels, mix, channels, frames);
		modified = true;
	}
	return mixBeep(mix, frames, channels, rate) || modified; // after the probes, which must not hear it
}
