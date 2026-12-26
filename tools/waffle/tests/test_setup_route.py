"""Offline URL routing tests. No requests or account data."""
from pathlib import Path
import subprocess
import tempfile
import unittest


class SetupRoute(unittest.TestCase):
    def test_native_configuration_only(self):
        src = (Path(__file__).resolve().parents[1] / 'userland/src/waffle_store26.m').read_text()
        lower = src[src.index('static int\nws_ascii_tolower('):src.index('static bool\nws_nonempty_str(')]
        router = src[src.index('static bool\nws_url_is_interactive_apple_web_page('):
                     src.index('static bool\nws_url_is_icloud_host(')]
        code = '''
#include <assert.h>
#include <stdbool.h>
#include <string.h>
''' + lower + router + '''
int main(void) {
    assert(!ws_url_is_gsa_proxy_host("https://setup.icloud.com/configurations/init"));
    assert(!ws_url_is_gsa_proxy_host("https://SETUP.icloud.com:443/configurations/init?v=1"));
    assert(ws_url_is_gsa_proxy_host("https://setup.icloud.com/configurations/initial"));
    assert(ws_url_is_gsa_proxy_host("https://setup.icloud.com/other?x=/configurations/init"));
    assert(ws_url_is_gsa_proxy_host("https://example.icloud.com/configurations/init"));
    assert(!ws_url_is_gsa_proxy_host("https://setup.icloud.com.invalid/configurations/init"));
    assert(!ws_url_is_gsa_proxy_host("http://setup.icloud.com/configurations/init"));
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'route'
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-x', 'c',
                            '-', '-o', str(exe)], input=code, text=True, check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    unittest.main()
