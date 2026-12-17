# Game-patch maintenance

PerfectRelease reads the client's Perfect Timing state, so it depends on a few internal layouts of `PathOfExile.exe`. Everything else (vtable and code addresses, the Actor → action pointer, heap addresses, skill timings and speeds) is resolved at run time and needs no update.

All constants are in `Plugins/PerfectRelease/src/TimingWatch.h`. Values are for the client build of 2026-12-16.

| # | Item | Value | Where to verify in the client | Failure mode |
|---|---|---|---|---|
| 1 | Action: parts vector (begin / end) | `+0x338` / `+0x340` | Perfect Timing skill action constructors (e.g. ChannelledSnipe, PerfectStrike): `lea rbx, [rsi+0x338]` after the part is created | Silent: no release |
| 2 | Parts vector entry | 16 bytes: `u16 type` at `+0`, pointer at `+8`; type `0x0B` | Same constructors: `cmp ax, 0x0B` / `cmp ax, 0x29` / `mov [rax+8], rsi` | Silent: no release |
| 3 | Timing helper: state field | `+0x34` (0 charging, 1 window open, 2 flash, 3 expired) | Helper event handler: `mov dword ptr [rbx+0x34], 1` / `2` | **Wrong reads: possible mistimed release** |
| 4 | Helper event IDs | `0x9B8D`, `0xE440` (state 2), `0x8EA2` (state 1) | Helper event handler, `cmp [rdx+0x38], ax` | Reported as unsupported |
| 5 | Helper vtable: event handler slot | slot 16 (`+0x80`); sanity checks on slots 0 and 11 | `.rdata` reference to the handler; vtable is written by the 0x38-byte factory (`mov word [rax+8], 0x29`) | Reported as unsupported |
| 6 | Code signature of the event handler | prologue `48 89 5C 24 08 57 48 83 EC 20` followed by the sequence in `FindVtable()` | Function reading stat 18688 `virtual_perfect_strike_timing_window_ms` | Reported as unsupported |

Locating the handler in a new build: search for the immediate `0x4900` (stat 18688). Its consumer is the helper's event handler; the factory and the skill constructors reference it through the helper vtable.

Only item 3 can fail unsafely. Items 1, 2, 4, 5 and 6 can be read from the instructions listed above at start-up instead of being hard-coded; that is planned for 1.1.
