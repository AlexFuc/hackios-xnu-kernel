#!/usr/bin/env python3
"""Host replay of S3910 interrupt level/edge transitions as seen by the real poller."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2]
src = (root / "xnu/files/bsd/dev/annibale/annibale_syna_tcm.c").read_text()
poll = src[src.index("static bool\nsyna_report_waiting("):src.index("static uint64_t\nmicros_now(")]
assert "i < 16 && syna_report_waiting(i != 0)" in src
with tempfile.TemporaryDirectory(prefix="syna-poll-") as d:
    f = Path(d) / "syna.c"
    f.write_text("""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#define PIN_INT 162
#define GPIO_INTR_STATUS(n) n
static bool low, edge, nextLow, nextEdge;
static unsigned waited, ack;
static unsigned rd(unsigned pin) { assert(pin==162); return edge; }
static bool gpio_get(unsigned pin) { assert(pin==162); return !low; }
static void wr(unsigned pin,unsigned v) { assert(pin==162 && !v); edge=false; ack++; }
static void sleep_us(unsigned n) { assert(n==8); waited++; low=nextLow; edge=nextEdge; }
""" + poll + """
int main(void) {
    assert(!syna_report_waiting(false) && !waited);
    /* A latched pulse is a report even after ATTN rose. */
    edge=true; assert(syna_report_waiting(true) && !waited && ack==1);
    /* CS just rose, ATTN deasserted while settling: don't clock a phantom transfer. */
    low=true; nextLow=false; assert(!syna_report_waiting(true) && waited==1 && ack==1);
    /* Real second report holds ATTN low, even when there is no new edge. */
    low=true; nextLow=true; assert(syna_report_waiting(true) && waited==2 && ack==1);
    /* A pulse during settling survives even with the signal high. */
    low=true; nextLow=false; nextEdge=true; assert(syna_report_waiting(true) && ack==2);
    low=true; assert(syna_report_waiting(false) && waited==3);
}
""")
    exe = Path(d) / "syna"
    subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", str(f), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    # Drive actual bit-bang code with a mock bus that checks CS, data and clock
    # ordering on every edge. Setup/command traffic is deliberately excluded.
    wire = src[src.index("static bool\nsyna_gpio_report("):src.index("static bool\nsyna_poll_read(")]
    assert "touch_short_spi != 1 || spi_transfer != bitbang_transfer" in src
    f.write_text("""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "annibale_syna_tcm_proto.h"
enum { PIN_CS=51,PIN_CLK=50,bitbang_in=48,bitbang_out=49 };
static uint8_t transfer[300];
static unsigned nbits, selected, released;
static bool active, high, mosi;
static void gpio_set(int pin,bool on) {
    if (pin==PIN_CS) {
        assert(!high && active==on); active=!on;
        if(on) released++; else selected++;
    } else if(pin==PIN_CLK) {
        assert(active && mosi && high!=on); high=on;
    } else { assert(pin==bitbang_out && active && on); mosi=on; }
}
static bool gpio_get(int pin) {
    assert(pin==bitbang_in && active && high && nbits/8<sizeof(transfer));
    unsigned n=nbits++; return (transfer[n/8]>>(7-n%8))&1;
}
""" + wire + """
int main(void) {
    uint8_t buf[64],code; uint32_t length;
    memset(transfer,0xff,sizeof(transfer)); memset(buf,0x7e,sizeof(buf));
    assert(!syna_gpio_report(buf,64,&code,&length) && nbits==8 && selected==1 && released==1);
    assert(buf[0]==0xff && buf[1]==0x7e);
    nbits=0; transfer[0]=0xa5; transfer[1]=0x11; transfer[2]=48; transfer[3]=0;
    for(unsigned i=0;i<48;i++) transfer[4+i]=(uint8_t)i;
    transfer[52]=0x5a;
    assert(syna_gpio_report(buf,64,&code,&length) && code==0x11 && length==48);
    assert(nbits==56*8 && selected==2 && released==2 && !memcmp(buf,transfer,56) && buf[56]==0x7e);
    nbits=0; transfer[2]=59; assert(syna_gpio_report(buf,64,&code,&length) && nbits==64*8);
    nbits=0; transfer[2]=60; assert(!syna_gpio_report(buf,64,&code,&length) && nbits==32 && !active);
    nbits=0; assert(!syna_gpio_report(buf,4,&code,&length) && !nbits && selected==released);
}
""")
    subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    "-I", str(root / "xnu/files/bsd/dev/annibale"), str(f), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print("PASS: S3910 IRQ edges; opt-in one-CS SPI marker, 48-byte payload, exact capacity and oversized frame")
