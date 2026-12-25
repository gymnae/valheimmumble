Positional audio for Valheim in Mumble, with a walkie-talkie radio effect for distant players. Players keep a vanilla game; they only install a Mumble plugin.

## New in 2.1.0

- **Several Valheim servers in one Mumble channel.** List them all and the plugin follows you to whichever one you are playing on: `valheim-radio=your.server.address:47812,47813,47814/yourkey`. Different hosts and keys work too, see [Several Valheim servers](https://github.com/gymnae/valheimmumble#several-valheim-servers).
- Existing channel tags and ini files keep working. If a description or ini file already lists more than one server, the extra ones used to be ignored and are now used.
- Players need the new Mumble plugin for this. The server mod has no functional changes, so updating it is optional.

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
