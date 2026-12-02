"""Generate optimizer-friendly copies of generated recompilation sources.

Leaves build/gen/ untouched. Forces __forceinline on cpu64.h helpers and
disables MSVC global optimization only around functions with _ljump or very
large bodies (>200 KB) that otherwise stall MSVC's optimizer, allowing the
remaining ~95% of functions (including CriWare codecs) to compile at /O2.
"""
import glob
import os
import re

OUT_GAME = os.path.dirname(os.path.abspath(__file__))
PCRECOMP = os.path.dirname(OUT_GAME)
GEN_DIR = os.path.join(PCRECOMP, "build", "gen")
OPT_DIR = os.path.join(OUT_GAME, "build", "opt_gen")

CPU_INCLUDE_PROLOG = """#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#if defined(_MSC_VER)
#include <intrin.h>
#define inline __forceinline
#endif
#include "cpu64.h"
#ifdef _MSC_VER
#undef inline
#endif"""

SIZE_LIMIT_BYTES = 200000


def transform_source(txt: str, fn_prefix: str) -> tuple[str, int, int]:
    txt = txt.replace('#include "cpu64.h"', CPU_INCLUDE_PROLOG, 1)
    pat = re.compile(rf"(?=^{fn_prefix}[0-9A-Fa-f]+\(CPU \*c\)|^const recomp_entry_t )", re.M)
    parts = pat.split(txt)
    out = []
    off_cnt = 0
    total_cnt = 0
    for p in parts:
        if p.startswith(fn_prefix):
            total_cnt += 1
            if "_ljump" in p or len(p) > SIZE_LIMIT_BYTES:
                off_cnt += 1
                out.append('#pragma optimize("", off)\n' + p + '\n#pragma optimize("", on)\n')
            else:
                out.append(p)
        else:
            out.append(p)
    return "".join(out), off_cnt, total_cnt


def write_if_changed(path: str, content: str) -> bool:
    if os.path.exists(path):
        with open(path, "r", encoding="utf-8", errors="ignore") as f:
            if f.read() == content:
                return False
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(content)
    return True


def main() -> None:
    os.makedirs(OPT_DIR, exist_ok=True)
    changed = 0
    total_off = 0
    total_fns = 0

    for src in sorted(glob.glob(os.path.join(GEN_DIR, "recomp_funcs_*.c"))):
        with open(src, "r", encoding="utf-8", errors="ignore") as f:
            txt = f.read()
        out, off_cnt, fn_cnt = transform_source(txt, "void L_")
        total_off += off_cnt
        total_fns += fn_cnt
        dst = os.path.join(OPT_DIR, os.path.basename(src))
        if write_if_changed(dst, out):
            changed += 1

    extra_src = os.path.join(OUT_GAME, "src", "recomp_extra.c")
    with open(extra_src, "r", encoding="utf-8", errors="ignore") as f:
        txt = f.read()
    out, off_cnt, fn_cnt = transform_source(txt, "void E_")
    total_off += off_cnt
    total_fns += fn_cnt
    extra_dst = os.path.join(OPT_DIR, "recomp_extra.c")
    if write_if_changed(extra_dst, out):
        changed += 1

    print(
        f"[gen_opt_sources] {total_fns - total_off}/{total_fns} functions /O2-enabled "
        f"({total_off} pragma-off), updated {changed} files in {OPT_DIR}"
    )


if __name__ == "__main__":
    main()
