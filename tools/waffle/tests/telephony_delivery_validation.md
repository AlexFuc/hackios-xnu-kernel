# Telephony client admission and reply-delivery integrity

Base: Wave44 0d6515c79b1c3972a6590b319d13bc6aa54f1e82.

## Why this is a real transport correction

The Wave44 acceptance aggregate found the local IMS, IMSA, VOICE and WMS
services, but no IMSA status observation. Network registration and actual
calls/messages were unverified; the data-connected sample was not obtained.
That does not show that CommCenter attempted an IMSA request, that the link
accepted it, or that a genuine response reached the host. Endpoint presence
is not carrier permission or registration.

Two independent pure host fault-injection cases exposed actual defects in
the existing bridge:

1. A CTL GetClientID reply was constructed after allocating a client, but
   bb_push could fail due to allocation failure or a full host-output queue.
   The unused client remained open even though its ID never entered a
   host frame. After 129 failed allocations the old fixture reports
   open=128 initial=1 restored_ctl_error=5 (client IDs exhausted). The
   repaired bridge rolls back only the freshly allocated client, under
   the same lock and only when its reply was not queued. Restoring memory
   gives open=2 initial=1 restored_ctl_error=0, with the older legitimate
   client preserved and the normal service path working. This applies to
   Waffle's local allocation failure. It does not revoke an already queued
   ACK or claim to know whether a queued ACK was subsequently consumed.

2. A timeout reply that failed to enter the host queue still set the old
   pending entry's answered flag. The real later reply was then suppressed;
   the old fixture receives zero responses. For Waffle's per-client WMS,
   VOICE, IMS, CSD, IMSA, IMSRTP standard routes only, keep a failed timeout
   delivery distinct from an answer actually queued. Accept a genuine
   response with exactly the existing slot/generation/service/txn/message
   and endpoint checks. Retain its recovery record until the real response
   has actually entered the host queue, and suppress duplicates within
   the existing 120s late window. If its enqueue also fails, do not claim
   a reply was delivered. A separate new request with a distinct txn or
   message remains independent; NAS shared-mux and WDS behavior unchanged.

   If another request with the identical direct-port wire key arrives
   while the older response remains unresolved, the bridge cannot safely
   correlate two independent operations on that key. Refuse only the
   definitely unsent new request with the existing QMI INTERNAL error; no
   new sends or retries. If this error cannot enter the host queue, the old
   real response remains eligible. Once the error is queued, the old
   operation's outcome is still unknown, but the wire key has a host
   completion. Do not allow another identical operation until the old
   real response arrives or the bounded late window ends. The worker
   rechecks never-attempted queued work in case the timeout was lost after
   admission. Once resolved, an explicitly new request may use the key.

   As before, a direct-port response with exactly the same key as an
   already-sent new request, or after the pending table evicts/expires the
   old record, is fundamentally ambiguous on the wire. No artificial
   modem state or claim of exactly-once network execution is made.
   Normal successfully queued timeout behavior is unchanged; no additional
   retransmissions, subscription operations or status queries are created.

Both failures are demonstrated in the actual existing fake QRTR/bridge
worker, not by a model that reimplements production logic. These are real
local transport bugs; neither has yet been tied to the live W44 symptom.

## New read-only aggregate route evidence

The separate kern.annibale.bb_tel_route sysctl emits a fixed schema=1
with aggregate counters only. It does not open clients, issue requests,
change subscriptions or inspect any real message payload. It retains no
subscriber/slot/CID/transaction/port/number/address or free-form text.
Counts are per boot, uint32 like the older diagnostic counters; modem
restart does not reset them. current is a local snapshot of open/current
transport clients, not SIM count. alloc_ack and resp_queued mean a frame
entered the local host queue, not that a host application consumed it.
send_ok means an existing call to the local QRTR send returned zero, not
network delivery or registration. rx_resp/rx_ind count endpoint- and
frame-valid real-shaped traffic before suppression/queue admission.

Each named standard service row has field order:

    current,alloc_req,alloc_ack,alloc_refused,alloc_drop,req_queued,
    send_try,send_ok,rx_resp,rx_ind,resp_queued,ind_queued,
    timeout_ack,timeout_drop,late_queued,reuse_block,late_suppressed

alloc_req counts valid local allocation handling with a constructed
reply. alloc_drop counts a new allocation whose ACK was never queued.
timeout_drop counts standard routes whose timeout reply was not queued;
late_queued counts a real recovery reply admitted to the host queue.
reuse_block is the number of definite unsent conflicting requests;
late_suppressed includes the old reply after a separately queued refusal
and actual duplicates while the recovered key remains resolved.

The four IMSA request counters are solely existing admitted message IDs,
not their contents or a claim of subscription binding success: registration
status, service status, indication registration, and bind. Public
[libqmi IMSA source](https://github.com/linux-mobile-broadband/libqmi/blob/main/data/qmi-service-imsa.json)
documents these definitions. No message is generated from a counter.

ctl_version_req counts existing GetVersionInfo requests without changing
the inherited CTL policy. The upstream
[libqmi QRTR endpoint](https://github.com/linux-mobile-broadband/libqmi/blob/main/src/libqmi-glib/qmi-endpoint-qrtr.c)
does not answer version information with fabricated major/minor values;
[QmiDevice](https://github.com/linux-mobile-broadband/libqmi/blob/main/src/libqmi-glib/qmi-device.c)
checks local available services instead. Wave44's empty CTL success is a
possible compatibility gap, but evidence does not establish that CommCenter
requests it or how changing it affects established data. No version is
invented and no initialization-policy experiment is included.

Interpretation: endpoint presence plus zero valid client attempts suggests
the missing host path is before transport; attempted allocations without
ACKs differentiate local admission/availability; existing admitted requests
without successful link send isolate the next boundary; real responses
versus admitted host frames distinguish receive/delivery. The original
bb_ims witness remains independent. Nothing here proves or creates IMS
registration, operator provisioning, support for a private Apple protocol,
SMS, a call, or an in-call modem audio route.

## Host validation

Run python3 -B tools/tests/test-annibale-bb-mux.py. The actual bridge,
policy and portable C/C++ core compile with strict warnings and ASan/UBSan
against an in-memory fake router. Tests exercise allocation ACK OOM and full
queue, preservation of an existing client, successful recovery, failed
timeout enqueue, wrong endpoint, different message/same txn, exact-key
reuse and duplicate rejection, late actual reply enqueue failure, failed
unsent-error enqueue, pre-send queue race, expiry, and full status queue;
read-only aggregation checks count and schema without opening/sending.

The full original mutation suite plus targeted faults must reject the
regressions. All existing IMSA, Baseband, WDS/IPA and public probe tests
remain independent. No actual handset, subscriber details, calls, SMS,
modem/network queries, carrier changes, or device activity are needed.
