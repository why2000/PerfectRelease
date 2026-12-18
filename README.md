# Perfect Release

A POEFixer plugin that releases a channelled skill as soon as its Perfect Timing window opens.

The timing is read straight from the game, so slows, speed buffs and supports that change the window don't throw it off. There is nothing to set up per skill. It works with every skill that has Perfect Timing, such as Snipe, Perfect Strike, Gathering Storm, Perfect Draw, Stormhunt and Windcaller.

> **Disclaimer.** This plugin is provided for testing the POEFixer framework only. It is a plugin for POEFixer and is meant to run only under it. It is not part of the framework itself. Using it with your own game account is entirely at your own risk. It is provided "as is", without warranty of any kind, and the author accepts no responsibility for any consequence of its use, including action taken against your account.

## Install

Download `PerfectRelease.zip` from the Releases page and extract it into the POEFixer folder. It creates `Plugins\PerfectRelease\`. Then enable the plugin in the Plugins tab.

## Use

1. Open the plugin's settings and pick the **Skill key**, the key or mouse button your Perfect Timing skill is bound to.
2. Hold the key as usual. The plugin lets go of it when the window opens.

In **One-button mode** you tap the key once instead of holding it. The plugin keeps charging the skill and releases it at the right time. Pressing the key again during the charge does not stop it. To release early, set an optional **Cancel key** (empty by default). Any other action in the game, such as a dodge roll, also ends the charge. One-button mode only holds a press that starts a Perfect Timing skill. Clicks on open panels (inventory, stash, friends list, skills, vendors, the passive tree, the world map) and on the chat while you type pass straight through.

**Extra delay** makes the plugin wait a little longer after the window opens. Leave it at 0 to release as early as possible.

**Random extra delay** adds a random 10 to 50 ms on top of that, different for every release.

The plugin leaves a press alone when the skill on the key has no Perfect Timing, when you don't have enough mana, or when the game releases or cancels the skill by itself. Only mouse and keyboard are supported, not controller mode.

## How it works

`src/InputHook.h` watches the chosen key with a low-level keyboard and mouse hook and sends the key-up at the release moment.

`src/TimingWatch.h` finds the Perfect Timing helper object the game creates for each use of the skill and reads its state. The helper is located through the game's code, so patches that only move things around don't break it. The game process is opened read-only and is never written to.

[MAINTENANCE.md](MAINTENANCE.md) lists what may need updating after a game patch.

## Build

The plugin compiles against the POEFixer plugin SDK, which is not included here.

1. Clone [POEFixer/ExamplePlugin](https://github.com/POEFixer/ExamplePlugin). It has the `POEFixer/` SDK folder, `tools/` and the `Directory.Build.*` files.
2. Copy `PerfectRelease.sln` and `Plugins/PerfectRelease/` from this repository into that clone.
3. Open `PerfectRelease.sln` and build **Release | x64**. The DLL is written to `x64\Release\Plugins\PerfectRelease\PerfectRelease.dll`.
4. Copy the DLL and the `lang` folder to `Plugins\PerfectRelease\` next to the POEFixer executable.

To build the release zip, run `python make_zip.py` (paths inside the zip use `/`, which the Plugin Manager requires).

After editing `lang/en.json`, run `python tools/plugin_i18n/gen.py Plugins/PerfectRelease`. To check every language, run `python tools/plugin_i18n/gen.py --gate --check Plugins/PerfectRelease`.
