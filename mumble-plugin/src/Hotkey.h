// A global hotkey: works while the game has focus, without a game mod or Mumble shortcut (plugins can't add
// those). It asks the OS whether the configured keys are down, and nothing else: no other key is looked at.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace vr {

struct Hotkey {
	enum Mod : uint8_t { Ctrl = 1, Shift = 2, Alt = 4, Super = 8 };

	// Mumble's key codes (letters and digits in ASCII, F1 = 256, ...), plus the ones below that Mumble lacks.
	uint32_t key = 0; // 0 = none
	uint8_t mods = 0;

	static constexpr uint32_t kInsert = 1000, kPause = 1001, kNum0 = 1010; // .. kNum0 + 9

	explicit operator bool() const { return key != 0; }
	bool operator==(const Hotkey &o) const { return key == o.key && mods == o.mods; }
	bool operator!=(const Hotkey &o) const { return !(*this == o); }
};

// "F8", "ctrl+shift+r", "Num5", "PageUp", ... Empty, "none" and "off" give no hotkey; unknown names nullopt.
std::optional< Hotkey > parseHotkey(const std::string &text);

// Reads the keyboard state from the OS. Use from one thread only.
class KeyState {
public:
	KeyState();
	~KeyState();
	// Whether the hotkey is held down right now. Extra modifiers don't matter (you may be sprinting).
	// nullopt: the keyboard can't be read, e.g. there is no X server.
	std::optional< bool > down(const Hotkey &h);

private:
	struct Impl;
	std::unique_ptr< Impl > m;
};

// The same from Mumble's key events, which plugins get while Mumble itself has focus.
class KeyEvents {
public:
	// Returns true when this event completes the hotkey (once per press, not on key repeat).
	bool event(const Hotkey &h, uint32_t keyCode, bool press);

private:
	uint8_t m_mods = 0;
	bool m_down    = false;
};

} // namespace vr
