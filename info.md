---
status: as-built
tier: working
verified: 2026-08-29
covers:
  - modules/hid/
tests:
  - modules/hid/tests/ring_test.cpp
  - modules/hid/tests/null_link_check.cpp
  - modules/hid/tests/sdl3_gamepad_test.cpp
---
# hid — thin cross-platform raw-input module

Devices + timestamped raw events, nothing else. Standalone like assetlib:
zero engine dependencies, consumable by any project. This is the bottom of
the AAA input pipeline — it reads the platform's HID stream BEFORE the OS
pointer pipeline (no acceleration, no pixel quantization, full 1000–8000 Hz
report rate, hardware timestamps), and hands the consumer a lock-free ring
of 24-byte POD events on one monotonic clock.

## Scope discipline (why this module stays thin)
IN: device enumeration/hotplug, raw motion counts, buttons/keys (HID usage
codes), gamepad raw axes, hardware-timestamp normalization, the SPSC ring.
OUT (consumer policy, deliberately): action maps, contexts, UI capture,
sensitivity/dead zones, key display names, text/IME (stays on the windowing
layer — GLFW keeps the window and typing), cursor handling.

High-level engine systems are INPUT-AGNOSTIC by project rule: gameplay binds
to actions; the developer wires devices→actions at the project/engine
input-manager layer, which consumes this module.

## Architecture
```
kernel/driver ─► backend thread (parks in OS wait; one producer)
                    │  normalize: usage codes + ONE monotonic ns clock
                    ▼
              EventRing<4096> (lock-free SPSC, drop-newest + counter)
                    │  pure userspace reads — game loop makes no syscalls
                    ▼
              consumer drain() → engine InputManager (later)
```

Backends are one TU each behind the same header contract (`include/hid/hid.h`
— the module's ABI):
- `hid_iohid.cpp` — macOS IOHIDManager. LIVE.
- Win32 Raw Input (`WM_INPUT`/GameInput) — with the Windows port.
- Linux evdev — with the Linux pass.
- `hid_null.cpp` — anything else: init() fails cleanly, consumers still link.

## macOS notes
- **Input Monitoring (TCC)**: event data requires the host process to be
  granted Input Monitoring (System Settings → Privacy & Security). Without
  it `IOHIDManagerOpen` returns `kIOReturnNotPermitted` and `init()` fails
  with an actionable `lastError()`. macOS may not show a prompt for CLI
  children — add the terminal/app manually.
- Timestamps: `IOHIDValueGetTimeStamp` (mach ticks) → ns via timebase;
  `hid::nowNs()` reads the same clock.
- Trackpads appear as Mouse-class relative devices. Gamepad events are RAW
  logical values (uncalibrated); a curated pad layer (GCController /
  GameInput) can sit above later without changing this module.

## Verification

### Why this document exists, and what it does NOT do

This module had no front-matter until 2026-08-29. It now does, and **that does not
put it on the engine's `ENGINE_STATUS.md`** — `modules/hid` is a git **submodule**,
and `engine_doctor` deliberately skips submodule-owned docs with the comment
*"another repo's contract"*. A tool that cannot see a submodule's history has no
business asserting whether its docs are stale, so refusing to make the claim is
correct.

`docs/plans/subsystem-audit.md` §3.1 originally gave the wrong reason for this
module's absence — it said "invisible for want of a `---` block", which is true of
`src/audio` and not of this. The audit has been corrected.

The front-matter is still worth having, for the reason the module exists at all:
it is **standalone and consumable by any project**, so it should be self-describing
in its own repository rather than only inside this one. Whoever vendors `hid`
gets a tier claim and a test list with it.

`tier: working` is what the evidence supports: real tests exist and pass, and
there is no fuzz, soak or stress lane, which `hardened` requires.

### The tests, and which of them actually run

| test | what it holds | runs when |
|---|---|---|
| `ring_test` | 2M-event concurrent FIFO integrity, drop-newest overflow accounting, clock monotonicity, the 24-byte `Event` wire POD | **every build** |
| `null_link_check` | the null backend still resolves the whole `Context` contract, so consumers link on an unsupported platform | every build |
| `sdl3_gamepad_test` | the SDL3 backend against SDL's VIRTUAL joystick — no controller needed | **`-DENGINE_WINDOW_BACKEND=sdl3` only** |

**`ring_test` had an `add_executable` and no `add_test` anywhere.** It was
compiled by every build and executed by nothing, and it passes — presumably it
always did. That is the shape of BUG-0010 (`kit_lifecycle_test` built but never
registered, so CI had never run it once), and it is why the table above says
*runs when* rather than listing tests as though they were all equivalent. Fixed
in the same change as this front-matter.

`sdl3_gamepad_test` is genuinely conditional: `ENGINE_WINDOW_BACKEND` defaults to
`glfw`, so on a default build the target does not exist. That is not a defect —
it tests a backend that is not compiled — but it does mean **the gamepad path has
no coverage in the default configuration**, which is worth knowing before trusting
this tier.

### What `hardened` would need

An endurance lane. The natural one is a soak over the ring under a synthetic
producer at real report rates (1000–8000 Hz), since the ring is the one piece
every backend shares and the one whose failure — a dropped or reordered event —
is silent. Device enumeration and hotplug cannot be soaked without hardware, so
the honest target is the ring and the clock, not the backends.

### By hand
- `hid_dump --list` / `hid_dump --seconds N` — enumerate devices, stream
  events, per-second motion report rate (shows the mouse's true polling rate
  reaching userspace), drop counter.

## Future Work
- Win32 Raw Input backend (message-only window thread, GetRawInputBuffer
  batching) + GameInput; evdev backend.
- Gamepad curation layer (GCController/XInput mapping to a stable pad model).
- Wheel high-resolution scroll units (Windows WM_INPUT gives 1/120ths).
- Optional MMAP'd event trace dump for input-latency regression testing.
