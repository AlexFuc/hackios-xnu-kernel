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
 *   - Strictly process-gated via getprogname():
 *     * "audiomxd": DYLD_INTERPOSE on CFPropertyListCreateWithData & CFPropertyListCreateWithStream.
 *       When AID8023 graph_configurations.plist is parsed, removes ONLY the invalid
 *       ['pmbi', 'fiid'] DeviceSpecificProperties entry from beamformed_mic_voice_recognition,
 *       leaving every other DSP graph untouched.
 *     * "VoiceMemos": installs ObjC runtime hooks (objc_getClass / class_getInstanceMethod /
 *       method_setImplementation) forcing VoiceMemos out of broken 6-ch V57 SpatialCapture
 *       (AVCaptureSession/BWAudioSourceNode silence timer) onto the 48 kHz mono AVAudioEngine
 *       path, and defaults rc_channelConfiguration to 0 (Mono) in NSUserDefaults/CFPreferences.
 */

#include <CoreFoundation/CoreFoundation.h>
#include <mach-o/dyld.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <pthread.h>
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
static atomic_bool g_is_voicememos;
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

static BOOL
wa_vm_return_no(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return NO;
}

static long
wa_vm_return_zero(id self, SEL _cmd)
{
	(void)self;
	(void)_cmd;
	return 0L;
}

struct wa_vm_hook {
	const char *cls_name;
	const char *sel_name;
	bool        is_int;
	bool        done;
};

static pthread_mutex_t g_vm_hook_lock = PTHREAD_MUTEX_INITIALIZER;
static struct wa_vm_hook g_vm_hooks[] = {
	/* VoiceMemos.app VMAudioService spatial capture preference getters -> NO (48 kHz mono AVAudioEngine) */
	{ "VMAudioService",        "_userPreferenceIsSpatialCapture", false, false },
	{ "VMAudioService",        "userPreferenceIsSpatialCapture",  false, false },
	{ "VMAudioService",        "isSpatialCaptureEnabled",         false, false },
	{ "VMAudioService",        "supportsSpatialCapture",          false, false },
	{ "VMAudioService",        "_isSpatialCaptureSupported",      false, false },
	/* VoiceMemos.framework NSUserDefaults(VoiceMemosSettings) verified in iOS 26 23G90 dyld cache */
	{ "NSUserDefaults",        "rc_channelConfiguration",         true,  false },
	{ "NSUserDefaults",        "rc_useStereoRecording",           false, false },
	/* Optional VoiceMemos audio session / recording controller spatial/stereo getters if present */
	{ "RCAVAudioSession",      "_userPreferenceIsSpatialCapture", false, false },
	{ "RCAVAudioSession",      "isSpatialCaptureEnabled",         false, false },
	{ "RCRecordingController", "_userPreferenceIsSpatialCapture", false, false },
	{ "RCRecordingController", "isSpatialCaptureEnabled",         false, false },
	{ "RCRecordingController", "useStereoRecording",              false, false },
};

static bool
wa_vm_encoding_matches(const char *enc, bool is_int)
{
	if (enc == NULL || enc[0] == '\0') {
		return false;
	}
	if (is_int) {
		return enc[0] == 'q' || enc[0] == 'Q' || enc[0] == 'i' || enc[0] == 'I';
	}
	return enc[0] == 'B' || enc[0] == 'c';
}

static void
wa_vm_install_hooks(void)
{
	if (!atomic_load_explicit(&g_is_voicememos, memory_order_acquire)) {
		return;
	}
	pthread_mutex_lock(&g_vm_hook_lock);
	for (size_t i = 0; i < sizeof(g_vm_hooks) / sizeof(g_vm_hooks[0]); i++) {
		struct wa_vm_hook *h = &g_vm_hooks[i];
		if (h->done) {
			continue;
		}
		Class cls = objc_getClass(h->cls_name);
		if (cls == Nil) {
			continue;
		}
		SEL sel = sel_registerName(h->sel_name);
		Method m = class_getInstanceMethod(cls, sel);
		if (m == NULL) {
			continue;
		}
		const char *enc = method_getTypeEncoding(m);
		if (!wa_vm_encoding_matches(enc, h->is_int)) {
			continue;
		}
		IMP repl = h->is_int ? (IMP)wa_vm_return_zero : (IMP)wa_vm_return_no;
		(void)method_setImplementation(m, repl);
		h->done = true;

		char buf[192];
		snprintf(buf, sizeof(buf),
		    "waffle_audiomxd26: VoiceMemos hooked -[%s %s] (enc=%s) -> %s\n",
		    h->cls_name, h->sel_name, enc, h->is_int ? "0 (Mono)" : "NO");
		wa_log(buf);
	}
	pthread_mutex_unlock(&g_vm_hook_lock);
}

static void
wa_vm_image_added(const struct mach_header *mh, intptr_t vmaddr_slide)
{
	(void)mh;
	(void)vmaddr_slide;
	wa_vm_install_hooks();
}

static void
wa_vm_set_mono_defaults(void)
{
	int64_t zero = 0;
	CFNumberRef zero_num = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt64Type, &zero);
	if (zero_num != NULL) {
		CFPreferencesSetAppValue(CFSTR("rc_channelConfiguration"), zero_num,
		    kCFPreferencesCurrentApplication);
		CFPreferencesSetAppValue(CFSTR("RCChannelConfiguration"), zero_num,
		    kCFPreferencesCurrentApplication);
		CFPreferencesAppSynchronize(kCFPreferencesCurrentApplication);
		CFRelease(zero_num);
	}
}

__attribute__((constructor))
static void
waffle_audiomxd26_init(void)
{
	const char *prog = getprogname();
	if (prog == NULL) {
		return;
	}
	if (strcmp(prog, "audiomxd") == 0) {
		atomic_store_explicit(&g_is_audiomxd, true, memory_order_release);
		wa_log("waffle_audiomxd26: armed AID8023 beam_mic_voice_recognition fiid sanitizer\n");
	} else if (strcmp(prog, "VoiceMemos") == 0) {
		atomic_store_explicit(&g_is_voicememos, true, memory_order_release);
		wa_vm_set_mono_defaults();
		wa_vm_install_hooks();
		_dyld_register_func_for_add_image(wa_vm_image_added);
		wa_log("waffle_audiomxd26: armed VoiceMemos mono AVAudioEngine capture guard\n");
	}
}
