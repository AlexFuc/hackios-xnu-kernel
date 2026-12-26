"""Offline, ordinary MTU updates through the production event handoffs.
No device, network, modem packets or platform runtime are used.
"""
import runpy
from pathlib import Path
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
BASE = runpy.run_path(str(HERE / "test-annibale-pdp-mtu.py"))
FACE = ROOT / "xnu/files/iokit/Kernel/AnnibaleBasebandWds.inc"
ROUTE = ROOT / "xnu/files/bsd/dev/annibale/annibale_modem_wds_route.inc"

def build_source():
    src = BASE["SRC"].read_text(encoding="utf-8")
    start = src.index("struct ipa_pdp_ctx {")
    end = src.index("\n};", start) + 3
    first = src.index("/* Shared per-family MTU policy;")
    last = src.index("\nvoid\nannibale_ipa_init(void);", first)
    base = (BASE["MODEL"] + src[start:end] + BASE["STUBS"] +
            src[first:last] + BASE["CASES"].split("int main(void)")[0])

    # Use the actual event handoff after the independent address/MTU decoders.
    bb = FACE.read_text(encoding="utf-8")
    p = bb.index("if (got_v6) {", bb.index("bool got_v6 = bb_wds_parse_v6_runtime"))
    q = bb.index("if (!got_v4 && !got_v6)", p)
    base += """
static void forward(uint8_t mux, bool got_v4, bool got_v6, uint32_t mtu, uint32_t v6_mtu) {
    uint32_t ip=1, gw=0, mask=0, dns1=0, dns2=0;
""" + bb[p:q] + "}\n"

    # Run the complete alternate family-dispatch body with pre-decoded events.
    # Only the parser/dependency boundaries are stubs, not the dispatch policy.
    route = ROUTE.read_text(encoding="utf-8")
    p = route.index("static bool\nmodem_wds_rx_dispatch(")
    q = route.index("\nstatic int\n",p)
    return base + ROUTE_STUBS + route[p:q] + CASES

ROUTE_STUBS = r"""
static int modem_lock;
enum { QMI_WDS_STOP_NET_IF=1, TEST_RUNTIME=2, MODEM_STATE_DATA_CONNECTED,
       MODEM_STATE_REGISTERED, MODEM_STATE_QMI_READY };
static unsigned wds_last_rx_mux;
static uint16_t event;
static bool has_mtu;
static uint32_t observed_mtu;
static struct { unsigned ipv4_addr,ipv4_gw,ipv4_dns1,ipv4_dns2,mtu,state,reg_state; } modem_status;
#define modem_wds_diag_receive(a,b,c,d,e) ((void)0)
#define modem_wds_receive(a,b,c,d,e) ((void)(a),(void)(b),(void)(c),(void)(d),(void)(e),event)
#define lck_mtx_unlock(x) ((void)(x))
#define lck_mtx_lock(x) ((void)(x))
#define modem_wds_route_clear() ((void)0)
#define modem_wds_route_set_source(ip) ((void)(ip))
#define modem_sync_sysctls() ((void)0)
static bool annibale_qmi_wds_parse_runtime(const uint8_t *p, size_t n, uint32_t *ip,
  uint32_t *gw, uint32_t *mask, uint32_t *d1, uint32_t *d2, uint32_t *mtu) {
    (void)p; (void)n; *ip=1; *gw=*mask=*d1=*d2=0;
    /* Unspecified optional input leaves the caller's output untouched. */
    if (has_mtu) *mtu=observed_mtu;
    return true;
}
"""
CASES = r"""
static void run_bridge(unsigned mux, bool six) {
    reset();
    forward(mux,!six,six,0,0); expect(mux,1500,!six,six);
    forward(mux,!six,six,1380,1380); expect(mux,1380,!six,six);
    unsigned writes=interfaces[mux-1].sets;
    forward(mux,!six,six,0,0); expect(mux,1380,!six,six);
    assert(interfaces[mux-1].sets==writes);
    forward(mux,!six,six,1500,1500); expect(mux,1500,!six,six);
    forward(mux,true,true,1360,1400); expect(mux,1360,true,true);
    forward(mux,true,true,0,0); expect(mux,1360,true,true);
    forward(mux,true,true,1500,0); expect(mux,1400,true,true);
    v4(mux,0,false); v6(mux,0,false); expect(mux,1500,false,false);
    forward(mux,!six,six,0,0); expect(mux,1500,!six,six);
    assert(interfaces[mux==1?1:0].sets==0);
}
static void dispatch(uint16_t kind,bool present,uint32_t value) {
    event=kind; has_mtu=present; observed_mtu=value;
    assert(modem_wds_rx_dispatch(0,0,0,NULL,0));
}
static void run_route(unsigned mux) {
    reset(); wds_last_rx_mux=mux-1; modem_status.mtu=1500;
    dispatch(TEST_RUNTIME,false,0); expect(mux,1500,true,false);
    dispatch(TEST_RUNTIME,true,1380); expect(mux,1380,true,false);
    dispatch(TEST_RUNTIME,false,0); expect(mux,1380,true,false);
    if (mux==1) assert(modem_status.mtu==1380);
    dispatch(TEST_RUNTIME,true,2000); expect(mux,1380,true,false);
    if (mux==1) assert(modem_status.mtu==1380);
    dispatch(TEST_RUNTIME,true,1500); expect(mux,1500,true,false);
    dispatch(TEST_RUNTIME,true,1300); expect(mux,1300,true,false);
    dispatch(QMI_WDS_STOP_NET_IF,false,0); expect(mux,1500,false,false);
    if (mux==1) assert(modem_status.mtu==1500);
    dispatch(TEST_RUNTIME,false,0); expect(mux,1500,true,false);
    if (mux == 1) {
        /* Ordinary link withdrawal can invalidate the address and clear IPA
         * outside the explicit Stop event; diagnostic history may survive. */
        dispatch(TEST_RUNTIME,true,1350); expect(mux,1350,true,false);
        v4(mux,0,false); modem_status.ipv4_addr=0;
        assert(modem_status.mtu==1350);
        dispatch(TEST_RUNTIME,false,0); expect(mux,1500,true,false);
        assert(modem_status.mtu==1500);
        dispatch(TEST_RUNTIME,true,1320);
        v4(mux,0,false); modem_status.ipv4_addr=0;
        dispatch(TEST_RUNTIME,true,1450); expect(mux,1450,true,false);
        assert(modem_status.mtu==1450);
    }
    assert(interfaces[mux==1?1:0].sets==0);
}
int main(int argc,char **argv) {
    assert(argc==3);
    unsigned mux=(unsigned)(argv[2][0]-'0');
    if (strcmp(argv[1],"bridge4")==0) run_bridge(mux,false);
    else if (strcmp(argv[1],"bridge6")==0) run_bridge(mux,true);
    else run_route(mux);
    return 0;
}
"""

class ForwardedMTU(unittest.TestCase):
    def test_forwarding_and_session_lifecycle(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "mtu-forward.exe"
            subprocess.run(["cc","-std=c11","-Wall","-Wextra","-Werror",
                            "-x","c","-","-o",str(exe)],
                           input=build_source(),text=True,check=True)
            for interface in ("1","2"):
                for event in ("bridge4","bridge6","alternate"):
                    with self.subTest(interface=interface,event=event):
                        subprocess.run([str(exe),event,interface],check=True)

if __name__ == "__main__":
    unittest.main()
