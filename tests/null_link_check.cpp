// ── null_link_check — the null backend must resolve the WHOLE contract ──────
// Links every public hid symbol against hid_null.cpp on every platform.
// The null backend is what Windows/Linux build until their real backends
// exist; a Context method implemented only in a platform backend otherwise
// becomes a link error discovered at port time (audit C.3: deviceGeneration
// was declared in hid.h, defined in hid_iohid.cpp only). Success here IS
// the test — behavior is trivially no-op by design.
#include <hid/hid.h>

#include <cstdio>

int main() {
    hid::Context ctx;
    const bool up = ctx.init({});          // null backend: false by design

    hid::DeviceInfo devices[4];
    hid::Event      events[8];
    (void)ctx.devices(devices, 4);
    (void)ctx.drain(events, 8);
    (void)ctx.dropped();
    (void)ctx.deviceGeneration();          // the C.3 symbol
    (void)ctx.lastError();
    (void)ctx.running();
    (void)hid::nowNs();
    ctx.shutdown();

    std::printf("hid_null_link_check: OK (init=%d, no-op backend)\n", (int)up);
    return 0;
}
