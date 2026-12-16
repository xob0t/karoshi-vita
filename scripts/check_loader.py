#!/usr/bin/env python3
"""Off-device checks of the Karoshi Vita loader's C code (requires softfp VitaSDK).

    python scripts/check_loader.py [--build build/loader] [--only dups,lto]

- dups: verifies no strong global symbol is defined in two object files linked into Karoshi.
- lto: compiles every loader/loader/*.c with -flto and partially links (-r) with -Wlto-type-mismatch
  to catch extern declaration/definition mismatches across translation units.

Exit status 1 if any check fails.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "loader" / "loader"
PREFIX = "arm-vita-eabi-"

ALLOWED_DUPLICATES: dict[str, str] = {}
ALLOWED_LTO: dict[str, str] = {}

CFLAGS = [
    "-mfloat-abi=softfp",
    "-D_GNU_SOURCE",
    '-DAPP_GAME_NAME="karoshi"',
    "-Wno-format-overflow",
]


def tool(name: str) -> str:
    dirs = ([Path(os.environ["VITASDK"]) / "bin"] if os.environ.get("VITASDK") else []) + [
        None,
        Path("C:/vitasdk-softfp/bin"),
    ]
    for d in dirs:
        if d is None:
            found = shutil.which(PREFIX + name)
            if found:
                return found
        else:
            for cand in (d / (PREFIX + name), d / (PREFIX + name + ".exe")):
                if cand.exists():
                    return str(cand)
    sys.exit(f"{PREFIX}{name} not found: set VITASDK")


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def linked_objects(build: Path) -> list[Path]:
    d = build / "CMakeFiles" / "Karoshi.dir"
    if (d / "objects1.rsp").exists():
        words = (d / "objects1.rsp").read_text().split()
        return [build / w for w in words if w.startswith("CMakeFiles/Karoshi.dir/") and w.endswith((".obj", ".o"))]
    if (d / "link.txt").exists():
        words = (d / "link.txt").read_text().split()
        return [build / w for w in words if w.startswith("CMakeFiles/Karoshi.dir/") and w.endswith((".obj", ".o"))]
    if d.exists():
        return sorted(p for p in d.rglob("*") if p.is_file() and p.suffix in (".obj", ".o"))
    return []


def check_dups(build: Path) -> list[str]:
    objects = linked_objects(build)
    if not objects:
        return [f"no object list in {build / 'CMakeFiles' / 'Karoshi.dir'}: build first"]
    nm = tool("nm")
    owners: dict[str, list[str]] = {}
    for obj in objects:
        out = run([nm, "-g", "--defined-only", str(obj)]).stdout
        for line in out.splitlines():
            parts = line.split()
            if len(parts) == 3 and parts[1] in "TDBRC":
                owners.setdefault(parts[2], []).append(obj.name)
    problems = [
        f"{sym} is defined in {', '.join(files)}"
        for sym, files in sorted(owners.items())
        if len(files) > 1 and sym not in ALLOWED_DUPLICATES
    ]
    print(f"dups: {len(objects)} objects, {len(owners)} global symbols, {len(problems)} defined twice")
    return problems


def sources() -> list[Path]:
    return sorted(SRC.glob("*.c"))


def check_lto(jobs: int) -> list[str]:
    gcc = tool("gcc")
    with tempfile.TemporaryDirectory() as d:
        def compile_one(src: Path):
            out = Path(d) / (src.name + ".o")
            r = run([gcc, *CFLAGS, "-O1", "-w", "-flto", "-c", str(src), "-o", str(out)])
            return src.name, r.returncode, r.stderr, out

        with ThreadPoolExecutor(jobs) as ex:
            results = list(ex.map(compile_one, sources()))
        failed = [f"{name}: compile failed\n{err}" for name, rc, err, _ in results if rc]
        if failed:
            return failed
        r = run([
            gcc, "-mfloat-abi=softfp", "-flto", "-r", "-nostdlib", "-Wlto-type-mismatch",
            "-o", str(Path(d) / "all.o"), *[str(o) for *_, o in results],
        ])
        text = re.sub(r"\x1b\[[0-9;]*[mK]", "", r.stderr)
    problems = []
    for m in re.finditer(r"warning: type of '([^']+)' does not match original declaration.*?(?=\n\S|\Z)", text, re.S):
        if m.group(1) not in ALLOWED_LTO:
            problems.append(m.group(0).strip())
    if r.returncode and not problems:
        problems.append("LTO partial link failed:\n" + text[-3000:])
    print(f"lto: {len(results)} files, {len(problems)} extern type mismatches")
    return problems


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--build", default=str(ROOT / "build" / "loader"), help="Karoshi CMake build directory")
    ap.add_argument("--only", default="dups,lto")
    ap.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 4)
    args = ap.parse_args()
    checks = {
        "dups": lambda: check_dups(Path(args.build)),
        "lto": lambda: check_lto(args.jobs),
    }
    problems = []
    for name in args.only.split(","):
        if name not in checks:
            sys.exit(f"unknown check: {name}")
        problems += [f"[{name}] {p}" for p in checks[name]()]
    for p in problems:
        print(p, file=sys.stderr)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
