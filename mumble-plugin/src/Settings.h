// Client-side settings.
//
// Players normally configure nothing: the server address comes from a tag in the Mumble channel
// description, e.g.   valheim-radio=play.example.com:47812/secretkey
// Several servers can be listed; the plugin connects to all and uses the one the player is on.
// The optional ini file (see settingsPath()) can override the address, the character name and any
// of the radio parameters the server hands out.
#pragma once

#include "Hotkey.h"
#include "Protocol.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace vr {

struct Endpoint {
	std::string host;
	uint16_t port = kDefaultPort;
	std::string key;

	bool valid() const { return !host.empty() && port != 0; }
	bool operator==(const Endpoint &o) const { return host == o.host && port == o.port && key == o.key; }
	bool operator!=(const Endpoint &o) const { return !(*this == o); }
};

struct RadioOverrides {
	std::optional< bool > enabled, squelch, keepVolume;
	std::optional< float > start, full, noise, drive, crackle, radioVolume, maxBoost, doppler;

	void applyTo(RadioConfig &c) const;
};

struct LocalSettings {
	std::vector< Endpoint > servers; // [server] address/key
	std::vector< std::string > characterNames; // [player] name, best first
	RadioOverrides radio;            // [radio] ...
	Hotkey toggleRadio;              // [hotkeys] toggleRadio
	std::string badHotkey;           // what it said, if we didn't understand it
};

// The most servers used at once; further ones are ignored.
constexpr size_t kMaxServers = 8;

// "host", "host:port", "host:port/key", "host/key", or several servers sharing one key, separated by
// commas: "host:port,port,otherhost:port/key" (a bare port belongs to the host before it). Everything
// after the first '/' is the key, commas included. Unusable entries are left out.
std::vector< Endpoint > parseAddresses(const std::string &text);

// Finds every "valheim-radio=<addresses>" inside a (possibly HTML) channel description, in order.
std::vector< Endpoint > findChannelTags(const std::string &description);

std::string settingsPath();
LocalSettings parseIni(const std::string &content);

// Reloads the ini when its modification time changes; creates a commented template if missing.
class SettingsFile {
public:
	// Returns true if the settings changed.
	bool poll(LocalSettings &out);

private:
	int64_t m_mtime = -1;
	bool m_templateTried = false;
};

} // namespace vr
