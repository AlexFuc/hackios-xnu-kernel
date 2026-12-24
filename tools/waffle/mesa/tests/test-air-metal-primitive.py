#!/usr/bin/env python3
# Adapted from iola1999/hackios-xnu-userland a8aad6da9c08d0066ecdf65d6de26584b6804463.
"""Host ASan+UBSan unit test for mesa_prim_from_metal() in air_metal_reflect_vertex.inc.

Verifies public MTLPrimitiveType 0..4 and AppleMetalGLRenderer private GL SPI
values 5 (GL_LINE_LOOP -> MESA_PRIM_LINE_LOOP) and 6 (GL_TRIANGLE_FAN ->
MESA_PRIM_TRIANGLE_FAN), while rejecting out-of-range values (>= 7).
"""
from __future__ import annotations

import pathlib
import os
import re
import subprocess
import tempfile

SRC_FILE = pathlib.Path(os.environ["ANNIBALE_AIR_DIR"]) / "air_metal_reflect_vertex.inc"


def cut_func(src: str, name: str) -> str:
    m = re.search(rf"static bool\n{name}\([^)]*\)\n\{{", src)
    assert m, f"function {name} not found in {SRC_FILE}"
    i = m.end() - 1
    depth = 0
    while i < len(src):
        if src[i] == "{":
            depth += 1
        elif src[i] == "}":
            depth -= 1
            if depth == 0:
                return src[m.start() : i + 1]
        i += 1
    raise AssertionError(f"unterminated {name}")


HARNESS = r"""
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

enum mesa_prim {
   MESA_PRIM_POINTS = 0,
   MESA_PRIM_LINES = 1,
   MESA_PRIM_LINE_LOOP = 2,
   MESA_PRIM_LINE_STRIP = 3,
   MESA_PRIM_TRIANGLES = 4,
   MESA_PRIM_TRIANGLE_STRIP = 5,
   MESA_PRIM_TRIANGLE_FAN = 6,
};

static void
say(char *buf, size_t size, const char *fmt, ...)
{
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(buf, size, fmt, ap);
   va_end(ap);
}

__FUNC__

int
main(void)
{
   const enum mesa_prim expected[7] = {
      MESA_PRIM_POINTS,
      MESA_PRIM_LINES,
      MESA_PRIM_LINE_STRIP,
      MESA_PRIM_TRIANGLES,
      MESA_PRIM_TRIANGLE_STRIP,
      MESA_PRIM_LINE_LOOP,
      MESA_PRIM_TRIANGLE_FAN,
   };
   char why[128] = { 0 };
   for (unsigned p = 0; p < 7; p++) {
      enum mesa_prim out = (enum mesa_prim)99;
      why[0] = '\0';
      assert(mesa_prim_from_metal(p, &out, why, sizeof(why)));
      assert(out == expected[p]);
      assert(why[0] == '\0');
   }
   enum mesa_prim out = (enum mesa_prim)99;
   assert(!mesa_prim_from_metal(7, &out, why, sizeof(why)));
   assert(strstr(why, "primitive type 7") != NULL);
   assert(!mesa_prim_from_metal(99, &out, why, sizeof(why)));
   assert(strstr(why, "primitive type 99") != NULL);
   puts("test-air-metal-primitive: PASS");
   return 0;
}
"""


def main() -> None:
    func = cut_func(SRC_FILE.read_text(), "mesa_prim_from_metal")
    with tempfile.TemporaryDirectory() as td:
        src = pathlib.Path(td) / "test.c"
        exe = pathlib.Path(td) / "test"
        src.write_text(HARNESS.replace("__FUNC__", func))
        subprocess.run(
            ["clang", "-std=c11", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", str(src), "-o", str(exe)],
            check=True,
        )
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
