// ── hid — SDL3 gamepad backend ──────────────────────────────────────────────
// GAMEPADS ONLY. This backend exists for the one part of raw input that is not
// worth hand-writing per platform: controller support. SDL ships the community
// mapping database (hundreds of pads, correctly labelled), hotplug, and one API
// across macOS/Windows/Linux. Writing that three times is weeks of work with a
// long tail of "this one controller reports its triggers as buttons".
//
// It does NOT serve mouse or keyboard — see THREADING below for why, and
// modules/hid/info.md for what that means when you pick a backend.
//
// ── THREADING: why we POLL instead of consuming SDL events ──────────────────
// SDL has ONE process-wide event queue and it is main-thread-bound (a Cocoa
// requirement, not an SDL preference). The hid contract wants a backend thread
// that parks in an OS wait primitive, independent of anyone's frame loop, so
// consuming SDL events here is not an option: it would couple raw input to
// whoever pumps the window, and in a headless/dedicated build nobody pumps at
// all — the queue would just grow.
//
// So: gamepad events are DISABLED (SDL_SetGamepadEventsEnabled(false)) so they
// never enter that queue, and this backend calls SDL_UpdateGamepads() itself on
// its own thread, diffing state into hid Events.
//
// The cost is timestamp fidelity: Event::timeNs is when WE observed the change,
// not when the driver reported it, so it carries up to one poll interval of
// error (default 1 ms). That is fine for gamepads — sticks are analog and pads
// report at 250 Hz–1 kHz — but it is exactly why this backend does not try to
// serve the MOUSE, where sub-tick timestamps are the whole point and the native
// backends (IOHIDManager / Raw Input / evdev) read hardware timestamps.
#include "hid/hid.h"

#include <SDL3/SDL.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace hid {

// steady_clock, not SDL_GetTicksNS: it needs no SDL initialization (so nowNs()
// is valid before init() and after shutdown()), and since we generate our own
// timestamps by polling there is no driver timestamp to preserve. If this
// backend ever switches to consuming SDL gamepad EVENTS, move to
// SDL_GetTicksNS so event.common.timestamp stays on the same clock.
uint64_t nowNs() {
    return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

namespace {

// SDL gamepad axis -> HID GenericDesktop usage. The contract says Axis events
// carry GenericDesktop usages, which is the vocabulary the native backends
// already speak, so a consumer's mapping code does not care which backend is
// compiled in. Conventional gamepad assignment:
//   X/Y (0x30/0x31) left stick, Rx/Ry (0x33/0x34) right stick,
//   Z/Rz (0x32/0x35) left/right trigger.
uint16_t axisUsage(SDL_GamepadAxis a) {
    switch (a) {
        case SDL_GAMEPAD_AXIS_LEFTX:         return 0x30;  // X
        case SDL_GAMEPAD_AXIS_LEFTY:         return 0x31;  // Y
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER:  return 0x32;  // Z
        case SDL_GAMEPAD_AXIS_RIGHTX:        return 0x33;  // Rx
        case SDL_GAMEPAD_AXIS_RIGHTY:        return 0x34;  // Ry
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: return 0x35;  // Rz
        default:                             return 0;
    }
}

// Poll rate. 1 kHz bounds timestamp error at 1 ms and costs a cheap
// SDL_UpdateGamepads per tick on a background thread; HID_POLL_HZ overrides for
// measurement (the A/B against the native backends).
long envLong(const char* name, long fallback) {
    const char* v = SDL_getenv(name);
    if (!v || !*v) return fallback;
    char* end = nullptr;
    const long n = std::strtol(v, &end, 10);
    return (end && *end == '\0' && n > 0) ? n : fallback;
}

} // namespace

// ── Impl ────────────────────────────────────────────────────────────────────
struct Context::Impl {
    static constexpr size_t kRingSize = 4096;

    Config      cfg;
    std::thread thread;
    std::atomic<bool> running{false};
    std::atomic<bool> stop{false};
    char        error[256] = {};
    bool        ownsSubsystem = false;

    EventRing<kRingSize> ring;

    // One open SDL gamepad plus the previous state we diff against. Mutated
    // only on the backend thread; devices() reads the info under devMu.
    struct Pad {
        SDL_JoystickID id      = 0;
        SDL_Gamepad*   pad     = nullptr;
        DeviceInfo     info    {};
        bool           buttons[SDL_GAMEPAD_BUTTON_COUNT] = {};
        int16_t        axes[SDL_GAMEPAD_AXIS_COUNT]       = {};
    };
    mutable std::mutex devMu;
    std::vector<Pad>   pads;
    DeviceId           nextId = 1;
    std::atomic<uint64_t> deviceGen{0};

    void setError(const char* msg) { std::snprintf(error, sizeof(error), "%s", msg); }

    void push(DeviceId dev, EventType t, uint16_t code, int32_t v, int32_t v2 = 0) {
        Event e{};
        e.timeNs = nowNs();
        e.device = dev;
        e.type   = t;
        e.code   = code;
        e.value  = v;
        e.value2 = v2;
        ring.push(e);
    }

    // Reconcile the open set against what SDL reports connected.
    void syncDevices() {
        int count = 0;
        SDL_JoystickID* ids = SDL_GetGamepads(&count);

        // Additions.
        for (int i = 0; i < count; ++i) {
            const SDL_JoystickID id = ids[i];
            bool known = false;
            for (const auto& p : pads) if (p.id == id) { known = true; break; }
            if (known) continue;

            SDL_Gamepad* g = SDL_OpenGamepad(id);
            if (!g) continue;                      // vanished mid-enumeration

            Pad p;
            p.id       = id;
            p.pad      = g;
            p.info.id  = nextId++;
            p.info.cls = DeviceClass::Gamepad;
            p.info.vendorId  = SDL_GetGamepadVendor(g);
            p.info.productId = SDL_GetGamepadProduct(g);
            // SDL already presents one physical controller as one gamepad, so
            // there are no sibling endpoints to collapse: physId is just the
            // instance id. (The native backends DO split by HID collection —
            // that is what physId exists for.)
            p.info.physId = (uint32_t)id;
            const char* n = SDL_GetGamepadName(g);
            std::snprintf(p.info.name, sizeof(p.info.name), "%s", n ? n : "Gamepad");
            // Seed state so the first poll does not emit a storm of "changes"
            // for a pad that was already holding a stick off-centre.
            for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b)
                p.buttons[b] = SDL_GetGamepadButton(g, (SDL_GamepadButton)b);
            for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; ++a)
                p.axes[a] = SDL_GetGamepadAxis(g, (SDL_GamepadAxis)a);

            const DeviceId did = p.info.id;
            {
                std::lock_guard<std::mutex> lk(devMu);
                pads.push_back(p);
            }
            deviceGen.fetch_add(1, std::memory_order_relaxed);
            push(did, EventType::DeviceAdded, 0, (int)DeviceClass::Gamepad);
        }

        // Removals.
        for (size_t i = 0; i < pads.size();) {
            bool still = false;
            for (int k = 0; k < count; ++k) if (ids[k] == pads[i].id) { still = true; break; }
            if (still && SDL_GamepadConnected(pads[i].pad)) { ++i; continue; }

            const DeviceId did = pads[i].info.id;
            SDL_CloseGamepad(pads[i].pad);
            {
                std::lock_guard<std::mutex> lk(devMu);
                pads.erase(pads.begin() + (long)i);
            }
            deviceGen.fetch_add(1, std::memory_order_relaxed);
            push(did, EventType::DeviceRemoved, 0, (int)DeviceClass::Gamepad);
        }

        SDL_free(ids);
    }

    void pollOnce() {
        // Drives SDL's joystick layer (and device detection) without touching
        // the main event queue.
        SDL_UpdateGamepads();

        std::lock_guard<std::mutex> lk(devMu);   // pads vector is stable here
        for (auto& p : pads) {
            for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) {
                const bool now = SDL_GetGamepadButton(p.pad, (SDL_GamepadButton)b);
                if (now == p.buttons[b]) continue;
                p.buttons[b] = now;
                // code = 0-based button index, per the contract.
                push(p.info.id, EventType::Button, (uint16_t)b, now ? 1 : 0);
            }
            for (int a = 0; a < SDL_GAMEPAD_AXIS_COUNT; ++a) {
                const int16_t now = SDL_GetGamepadAxis(p.pad, (SDL_GamepadAxis)a);
                if (now == p.axes[a]) continue;
                p.axes[a] = now;
                const uint16_t usage = axisUsage((SDL_GamepadAxis)a);
                if (!usage) continue;              // axis we don't map
                // RAW logical value (-32768..32767 sticks, 0..32767 triggers).
                // Dead zones and curves are the consumer's policy, not ours.
                push(p.info.id, EventType::Axis, usage, now);
            }
        }
    }

    void run(long pollHz) {
        const auto period = std::chrono::nanoseconds(1'000'000'000LL / pollHz);
        auto next = std::chrono::steady_clock::now();
        int  sinceEnumerate = 0;
        const int enumEvery = (int)(pollHz / 4);   // re-enumerate ~4x/second

        while (!stop.load(std::memory_order_relaxed)) {
            if (sinceEnumerate-- <= 0) { syncDevices(); sinceEnumerate = enumEvery; }
            pollOnce();
            next += period;
            // If we fell behind (a long stall), resync rather than spinning to
            // catch up on a backlog of poll slots that no longer matter.
            const auto now = std::chrono::steady_clock::now();
            if (next < now) next = now + period;
            std::this_thread::sleep_until(next);
        }

        std::lock_guard<std::mutex> lk(devMu);
        for (auto& p : pads) SDL_CloseGamepad(p.pad);
        pads.clear();
    }
};

Context::Context()  = default;
Context::~Context() { shutdown(); }

bool Context::init(const Config& cfg) {
    if (m_impl) return true;
    m_impl = new Impl();
    m_impl->cfg = cfg;

    if (!cfg.gamepad) {
        m_impl->setError("hid(sdl3): gamepad disabled in Config — this backend "
                         "serves gamepads only, nothing to do");
        return false;
    }

    // Let SDL run its own joystick thread so device detection does not depend
    // on anyone pumping the main event queue (matters on Windows).
    SDL_SetHint(SDL_HINT_JOYSTICK_THREAD, "1");

    // Refcounted: coexists with a Sdl3Platform that already initialized VIDEO,
    // and works standalone in a headless build that has no window at all.
    if (!SDL_WasInit(SDL_INIT_GAMEPAD)) {
        if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "hid(sdl3): SDL_InitSubSystem(GAMEPAD) failed: %s",
                          SDL_GetError());
            m_impl->setError(buf);
            return false;
        }
        m_impl->ownsSubsystem = true;
    }

    // Keep gamepad traffic OUT of the shared event queue: we poll instead, and
    // in a headless build nobody would ever drain it.
    SDL_SetGamepadEventsEnabled(false);

    const long pollHz = envLong("HID_POLL_HZ", 1000);
    m_impl->running.store(true);
    m_impl->thread = std::thread([impl = m_impl, pollHz] { impl->run(pollHz); });
    return true;
}

void Context::shutdown() {
    if (!m_impl) return;
    m_impl->stop.store(true);
    if (m_impl->thread.joinable()) m_impl->thread.join();
    m_impl->running.store(false);
    if (m_impl->ownsSubsystem) SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    delete m_impl;
    m_impl = nullptr;
}

bool Context::running() const {
    return m_impl && m_impl->running.load();
}

size_t Context::devices(DeviceInfo* out, size_t max) const {
    if (!m_impl || !out) return 0;
    std::lock_guard<std::mutex> lk(m_impl->devMu);
    size_t n = 0;
    for (const auto& p : m_impl->pads) {
        if (n >= max) break;
        out[n++] = p.info;
    }
    return n;
}

uint64_t Context::deviceGeneration() const {
    return m_impl ? m_impl->deviceGen.load(std::memory_order_relaxed) : 0;
}

size_t Context::drain(Event* out, size_t max) {
    return m_impl ? m_impl->ring.drain(out, max) : 0;
}

uint64_t Context::dropped() const {
    return m_impl ? m_impl->ring.dropped() : 0;
}

const char* Context::lastError() const {
    return m_impl ? m_impl->error : "hid(sdl3): not initialized";
}

} // namespace hid
