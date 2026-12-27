# Valheim Positional Audio + Radio for Mumble (vanilla game clients)

Positional audio for Valheim in Mumble. **Players keep an unmodified game.** They only install a
plugin in Mumble. Players who are close sound like they are standing next to you. Further away,
their voice gradually turns into a walkie-talkie: band-limited, slightly distorted and compressed,
with static, crackle and a squelch burst. Radio voices stay audible at any distance instead of fading
out.

| Part | Installed by | Where |
|---|---|---|
| `ValheimMumbleRadioServer.dll` (BepInEx mod) | server admin | Valheim **dedicated server** (or the PC hosting a world) |
| `valheim_radio.mumble_plugin` | every player | Mumble ≥ 1.5 |

## How it works

```
Valheim server + mod ──TCP 47812, ~15×/s: every player's name, position, facing──▶ each player's Mumble plugin
                                                                                       │
            Mumble channel description: "valheim-radio=host:port/key" ──(discovery)──▶ │
                                                                                       ├─▶ own position ▶ Mumble 3D audio
                                                                                       └─▶ others' distance ▶ radio effect
```

- **Positions come from the server.** The dedicated server already knows every player's position
  (their character's ZDO). The mod streams all of them to every connected Mumble plugin.
- **Players are matched by name.** Your Mumble username must equal your character name (case doesn't
  matter). If it doesn't, set `name` in the plugin's ini file, also several names separated by commas. The plugin uses
  the first one that is in the game, your Mumble name last, and announces it to the other players' plugins.
- **Zero-config discovery.** The admin puts a tag like `valheim-radio=vh.example.com:47812/secret` into
  the Mumble channel description, or the root channel's. Plugins in that channel find the server
  automatically. It can list [several Valheim servers](#several-valheim-servers).
- **Radio settings come from the server**, so everyone gets the same distances. Each player can override
  them locally.
- **The effect** works on each speaker's voice before Mumble's 3D panning, so radio voices still come
  from the right direction.
  - Between `StartDistance` and `FullDistance` the voice morphs continuously: the band-pass narrows from
    20 Hz–20 kHz to 350 Hz–2.8 kHz, and a 1.7 kHz "honk", saturation and static fade in. Changes are
    smoothed over about 0.35 s.
  - With `KeepVolume` (default), the plugin replaces Mumble's distance fade with its own: full volume up
    to Mumble's *Minimum Distance*, a gentle fade down to `RadioVolume` at `StartDistance`, then
    `RadioVolume` whatever the distance. Mumble's *Maximum Distance* then barely matters.

- **Doppler effect:** voices rise in pitch while someone comes towards you and drop as they move away.
  At running speed it's subtle (about a third of a semitone), at 25 m/s it's clearly audible.
  - It works like real sound: each voice is delayed by its distance divided by the speed of sound, and the
    changing delay shifts the pitch. So nearby voices arrive up to 87 ms later (at 30 m).
  - Radio has no Doppler shift. It fades out as the radio effect fades in, and radio voices keep a
    constant delay of about 131 ms.
  - It is on by default and only needs the listener's plugin. The server's `Doppler` option or `doppler`
    in the ini turns it off (0) or exaggerates it (up to 3).

## Server admin setup

1. Install [BepInExPack Valheim](https://thunderstore.io/c/valheim/p/denikson/BepInExPack_Valheim/) on the
   dedicated server.
2. Build the mod against your server: see [Building](#building). Copy `ValheimMumbleRadioServer.dll` to
   `BepInEx/plugins/` and start the server once.
3. Edit `BepInEx/config/de.grundstil.valheim.mumbleradio.server.cfg`:
   - `Key`: set a secret. Anyone with the key can see where every player is.
   - `Port`: default 47812. **Open this TCP port** in your firewall or router.
   - `[Radio]`: distances and the character of the effect.
4. In Mumble, edit the channel your group uses, or the root channel. Add a line to the description:

   `valheim-radio=your.server.address:47812/yourkey`

   Keep the description short: under about 128 bytes, and the HTML Mumble's editor adds counts too.
   Mumble only sends a longer description to a client after that client has opened it, so the plugin
   doesn't see the tag. The log then says `no Valheim server address found (… not downloaded yet …)`.
   Opening the description once (hover over the channel or click it) fixes it for that player for good,
   because Mumble caches it.

### Several Valheim servers

One Mumble channel can serve several Valheim servers, each running the mod. The plugin connects to all of
them (up to 8) and uses the one your character is on, so switching servers needs no change in Mumble.

- Same host and key: list the ports. `valheim-radio=vh.example.com:47812,47813,47814/yourkey`
- Different hosts, same key: `valheim-radio=a.example.com:47812,b.example.com:47812/yourkey`
- Different keys: one tag per key, separated by a space or line break.

The ports are the mod's `Port` settings, not the game ports. Servers on the same machine need different
ones. Each server also needs its own `Context`: if you copy a config file to another server, clear
`Context` there and a new one is generated. The description size limit above still applies, so prefer
the short form.

Older plugin versions use only the first server. They can read the port list and separate tags, but not
a list of different hosts in one tag.

The mod doesn't need to be installed on clients, and vanilla clients can join.

## Player setup

1. Mumble ≥ 1.5: *Settings → Plugins → Install plugin…*, pick `valheim_radio.mumble_plugin`, enable
   **Valheim** and tick *Positional audio* for it. *Link to game and transmit position* must be on.
2. *Settings → Audio Output → Positional Audio*:
   - enable it. You need stereo output. A Bluetooth headset in hands-free (mic) mode is mono, and
     Mumble skips 3D audio on mono output. Tick *Headphones* if you use them;
   - recommended values (they make Mumble's fade match the plugin's, so nothing needs correcting):

     | Setting | Value |
     |---|---|
     | Minimum Distance | 2 m (full volume this close) |
     | Maximum Distance | 30 m (the server's `StartDistance`) |
     | Minimum Volume | 70 % (the server's `RadioVolume`) |
     | Bloom | leave as is |

     If the server admin changes `StartDistance` or `RadioVolume`, change these to match. The Mumble
     log prints your settings and the server's values when you're linked.

     Other values work too, because the plugin corrects Mumble's fade (`KeepVolume`). But **Minimum
     Volume must never be 0**, or Mumble mutes far voices before they can turn into radio. Below about
     `RadioVolume` ÷ `MaxBoost` (18 % by default), far voices get quieter than intended. The log warns
     about both.
3. *Settings → Plugins → Link to Game and transmit position* must be on, or nobody hears *you* in 3D.
4. Use your character name as your Mumble name, or set it in the ini (below).
5. Join the channel and load into the world. Mumble's log shows `Valheim Radio: found you ("name") in the
   game`. If not, it lists the names that are in the game. It also says so if Mumble doesn't ask the plugin for
   your position, which steps 1 and 3 fix.

### Optional ini

The plugin creates a commented template on first start:

- **Windows:** `%APPDATA%\Mumble\valheim_radio.ini`
- **Linux:** `~/.config/Mumble/valheim_radio.ini`

Edits apply live.

```ini
;[server]
;address = vh.example.com:47812   ; instead of the channel tag
;key = secret                     ; several servers: address = host:47812,47813 or more address/key lines
[player]
name = Ragnar, Bjorn             ; your characters, if your Mumble name differs
;[radio]
;start = 40                       ; any radio setting, for you only
;squelch = off
;doppler = 0                      ; no Doppler effect and no added delay
```

### Radio hotkey

You can switch your radio off and on with a key, also while the game has focus. Set it in the ini
(add the section if your file doesn't have it yet):

```ini
[hotkeys]
toggleRadio = F8                 ; or e.g. Ctrl+Shift+R, Num5, Pause
```

- **Off** works like a radio that is switched off: voices get quieter from `StartDistance` on and are silent
  from `FullDistance`. Nearby voices don't change, and others still hear you. A low beep means off, a high
  one on. The radio is on again after restarting Mumble.
- It isn't a Mumble shortcut, because plugins can't add those. The plugin asks the system about this one key
  (and Ctrl, Shift, ... if you use them), and only if you set it. The game gets the key press too, so pick a key it
  doesn't use.
- **Windows:** if the game runs as administrator, Mumble has to as well.
- **Linux:** works on X11, and on Wayland while an XWayland window has focus, as most games do. Otherwise
  switch to Mumble and press the key there. For that, allow the plugin to monitor the keyboard in
  *Settings → Plugins*.
- **macOS:** the system may ask you to allow Mumble *Input Monitoring*.

## Building

**Server mod** (needs the .NET SDK and a Valheim install with BepInEx; either the dedicated server or the
game works):

```sh
cd server-mod
dotnet build -c Release -p:ValheimDir="/path/to/Valheim dedicated server"
# -> bin/Release/ValheimMumbleRadioServer.dll
```

**Mumble plugin** (C++17; the only dependency is the vendored `include/MumblePlugin.h`, BSD license).
For your own machine:

```sh
cd mumble-plugin
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build --config Release
```

The release bundle in `dist/` holds builds for Windows (x64, x86, arm64), Linux (x64, x86, arm64,
armv7) and macOS (universal: x64 + arm64). All are cross-compiled from Linux with zig
(`pip install ziglang`):

```sh
mumble-plugin/tools/build_all.sh   # -> dist/valheim_radio.mumble_plugin (a path argument is relative to mumble-plugin/)
```

**Tests:** run `tests/run_tests.sh` (Linux). It covers:

- the plugin end to end, with a fake Mumble API and a fake Valheim server: discovery, wrong key, name
  matching and announcements, radio effect, unlinking, following a player between several servers;
- the radio hotkey, with a fake X server;
- the Doppler effect: pitch with jittery position updates, teleports, ends of transmissions;
- a radio render;
- the server mod's real C# serializer against the plugin's C++ parser.

**Hearing the effect:** `radio_demo out.wav [voice.wav]` renders a voice walking from 0 to 100 m. See
`dist/radio_demo_0-100m.wav` (synthetic voice). `radio_demo --pass out.wav [speed] [strength] [voice.wav]`
renders someone passing by with the Doppler effect.

## Limitations

- **Listener direction** is the character's facing, not the camera: the server doesn't know the camera.
- **Name matching:** non-ASCII letters match case-sensitively. Two players with the same character name
  will be confused, also across servers if you list several.
- **Positions lag** about 100–200 ms (client → server → plugin). That's fine for voice.
- **Privacy:** positions of everyone on the server go to every plugin that knows the key. On PvP servers
  that is a potential radar.
- **KeepVolume** assumes Mumble actually faded the voice by distance: positional audio is on in the
  listener's Mumble *and* the speaker transmits position. If not, distant voices get up to `MaxBoost`
  louder.
- **Effect scope:** only users in your own Mumble channel get the radio effect, not users heard through
  linked channels or channel listeners.
