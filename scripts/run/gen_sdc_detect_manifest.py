#!/usr/bin/env python3
"""Generate scripts/run/sdc_detect_manifest.tsv from the test sources.

The manifest is the source-side full enumeration for sdc_detect.sh: one row
per test id declared with DECLARE_TEST / DECLARE_MANUAL_TEST (or expanded
from a tiny function-like #define template), carrying the ISA requirement
bits, minimum VL, quality level, architecture, and a family tag used to
select test classes for a chip model.

Usage:
    scripts/run/gen_sdc_detect_manifest.py            # rewrite the manifest
    scripts/run/gen_sdc_detect_manifest.py --check    # fail if it is stale
    scripts/run/gen_sdc_detect_manifest.py --out PATH
    scripts/run/gen_sdc_detect_manifest.py --verbose

Python 3.7-compatible (openEuler 20.03 images ship 3.7).
"""
from __future__ import annotations

import argparse
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
DEFAULT_OUT = ROOT / "scripts/run/sdc_detect_manifest.tsv"

# Snapshot copies that are not built, and directories outside the CPU suite.
EXCLUDE_DIRS = (
    "tests/cpu/neon_920",
    "tests/cpu/sdc_fuzzing",
    "tests/examples",
    "tests/gpu",
    "tests/idxd",
)
SCAN_DIRS = (ROOT / "tests", ROOT / "sdc-fuzzing/adaptive")

HEADER = "# id\tfamily\trequires\tmin_vl_bits\tquality\tarch\tkind\tcombos\tdecls\tfile\tline"

COMBO_RE = re.compile(r"#\s*define\s+[A-Za-z0-9_]*COMBO_COUNT\s+([0-9]+)")
LOCAL_INCLUDE_RE = re.compile(r'#\s*include\s+"([^"]+)"')

# Library-mediated NEON families: the test body itself does not call NEON
# intrinsics, but the library it feeds uses NEON kernels. Matched by id.
FAMILY_OVERRIDE = (
    (re.compile(r"^acl_gemm$"), "neon"),
    (re.compile(r"^openblas_"), "neon"),
    (re.compile(r"^openssl_"), "neon"),
    (re.compile(r"^isal_"), "neon"),
    # Incidental NEON intrinsics (not the test's data path): keep out of neon.
    (re.compile(r"^(mmu_domain_switch|numa_affinity_diff|prefetch_stride_consistency)$"), "nonsimd"),
)

REQ_ORDER = ("sve", "sve2", "sme", "sme2")
REQ_RE = re.compile(r"ARM64_REQUIRES_(SME2|SME|SVE2|SVE)\b")

# NEON source criteria (comments and #include lines already stripped).
NEON_TYPE_RE = re.compile(
    r"\b(?:u?int(?:8|16|32|64)|float(?:16|32|64)|poly(?:8|16))x(?:1|2|4|8|16)_t\b"
)
NEON_INTRIN_RE = re.compile(
    r"\bv(?:ld|st|add|sub|mul|mla|mls|fma|fms|div|abs|neg|sqrt|max|min|"
    r"zip|uzp|trn|ext|shl|shr|bsl|bit|bif|tbl|tbx|cvt|dup|combine|get|set|"
    r"create|reinterpret|padd|pmax|pmin|addv|maxv|minv|addl|addlv|mull|"
    r"shrn|shll|sqxtn|sqxtun|uqxtn|sxtl|uxtl|clt|cle|cge|cgt|ceq|tst|"
    r"and|orr|eor|bic|orn|mvn|not|cnt|rev|qadd|qsub|qshl|qrshl|qmovn|"
    r"qmovun|saddl|uaddl|subl|ssubl|usubl|saddw|uaddw|subw|mov|rsqrte|"
    r"recpe|rsqrts|recps|sli|sri|sra|srl|ushl|sshl|trn|padd|had|rhadd|"
    r"abd|abal|abdl)[a-z0-9_]*\s*\("
)
NEON_COPY_RE = re.compile(r"\bneon_copy\s*\(")
NEON_ASM_RE = re.compile(
    r"\b(?:ldp|stp|ldr|str|ld1|st1|ld2|st2|ld3|st3|ld4|st4)\s+[^;\n]*\bq[0-9]+\b"
    r"|\bv[0-9]+\.[248][a-z]\b|%q"
)

TEST_RE = re.compile(r"\bDECLARE_(MANUAL_)?TEST\s*\(\s*([^,)]+?)\s*(?=,|\))")
END_RE = re.compile(r"\bEND_DECLARE_TEST\b")
DEFINE_RE = re.compile(r"^\s*#\s*define\s+([A-Za-z_][A-Za-z0-9_]*)\s*\(([^)]*)\)")


def mask_comments(text: str) -> str:
    """Replace comments with spaces, preserving offsets and newlines."""
    out = list(text)
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            j = text.find("\n", i)
            j = n if j < 0 else j
            for k in range(i, j):
                out[k] = " "
            i = j
        elif c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            for k in range(i, j):
                if out[k] != "\n":
                    out[k] = " "
            i = j
        elif c in ('"', "'"):
            quote = c
            i += 1
            while i < n:
                if text[i] == "\\":
                    i += 2
                    continue
                if text[i] == quote:
                    i += 1
                    break
                if text[i] == "\n":
                    break
                i += 1
        else:
            i += 1
    return "".join(out)


def strip_includes(text: str) -> str:
    return re.sub(r"(?m)^\s*#\s*include\b.*$", "", text)


def split_top_level(s: str):
    """Split a C argument list on top-level commas."""
    args, cur, depth, quote, i = [], [], 0, None, 0
    while i < len(s):
        c = s[i]
        if quote:
            cur.append(c)
            if c == "\\" and i + 1 < len(s):
                cur.append(s[i + 1])
                i += 2
                continue
            if c == quote:
                quote = None
            i += 1
            continue
        if c in ('"', "'"):
            quote = c
            cur.append(c)
        elif c in "([{":
            depth += 1
            cur.append(c)
        elif c in ")]}":
            depth -= 1
            cur.append(c)
        elif c == "," and depth == 0:
            args.append("".join(cur).strip())
            cur = []
        else:
            cur.append(c)
        i += 1
    if cur or args:
        args.append("".join(cur).strip())
    return args


def arch_set_from_cond(cond: str):
    """Return the set of CPU architectures a preprocessor condition admits."""
    c = " ".join(cond.split())
    if "__aarch64__" in c and "__x86_64__" in c:
        return {"aarch64", "x86_64"}
    if "__aarch64__" in c:
        if re.search(r"!\s*defined\s*\(\s*__aarch64__\s*\)", c) or re.search(
            r"!\s*__aarch64__", c
        ) or re.match(r"#\s*ifndef\b", c):
            return {"x86_64"}
        return {"aarch64"}
    if "__x86_64__" in c:
        if re.search(r"!\s*defined\s*\(\s*__x86_64__\s*\)", c) or re.search(
            r"!\s*__x86_64__", c
        ):
            return {"aarch64"}
        return {"x86_64"}
    return {"any", "aarch64", "x86_64"}


def arch_at_lines(masked: str):
    """Map 0-based line index -> (arch, active_stack)."""
    lines = masked.splitlines()
    stack = []  # each: {"cur": set, "else": set or None}
    result = []
    for line in lines:
        s = line.strip()
        m = re.match(r"#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)", s)
        if m:
            kind, rest = m.group(1), m.group(2)
            if kind in ("if", "ifdef", "ifndef"):
                cond = ("#" + kind + rest) if kind != "if" else rest
                stack.append({"cur": arch_set_from_cond(cond), "else": None})
            elif kind == "elif" and stack:
                stack[-1]["cur"] = arch_set_from_cond(rest)
            elif kind == "else" and stack:
                top = stack[-1]
                if top["cur"] == {"aarch64"}:
                    top["cur"] = {"x86_64"}
                elif top["cur"] == {"x86_64"}:
                    top["cur"] = {"aarch64"}
                else:
                    top["cur"] = {"any", "aarch64", "x86_64"}
            elif kind == "endif" and stack:
                stack.pop()
        active = {"any", "aarch64", "x86_64"}
        for frame in stack:
            active = active & frame["cur"]
            if not active:
                active = {"other"}
        if active == {"aarch64"}:
            arch = "aarch64"
        elif active == {"x86_64"}:
            arch = "x86_64"
        else:
            arch = "any"
        result.append(arch)
    return result


def line_of_offset(text: str, offset: int) -> int:
    return text.count("\n", 0, offset) + 1


def parse_requires(seg: str) -> str:
    names = set(REQ_RE.findall(seg))
    names = [n.lower() for n in names]
    ordered = [n for n in REQ_ORDER if n in names]
    return "+".join(ordered) if ordered else "none"


def parse_min_vl(seg: str) -> int:
    m = re.search(r"\.arm64_min_vl_bits\s*=\s*([0-9]+)", seg)
    return int(m.group(1)) if m else 0


def parse_quality(seg: str) -> int:
    m = re.search(r"\.quality_level\s*=\s*([^,\n]+)", seg)
    if not m:
        return 0
    expr = m.group(1)
    if "TEST_QUALITY_PROD" in expr:
        return 2
    if "TEST_QUALITY_BETA" in expr:
        return 0
    if "TEST_QUALITY_SKIP" in expr:
        return -1
    return 0


def find_combos(path: pathlib.Path, masked: str) -> int:
    """Return the adaptive combo count defined by the test or its local headers."""
    values = {int(m.group(1)) for m in COMBO_RE.finditer(masked)}
    if not values:
        for inc in LOCAL_INCLUDE_RE.findall(masked):
            cand = path.parent / inc
            if cand.exists():
                hdr = mask_comments(cand.read_text(encoding="utf-8", errors="replace"))
                values.update(int(m.group(1)) for m in COMBO_RE.finditer(hdr))
    return max(values) if values else 0


def neon_hit(text: str):
    """Return the first NEON criterion matched, or None."""
    body = strip_includes(text)
    for name, rx in (
        ("type", NEON_TYPE_RE),
        ("intrin", NEON_INTRIN_RE),
        ("neon_copy", NEON_COPY_RE),
        ("asm", NEON_ASM_RE),
    ):
        if rx.search(body):
            return name
    return None


def family_for(tid: str, requires: str, neon: str, verbose: bool):
    req = set(requires.split("+")) if requires != "none" else set()
    if req & {"sme", "sme2"}:
        return "sme", "requires-sme"
    if "sve2" in req:
        return "sve2", "requires-sve2"
    if "sve" in req:
        return "sve", "requires-sve"
    if re.match(r"^eigen_", tid):
        return "eigen", "id-eigen"
    if re.match(r"^(zlib|zstd|zfuzz)", tid):
        return "zlib", "id-zlib"
    for rx, fam in FAMILY_OVERRIDE:
        if rx.search(tid):
            return fam, "override:" + fam
    if neon:
        return "neon", "source:" + neon
    return "nonsimd", "default"


def logical_define_blocks(masked: str):
    """Yield (name, params, body_start_offset, body_text, line_no) for #define
    macros whose body contains DECLARE_TEST."""
    lines = masked.splitlines(keepends=True)
    offsets, off = [], 0
    for ln in lines:
        offsets.append(off)
        off += len(ln)
    i = 0
    while i < len(lines):
        m = DEFINE_RE.match(lines[i])
        if not m:
            i += 1
            continue
        name, params = m.group(1), [p.strip() for p in m.group(2).split(",") if p.strip()]
        start_line = i
        parts = [lines[i]]
        while parts[-1].rstrip("\n").endswith("\\") and i + 1 < len(lines):
            parts[-1] = parts[-1].rstrip("\n")[:-1] + "\n"
            i += 1
            parts.append(lines[i])
        body = "".join(parts)
        if "DECLARE_TEST" in body or "DECLARE_MANUAL_TEST" in body:
            yield name, params, offsets[start_line], body, start_line + 1
        i += 1


def expand_macro_ids(name, params, body):
    """Return (ok, id_expr) where id_expr is the first DECLARE_TEST argument."""
    m = re.search(r"DECLARE_(?:MANUAL_)?TEST\s*\(\s*([^,)]+)", body)
    if not m:
        return False, None
    return True, m.group(1).strip()


def substitute_id(expr: str, params, args):
    expr = expr.strip()
    if expr in params:
        idx = params.index(expr)
        if idx >= len(args):
            return None
        val = args[idx].strip()
        if re.match(r"^[A-Za-z_][A-Za-z0-9_]*$", val):
            return val
        return None
    if "##" in expr:
        parts = [p.strip() for p in expr.split("##")]
        out = []
        for p in parts:
            if p in params:
                idx = params.index(p)
                if idx >= len(args):
                    return None
                val = args[idx].strip()
                if not re.match(r"^[A-Za-z0-9_]+$", val):
                    return None
                out.append(val)
            elif re.match(r"^[A-Za-z_][A-Za-z0-9_]*$", p):
                out.append(p)
            else:
                return None
        return "".join(out)
    return None


def collect_declarations():
    """Return (decls, macro_templates, unexpanded) from the scanned sources."""
    decls = []  # dicts
    macro_templates = []
    unexpanded = []
    for base in SCAN_DIRS:
        if not base.exists():
            continue
        for path in sorted(base.rglob("*")):
            if path.suffix not in (".cpp", ".c", ".cc", ".cxx"):
                continue
            rel = str(path.relative_to(ROOT))
            if any(rel == d or rel.startswith(d + "/") for d in EXCLUDE_DIRS):
                continue
            raw = path.read_text(encoding="utf-8", errors="replace")
            masked = mask_comments(raw)
            archs = arch_at_lines(masked)
            neon = neon_hit(masked)
            combos = find_combos(path, masked)

            # Literal DECLARE_TEST / DECLARE_MANUAL_TEST occurrences.
            for m in TEST_RE.finditer(masked):
                tid = m.group(2).strip()
                manual = bool(m.group(1))
                # Is this occurrence inside a #define continuation body?
                ls = masked.rfind("\n", 0, m.start()) + 1
                prev_end = ls - 1
                in_define = False
                while prev_end > 0:
                    pls = masked.rfind("\n", 0, prev_end) + 1
                    pline = masked[pls:prev_end]
                    if pline.rstrip().endswith("\\"):
                        if re.match(r"^\s*#\s*define\b", pline):
                            in_define = True
                            break
                        prev_end = pls - 1
                        continue
                    if re.match(r"^\s*#\s*define\b", pline):
                        in_define = True
                    break
                if in_define:
                    continue
                if "##" in tid or not re.match(r"^[A-Za-z_][A-Za-z0-9_]*$", tid):
                    continue
                e = END_RE.search(masked, m.end())
                seg_end = e.end() if e else min(len(masked), m.end() + 4000)
                seg = masked[m.end():seg_end]
                line = line_of_offset(masked, m.start())
                arch = archs[line - 1] if line - 1 < len(archs) else "any"
                decls.append(
                    {
                        "id": tid,
                        "manual": manual,
                        "requires": parse_requires(seg),
                        "min_vl": parse_min_vl(seg),
                        "quality": parse_quality(seg),
                        "arch": arch,
                        "kind": "manual" if manual else "test",
                        "file": rel,
                        "line": line,
                        "neon": neon,
                        "combos": combos,
                    }
                )

            # Function-like macro templates expanded by invocation.
            for name, params, body_off, body, dline in logical_define_blocks(masked):
                ok, expr = expand_macro_ids(name, params, body)
                if not ok:
                    unexpanded.append((rel, dline, name))
                    continue
                macro_templates.append((rel, dline, name))
                # Body fields (requires/min_vl/quality).
                mseg = body[body.find("DECLARE_TEST"):] if "DECLARE_TEST" in body else body
                b_req = parse_requires(mseg)
                b_min = parse_min_vl(mseg)
                b_qual = parse_quality(mseg)
                inv_re = re.compile(r"(?m)^\s*" + re.escape(name) + r"\s*\(([^\n]*)\)\s*$")
                for im in inv_re.finditer(masked):
                    ls = masked.rfind("\n", 0, im.start()) + 1
                    if re.match(r"^\s*#\s*define\b", masked[ls:im.end()]):
                        continue
                    args = split_top_level(im.group(1))
                    tid = substitute_id(expr, params, args)
                    if not tid:
                        unexpanded.append((rel, line_of_offset(masked, im.start()), name))
                        continue
                    line = line_of_offset(masked, im.start())
                    arch = archs[line - 1] if line - 1 < len(archs) else "any"
                    decls.append(
                        {
                            "id": tid,
                            "manual": False,
                            "requires": b_req,
                            "min_vl": b_min,
                            "quality": b_qual,
                            "arch": arch,
                            "kind": "test",
                            "file": rel,
                            "line": line,
                            "neon": neon,
                            "combos": combos,
                        }
                    )
    return decls, macro_templates, unexpanded


def merge_declarations(decls):
    by_id = {}
    for d in decls:
        by_id.setdefault(d["id"], []).append(d)
    rows = []
    for tid in sorted(by_id):
        group = by_id[tid]
        # Prefer an aarch64/any declaration for the metadata; fall back to x86.
        preferred = None
        for arch_pref in ("aarch64", "any", "x86_64"):
            for d in group:
                if d["arch"] == arch_pref and arch_pref != "x86_64":
                    preferred = d
                    break
            if preferred:
                break
        if preferred is None:
            preferred = group[0]
        archs = {d["arch"] for d in group}
        if "any" in archs or ("aarch64" in archs and "x86_64" in archs):
            arch = "any"
        elif archs == {"aarch64"}:
            arch = "aarch64"
        elif archs == {"x86_64"}:
            arch = "x86_64"
        else:
            arch = "any"
        requires = preferred["requires"]
        neon = preferred["neon"] or any(d["neon"] for d in group)
        fam, reason = family_for(tid, requires, neon, False)
        rows.append(
            {
                "id": tid,
                "family": fam,
                "requires": requires,
                "min_vl_bits": preferred["min_vl"],
                "quality": preferred["quality"],
                "arch": arch,
                "kind": "manual" if any(d["manual"] for d in group) else "test",
                "combos": max(d["combos"] for d in group),
                "decls": len(group),
                "file": preferred["file"],
                "line": preferred["line"],
                "reason": reason,
            }
        )
    return rows


def render(rows) -> str:
    out = [HEADER]
    for r in rows:
        out.append(
            "\t".join(
                str(r[k])
                for k in (
                    "id",
                    "family",
                    "requires",
                    "min_vl_bits",
                    "quality",
                    "arch",
                    "kind",
                    "combos",
                    "decls",
                    "file",
                    "line",
                )
            )
        )
    return "\n".join(out) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", default=str(DEFAULT_OUT), help="output TSV path")
    ap.add_argument("--check", action="store_true", help="fail if the manifest is stale")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    decls, templates, unexpanded = collect_declarations()
    rows = merge_declarations(decls)
    text = render(rows)

    if args.verbose:
        counts = {}
        for r in rows:
            counts[r["family"]] = counts.get(r["family"], 0) + 1
        print("families: " + " ".join(f"{k}={counts[k]}" for k in sorted(counts)), file=sys.stderr)
        print(f"rows: {len(rows)} decls: {len(decls)} macro-templates: {len(templates)}", file=sys.stderr)
        for r in rows:
            if r["family"] == "neon":
                print(f"  neon {r['id']} ({r['reason']})", file=sys.stderr)
        for rel, line, name in unexpanded:
            print(f"  unexpanded macro {name} at {rel}:{line}", file=sys.stderr)

    if args.check:
        path = pathlib.Path(args.out)
        current = path.read_text(encoding="utf-8") if path.exists() else ""
        if current != text:
            print(
                "manifest is stale: run python3 scripts/run/gen_sdc_detect_manifest.py",
                file=sys.stderr,
            )
            return 1
        print("ok: manifest matches sources")
        return 0

    if args.out == "/dev/stdout":
        sys.stdout.write(text)
    else:
        pathlib.Path(args.out).write_text(text, encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
