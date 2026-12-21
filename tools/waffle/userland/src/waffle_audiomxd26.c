/*
 * libannibale-audiomxd26.dylib (tools/waffle/userland/src/waffle_audiomxd26.c):
 * OnePlus 12 (waffle / SM8650 / iOS 26 23G90 V57 AID8023) VirtualAudio route-fix dylib.
 *
 * Root cause proven via 23G90 os.dmg disassembly + live audiomxd os_log (Wave 18c):
 *   - During default playback route activation (csav/imdf), VirtualAudio (AID8023)
 *     successfully activates vdef -> Speaker (pspk, speaker_general, -58..0 dB
 *     SoftwareHardwareMix volume control) and vcal -> Baseband Voice.
 *   - Immediately afterwards, the same route bundle activates the speech-detection VAD
 *     sub-route (crec/vrom -> beamformed_mic_voice_recognition -> beam_mic_voice_recognition.dspg).
 *   - Apple's /Library/Audio/Tunings/AID8023/VAD/graph_configurations.plist lists
 *     DeviceSpecificProperties: [['pmbi', 'fiid']] (1886216809, 1718184292) for
 *     beamformed_mic_voice_recognition, yet AID8023/VAD/beam_mic_voice_recognition.dspg
 *     only defines properties chsl, gndb, rvrs and does NOT declare property 'fiid'.
 *   - AudioDSPGraph returns RealTimeError Code=1702388592 ("graph property 'fiid' does not exist"),
 *     DSPChain.mm:865 throws std::logic_error, and RoutingManager aborts the ENTIRE route list
 *     (tearing down Speaker!) and falls back to Null_Device (pnul), which has 0 audio outputs
 *     and 0 volume controls (locking Control Center volume & hardware volume buttons and leaving
 *     only the Actuator haptic motor audible on ringtone previews).
 *
 * Fix (zero os.dmg edits, zero private framework links, zero K90 impact):
 *   - Strictly process-gated to "audiomxd".
 *   - DYLD_INTERPOSE on CFPropertyListCreateWithData & CFPropertyListCreateWithStream.
 *   - When AID8023 graph_configurations.plist is parsed, removes ONLY the invalid
 *     ['pmbi', 'fiid'] DeviceSpecificProperties entry from beamformed_mic_voice_recognition,
 *     leaving every other DSP graph (speaker_general, beam_mic_general, beam_mic_video_recording,
 *     bottom_mic_voice_recognition, etc.) 100% untouched.
 */

#include <CoreFoundation/CoreFoundation.h>
#include <os/log.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

#define WAFFLE_FOURCC_PMBI  1886216809LL  /* 'pmbi' = 0x706d6269 */
#define WAFFLE_FOURCC_FIID  1718184292LL  /* 'fiid' = 0x66696964 */

#define WAFFLE_DYLD_INTERPOSE(_replacement, _replacee) \
	__attribute__((used)) static struct { const void *replacement; const void *replacee; } \
	_waffle_interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = { \
		(const void *)(unsigned long)&_replacement, \
		(const void *)(unsigned long)&_replacee \
	};

static atomic_bool g_is_audiomxd;
static atomic_uint g_patched_count;

static void
wa_log(const char *msg)
{
	os_log(OS_LOG_DEFAULT, "%{public}s", msg);
	size_t len = strlen(msg);
	if (len > 0) {
		(void)sysctlbyname("kern.annibale.say", NULL, NULL, (void *)msg, len);
	}
}

static bool
wa_is_pmbi_fiid_pair(CFTypeRef item)
{
	if (item == NULL || CFGetTypeID(item) != CFArrayGetTypeID()) {
		return false;
	}
	CFArrayRef pair = (CFArrayRef)item;
	if (CFArrayGetCount(pair) != 2) {
		return false;
	}
	CFTypeRef a = CFArrayGetValueAtIndex(pair, 0);
	CFTypeRef b = CFArrayGetValueAtIndex(pair, 1);
	if (a == NULL || b == NULL ||
	    CFGetTypeID(a) != CFNumberGetTypeID() ||
	    CFGetTypeID(b) != CFNumberGetTypeID()) {
		return false;
	}
	int64_t va = 0, vb = 0;
	if (!CFNumberGetValue((CFNumberRef)a, kCFNumberSInt64Type, &va) ||
	    !CFNumberGetValue((CFNumberRef)b, kCFNumberSInt64Type, &vb)) {
		return false;
	}
	return va == WAFFLE_FOURCC_PMBI && vb == WAFFLE_FOURCC_FIID;
}

static CFPropertyListRef
wa_patch_graph_configurations(CFPropertyListRef pl)
{
	if (pl == NULL || CFGetTypeID(pl) != CFDictionaryGetTypeID()) {
		return pl;
	}
	CFDictionaryRef root = (CFDictionaryRef)pl;
	CFTypeRef configs_raw = CFDictionaryGetValue(root, CFSTR("Configurations"));
	if (configs_raw == NULL || CFGetTypeID(configs_raw) != CFDictionaryGetTypeID()) {
		return pl;
	}
	CFDictionaryRef configs = (CFDictionaryRef)configs_raw;
	CFTypeRef entry_raw = CFDictionaryGetValue(configs, CFSTR("beamformed_mic_voice_recognition"));
	if (entry_raw == NULL || CFGetTypeID(entry_raw) != CFDictionaryGetTypeID()) {
		return pl;
	}
	CFDictionaryRef entry = (CFDictionaryRef)entry_raw;
	CFTypeRef props_raw = CFDictionaryGetValue(entry, CFSTR("properties"));
	if (props_raw == NULL || CFGetTypeID(props_raw) != CFArrayGetTypeID()) {
		return pl;
	}
	CFArrayRef props = (CFArrayRef)props_raw;
	CFIndex nprops = CFArrayGetCount(props);
	CFMutableArrayRef new_props = CFArrayCreateMutable(kCFAllocatorDefault, nprops, &kCFTypeArrayCallBacks);
	if (new_props == NULL) {
		return pl;
	}

	bool changed = false;
	for (CFIndex i = 0; i < nprops; i++) {
		CFTypeRef p = CFArrayGetValueAtIndex(props, i);
		if (p != NULL && CFGetTypeID(p) == CFDictionaryGetTypeID()) {
			CFDictionaryRef pdict = (CFDictionaryRef)p;
			CFTypeRef pid = CFDictionaryGetValue(pdict, CFSTR("ID"));
			CFTypeRef info = CFDictionaryGetValue(pdict, CFSTR("Info"));
			if (pid != NULL && CFGetTypeID(pid) == CFStringGetTypeID() &&
			    CFEqual(pid, CFSTR("ddpr")) &&
			    info != NULL && CFGetTypeID(info) == CFDictionaryGetTypeID()) {
				CFTypeRef dsp = CFDictionaryGetValue((CFDictionaryRef)info, CFSTR("DeviceSpecificProperties"));
				if (dsp != NULL && CFGetTypeID(dsp) == CFArrayGetTypeID()) {
					CFArrayRef darr = (CFArrayRef)dsp;
					CFIndex nd = CFArrayGetCount(darr);
					CFMutableArrayRef kept = CFArrayCreateMutable(kCFAllocatorDefault, nd, &kCFTypeArrayCallBacks);
					bool stripped_here = false;
					if (kept != NULL) {
						for (CFIndex j = 0; j < nd; j++) {
							CFTypeRef item = CFArrayGetValueAtIndex(darr, j);
							if (wa_is_pmbi_fiid_pair(item)) {
								stripped_here = true;
							} else {
								CFArrayAppendValue(kept, item);
							}
						}
						if (stripped_here) {
							changed = true;
							if (CFArrayGetCount(kept) > 0) {
								CFMutableDictionaryRef new_info = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, (CFDictionaryRef)info);
								CFMutableDictionaryRef new_pdict = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, pdict);
								if (new_info != NULL && new_pdict != NULL) {
									CFDictionarySetValue(new_info, CFSTR("DeviceSpecificProperties"), kept);
									CFDictionarySetValue(new_pdict, CFSTR("Info"), new_info);
									CFArrayAppendValue(new_props, new_pdict);
								}
								if (new_info != NULL) CFRelease(new_info);
								if (new_pdict != NULL) CFRelease(new_pdict);
							}
							/* If kept is empty, omit the empty ddpr entry cleanly */
							CFRelease(kept);
							continue;
						}
						CFRelease(kept);
					}
				}
			}
		}
		CFArrayAppendValue(new_props, p);
	}

	if (!changed) {
		CFRelease(new_props);
		return pl;
	}

	CFMutableDictionaryRef new_entry = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, entry);
	CFMutableDictionaryRef new_configs = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, configs);
	CFMutableDictionaryRef new_root = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, root);
	if (new_entry == NULL || new_configs == NULL || new_root == NULL) {
		if (new_entry != NULL) CFRelease(new_entry);
		if (new_configs != NULL) CFRelease(new_configs);
		if (new_root != NULL) CFRelease(new_root);
		CFRelease(new_props);
		return pl;
	}

	CFDictionarySetValue(new_entry, CFSTR("properties"), new_props);
	CFDictionarySetValue(new_configs, CFSTR("beamformed_mic_voice_recognition"), new_entry);
	CFDictionarySetValue(new_root, CFSTR("Configurations"), new_configs);

	CFRelease(new_props);
	CFRelease(new_entry);
	CFRelease(new_configs);
	CFRelease(pl);

	unsigned cnt = atomic_fetch_add_explicit(&g_patched_count, 1u, memory_order_relaxed) + 1u;
	if (cnt <= 4u) {
		char buf[160];
		snprintf(buf, sizeof(buf),
		    "waffle_audiomxd26: stripped invalid pmbi/fiid from AID8023 beamformed_mic_voice_recognition (#%u)\n",
		    cnt);
		wa_log(buf);
	}
	return new_root;
}

static CFPropertyListRef
wa_CFPropertyListCreateWithData(CFAllocatorRef allocator, CFDataRef data,
    CFOptionFlags options, CFPropertyListFormat *format, CFErrorRef *error)
{
	CFPropertyListRef pl = CFPropertyListCreateWithData(allocator, data, options, format, error);
	if (pl != NULL && atomic_load_explicit(&g_is_audiomxd, memory_order_acquire)) {
		pl = wa_patch_graph_configurations(pl);
	}
	return pl;
}

static CFPropertyListRef
wa_CFPropertyListCreateWithStream(CFAllocatorRef allocator, CFReadStreamRef stream,
    CFIndex streamLength, CFOptionFlags options, CFPropertyListFormat *format, CFErrorRef *error)
{
	CFPropertyListRef pl = CFPropertyListCreateWithStream(allocator, stream, streamLength, options, format, error);
	if (pl != NULL && atomic_load_explicit(&g_is_audiomxd, memory_order_acquire)) {
		pl = wa_patch_graph_configurations(pl);
	}
	return pl;
}

WAFFLE_DYLD_INTERPOSE(wa_CFPropertyListCreateWithData, CFPropertyListCreateWithData)
WAFFLE_DYLD_INTERPOSE(wa_CFPropertyListCreateWithStream, CFPropertyListCreateWithStream)

__attribute__((constructor))
static void
waffle_audiomxd26_init(void)
{
	const char *prog = getprogname();
	if (prog != NULL && strcmp(prog, "audiomxd") == 0) {
		atomic_store_explicit(&g_is_audiomxd, true, memory_order_release);
		wa_log("waffle_audiomxd26: armed AID8023 beam_mic_voice_recognition fiid sanitizer\n");
	}
}
