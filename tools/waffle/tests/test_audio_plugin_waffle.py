#!/usr/bin/env python3
"""Full production AnnibaleAudio HAL host test for Waffle (ASan+UBSan, macOS CoreFoundation).

Verifies Receiver device ('rcvr'), ANNIBALE_AUDIO_SET_ROUTE switching, Speaker/Receiver
mute controls ('mute'/'togl'/'bcvl'), element 3 ('prec') boundaries, NaN guards, inactive
stream guards, late sink reopen on StartIO (returning error on unavailable sink), and
Waffle's fmic=sample/4 channel scaling.
"""
from pathlib import Path
import json
import os
import subprocess
import sys
import tempfile
import unittest

DEFAULT_WS = Path("/Users/david/.gemini/antigravity/scratch/ios-oneplus12")
FIXTURE = Path(sys.argv[1]) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else (
    DEFAULT_WS / "assets/fixtures/userland-audio-speaker-final"
)
SOURCE = FIXTURE / "userland/src/services/audio_plugin.c"

HARNESS = r'''
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "annibale_audio.h"

static uint64_t fake_ticks = 1000000;
static bool device_available = true;
static bool route_fails;
static bool volume_fails;
static int write_mode, device_writes;
static unsigned ioctl_vol_calls, ioctl_route_calls;
static uint32_t last_vol_below, last_vol_muted, last_route;
static size_t last_bytes;
static unsigned char last_samples[64];

static int fake_open(const char *path, int flags, ...) {
    (void)path; (void)flags;
    if (!device_available) { errno = ENOENT; return -1; }
    return 10;
}
static int fake_close(int fd) { (void)fd; return 0; }
static int fake_ioctl(int fd, unsigned long request, ...) {
    (void)fd;
    if (request == ANNIBALE_AUDIO_SET_VOLUME) {
        va_list ap;
        va_start(ap, request);
        const struct annibale_audio_volume *v = va_arg(ap, const struct annibale_audio_volume *);
        va_end(ap);
        ioctl_vol_calls++;
        if (volume_fails) { errno = EIO; return -1; }
        last_vol_below = v->below;
        last_vol_muted = v->muted;
    }
    if (request == ANNIBALE_AUDIO_SET_ROUTE) {
        va_list ap;
        va_start(ap, request);
        const struct annibale_audio_route *r = va_arg(ap, const struct annibale_audio_route *);
        va_end(ap);
        ioctl_route_calls++;
        last_route = r->route;
        if (route_fails) { errno = EIO; return -1; }
    }
    return 0;
}
static const int16_t mic_pcm[3] = { 1000, -2000, 3000 };
static bool mic_has_samples;
static ssize_t fake_read(int fd, void *buffer, size_t count) {
    (void)fd;
    if (!mic_has_samples) { errno = EAGAIN; return -1; }
    size_t n = count < sizeof(mic_pcm) ? count : sizeof(mic_pcm);
    memcpy(buffer, mic_pcm, n);
    return (ssize_t)n;
}
static ssize_t fake_write(int fd, const void *buffer, size_t count) {
    if (fd == STDERR_FILENO) return (ssize_t)count;
    assert(fd == 10 && count <= sizeof(last_samples));
    device_writes++;
    last_bytes = count;
    memcpy(last_samples, buffer, count);
    if (write_mode == 1) { errno = EIO; return -1; }
    if (write_mode == 2) return 8;
    if (write_mode == 3) return 10;
    return (ssize_t)count;
}
static uint64_t fake_absolute_time(void) { return fake_ticks; }
static kern_return_t fake_timebase_info(mach_timebase_info_t value) {
    value->numer = 625; value->denom = 12;
    return KERN_SUCCESS;
}
#define open fake_open
#define close fake_close
#define ioctl fake_ioctl
#define read fake_read
#define write fake_write
#define mach_absolute_time fake_absolute_time
#define mach_timebase_info fake_timebase_info
SOURCE_INCLUDE
#undef open
#undef close
#undef ioctl
#undef read
#undef write
#undef mach_absolute_time
#undef mach_timebase_info

static AudioServerPlugInDriverRef plugin;
static const int16_t pcm[12] = { -32768, 32767, -2000, 2000, -1, 1, 0, 0, 101, -101, 1234, -1234 };
static struct { AudioObjectID obj; UInt32 sel, scope, elem; } prop_notes[32];
static unsigned prop_note_count;

static OSStatus fake_props_changed(AudioServerPlugInHostRef h, AudioObjectID obj, UInt32 n, const AudioObjectPropertyAddress *addrs) {
    (void)h;
    for (UInt32 i = 0; i < n && prop_note_count < 32; i++) {
        prop_notes[prop_note_count].obj = obj;
        prop_notes[prop_note_count].sel = addrs[i].mSelector;
        prop_notes[prop_note_count].scope = addrs[i].mScope;
        prop_notes[prop_note_count].elem = addrs[i].mElement;
        prop_note_count++;
    }
    return 0;
}
static const AudioServerPlugInHostInterface fake_host = { .PropertiesChanged = fake_props_changed };

static void setup(void) {
    plugin = AnnibaleAudio_Create(NULL, kAudioServerPlugInTypeUUID);
    assert(plugin != NULL);
    assert((*plugin)->Initialize(plugin, &fake_host) == 0);
}
static void start(AudioObjectID device) {
    assert((*plugin)->StartIO(plugin, device, 1) == 0);
}
static void stop(AudioObjectID device) {
    assert((*plugin)->StopIO(plugin, device, 1) == 0);
}
static OSStatus output_speaker(void) {
    return (*plugin)->DoIOOperation(plugin, OBJECT_SPEAKER, OBJECT_SPEAKER_OUTPUT, 1,
        kAudioServerPlugInIOOperationWriteMix, 6, NULL, (void *)pcm, NULL);
}
static OSStatus output_receiver(void) {
    return (*plugin)->DoIOOperation(plugin, OBJECT_RECEIVER, OBJECT_RECEIVER_OUTPUT, 1,
        kAudioServerPlugInIOOperationWriteMix, 6, NULL, (void *)pcm, NULL);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    if (!strcmp(argv[1], "missing_device") || !strcmp(argv[1], "late_sink_and_route_mute_recovery")) {
        device_available = false;
    }
    setup();

    if (!strcmp(argv[1], "missing_device")) {
        /* Waffle StartIO fails closed when /dev/annibale-audio cannot be opened */
        assert((*plugin)->StartIO(plugin, OBJECT_SPEAKER, 1) == kAudioHardwareUnspecifiedError);
        assert((*plugin)->StartIO(plugin, OBJECT_RECEIVER, 1) == kAudioHardwareUnspecifiedError);
        assert(output_speaker() == kAudioHardwareUnspecifiedError && device_writes == 0);
        return 0;
    }
    if (!strcmp(argv[1], "late_sink_and_route_mute_recovery")) {
        assert(sink < 0 && (*plugin)->StartIO(plugin, OBJECT_SPEAKER, 1) == kAudioHardwareUnspecifiedError);
        AudioObjectPropertyAddress bcvl = { kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, 0 };
        UInt32 on = 1, off = 0;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_SPEAKER_MUTE, 1, &bcvl, 0, NULL, sizeof(on), &on) == 0);
        assert(ioctl_route_calls == 0 && ioctl_vol_calls == 0);
        device_available = true;
        start(OBJECT_SPEAKER);
        assert(sink >= 0 && ioctl_route_calls == 1 && last_route == ANNIBALE_AUDIO_ROUTE_SPEAKER);
        assert(ioctl_vol_calls == 1 && last_vol_muted == 1);
        assert(output_speaker() == 0 && device_writes == 1);

        start(OBJECT_RECEIVER);
        route_fails = true;
        assert(output_receiver() == kAudioHardwareUnspecifiedError);
        stop(OBJECT_RECEIVER);
        unsigned vol_before = ioctl_vol_calls;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_SPEAKER_MUTE, 1, &bcvl, 0, NULL, sizeof(off), &off) == 0);
        assert(ioctl_vol_calls == vol_before);
        route_fails = false;
        assert(output_speaker() == 0 && device_writes == 2 && last_route == ANNIBALE_AUDIO_ROUTE_SPEAKER);
        assert(ioctl_vol_calls == vol_before + 1 && last_vol_muted == 0);
        stop(OBJECT_SPEAKER);
        return 0;
    }

    start(OBJECT_SPEAKER);
    if (!strcmp(argv[1], "receiver_route")) {
        AudioObjectPropertyAddress uidd = { kAudioPlugInPropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, 0 };
        CFStringRef want_uid = CFSTR("Receiver");
        AudioObjectID dev_id = 0;
        UInt32 size = sizeof(dev_id);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_PLUGIN, 1, &uidd, sizeof(want_uid), &want_uid, sizeof(dev_id), &size, &dev_id) == 0);
        assert(dev_id == OBJECT_RECEIVER);

        AudioObjectPropertyAddress term = { kAudioStreamPropertyTerminalType, kAudioObjectPropertyScopeGlobal, 0 };
        UInt32 tt = 0;
        size = sizeof(tt);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_RECEIVER_OUTPUT, 1, &term, 0, NULL, sizeof(tt), &size, &tt) == 0);
        assert(tt == kAudioStreamTerminalTypeReceiver);

        /* Switch Speaker -> Receiver -> Speaker via DoIOOperation */
        assert(ioctl_route_calls == 1 && last_route == ANNIBALE_AUDIO_ROUTE_SPEAKER);
        assert(output_speaker() == 0 && ioctl_route_calls == 1 && device_writes == 1);
        start(OBJECT_RECEIVER);
        assert(output_receiver() == 0 && ioctl_route_calls == 2 && last_route == ANNIBALE_AUDIO_ROUTE_RECEIVER && device_writes == 2);
        assert(output_receiver() == 0 && ioctl_route_calls == 2 && device_writes == 3);
        assert(output_speaker() == 0 && ioctl_route_calls == 3 && last_route == ANNIBALE_AUDIO_ROUTE_SPEAKER && device_writes == 4);
        stop(OBJECT_RECEIVER);
    } else if (!strcmp(argv[1], "inactive_streams")) {
        AudioObjectPropertyAddress active = { kAudioStreamPropertyIsActive, kAudioObjectPropertyScopeGlobal, 0 };
        UInt32 zero = 0, one = 1;
        start(OBJECT_RECEIVER);
        assert((*plugin)->SetPropertyData(plugin, OBJECT_RECEIVER_OUTPUT, 1, &active, 0, NULL, sizeof(zero), &zero) == 0);
        unsigned r0 = ioctl_route_calls;
        assert(output_receiver() == 0 && ioctl_route_calls == r0 && device_writes == 0);
        assert((*plugin)->SetPropertyData(plugin, OBJECT_RECEIVER_OUTPUT, 1, &active, 0, NULL, sizeof(one), &one) == 0);
        assert(output_receiver() == 0 && ioctl_route_calls == r0 + 1 && last_route == ANNIBALE_AUDIO_ROUTE_RECEIVER && device_writes == 1);
        stop(OBJECT_RECEIVER);
    } else if (!strcmp(argv[1], "mute_and_volume_controls")) {
        AudioObjectPropertyAddress ctrl_list = { kAudioObjectPropertyControlList, kAudioObjectPropertyScopeGlobal, 0 };
        UInt32 ids[8] = { 0 }, size = 0;
        assert((*plugin)->GetPropertyData(plugin, OBJECT_SPEAKER, 1, &ctrl_list, 0, NULL, sizeof(ids), &size, ids) == 0);
        assert(size == 2 * sizeof(UInt32) && ids[0] == OBJECT_SPEAKER_VOLUME && ids[1] == OBJECT_SPEAKER_MUTE);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_RECEIVER, 1, &ctrl_list, 0, NULL, sizeof(ids), &size, ids) == 0);
        assert(size == 2 * sizeof(UInt32) && ids[0] == OBJECT_RECEIVER_VOLUME && ids[1] == OBJECT_RECEIVER_MUTE);
        /* Partial read truncation + <4B error */
        assert((*plugin)->GetPropertyData(plugin, OBJECT_RECEIVER, 1, &ctrl_list, 0, NULL, 6, &size, ids) == 0 && size == 4);
        assert((*plugin)->GetPropertyData(plugin, OBJECT_RECEIVER, 1, &ctrl_list, 0, NULL, 2, &size, ids) == kAudioHardwareBadPropertySizeError);
        /* NaN rejected */
        Float32 nan_v = NAN;
        AudioObjectPropertyAddress vol_out = { kAudioDevicePropertyVolumeScalar, kAudioObjectPropertyScopeOutput, 0 };
        assert((*plugin)->SetPropertyData(plugin, OBJECT_RECEIVER, 1, &vol_out, 0, NULL, sizeof(nan_v), &nan_v) == kAudioHardwareIllegalOperationError);
        /* Receiver element 3 ('prec') works; element 4 ('pspk') rejected */
        AudioObjectPropertyAddress rx_e3 = { kAudioDevicePropertyVolumeDecibels, kAudioObjectPropertyScopeOutput, 3 };
        AudioObjectPropertyAddress rx_e4 = { kAudioDevicePropertyVolumeDecibels, kAudioObjectPropertyScopeOutput, 4 };
        Float32 minus24 = -24.0f;
        assert((*plugin)->SetPropertyData(plugin, OBJECT_RECEIVER, 1, &rx_e3, 0, NULL, sizeof(minus24), &minus24) == 0);
        assert((*plugin)->SetPropertyData(plugin, OBJECT_RECEIVER, 1, &rx_e4, 0, NULL, sizeof(minus24), &minus24) == kAudioHardwareUnknownPropertyError);
        /* Switching to Receiver sends Receiver's -24 dB (below=192) */
        start(OBJECT_RECEIVER);
        assert(output_receiver() == 0 && last_route == ANNIBALE_AUDIO_ROUTE_RECEIVER && last_vol_below == 192 && last_vol_muted == 0);
        stop(OBJECT_RECEIVER);
    } else if (!strcmp(argv[1], "waffle_fmic_scaling")) {
        start(OBJECT_CODEC);
        mic_has_samples = true;
        int16_t buf[3 * 4] = { 0 };
        assert((*plugin)->DoIOOperation(plugin, OBJECT_CODEC, OBJECT_CODEC_INPUT, 1,
            kAudioServerPlugInIOOperationReadInput, 3, NULL, buf, NULL) == 0);
        for (int f = 0; f < 3; f++) {
            assert(buf[f * 4 + 0] == mic_pcm[f]);
            assert(buf[f * 4 + 1] == mic_pcm[f]);
            assert(buf[f * 4 + 2] == (int16_t)(mic_pcm[f] / 4)); /* Waffle fmic */
            assert(buf[f * 4 + 3] == mic_pcm[f]);
        }
        stop(OBJECT_CODEC);
    } else {
        return 2;
    }
    stop(OBJECT_SPEAKER);
    return 0;
}
'''

class WaffleAudioPluginTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        assert SOURCE.is_file(), f"missing audio_plugin.c fixture: {SOURCE}"
        cls.td = tempfile.TemporaryDirectory(prefix="waffle-audio-plugin-")
        cls.addClassCleanup(cls.td.cleanup)
        d = Path(cls.td.name)
        harness = d / "harness.c"
        harness.write_text(HARNESS.replace("SOURCE_INCLUDE", "#include " + json.dumps(str(SOURCE.resolve()))), encoding="utf-8")
        cls.exe = d / "harness"
        subprocess.run([
            "xcrun", "--sdk", "macosx", "clang", "-O1", "-Wall", "-Wextra", "-Werror",
            "-Wno-four-char-constants",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            "-I", str(SOURCE.parent), "-framework", "CoreFoundation",
            str(harness), "-o", str(cls.exe),
        ], check=True)

    def test_cases(self):
        for case in ("missing_device", "late_sink_and_route_mute_recovery", "receiver_route",
                     "inactive_streams", "mute_and_volume_controls", "waffle_fmic_scaling"):
            with self.subTest(case=case):
                r = subprocess.run([str(self.exe), case], capture_output=True, text=True, timeout=10)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]], verbosity=2)
