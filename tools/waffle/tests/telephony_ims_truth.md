# Waffle phone/SMS readiness: truthful diagnostic candidate (58baac7)

## Scope

The user's mobile data works but phone calls/SMS do not. This isolated
candidate removes source-proven false readiness and adds passive read-only
IMSA observations. It **does not** claim to implement or establish IMS,
VoLTE/VoNR, SMS over IMS, CS/EPS fallback, emergency calling, or in-call
audio. Do not deploy as a replacement for the known-working data bundle
until real-device data and registration regression gates are separately
satisfied.

## Source evidence

* `tools/waffle/pack_waffle.py` full/live use `waffle_bb=1 modem_nas_usage=2`.
  `AnnibaleBasebandClients.inc` also defaults SM8650 to data-centric.
  The NAS policy documents a prior failure in voice-centric, IMS-absent
  operation (5G departure and MPSS assert). Keep this proven data-centric
  choice; do not flip usage/domain/carrier configuration as a guess.
* `annibale_waffle_modem_ops.inc` makes `modem_bb_arg=1`.
  The standalone WMS registration/voice helpers then are not the
  CommCenter service owner; the QMUX/QRTR bridge is. Kernel standalone
  WMS counts are not evidence the Messages app received SMS.
* Existing Waffle bridge rewrote genuine NAS 0x0073 error to success,
  0x0074 NO_SRV/zero IMS masks to ready, broadcast synthetic 0x0074 from
  generic WDS success/registration, changed LTE/NR VoPS 0/absent to 1,
  upgraded PS-only domain to CS+PS, and changed secondary CS detach to
  attached. Ordinary internet PDN is not proof of IMS registration,
  especially on a different subscription. Even public VoPS capability
  is not the same as registration.
* This candidate passes these exact modem bytes through, including errors,
  missing TLVs, existing positive or negative bits and PS-only/CS-detached
  states. No synthetic readiness on a WDS start or stop. Retains existing
  NAS use preference, dual-NAS shared-port ownership, data attach/profile
  and WDS/IPA reconciliation, including unrelated cell-location format
  translation. The old `nas_vops=0/0` status field now truthfully counts
  zero fabricated patches, not measured VoPS support.
* The repository's generic per-client QRTR routing can forward VOICE,
  WMS, IMS settings and IMSA if the real modem advertises them. A routed
  voice request or SMS result is not proof of carrier service. There is
  no demonstrated complete IMS DCM (32-bit QRTR service 0x302), carrier
  provision/registration lifecycle or modem-to-iOS call audio path.
  App playback/capture graph functionality is not modem voice routing.
  Apple's private AUDIO service otherwise returns unsupported; its
  historical NotifyIpVersion bookkeeping acknowledgement does not prove
  an RTP stream or in-call audio. Do not synthesize missing call/SMS
  success or disable carrier/backend protections.

Open-source protocol references (primary project definitions):
- [libqmi IMSA messages](https://github.com/linux-mobile-broadband/libqmi/blob/main/data/qmi-service-imsa.json)
- [libqmi IMSA enums](https://github.com/linux-mobile-broadband/libqmi/blob/main/src/libqmi-glib/qmi-enums-imsa.h)
- [libqmi service IDs](https://github.com/linux-mobile-broadband/libqmi/blob/main/src/libqmi-glib/qmi-enums.h)
- [libqmi IMS settings](https://github.com/linux-mobile-broadband/libqmi/blob/main/data/qmi-service-ims.json)
- [Archived upstream IMSD architecture](https://github.com/Biktorgj/imsd) (its current postmarketOS GitLab location was not accessible to the web search; archive maps the distinct required subsystems, not proof of SM8650-specific support). IMS configuration, IMSA state, WDS IMS session, DCM service, per-carrier provisioning and actual voice mixer/audio need separate validated work.

## Read-only diagnostics

On Waffle bridge only: `sysctl kern.annibale.bb_ims` returns a fixed
numeric schema. The query is **local kernel state only**, no new QRTR packet
or modem request. No phone numbers, message contents, SIM identity, operator
identity, network address or IMS error message copied or logged.

- `ims_service, imsa_service, voice_service, wms_service, csd_service`:
  0/1 for selected MPSS QRTR endpoint currently in existing server table,
  not carrier registration or actual service usability.
- `imsa_observed, imsa_errors, imsa_invalid`: per-boot count of
  successfully decoded genuine status frames, QMI status-query failures,
  or malformed known status frame; not call or messaging counters.
- `reg_raw`: last valid routed IMSA registration event/response's
  raw enum 0 not registered, 1 registering, 2 registered, 3 limited,
  -1 unknown/absent/error/no longer current endpoint/client. Separate
  `reg_ch, reg_age_ms, reg_qmi_error` describe that witness. The separate
  `reg_ims_error` is the optional modem-reported numeric IMS registration
  error (-1 absent), not a QMI transport error. No free-form text is retained.
- `sms_raw, voice_raw`: last valid routed IMSA services-status event's
  values 0 unavailable, 1 limited, 2 available, -1 unknown.
  `svc_ch, svc_age_ms, svc_qmi_error` describe the independent witness.
  QMI error (if any) is numeric; unknown -1, no QMI error 0.
- Channel is a QMUX transport channel, not a SIM binding. Do not combine
  registration and service witnesses as a per-SIM ready boolean. Timestamp
  age and endpoint/client lifecycle matter; no current witness should be
  reported as current registration merely due to observed value. Closed or
  replaced clients, bridge reset, service loss invalidate witness data.
- Parser uses actual IMSA response 0x20/0x21 and indication 0x23/0x24
  framing and public enum/tag widths; strict unique result TLV with success
  vs error consistency, unique status TLVs, full bounds; unknown omitted
  data stays unknown, never treated as success. It observes only messages
  accepted by the original QRTR client routing. No new IMS activation,
  registration requests, SMS, dial, hang-up, radio changes or service
  configuration transactions. A zero observation count says only that
  this passive bridge has no evidence. It does not prove IMS is absent.
  A separately authorized future device investigation can establish real
  subscription ownership and appropriate status-query endpoints.

## Host gates and next verification

```sh
UBSAN_OPTIONS=halt_on_error=1 ASAN_OPTIONS=halt_on_error=1 python3 tools/tests/test-annibale-bb-imsa.py
UBSAN_OPTIONS=halt_on_error=1 ASAN_OPTIONS=halt_on_error=1 python3 tools/tests/test-annibale-bb-mux.py
UBSAN_OPTIONS=halt_on_error=1 ASAN_OPTIONS=halt_on_error=1 python3 tools/tests/test-annibale-bb-bridge.py
```

These exercise real source callbacks with fake QRTR and byte-for-byte
true NAS errors/flags/absence, no fabricated 0x0074 fanout, unchanged real
WDS data lifecycle, K90 behavior, passive IMSA response/indication,
wrong port/invalid inputs, service and client lifecycle. Strict parser
C11/C++17 tests also cover duplicate/malformed/truncated TLV and
contradictory result, missing/unknown enum, message-kind/operation-error
handling. No tests contact a carrier.

The standalone `test-annibale-modem-{voice-wms,nas,wds}.py` currently fail
before compilation on unmodified **58baac7** and this branch alike because
the fixture expects newline-formatted declarations of modem_sms_send or
modem_qmi_rx_cb while the actual source uses one-line declarations. These
standalone paths are unchanged apart from the new read-only status getter;
their stale fixture is not counted as a pass.

Real-device candidate validation must independently record baseline
internet data and true NAS+IMSA observations, check identical WDS/IPA
connectivity and modem stability over at least the previously observed
~90 s data attach window (without assuming signal-bar UI reflects service),
then only with separate authorization validate ordinary call/SMS flows
using the user's own test endpoints, including audio, incoming and outgoing.
No emergency test calls. Carrier-specific IMS/APN/P-CSCF/SIP authentication,
profile and provisioning, actual modem firmware, e.g. China carrier IMS
and fallback availability need real authorized evidence. No setting changes
to those mechanisms are warranted by this host-only result.


## Restoring truth after the Wave51/52 regression

The later Waffle bridge reintroduced the synthetic NAS IMS preference,
VoPS, CS-attach and CS/PS-domain changes described above. It also used any
WDS client with an active packet bearer to set IMS voice/SMS availability,
including on the other logical transport channel. Remove that behavior
again while retaining later admission, reply-delivery, correlation and
data-centric usage/retry improvements. This does not change real carrier
configuration, actual IMS registration, native SMS routing or bearer
establishment. The legacy nas_vops counter remains 0/0 because the
fabricated patches it counted have been removed; it is not measured
network VoPS.

The appended wms_obs_schema=1 extension of kern.annibale.bb_tel_route
reports per-boot aggregate categories for existing WMS frames. The two
rows, wms_obs0 and wms_obs1, correspond to QMUX logical transport channels,
not SIM IDs, and are not current registration states. rawq_ counts an
existing RAW_SEND request admitted to the local transmit queue, not modem
or network delivery; the optional SMS-on-IMS flag can be true, false,
missing, or invalid. rawr_ counts an actual routed response admitted to
the host-output queue; a QMI success is not proof of delivery to another
phone. Separate reg_ categories record actual WMS transport network
registration status responses/indications admitted to the host queue,
not IMS registration. No status is inferred from another service or
channel and no new transaction is created. Malformed frames are counted
only if the existing transport admitted the recognized message, and
unrecognized frames are ignored. Subscriber/phone addresses and SMS
bodies are never decoded, retained, or emitted by this observer.

The definitions follow libqmi 1.38 WMS message schema. The mux fixture
exercises real worker paths, including negative/positive/absent
readiness fields, actual WDS data transitions across channels, real
WMS route choices, error/registration statuses, malformed frames,
out-of-order channel responses, endpoint loss, and the bounded sysctl
report. All frames are inert host fixtures; no actual phone operation.
