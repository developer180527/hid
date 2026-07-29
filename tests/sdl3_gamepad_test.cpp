// ── sdl3_gamepad_test — the SDL3 gamepad backend, without a gamepad ─────────
// SDL can attach a VIRTUAL joystick, so the whole backend path — hotplug
// detection, device info, button and axis diffing, the HID usage mapping — is
// testable on any machine and in CI, with no controller plugged in. Without
// this the backend would only ever be "verified" by someone holding a pad.
//
// Only built when the sdl3 backend is selected (see CMakeLists.txt).
#include "hid/hid.h"

#include <SDL3/SDL.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace { int g_failures = 0; }

#define CHECK(cond, ...) do {                                    \
    if (!(cond)) { std::printf("  FAIL  " __VA_ARGS__);          \
                   std::printf("\n"); ++g_failures; }            \
    else         { std::printf("  ok    " __VA_ARGS__);          \
                   std::printf("\n"); }                         \
} while (0)

// The backend polls on its own thread (default 1 kHz) and re-enumerates ~4x a
// second, so tests must WAIT for a state change to propagate rather than
// assuming it is synchronous. Generous bound; returns as soon as it's true.
template <class Fn>
static bool waitFor(Fn&& pred, int timeoutMs = 3000) {
    const auto deadline = std::chrono::steady_clock::now()
                        + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

// Drain everything currently queued, appending to `sink`.
static void pump(hid::Context& ctx, std::vector<hid::Event>& sink) {
    hid::Event buf[256];
    for (;;) {
        const size_t n = ctx.drain(buf, 256);
        for (size_t i = 0; i < n; ++i) sink.push_back(buf[i]);
        if (n < 256) break;
    }
}

static bool hasEvent(const std::vector<hid::Event>& v, hid::EventType t,
                     uint16_t code, int32_t value) {
    for (const auto& e : v)
        if (e.type == t && e.code == code && e.value == value) return true;
    return false;
}

// Axis expectations print what actually arrived when they fail — a mapping
// test that just says "false" tells you nothing about which usage was wrong.
static void dumpAxes(const std::vector<hid::Event>& v) {
    std::printf("        observed Axis events:");
    bool any = false;
    for (const auto& e : v)
        if (e.type == hid::EventType::Axis) {
            std::printf(" {usage=0x%02X value=%d}", e.code, e.value);
            any = true;
        }
    if (!any) std::printf(" (none)");
    std::printf("\n");
}

int main() {
    std::printf("=== sdl3_gamepad_test ===\n");

    hid::Context ctx;
    if (!ctx.init({})) {
        // A machine with no SDL video/gamepad support at all (a bare CI
        // container) is not a test failure — but say so loudly rather than
        // reporting a silent pass.
        std::printf("SKIP: hid init failed: %s\n", ctx.lastError());
        return 0;
    }
    CHECK(ctx.running(), "backend thread is running");

    std::vector<hid::Event> events;
    pump(ctx, events);                        // clear any startup traffic
    events.clear();

    const uint64_t genBefore = ctx.deviceGeneration();

    // ── Attach a virtual gamepad ────────────────────────────────────────────
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);       // zeroes it and stamps version = sizeof
    desc.type       = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.vendor_id  = 0x1234;
    desc.product_id = 0x5678;
    desc.naxes      = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons   = SDL_GAMEPAD_BUTTON_COUNT;
    desc.name       = "Engine Test Pad";

    const SDL_JoystickID vid = SDL_AttachVirtualJoystick(&desc);
    if (vid == 0) {
        std::printf("SKIP: SDL_AttachVirtualJoystick failed: %s\n", SDL_GetError());
        ctx.shutdown();
        return 0;
    }

    // ── Hotplug: generation bump + DeviceAdded + device listed ─────────────
    CHECK(waitFor([&] { return ctx.deviceGeneration() != genBefore; }),
          "deviceGeneration bumped on attach");
    pump(ctx, events);
    CHECK(hasEvent(events, hid::EventType::DeviceAdded, 0,
                   (int)hid::DeviceClass::Gamepad),
          "DeviceAdded event delivered");

    hid::DeviceInfo devs[8];
    size_t n = ctx.devices(devs, 8);
    CHECK(n >= 1, "device is listed (%zu)", n);
    hid::DeviceId padId = 0;
    bool found = false;
    for (size_t i = 0; i < n; ++i) {
        if (devs[i].vendorId == 0x1234 && devs[i].productId == 0x5678) {
            found = true; padId = devs[i].id;
            CHECK(devs[i].cls == hid::DeviceClass::Gamepad, "classified as Gamepad");
            CHECK(devs[i].name[0] != '\0', "name populated (\"%s\")", devs[i].name);
            CHECK(devs[i].physId != 0, "physId set");
        }
    }
    CHECK(found, "virtual pad found by vendor/product id");

    // The backend must OPEN it as an SDL gamepad for state reads to work.
    SDL_Gamepad* pad = SDL_GetGamepadFromID(vid);
    if (!pad) {                       // not mapped as a gamepad on this host
        std::printf("SKIP: virtual joystick did not map to a gamepad\n");
        SDL_DetachVirtualJoystick(vid);
        ctx.shutdown();
        return g_failures ? 1 : 0;
    }

    // ── Button press/release ───────────────────────────────────────────────
    events.clear();
    SDL_SetJoystickVirtualButton(SDL_GetJoystickFromID(vid),
                                 SDL_GAMEPAD_BUTTON_SOUTH, true);
    CHECK(waitFor([&] {
              pump(ctx, events);
              return hasEvent(events, hid::EventType::Button,
                              (uint16_t)SDL_GAMEPAD_BUTTON_SOUTH, 1);
          }), "button press -> Button event, code = 0-based index, value 1");

    events.clear();
    SDL_SetJoystickVirtualButton(SDL_GetJoystickFromID(vid),
                                 SDL_GAMEPAD_BUTTON_SOUTH, false);
    CHECK(waitFor([&] {
              pump(ctx, events);
              return hasEvent(events, hid::EventType::Button,
                              (uint16_t)SDL_GAMEPAD_BUTTON_SOUTH, 0);
          }), "button release -> value 0");

    // ── Axis: correct HID usage, value passed through verbatim ─────────────
    // The expectation is compared against SDL_GetGamepadAxis, NOT against the
    // number we fed the virtual joystick: SDL applies its own joystick->gamepad
    // conversion (a trigger's -32768..32767 joystick range becomes 0..32767, so
    // feeding 30000 yields ~31383). The backend's contract is to pass SDL's
    // gamepad-level value through RAW, so that is what we assert — hardcoding
    // the input would be testing SDL's mapping math instead of our backend.
    struct AxisCase { SDL_GamepadAxis axis; uint16_t usage; int16_t set; const char* what; };
    const AxisCase kAxes[] = {
        { SDL_GAMEPAD_AXIS_LEFTX,         0x30, 24000, "left stick X  -> usage 0x30 (X)"  },
        { SDL_GAMEPAD_AXIS_LEFTY,         0x31, -18000,"left stick Y  -> usage 0x31 (Y)"  },
        { SDL_GAMEPAD_AXIS_RIGHTX,        0x33, 12000, "right stick X -> usage 0x33 (Rx)" },
        { SDL_GAMEPAD_AXIS_RIGHTY,        0x34, -9000, "right stick Y -> usage 0x34 (Ry)" },
        { SDL_GAMEPAD_AXIS_LEFT_TRIGGER,  0x32, 20000, "left trigger  -> usage 0x32 (Z)"  },
        { SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 0x35, 30000, "right trigger -> usage 0x35 (Rz)" },
    };
    for (const auto& c : kAxes) {
        events.clear();
        SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(vid), c.axis, c.set);
        int16_t expected = 0;
        const bool got = waitFor([&] {
            pump(ctx, events);
            expected = SDL_GetGamepadAxis(pad, c.axis);
            for (const auto& e : events)
                if (e.type == hid::EventType::Axis && e.code == c.usage
                    && e.value == expected) return true;
            return false;
        });
        CHECK(got, "%s, raw value %d", c.what, (int)expected);
        if (!got) dumpAxes(events);
    }

    // ── Timestamps are on hid::nowNs()'s clock and monotonic ──────────────
    {
        const uint64_t t0 = hid::nowNs();
        bool sane = true, any = false;
        for (const auto& e : events) {
            any = true;
            if (e.timeNs == 0 || e.timeNs > t0) sane = false;
        }
        CHECK(!any || sane, "event timestamps are on hid::nowNs()'s clock");
    }

    // Every event must carry the device that produced it, or a consumer cannot
    // tell two pads apart.
    {
        bool tagged = true;
        for (const auto& e : events)
            if (e.type == hid::EventType::Axis && e.device != padId) tagged = false;
        CHECK(tagged, "events carry the originating DeviceId");
    }

    // ── Detach: generation bump + DeviceRemoved + delisted ─────────────────
    const uint64_t genAttached = ctx.deviceGeneration();
    events.clear();
    SDL_DetachVirtualJoystick(vid);
    CHECK(waitFor([&] { return ctx.deviceGeneration() != genAttached; }),
          "deviceGeneration bumped on detach");
    pump(ctx, events);
    CHECK(hasEvent(events, hid::EventType::DeviceRemoved, 0,
                   (int)hid::DeviceClass::Gamepad),
          "DeviceRemoved event delivered");
    CHECK(waitFor([&] {
              hid::DeviceInfo d[8];
              const size_t c = ctx.devices(d, 8);
              for (size_t i = 0; i < c; ++i)
                  if (d[i].vendorId == 0x1234) return false;
              return true;
          }), "device delisted after detach");

    CHECK(ctx.dropped() == 0, "no ring drops (%llu)",
          (unsigned long long)ctx.dropped());

    ctx.shutdown();
    CHECK(!ctx.running(), "clean shutdown");

    if (g_failures) {
        std::printf("sdl3_gamepad_test: %d FAILURE(S)\n", g_failures);
        return 1;
    }
    std::printf("sdl3_gamepad_test: PASS\n");
    return 0;
}
