Positional audio for Valheim in Mumble, with a walkie-talkie radio effect for distant players. Players keep a vanilla game; they only install a Mumble plugin.

## New in 2.2.0

- **Doppler effect, on by default.** Voices rise in pitch while someone comes towards you and drop as they move away: subtle when running, clear at skiing speed. Voices now arrive as late as sound would, up to 87 ms at 30 m and about 131 ms over the radio. Set `doppler = 0` under `[radio]` in the plugin's ini file to turn the effect and the delay off, or up to 3 to exaggerate it.
- **Radio hotkey.** Switch your radio off and on while playing: far-away voices go silent, nearby ones stay. Add `toggleRadio = F8` under `[hotkeys]` in the ini file. See [Radio hotkey](https://github.com/gymnae/valheimmumble#radio-hotkey) for the keys and notes on Windows, Linux and macOS.
- Players need the new Mumble plugin for both. Updating the server mod is optional: it adds a `Doppler` setting for everyone. Old and new versions work together.

## Downloads

| File | Who installs it |
|---|---|
| `ValheimMumbleRadioServer.dll` | The server admin. Copy it to `BepInEx/plugins/` on the Valheim dedicated server (BepInExPack Valheim required). |
| `valheim_radio.mumble_plugin` | Every player. Open it with Mumble 1.5 or later. Works on Windows (x64, x86, arm64), Linux (x64, x86, arm64, armv7) and macOS (Intel and Apple Silicon). |
| `radio_demo_0-100m.wav` | Optional. A demo of the effect from 0 to 100 m. |

The server mod is built automatically against the current Valheim dedicated server. If a game update breaks it, rebuild it yourself: see [Building](https://github.com/gymnae/valheimmumble#building).

## Setup in short

1. The server admin installs BepInEx and the server mod, sets a `Key` in `BepInEx/config/de.grundstil.valheim.mumbleradio.server.cfg`, and opens TCP port 47812.
2. In the Mumble channel description, add `valheim-radio=your.server.address:47812/yourkey`.
3. Players install the plugin. Your Mumble name must match your character name, or set `name` in the plugin's ini file.

See the [README](https://github.com/gymnae/valheimmumble#readme) for the full details.
