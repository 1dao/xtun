/* Exercise the real utun framing code without requiring a privileged device. */
#include "../src/platform.c"
#include <assert.h>

volatile sig_atomic_t xt_stop;

int main(void) {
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
    return 0;
}
