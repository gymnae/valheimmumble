#include "Hotkey.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <initializer_list>
#include <type_traits>
#include <vector>

#ifdef _WIN32
#	ifndef NOMINMAX
#		define NOMINMAX
#	endif
#	include <windows.h>
#else
#	include <dlfcn.h>
#endif

namespace vr {

namespace {
	// Mumble_KeyCode values (MumblePlugin.h can't be included twice in one plugin).
	enum : uint32_t { kEnd = 1, kDelete = 7, kPageUp = 11, kPageDown = 12, kShift = 13, kControl = 14, kMeta = 15,
					  kAlt = 16, kSuper = 20, kHome = 21, kScrollLock = 23, kF1 = 256, kLastF = kF1 + 18 };

	struct Named {
		const char *name;
		uint32_t key;
	};
	const Named kNamed[] = { { "end", kEnd },			{ "delete", kDelete },		   { "del", kDelete },
							 { "pageup", kPageUp },		{ "pagedown", kPageDown },	   { "home", kHome },
							 { "scrolllock", kScrollLock }, { "insert", Hotkey::kInsert }, { "ins", Hotkey::kInsert },
							 { "pause", Hotkey::kPause } };

	[[maybe_unused]] bool isAlnum(uint32_t k) { return (k >= 'A' && k <= 'Z') || (k >= '0' && k <= '9'); }
	bool isF(uint32_t k) { return k >= kF1 && k <= kLastF; }
	bool isNum(uint32_t k) { return k >= Hotkey::kNum0 && k <= Hotkey::kNum0 + 9; }
} // namespace

std::optional< Hotkey > parseHotkey(const std::string &text) {
	std::string s;
	for (char c : text) {
		if (c != ' ' && c != '\t' && c != '_') {
			s += c >= 'A' && c <= 'Z' ? static_cast< char >(c - 'A' + 'a') : c;
		}
	}
	Hotkey h;
	if (s.empty() || s == "none" || s == "off") {
		return h;
	}
	size_t begin = 0;
	while (begin <= s.size()) {
		const size_t end    = std::min(s.find('+', begin), s.size());
		const std::string p = s.substr(begin, end - begin);
		begin               = end + 1;
		if (p == "ctrl" || p == "control" || p == "strg") {
			h.mods |= Hotkey::Ctrl;
			continue;
		} else if (p == "shift") {
			h.mods |= Hotkey::Shift;
			continue;
		} else if (p == "alt") {
			h.mods |= Hotkey::Alt;
			continue;
		} else if (p == "super" || p == "win" || p == "cmd") {
			h.mods |= Hotkey::Super;
			continue;
		}
		if (h.key != 0 || p.empty()) {
			return std::nullopt; // two keys, or a stray '+'
		}
		const auto number = [&p](size_t from) -> int {
			if (p.size() <= from || p.size() > from + 2 || p.find_first_not_of("0123456789", from) != std::string::npos) {
				return -1;
			}
			return std::atoi(p.c_str() + from);
		};
		if (p.size() == 1 && ((p[0] >= 'a' && p[0] <= 'z') || (p[0] >= '0' && p[0] <= '9'))) {
			h.key = static_cast< uint32_t >(p[0] >= 'a' ? p[0] - 'a' + 'A' : p[0]);
		} else if (p[0] == 'f' && number(1) >= 1 && number(1) <= 19) {
			h.key = kF1 + static_cast< uint32_t >(number(1)) - 1;
		} else if (p.compare(0, 3, "num") == 0 && p.size() == 4 && number(3) >= 0) {
			h.key = Hotkey::kNum0 + static_cast< uint32_t >(number(3));
		} else {
			for (const Named &n : kNamed) {
				if (p == n.name) {
					h.key = n.key;
				}
			}
			if (h.key == 0) {
				return std::nullopt;
			}
		}
	}
	return h.key ? std::optional< Hotkey >(h) : std::nullopt; // only modifiers: not a hotkey
}

bool KeyEvents::event(const Hotkey &h, uint32_t keyCode, bool press) {
	const uint8_t mod = keyCode == kControl ? Hotkey::Ctrl
						: keyCode == kShift ? Hotkey::Shift
						: keyCode == kAlt	? Hotkey::Alt
						: keyCode == kSuper || keyCode == kMeta ? Hotkey::Super
															 : 0;
	if (mod) {
		m_mods = static_cast< uint8_t >(press ? m_mods | mod : m_mods & ~mod);
		return false;
	}
	if (!h || keyCode != h.key) {
		return false;
	}
	const bool first = press && !m_down;
	m_down           = press;
	return first && (m_mods & h.mods) == h.mods;
}

#if defined(_WIN32)

struct KeyState::Impl {};

std::optional< bool > KeyState::down(const Hotkey &h) {
	const auto held = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
	int vk          = 0;
	if (isAlnum(h.key)) {
		vk = static_cast< int >(h.key);
	} else if (isF(h.key)) {
		vk = VK_F1 + static_cast< int >(h.key - kF1);
	} else if (isNum(h.key)) {
		vk = VK_NUMPAD0 + static_cast< int >(h.key - Hotkey::kNum0);
	} else {
		switch (h.key) {
			case kEnd: vk = VK_END; break;
			case kDelete: vk = VK_DELETE; break;
			case kPageUp: vk = VK_PRIOR; break;
			case kPageDown: vk = VK_NEXT; break;
			case kHome: vk = VK_HOME; break;
			case kScrollLock: vk = VK_SCROLL; break;
			case Hotkey::kInsert: vk = VK_INSERT; break;
			case Hotkey::kPause: vk = VK_PAUSE; break;
			default: return false;
		}
	}
	return held(vk) && (!(h.mods & Hotkey::Ctrl) || held(VK_CONTROL)) && (!(h.mods & Hotkey::Shift) || held(VK_SHIFT))
		   && (!(h.mods & Hotkey::Alt) || held(VK_MENU))
		   && (!(h.mods & Hotkey::Super) || held(VK_LWIN) || held(VK_RWIN));
}

#elif defined(__APPLE__)

struct KeyState::Impl {
	// bool CGEventSourceKeyState(CGEventSourceStateID, CGKeyCode); looked up at run time, so building needs no SDK.
	bool (*state)(int32_t, uint16_t) = nullptr;
	Impl() {
		if (void *lib = dlopen("/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices", RTLD_LAZY)) {
			state = reinterpret_cast< bool (*)(int32_t, uint16_t) >(dlsym(lib, "CGEventSourceKeyState"));
		}
	}
};

std::optional< bool > KeyState::down(const Hotkey &h) {
	if (!m->state) {
		return std::nullopt;
	}
	// Virtual key codes from Carbon's Events.h (positions on a US keyboard).
	static const uint8_t letters[26] = { 0x00, 0x0B, 0x08, 0x02, 0x0E, 0x03, 0x05, 0x04, 0x22, 0x26, 0x28, 0x25, 0x2E,
										 0x2D, 0x1F, 0x23, 0x0C, 0x0F, 0x01, 0x11, 0x20, 0x09, 0x0D, 0x07, 0x10, 0x06 };
	static const uint8_t digits[10]  = { 0x1D, 0x12, 0x13, 0x14, 0x15, 0x17, 0x16, 0x1A, 0x1C, 0x19 };
	static const uint8_t numpad[10]  = { 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5B, 0x5C };
	static const uint8_t fkeys[19]   = { 0x7A, 0x78, 0x63, 0x76, 0x60, 0x61, 0x62, 0x64, 0x65, 0x6D,
										 0x67, 0x6F, 0x69, 0x6B, 0x71, 0x6A, 0x40, 0x4F, 0x50 };
	const auto held = [this](uint16_t code) { return m->state(0 /* combined session state */, code); };
	uint16_t code   = 0;
	if (h.key >= 'A' && h.key <= 'Z') {
		code = letters[h.key - 'A'];
	} else if (h.key >= '0' && h.key <= '9') {
		code = digits[h.key - '0'];
	} else if (isF(h.key)) {
		code = fkeys[h.key - kF1];
	} else if (isNum(h.key)) {
		code = numpad[h.key - Hotkey::kNum0];
	} else {
		switch (h.key) {
			case kEnd: code = 0x77; break;
			case kDelete: code = 0x75; break;
			case kPageUp: code = 0x74; break;
			case kPageDown: code = 0x79; break;
			case kHome: code = 0x73; break;
			case Hotkey::kInsert: code = 0x72; break; // Help, in the same place
			default: return false;
		}
	}
	return held(code) && (!(h.mods & Hotkey::Ctrl) || held(0x3B) || held(0x3E))
		   && (!(h.mods & Hotkey::Shift) || held(0x38) || held(0x3C))
		   && (!(h.mods & Hotkey::Alt) || held(0x3A) || held(0x3D))
		   && (!(h.mods & Hotkey::Super) || held(0x37) || held(0x36));
}

#else // Linux: X11 (or XWayland), through libxcb

// Loaded at run time, so the plugin also works where it's missing. Not Xlib: that exits the whole process,
// i.e. Mumble, when the X server goes away.
struct KeyState::Impl {
	struct Cookie {
		unsigned sequence;
	};
	struct KeymapReply {
		uint8_t type, pad;
		uint16_t sequence;
		uint32_t length;
		uint8_t keys[32];
	};
	struct MappingReply {
		uint8_t type, symsPerCode;
		uint16_t sequence;
		uint32_t length; // = number of keysyms
		uint8_t pad[24]; // the keysyms (uint32_t) follow
	};

	void *(*connect)(const char *, int *)                              = nullptr;
	int (*hasError)(void *)                                            = nullptr;
	void (*disconnect)(void *)                                         = nullptr;
	const uint8_t *(*getSetup)(void *)                                 = nullptr;
	Cookie (*queryKeymap)(void *)                                      = nullptr;
	KeymapReply *(*queryKeymapReply)(void *, Cookie, void **)          = nullptr;
	Cookie (*getMapping)(void *, uint8_t, uint8_t)                     = nullptr;
	MappingReply *(*getMappingReply)(void *, Cookie, void **)          = nullptr;

	void *conn  = nullptr;
	int minCode = 8, symsPerCode = 0;
	std::vector< uint32_t > syms;
	std::chrono::steady_clock::time_point nextTry, nextMapping;

	Impl() {
		void *lib = dlopen("libxcb.so.1", RTLD_LAZY | RTLD_LOCAL);
		if (!lib) {
			return;
		}
		const auto load = [lib](auto &fn, const char *name) {
			fn = reinterpret_cast< std::remove_reference_t< decltype(fn) > >(dlsym(lib, name));
			return fn != nullptr;
		};
		if (!(load(hasError, "xcb_connection_has_error") && load(disconnect, "xcb_disconnect")
			  && load(getSetup, "xcb_get_setup") && load(queryKeymap, "xcb_query_keymap")
			  && load(queryKeymapReply, "xcb_query_keymap_reply") && load(getMapping, "xcb_get_keyboard_mapping")
			  && load(getMappingReply, "xcb_get_keyboard_mapping_reply") && load(connect, "xcb_connect"))) {
			connect = nullptr;
		}
	}
	~Impl() { close(); }

	void close() {
		if (conn) {
			disconnect(conn);
			conn = nullptr;
		}
	}

	bool ready() {
		const auto now = std::chrono::steady_clock::now();
		if (conn && hasError(conn)) {
			close();
		}
		if (!conn) {
			if (!connect || now < nextTry) {
				return false;
			}
			nextTry = now + std::chrono::seconds(5);
			conn    = connect(nullptr, nullptr); // never null, but may have an error
			if (hasError(conn)) {
				close();
				return false;
			}
			nextMapping = now;
		}
		if (now >= nextMapping) { // again now and then: the keyboard layout may change
			nextMapping          = now + std::chrono::seconds(10);
			const uint8_t *setup = getSetup(conn);
			minCode              = setup[34]; // xcb_setup_t::min_keycode, max_keycode
			MappingReply *r =
				getMappingReply(conn, getMapping(conn, setup[34], static_cast< uint8_t >(setup[35] - setup[34] + 1)), nullptr);
			if (!r) {
				return false;
			}
			symsPerCode     = r->symsPerCode;
			const auto *all = reinterpret_cast< const uint32_t * >(r + 1);
			syms.assign(all, all + r->length);
			std::free(r);
		}
		return symsPerCode > 0;
	}

	bool held(const KeymapReply &keys, std::initializer_list< uint32_t > wanted) const {
		for (size_t i = 0; i < syms.size(); ++i) {
			const size_t code = static_cast< size_t >(minCode) + i / static_cast< size_t >(symsPerCode);
			if (code < 256 && (keys.keys[code / 8] >> (code % 8) & 1)) {
				for (uint32_t w : wanted) {
					if (syms[i] == w) {
						return true;
					}
				}
			}
		}
		return false;
	}
};

std::optional< bool > KeyState::down(const Hotkey &h) {
	if (!m->ready()) {
		return std::nullopt;
	}
	Impl::KeymapReply *r = m->queryKeymapReply(m->conn, m->queryKeymap(m->conn), nullptr);
	if (!r) {
		return std::nullopt;
	}
	const Impl::KeymapReply keys = *r;
	std::free(r);
	uint32_t sym = 0; // X keysym
	if (h.key >= 'A' && h.key <= 'Z') {
		sym = h.key - 'A' + 'a';
	} else if (h.key >= '0' && h.key <= '9') {
		sym = h.key;
	} else if (isF(h.key)) {
		sym = 0xffbe + h.key - kF1;
	} else if (isNum(h.key)) {
		sym = 0xffb0 + h.key - Hotkey::kNum0;
	} else {
		switch (h.key) {
			case kEnd: sym = 0xff57; break;
			case kDelete: sym = 0xffff; break;
			case kPageUp: sym = 0xff55; break;
			case kPageDown: sym = 0xff56; break;
			case kHome: sym = 0xff50; break;
			case kScrollLock: sym = 0xff14; break;
			case Hotkey::kInsert: sym = 0xff63; break;
			case Hotkey::kPause: sym = 0xff13; break;
			default: return false;
		}
	}
	return m->held(keys, { sym }) && (!(h.mods & Hotkey::Ctrl) || m->held(keys, { 0xffe3, 0xffe4 }))
		   && (!(h.mods & Hotkey::Shift) || m->held(keys, { 0xffe1, 0xffe2 }))
		   && (!(h.mods & Hotkey::Alt) || m->held(keys, { 0xffe9, 0xffea }))
		   && (!(h.mods & Hotkey::Super) || m->held(keys, { 0xffeb, 0xffec }));
}

#endif

KeyState::KeyState() : m(new Impl) {}
KeyState::~KeyState() = default;

} // namespace vr
