/*
 * Optional Waffle diagnostic. Only the modem worker opens, sends and closes.
 * No QMUX client IDs, shared ports, profiles or network registration requests.
 * Each binding is a wire value, never a physical slot or a DDS inference.
 */
static uint32_t bb_imsa_probe_arg;
static const uint16_t bb_probe_ops[] = { 0x33, 0x34, 0x22, 0x20, 0x21 };
struct bb_probe_client {
    annibale_qrtr_port *port;
    uint64_t generation, due, reg_at, svc_at;
    uint32_t node, remote, failures;
    uint16_t txn, pending, last_op, error;
    unsigned step;
    bool bound, failed, newer_ind;
    int reg, sms, voice, ims_error;
};
static bb_probe_client bb_probes[2];

static bool
bb_probe_current(const bb_probe_client &p)
{
    uint32_t node, remote;
    return p.generation && p.generation == annibale_qrtr_mpss_server_find(BB_IMSA_SERVICE, &node, &remote)
        && node == p.node && remote == p.remote;
}

/* Leave port destruction to the worker, outside bb_lock. */
static void
bb_probe_forget(bb_probe_client &p)
{
    p.bound = false;
    p.reg_at = p.svc_at = 0;
    p.reg = p.sms = p.voice = p.ims_error = -1;
    p.pending = 0;
    p.step = 0;
    p.due = 0;
    p.failed = false;
}

static void
bb_probe_fail(bb_probe_client &p, uint16_t error)
{
    bb_probe_forget(p);
    p.failed = true;
    p.error = error;
    p.failures++;
    clock_interval_to_deadline(30, kSecondScale, &p.due);
}

/* Strict response result and, for GetBind, exactly one uint32 binding.
 * Never apply the NAS NO_EFFECT exception to IMSA. */
static bool
bb_probe_result(const uint8_t *s, size_t len, unsigned sub, uint16_t &error)
{
    bool result = false, binding = false;
    for (size_t at = BBQ_SDU_HDR; at < len;) {
        if (len - at < 3) return false;
        uint8_t tag = s[at];
        uint32_t width = bbq_rd16(s + at + 1);
        at += 3;
        if (width > len - at) return false;
        if (tag == 2) {
            if (result || width != 4) return false;
            result = true;
            uint32_t rc = bbq_rd16(s + at);
            error = (uint16_t)bbq_rd16(s + at + 2);
            if (rc > 1 || ((rc == 0) != (error == 0))) return false;
        } else if (tag == 0x10 && bbq_rd16(s + 3) == 0x34) {
            if (binding || width != 4 || bbq_rd32(s + at) != sub) return false;
            binding = true;
        }
        at += width;
    }
    return result && !error && (bbq_rd16(s + 3) != 0x34 || binding);
}

static void
bb_probe_receive(void *context, uint32_t node, uint32_t remote, const void *data, size_t len)
{
    const unsigned sub = (unsigned)(uintptr_t)context - 1u;
    if (sub > 1 || !data || len < BBQ_SDU_HDR) return;
    const auto *s = static_cast<const uint8_t *>(data);
    const uint16_t msg = (uint16_t)bbq_rd16(s + 3);
    const bool ind = s[0] == BBQ_INDICATION;
    if (ind ? (msg != 0x23 && msg != 0x24) : s[0] != BBQ_RESPONSE) return;

    IOLockLock(bb_lock);
    auto &p = bb_probes[sub];
    if (!p.port || p.failed || !bb_probe_current(p) || p.node != node || p.remote != remote ||
        (ind ? !p.bound : (!p.pending || p.pending != msg || bbq_rd16(s + 1) != p.txn))) {
        IOLockUnlock(bb_lock);
        return;
    }
    uint16_t error = 0;
    if (bbq_rd16(s + 5) != len - BBQ_SDU_HDR ||
        (!ind && !bb_probe_result(s, len, sub, error))) {
        bb_probe_fail(p, error);
        IOLockUnlock(bb_lock);
        return;
    }
    if (msg == 0x34) p.bound = true;
    if (ind || msg == 0x20 || msg == 0x21) {
        bb_imsa_observation o;
        if (!p.bound || bb_imsa_observe(s, (uint32_t)len, &o) != BB_IMSA_OBSERVED) {
            bb_probe_fail(p, 0);
            IOLockUnlock(bb_lock);
            return;
        }
        if (ind && p.pending == (o.kind == BB_IMSA_REGISTRATION ? 0x20 : 0x21)) p.newer_ind = true;
        if (ind || !p.newer_ind) {
            if (o.kind == BB_IMSA_REGISTRATION) {
                p.reg = o.registration;
                p.ims_error = o.registration_error;
                p.reg_at = mach_absolute_time();
            } else {
                p.sms = o.sms;
                p.voice = o.voice;
                p.svc_at = mach_absolute_time();
            }
        }
    }
    if (!ind) {
        p.pending = 0;
        p.due = 0;
        if (++p.step == sizeof(bb_probe_ops) / sizeof(bb_probe_ops[0])) {
            p.step = 3; /* Refresh status only, never rebind a live client. */
            clock_interval_to_deadline(60, kSecondScale, &p.due);
        }
    }
    IOLockUnlock(bb_lock);
}

static void
bb_probe_poll(unsigned sub)
{
    auto &p = bb_probes[sub];
    IOLockLock(bb_lock);
    bool enabled = bb_imsa_probe_arg == 1 && annibale_platform_is_waffle();
    if (!enabled || !bb_probe_current(p)) {
        bb_probe_forget(p);
        p.generation = 0;
        p.error = p.last_op = 0;
    } else if (p.pending && mach_absolute_time() >= p.due) {
        bb_probe_fail(p, 0);
    }
    if (p.port && (!p.generation || p.failed)) {
        auto *old = p.port;
        p.port = NULL;
        IOLockUnlock(bb_lock);
        annibale_qrtr.close(old);
        IOLockLock(bb_lock);
    }
    if (!enabled || p.pending || mach_absolute_time() < p.due) {
        IOLockUnlock(bb_lock);
        return;
    }
    if (!p.port) {
        p.generation = annibale_qrtr_mpss_server_find(BB_IMSA_SERVICE, &p.node, &p.remote);
        if (!p.generation || !p.remote) {
            IOLockUnlock(bb_lock);
            return;
        }
        IOLockUnlock(bb_lock);
        auto *port = annibale_qrtr.open(bb_probe_receive, NULL, (void *)(uintptr_t)(sub + 1u));
        IOLockLock(bb_lock);
        p.port = port;
        if (!port || !bb_probe_current(p)) {
            bb_probe_fail(p, 0);
            IOLockUnlock(bb_lock);
            return;
        }
        p.failed = false;
    }
    uint8_t s[BBQ_SDU_HDR + 8] = {};
    if (++p.txn == 0) ++p.txn;
    p.last_op = p.pending = bb_probe_ops[p.step];
    p.newer_ind = false;
    p.error = 0;
    s[0] = BBQ_REQUEST;
    bbq_wr16(s + 1, p.txn);
    bbq_wr16(s + 3, p.pending);
    if (p.pending == 0x33) {
        s[5] = 7;
        s[7] = 0x10;
        s[8] = 4;
        bbq_wr32(s + 10, sub);
    } else if (p.pending == 0x22) {
        const uint8_t flags[] = { 0x10, 1, 0, 1, 0x11, 1, 0, 1 };
        s[5] = sizeof(flags);
        memcpy(s + BBQ_SDU_HDR, flags, sizeof(flags));
    }
    clock_interval_to_deadline(10, kSecondScale, &p.due);
    auto *port = p.port;
    uint32_t node = p.node, remote = p.remote;
    IOLockUnlock(bb_lock);
    if (annibale_qrtr.send(port, node, remote, s, BBQ_SDU_HDR + s[5])) {
        IOLockLock(bb_lock);
        if (p.pending) bb_probe_fail(p, 0);
        IOLockUnlock(bb_lock);
    }
}
