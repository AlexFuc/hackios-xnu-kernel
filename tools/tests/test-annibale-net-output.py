"""Exercise the actual generic en0 output callback with stubbed kernel APIs.

The fixture never opens a socket, invokes real drivers, or exercises any auth.
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

SOURCE = Path(__file__).resolve().parents[2] / "xnu/files/bsd/dev/annibale/annibale_net.c"
STUBS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <string.h>
typedef int errno_t;
typedef void *ifnet_t;
struct mbuf { size_t length; unsigned freed; };
typedef struct mbuf *mbuf_t;
#define ANNIBALE_NET_FRAME_MAX 1514
#define DLT_EN10MB 1
static bool net_link_up, reject_tx, link_changes_at_lock;
static int net_tx_lock;
static struct { unsigned sent, sent_bytes, dropped_out; } net_count;
static unsigned tx_calls, tap_calls, trace_calls, locks, unlocks, stat_packets, stat_bytes, stat_errors;
static bool link_transmit(mbuf_t packet, size_t length) {
    assert(packet && packet->freed == 0 && packet->length == length);
    assert(locks == unlocks + 1);
    tx_calls++;
    return !reject_tx;
}
static const struct fixture_link { bool (*transmit)(mbuf_t, size_t); } link = {link_transmit};
static const struct fixture_link *net_link = &link;
static size_t mbuf_pkthdr_len(mbuf_t packet) { return packet->length; }
static void bpf_tap_out(ifnet_t ifp, int type, mbuf_t packet, void *header, int len) {
    (void)ifp; (void)type; (void)packet; (void)header; (void)len; tap_calls++;
}
static void trace_packet(mbuf_t packet, size_t length) {
    assert(packet->length == length); trace_calls++;
}
static void lck_mtx_lock(int *lock) {
    assert(lock == &net_tx_lock && locks == unlocks); locks++;
    if (link_changes_at_lock) net_link_up = false;
}
static void lck_mtx_unlock(int *lock) {
    assert(lock == &net_tx_lock && locks == unlocks + 1); unlocks++;
}
static void ifnet_stat_increment_out(ifnet_t ifp, unsigned packets, uint32_t bytes, unsigned errors) {
    (void)ifp; stat_packets += packets; stat_bytes += bytes; stat_errors += errors;
}
static void mbuf_freem(mbuf_t packet) { assert(packet->freed == 0); packet->freed++; }
"""
MATRIX = r"""
static void run(size_t length, bool up, bool rejected, bool down_at_lock,
    int expected, unsigned expected_calls, bool expected_tap) {
    struct mbuf packet = { .length = length, .freed = 0 };
    memset(&net_count, 0, sizeof(net_count));
    tx_calls = tap_calls = trace_calls = locks = unlocks = 0;
    stat_packets = stat_bytes = stat_errors = 0;
    net_link_up = up; reject_tx = rejected; link_changes_at_lock = down_at_lock;
    int rc = net_output(NULL, &packet);
    assert(rc == expected);
    assert(packet.freed == 1 && locks == unlocks);
    assert(tx_calls == expected_calls);
    assert(tap_calls == (unsigned)expected_tap && trace_calls == tap_calls);
    assert(net_count.sent == (unsigned)(rc == 0));
    assert(net_count.sent_bytes == (rc == 0 ? length : 0));
    assert(net_count.dropped_out == (unsigned)(rc != 0));
    assert(stat_packets == net_count.sent && stat_bytes == net_count.sent_bytes);
    assert(stat_errors == net_count.dropped_out);
}
int main(void) {
    run(64, true, false, false, 0, 1, true);
    run(1514, true, false, false, 0, 1, true);
    run(1515, true, false, false, EMSGSIZE, 0, false);
    run(64, false, false, false, ENETDOWN, 0, false);
    run(64, true, false, true, ENETDOWN, 0, true);
    run(64, true, true, false, ENOBUFS, 1, true);
    run(1515, false, false, false, EMSGSIZE, 0, false);
    return 0;
}
"""


class NetOutputTest(unittest.TestCase):
    def test_production_callback(self):
        source = SOURCE.read_text(encoding="utf-8")
        start = source.index("static errno_t\nnet_output(")
        end = source.index("\n/* A frame has arrived. */", start)
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "net-output.exe"
            subprocess.run(
                ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-x", "c", "-", "-o", str(exe)],
                input=STUBS + source[start:end] + MATRIX, text=True, check=True,
            )
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
