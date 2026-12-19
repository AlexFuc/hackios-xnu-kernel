#!/usr/bin/env python3
"""The feeder's take_period(): a stream that stops and restarts anywhere in a wave gives no steps, loses nothing."""
from pathlib import Path
import os
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
text = (ROOT / 'xnu/files/bsd/dev/annibale/annibale_audio_reach.c').read_text()


def body(start):
    at = text.index(start)
    end = text.index('{', at) + 1
    depth = 1
    while depth:
        depth += (text[end] == '{') - (text[end] == '}')
        end += 1
    return text[at:end]


defines = '\n'.join(re.findall(r'^#define (?:PRIME_FRAMES|FADE_IN_FRAMES|FADE_OUT_FRAMES|CHANNELS|PERIOD_FRAMES|RATE|RING_FRAMES|RING_MASK)\b.*$',
                               text, re.M))
code = r'''
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
''' + defines + '''
static int16_t ring_storage[2 * RING_FRAMES];
static uint32_t ring_head, ring_tail;
#define NSEC_PER_SEC 1000000000ULL
static uint64_t ticks = 1;
static uint64_t mach_absolute_time(void) { return ticks; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
''' + body('static struct {\n\tbool playing') + ' stream;\n' + body('static bool\ntake_period(') + r'''
static double phase, step;
static long wrote;
static void put(unsigned n) {
    for (unsigned i = 0; i < n; i++, phase += step) {
        int16_t x = (int16_t)(20000 * sin(phase));
        ring_storage[2 * (ring_head & RING_MASK)] = x;
        ring_storage[2 * (ring_head & RING_MASK) + 1] = (int16_t)-x;
        ring_head++;
    }
    wrote += n;
}
int main(void) {
    int16_t out[2 * PERIOD_FRAMES], last[2] = { 0, 0 };
    int largest = 0;
    long sounding = 0;
    srand(1);
    for (int tone = 0; tone < 400; tone++) {
        /* a tone of 300 to 1500 Hz that starts at any phase, 512 frames at a time with jitter, stops anywhere, a gap */
        step = 2 * M_PI * (300 + rand() % 1200) / 48000;
        phase = (rand() % 628) / 100.0;
        unsigned length = 300 + rand() % 40000, gap = 1300 + rand() % 9000;
        double clock = 0, next = rand() % 960;
        unsigned sent = 0;
        if (ring_head != ring_tail && !stream.joint) {        /* what the sink does after RESTART_MS */
            stream.joint = true;
            stream.joint_at = ring_head;
        }
        while (clock < length + gap || ring_head != ring_tail || stream.playing) {
            while (sent < length && sent <= clock) {
                unsigned n = length - sent < 512 ? length - sent : 512;
                put(n);
                sent += n;
            }
            ticks += 10000000; /* 480 frames at 48 kHz */
            clock += 480;
            next -= 480;
            if (next <= 0) {
                next += 960;
                (void)take_period(out, PERIOD_FRAMES);
                for (unsigned i = 0; i < PERIOD_FRAMES; i++) {
                    for (unsigned c = 0; c < 2; c++) {
                        int d = abs(out[2 * i + c] - last[c]);
                        if (d > largest) largest = d;
                        last[c] = out[2 * i + c];
                    }
                    sounding += out[2 * i] != 0;
                }
            }
            if (clock > length + gap && gap < 3000) break;      /* the next tone comes while this one is still playing out */
            assert(ring_head - ring_tail < RING_FRAMES);
        }
    }
    /* a 1500 Hz wave of 20000 moves at most 3927 a frame; a cut would be up to 20000 and a joint up to 40000 */
    printf("largest step %d, gaps %u, frames %ld\n", largest, stream.gaps, sounding);
    assert(stream.gaps > 100 && sounding > wrote / 2);
    return JOINTS;
}
'''
with tempfile.TemporaryDirectory(prefix='audio-gaps-') as temp:
    source, binary = Path(temp) / 't.c', Path(temp) / 't'
    source.write_text(code.replace('JOINTS', '0'))
    subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', str(source), '-lm', '-o', str(binary)],
                   check=True)
    out = subprocess.run([binary], capture_output=True, text=True, timeout=20)
    assert out.returncode == 0, out
    print(out.stdout.strip())
    largest = int(re.search(r'largest step (\d+)', out.stdout).group(1))
    assert largest < 4100, 'a step in the sound'
    print('PASS: no steps where streams stop, restart or run dry')
