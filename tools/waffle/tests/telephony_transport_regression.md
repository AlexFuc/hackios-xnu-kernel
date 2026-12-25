# Waffle QMI transport correlation and definite local admission failure

Base: 58baac707000ccab780b75e530d40c72d0a7a4af. This is a transport reliability candidate,
not an IMS implementation or a claim that calls or SMS work.

## Evidence and scope

- The existing generic QMUX/QRTR path already allocates per-client endpoints and forwards
  real service requests/responses/indications unchanged for WMS, VOICE, IMS, CSD, IMSA and
  IMSRTP when the service is actually present. No new service is advertised or queried.
  Public service and protocol error definitions: [libqmi service enum](https://www.freedesktop.org/software/libqmi/libqmi-glib/latest/enum.Service.html),
  [libqmi protocol errors](https://www.freedesktop.org/software/libqmi/libqmi-glib/latest/error.ProtocolError.html)
  and [message response constructor](https://www.freedesktop.org/software/libqmi/libqmi-glib/1.36.0/libqmi-glib-QmiMessage.html).
- The pending table stored the message ID but previously matched only client slot,
  generation and client transaction. The new regressions first fail on the original
  bridge, then pass with exact message/service matching. Shared NAS routing also used
  only the bridge transaction and consumed its entry even on a wrong endpoint.
  The shared table now validates message and current endpoint before consuming a valid
  mapping. Pending entries additionally record the assigned shared bridge transaction
  and mux, so even the same client transaction/message reused after expiry is distinct.
- The existing timeout path already removes an expired cell-location translation. An
  older response must never remove a newer translation with the same client txn. The
  regression sends a synthetic late unrelated response and verifies the subsequent
  real-form modem **error** still emerges under the expected existing translated ID.
- Local out-of-memory, full host-to-modem queue, and QRTR port allocation failure
  are all definitely before the request is sent. On Waffle only, for the six standard
  per-client services above, report the existing QMI INTERNAL error (0x0003), framed
  for the original request/service/client/channel, instead of silently pretending
  nothing happened. A queued reply is generation-checked and a direct owner is
  preserved. The error allocation itself can also fail under extreme memory pressure.
  Do not return this error after calling the link, because actual delivery is not
  proved absent. No new retransmission, operation, or fabricated success is introduced.
- Do not change the existing WDS/NAS/UIM admission rollback, request policy, or payload.
  Correlation validates only the original message before any host-side translation.
  For independent ports, identical reused client transaction/message after expiry
  remains ambiguous on the wire. We intentionally do not guess which reply belongs to
  which operation or add a retry; only multiplexed ports provide a distinct bridge txn.
- The inherited timeout result NOT_SUPPORTED (after 20 s) is not evidence of carrier
  rejection or protocol non-support. This patch does not change timeout policy.

## Reproduction (host only)

From this checkout on a Linux host with cc/c++ and ASan/UBSan:

    python3 -B tools/tests/test-annibale-bb-mux.py
    python3 -B tools/tests/test-annibale-bb-bridge.py
    python3 -B tools/tests/test-annibale-bb-activation.py
    python3 -B tools/tests/test-annibale-bb-read.py
    python3 -B tools/tests/test-annibale-bb-pds.py
    python3 -B tools/tests/test-annibale-bb-pds-measurement.py
    python3 -B tools/tests/test-annibale-bb-pds-position.py

The mux fixture compiles the actual bridge worker, policy and portable C/C++ QMUX
core with strict warnings and sanitizers against an in-memory fake router.
New regression IDs 0x7f10/0x7f11 and inert TLVs are fixture data only, never sent to
a device. It validates endpoint presence/removal, both channels, exact frame body,
indications, timeouts, different and identical reused transactions, translated error,
wrong endpoint, full queue, deliberately failed allocator and local port, owner and
a link attempted but failed. The optional --mutations rejects intentional regressions.
A pre-existing NAS response fixture now uses the request's actual message 0x33 rather
than an unrelated hard-coded 0x4d. No user or carrier account data is accessed.

## Still needed for real Phone/Messages operation

A functioning WDS/IP data connection proves only packet service. Carrier-supported
voice/SMS configuration and real on-device registration evidence are still required.
The existing generic bridge is not a substitute for the missing supported modem
in-call audio route or a validated carrier IMS configuration. Real device/OS/firmware
and network interoperability are unverified. The separate passive IMSA witness work
must be integrated and retested; never infer subscription readiness from endpoint
presence or from the aggregate RAT display alone. No active modem/network queries,
calls, messages, subscriber identifiers, entitlement or policy changes are required
for these tests.
