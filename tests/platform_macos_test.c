/* Exercise the real utun framing code without requiring a privileged device. */
#include <assert.h>
#include <errno.h>
#include "../src/config.h"

#ifdef __APPLE__
#include "../src/platform.c"

volatile sig_atomic_t xt_stop;

static void test_frames(void) {
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0);
    XtDevice dev = {.fd = pair[0]};
    assert(fcntl(dev.fd, F_SETFL, O_NONBLOCK) == 0);
    unsigned char packet[XT_MTU_MAX] = {0x45, 0, 0, 1};
    unsigned char wire[sizeof(packet) + 5], out[sizeof(packet)];
    assert(xt_device_read(&dev, out, sizeof(out)) == 0);
    assert(xt_device_write(&dev, packet, sizeof(packet)) == sizeof(packet));
    assert(read(pair[1], wire, sizeof(wire)) == sizeof(packet) + 4);
    assert(memcmp(wire, "\0\0\0\2", 4) == 0);
    assert(memcmp(wire + 4, packet, sizeof(packet)) == 0);
    assert(write(pair[1], wire, sizeof(packet) + 4) == sizeof(packet) + 4);
    assert(xt_device_read(&dev, out, sizeof(out)) == sizeof(packet));
    assert(memcmp(out, packet, sizeof(packet)) == 0);
    wire[sizeof(wire)-1] = 1;
    assert(write(pair[1], wire, sizeof(wire)) == sizeof(wire));
    assert(xt_device_read(&dev, out, sizeof(out)) == 0);
    wire[3] = AF_INET6;
    assert(write(pair[1], wire, 24) == 24);
    assert(xt_device_read(&dev, out, sizeof(out)) == 0);
    assert(write(pair[1], wire, 3) == 3);
    assert(xt_device_read(&dev, out, sizeof(out)) == 0);
    close(pair[0]);
    close(pair[1]);
    puts("PASS macOS utun IPv4 framing, bounds and nonblocking reads");
}
#endif

/* Compile the same transaction against deterministic kernel and resolver
   substitutes so rollback can also be tested on non-Darwin hosts. */
typedef struct {
    int index, uplink;
    char name[16];
    uint32_t endpoint, gateway;
    XtRoute routes[XT_MAX_ROUTES];
    unsigned route_count;
    void *dns_store;
} FakeDevice;
typedef struct { int index, host; uint32_t gateway; int cloned; } FakePath;
static int fail_step, existing, cloned, host_owned, halves, dns_live;
static int lookup(uint32_t ip, FakePath *p) {
    /* Protocol-cloned host routes disappear once a covering /1 is installed. */
    int live_clone = cloned && !existing && !host_owned && halves < 2;
    *p = (FakePath){2, existing || host_owned || live_clone, 42, live_clone};
    if (ip == 9) p->index = fail_step == 5 ? 2 : 7;
    else if (halves == 2 && fail_step == 4) p->index = 7;
    return 1;
}
static int bypass(int index, uint32_t gateway, int via, const XtRoute *r, int add) {
    assert(index == 2 && gateway == 42 && via && r->prefix == 32 && r->network == 8);
    if (add && (existing || fail_step == 7)) { errno = EEXIST; return 0; }
    assert(host_owned != add);
    if (add && fail_step == 1) { errno = EIO; return 0; }
    host_owned = add;
    return 1;
}
static int change(FakeDevice *d, const XtRoute *r, int add) {
    assert(d->index == 7 && (existing || host_owned));
    assert(r->prefix == 1 && r->network == (unsigned)(add ? halves : halves-1) << 31);
    if (add && fail_step == halves + 2) { errno = EEXIST; return 0; }
    halves += add ? 1 : -1;
    return 1;
}
static int resolver(FakeDevice *d, uint32_t ip) {
    assert(ip == 9);
    d->dns_store = &dns_live;
    dns_live = 1;
    return fail_step != 6;
}
#define XtDevice FakeDevice
#define MacPath FakePath
#define mac_lookup lookup
#define mac_route bypass
#define route_change change
#define mac_dns resolver
#define CFRelease(ptr) (*(int *)(ptr) = 0)
#define mac_full_routes test_install
#define mac_remove_routes test_remove
#include "../src/mac_routes.inl"

int main(void) {
#ifdef __APPLE__
    test_frames();
#endif
    XtConfig cfg = {.endpoint_address = 8, .dns_address = 9};
    for (existing = 0; existing <= 1; ++existing) {
        for (cloned = 0; cloned <= 1; ++cloned) {
            if (existing && cloned) continue;
            for (fail_step = 0; fail_step <= 7; ++fail_step) {
                FakeDevice d = {.index = 7};
                char error[256] = {0};
                int ok = test_install(&d, &cfg, error);
                assert(ok == (!fail_step || (existing && (fail_step == 1 || fail_step == 7))));
                if (!existing && fail_step == 7) assert(strstr(error, "conflicting route"));
                if (ok) {
                    assert(halves == 2 && dns_live && host_owned == !existing);
                    test_remove(&d);
                } else assert(error[0]);
                assert(!halves && !host_owned && !dns_live && !d.route_count);
                test_remove(&d);
            }
        }
    }
    puts("PASS macOS full routing, existing endpoint preservation and rollback");
    return 0;
}
