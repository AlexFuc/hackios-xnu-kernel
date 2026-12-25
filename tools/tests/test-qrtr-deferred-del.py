#!/usr/bin/env python3
"""Host regression test for QRTR deferred DEL_SERVER/DEL_CLIENT queueing and flush ordering."""
from pathlib import Path
import re
import subprocess
import tempfile

REPO = Path(__file__).resolve().parents[2]
QRTR_C = REPO / "xnu/files/bsd/dev/annibale/annibale_qrtr.c"


def extract_block(text: str, marker: str, end_marker: str) -> str:
    i = text.index(marker)
    j = text.index(end_marker, i)
    return text[i:j]


def extract_func(text: str, sig: str) -> str:
    m = re.search(rf"^{re.escape(sig)}\s*\{{", text, re.MULTILINE)
    if not m:
        raise RuntimeError(f"function not found: {sig}")
    start = m.start()
    depth = 0
    for k in range(m.end() - 1, len(text)):
        if text[k] == "{":
            depth += 1
        elif text[k] == "}":
            depth -= 1
            if depth == 0:
                return text[start:k + 1]
    raise RuntimeError(f"unterminated function: {sig}")


def main() -> None:
    src = QRTR_C.read_text(encoding="utf-8")
    del_struct = extract_block(src, "#define QRTR_MAX_PENDING_DEL 128", "#define QRTR_MAX_LINKS")
    defer_fn = extract_func(src, "qrtr_defer_del(uint32_t type, uint32_t from_port, uint32_t to_node, uint32_t to_port,\n    const void *data, uint32_t length, int err)")
    flush_fn = extract_func(src, "qrtr_flush_dels(uint32_t filter_node)")

    # Include preceding static declaration lines so extracted functions compile verbatim.
    defer_fn = "static void\n" + defer_fn
    flush_fn = "static int\n" + flush_fn

    test_c = f"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define QRTR_NODE_NONE 0xffffffffu
#define QRTR_CONTROL   0xfffffffeu
#define QRTR_DATA      1u
#define QRTR_DEL_CLIENT 3u
#define QRTR_DEL_SERVER 5u
#define QRTR_US        1u

struct qrtr_control {{
    uint32_t command;
    uint32_t words[4];
}};

static int qrtr_lock;
static void lck_mtx_lock(int *l) {{ (void)l; }}
static void lck_mtx_unlock(int *l) {{ (void)l; }}

struct tx_rec {{
    uint32_t type, from_port, to_node, to_port, length;
    uint8_t data[sizeof(struct qrtr_control)];
}};
static struct tx_rec tx_log[64];
static unsigned tx_count;
static int fail_next_err;
static unsigned fail_remaining;

static int qrtr_out_packet(uint32_t type, uint32_t from_port, uint32_t to_node, uint32_t to_port,
    const void *data, uint32_t length) {{
    if (fail_remaining > 0) {{
        fail_remaining--;
        return fail_next_err;
    }}
    assert(tx_count < 64 && length <= sizeof(struct qrtr_control));
    struct tx_rec *r = &tx_log[tx_count++];
    r->type = type;
    r->from_port = from_port;
    r->to_node = to_node;
    r->to_port = to_port;
    r->length = length;
    memcpy(r->data, data, length);
    return 0;
}}

{del_struct}
{defer_fn}
{flush_fn}

static int qrtr_send_shim(uint32_t from_port, uint32_t node, uint32_t to, const void *data, uint32_t length) {{
    int rerr = qrtr_flush_dels(node);
    if (rerr != 0) return rerr;
    return qrtr_out_packet(QRTR_DATA, from_port, node, to, data, length);
}}

int main(void) {{
    struct qrtr_control del_srv = {{ .command = QRTR_DEL_SERVER, .words = {{ 3, 1, QRTR_US, 0x4001 }} }};
    struct qrtr_control del_cli = {{ .command = QRTR_DEL_CLIENT, .words = {{ QRTR_US, 0x4001, 0, 0 }} }};
    uint8_t payload[4] = {{ 1, 2, 3, 4 }};

    /* Queue DEL_SERVER and DEL_CLIENT on EAGAIN, verify dedup. */
    qrtr_defer_del(QRTR_DEL_SERVER, QRTR_CONTROL, 0, QRTR_CONTROL, &del_srv, sizeof(del_srv), EAGAIN);
    qrtr_defer_del(QRTR_DEL_SERVER, QRTR_CONTROL, 0, QRTR_CONTROL, &del_srv, sizeof(del_srv), EAGAIN);
    qrtr_defer_del(QRTR_DEL_CLIENT, 0x4001, 0, QRTR_CONTROL, &del_cli, sizeof(del_cli), EAGAIN);
    assert(qrtr_del_deferred == 2u);

    /* If flush still hits EAGAIN, qrtr_send blocks QRTR_DATA instead of leaking ahead of deletes. */
    fail_next_err = EAGAIN;
    fail_remaining = 1u;
    assert(qrtr_send_shim(0x4002, 0, 41, payload, sizeof(payload)) == EAGAIN);
    assert(tx_count == 0u);

    /* Once link accepts packets again, both deletes flush BEFORE QRTR_DATA. */
    assert(qrtr_send_shim(0x4002, 0, 41, payload, sizeof(payload)) == 0);
    assert(tx_count == 3u);
    assert(tx_log[0].type == QRTR_DEL_SERVER && tx_log[0].to_node == 0);
    assert(tx_log[1].type == QRTR_DEL_CLIENT && tx_log[1].from_port == 0x4001);
    assert(tx_log[2].type == QRTR_DATA && tx_log[2].to_port == 41);
    assert(qrtr_del_dropped == 0u);

    /* Subsequent send emits only QRTR_DATA (pending queue drained). */
    assert(qrtr_send_shim(0x4002, 0, 41, payload, sizeof(payload)) == 0);
    assert(tx_count == 4u && tx_log[3].type == QRTR_DATA);

    /* Node filter leaves deletes for other nodes queued. */
    qrtr_defer_del(QRTR_DEL_CLIENT, 0x4003, 5, QRTR_CONTROL, &del_cli, sizeof(del_cli), EAGAIN);
    assert(qrtr_send_shim(0x4002, 0, 41, payload, sizeof(payload)) == 0);
    assert(tx_count == 5u && tx_log[4].type == QRTR_DATA);
    assert(qrtr_flush_dels(5) == 0);
    assert(tx_count == 6u && tx_log[5].type == QRTR_DEL_CLIENT && tx_log[5].to_node == 5);

    puts("PASS: QRTR deferred DEL_SERVER/DEL_CLIENT dedup, backpressure, node filter, and flush-before-data");
    return 0;
}}
"""
    with tempfile.TemporaryDirectory(prefix="qrtr-del-") as td:
        cpath = Path(td) / "test.c"
        exe = Path(td) / "test"
        cpath.write_text(test_c, encoding="utf-8")
        subprocess.run(
            ["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", str(cpath), "-o", str(exe)],
            check=True,
        )
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
