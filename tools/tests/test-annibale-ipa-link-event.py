"""Offline tests of the ordinary BSD link-event producer and public XNU ABI.

Only synthetic interface metadata is used. No real device, kernel event socket,
network communication or platform build. The stub observes what the documented
ifnet_event API would read, after its public header.
"""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "xnu/files/bsd/dev/annibale/annibale_ipa.c"

MODEL = r"""
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define IFNAMSIZ 16
/* Shapes from apple-oss-distributions/xnu xnu-12377.121.6:
 * bsd/sys/kern_event.h, bsd/net/if_var.h and bsd/net/dlil.c. */
struct kern_event_msg {
    uint32_t total_size, vendor_code, kev_class, kev_subclass, id, event_code;
#ifdef TEST_FLEX
    uint32_t event_data[];
#else
    uint32_t event_data[1];
#endif
};
#define KEV_MSG_HEADER_SIZE offsetof(struct kern_event_msg, event_data[0])
struct net_event_data {
    uint32_t if_family, if_unit;
    char if_name[IFNAMSIZ];
};
/* Numeric event constants are synthetic, only consistent attribution matters. */
#define KEV_VENDOR_APPLE 1u
#define KEV_NETWORK_CLASS 2u
#define KEV_DL_SUBCLASS 3u
#define KEV_DL_LINK_ON 4u
#define KEV_DL_LINK_OFF 5u
typedef int errno_t;
struct fixture_ifnet { uint32_t family, unit; const char *name; };
typedef struct fixture_ifnet *ifnet_t;
static unsigned calls;
static errno_t simulated_error;
static uint32_t last_code, last_family, last_unit;
static size_t payload_len;
static char last_name[IFNAMSIZ];
static uint32_t ifnet_family(ifnet_t i) { return i->family; }
static uint32_t ifnet_unit(ifnet_t i) { return i->unit; }
static const char *ifnet_name(ifnet_t i) { return i->name; }
static size_t strlcpy(char *out, const char *str, size_t len) {
    size_t n = strlen(str);
    if (len) { size_t c = n < len-1 ? n : len-1; memcpy(out,str,c); out[c]='\0'; }
    return n;
}
static int ifnet_event(ifnet_t i, struct kern_event_msg *e) {
    assert(i != NULL && e);
    assert(e->vendor_code==KEV_VENDOR_APPLE && e->kev_class==KEV_NETWORK_CLASS);
    assert(e->kev_subclass==KEV_DL_SUBCLASS && e->id==0);
    assert(e->total_size >= KEV_MSG_HEADER_SIZE);
    payload_len=e->total_size-KEV_MSG_HEADER_SIZE;
    assert(payload_len>=sizeof(struct net_event_data));
    struct net_event_data value;
    /* Public XNU receiver reads event_data rather than sizeof(header). */
    memcpy(&value, &e->event_data, sizeof value);
    last_family=value.if_family; last_unit=value.if_unit;
    memcpy(last_name,value.if_name,sizeof last_name);
    last_code=e->event_code;
    calls++;
    return simulated_error;
}
"""
CASES = r"""
static void expect(struct fixture_ifnet *i, uint32_t code) {
    assert(payload_len==sizeof(struct net_event_data));
    assert(last_code==code && last_family==i->family && last_unit==i->unit);
    assert(memcmp(last_name,i->name,strlen(i->name)+1)==0);
    for (size_t j=strlen(i->name)+1;j<sizeof last_name;++j) assert(last_name[j]==0);
}
int main(int argc,char **argv) {
    assert(argc==2);
    struct fixture_ifnet a={27,0,"pdp_ip"}, b={27,3,"pdp_ip"};
    ipa_link_event(NULL,KEV_DL_LINK_ON); assert(calls==0);
    if (strcmp(argv[1],"layout")==0) {
        ipa_link_event(&a,KEV_DL_LINK_ON); expect(&a,KEV_DL_LINK_ON);
        ipa_link_event(&b,KEV_DL_LINK_ON); expect(&b,KEV_DL_LINK_ON);
        ipa_link_event(&a,KEV_DL_LINK_OFF); expect(&a,KEV_DL_LINK_OFF);
        ipa_link_event(&b,KEV_DL_LINK_OFF); expect(&b,KEV_DL_LINK_OFF);
        assert(calls==4);
    } else {
        simulated_error=ENOBUFS;
        ipa_link_event(&b,KEV_DL_LINK_ON); assert(calls==1);
        simulated_error=0;
        ipa_link_event(&b,KEV_DL_LINK_OFF); assert(calls==2);
    }
    return 0;
}
"""


class LinkEventTest(unittest.TestCase):
    def check_case(self, flexible, mode):
        source = SRC.read_text(encoding="utf-8")
        start = source.index("static void\nipa_link_event(")
        end = source.index("\n/* Inject", start)
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "link-event"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                            "-fno-pie", "-no-pie",
                            *(["-DTEST_FLEX"] if flexible else []),
                            "-x", "c", "-", "-o", str(exe)],
                           input=MODEL+source[start:end]+CASES, text=True, check=True)
            p=subprocess.run([str(exe),mode],capture_output=True,text=True)
            self.assertEqual(p.returncode,0,p.stderr)
            if mode=="error":
                self.assertEqual(len([ln for ln in p.stdout.splitlines()
                                      if "link event" in ln and "error=" in ln]),1)

    def test_ordinary_public_header_placeholder(self):
        self.check_case(False,"layout")

    def test_flexible_array_public_header(self):
        self.check_case(True,"layout")

    def test_failed_notification_visible_without_retry(self):
        self.check_case(True,"error")


if __name__ == "__main__":
    unittest.main(verbosity=2)
