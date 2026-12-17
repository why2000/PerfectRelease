# Perfect Release

A POE2Fixer plugin that lets go of a channelled skill the moment its Perfect Timing window opens.

It reads the moment from the game itself (the Perfect Timing state the game keeps for the skill in use), so chill, slows, speed buffs and supports that change the window are always taken into account. No per-skill setup: it works with every Perfect Timing skill (Snipe, Perfect Strike, Gathering Storm, Perfect Draw, Stormhunt, Windcaller, ...).

> **Disclaimer.** This plugin is provided for testing the POEFixer framework only. It is a plugin for POEFixer and is meant to run only under it; it is not part of the framework itself. Using it with your own game account is entirely at your own risk. It is provided "as is", without warranty of any kind, and the author accepts no responsibility for any consequence of its use, including action taken against your account.

## Use

1. Enable the plugin in POE2Fixer → Plugins.
2. In its settings, pick the **Skill key**: the key or mouse button your Perfect Timing skill is on.
3. Hold the key as usual; the plugin releases it for you when the window opens.

Options:

- **One-button mode**: tap the key instead of holding it. The plugin keeps the skill charging and releases it at the right moment; tap again to release early.
- **Extra delay (ms)**: wait a little after the window opens. 0 releases at the earliest moment.

Presses of other skills on the same key, presses without enough mana, and skills that the game releases or cancels by itself are left alone.

Mouse and keyboard only; controller mode is not supported.

## How it works

- `src/InputHook.h`: low-level keyboard/mouse hook on the chosen key; sends the key-up (marked as its own) at the release moment.
- `src/TimingWatch.h`: finds the game's Perfect Timing helper object (located through the game's code, so it survives patches that only move things), then follows the player's current action to it. It opens the game process read-only and never writes to it.

See [MAINTENANCE.md](MAINTENANCE.md) for what may need updating after a game patch.

## Install

Download `PerfectRelease.zip` from the Releases page and extract it into the POE2Fixer folder (it creates `Plugins\PerfectRelease\`). Then enable the plugin in the Plugins tab.

## Build

The plugin compiles against the POE2Fixer plugin SDK, which is not part of this repository:

1. Clone [POEFixer/ExamplePlugin](https://github.com/POEFixer/ExamplePlugin) (it has the `POEFixer/` SDK folder, `tools/` and `Directory.Build.*`).
2. Copy this repository's `PerfectRelease.sln` and `Plugins/PerfectRelease/` into that clone.
3. Open `PerfectRelease.sln`, build **Release | x64**. The DLL is written to `x64\Release\Plugins\PerfectRelease\PerfectRelease.dll`.
4. Copy the DLL and `Plugins/PerfectRelease/lang/` to `Plugins\PerfectRelease\` next to the POE2Fixer executable.

After editing `lang/en.json`, run `python tools/plugin_i18n/gen.py Plugins/PerfectRelease` and check every language with `python tools/plugin_i18n/gen.py --gate --check Plugins/PerfectRelease`.