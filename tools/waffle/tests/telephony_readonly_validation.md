# Waffle telephone/SMS: separate observed data from service readiness

The owner reports normal cellular Internet, but native telephone calls and
SMS have never worked. Exact W33 source 58baac707000ccab780b75e530d40c72d0a7a4af
and historical technical summaries provide no proven modem/IMS, voice or SMS
delivery outcome. The [GSMA IR.92 profile](https://www.gsma.com/newsroom/gsma_resources/ir-92-ims-profile-for-voice-and-sms-20-0/)
requires compatible device and network features for IMS voice and LTE SMS
(IMS-based or appropriate network-supported fallback). Internet access is
not proof of any of those service capabilities. Do not infer which layer
failed from signal bars, RAT,
carrier bundle name, or data alone. No live phone, SIM/phone identifier,
actual call, message, network request, or subscriber data was accessed.

## Source audit and limits

- The native CommCenter path is the baseband QMI bridge (bb=1); the
  standalone modem driver's root-only voice/WMS control ioctl is not a
  wired userland Phone/Messages client in this tree. Bypassing the native
  client with those controls is not a legitimate fix or a test here.
- Existing historical carrier policy interposition (waffle_bb26.c,
  waffle_bb26_cxx.cpp, and the CommCenter injection entry) modifies
  carrier configuration. It does not implement the carrier's actual IMS
  registration or call/SMS delivery. Existing behavior remains untouched
  by this observation-only candidate; strengthening a policy override or
  fabricating availability is not a solution. Disabling it requires a
  separate isolated compatibility check to preserve existing data service.
- Kernel baseband observation must distinguish real modem QMI service
  discovery and real IMS status from ordinary data PDN or RAT. Do not
  treat a claimed/synthesized readiness indicator as network registration.
  The kernel transport and data-path changes are separately reviewed.
- There is no evidenced integrated modem call-audio route in the current
  userland media audio path. Even eventual signaling success does not
  establish bidirectional call audio. A real, legitimate carrier-supported
  modem/IMS stack and a compatible call audio path are separate gates.

## Public API and new probe

Apple's documented properties describe the reported radio technology per
service and the current data service, not native IMS registration, call
routing or traditional SMS delivery:

- [serviceCurrentRadioAccessTechnology](https://developer.apple.com/documentation/coretelephony/cttelephonynetworkinfo/servicecurrentradioaccesstechnology?language=objc)
- [dataServiceIdentifier](https://developer.apple.com/documentation/coretelephony/cttelephonynetworkinfo/dataserviceidentifier?language=objc)
- [Public radio technology constants](https://developer.apple.com/documentation/coretelephony/radio-access-technology-constants)

waffle_probe telephony uses only those public getters, dynamically and
read-only. It resolves the public RAT constant symbols to actual values,
reports fixed aggregate labels, tolerates unsupported/missing/invalid
metadata, and samples the default data-service key on both sides of the
RAT map; a change during sampling is not reported as a consistent
association. Opaque service keys are never printed, persisted, mapped
to guessed physical slots, or associated with subscriber identifiers.
The original carriers, data route, SIM configuration, and all other
probe commands are unchanged. IMS, voice, and SMS are always unverified.
An exit zero means usable observation, not service health; an empty
map is not proof a SIM is absent. No active telephony request is initiated.

Run offline host regression:
    python3 -B tools/waffle/tests/test_telephony_status.py

The strict C formatter and classification test exercises actual source
under ASan/UBSan, two stable/changing observations, empty/unsupported/
malformed/unknown states, fixed output and bounded enumeration. It does
not run the public getters or device. The complete waffle_probe Objective-C source
is also syntax-checked with strict ARC/arm64e against the available host
iPhoneOS 16.5 SDK (not iOS 26 runtime evidence). The actual arm64e Input26 userland
build remains a CI compilation gate.

After separate authorization on the known exact booted candidate, this
probe can be paired with privacy-safe, genuinely observed kernel IMS
/endpoint readiness counters, such as the separate kernel candidate's
kern.annibale.bb_ims read-only observation (not present in W33 baseline).
Its endpoint flags indicate discovery only; true IMSA registration and
service status observations, QMI errors, transport channel and age must
remain distinct frames and may be unknown. Discovery alone is not
registration; different observation frames cannot be combined to infer
availability. The public probe does not access those raw modem fields.
No raw QMI/SIP messages, identifiers, call records or SMS contents should
be collected. Pending actual carrier/device acceptance, both native
telephone and SMS remain unverified.
