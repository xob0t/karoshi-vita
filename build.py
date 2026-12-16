"""Builds the Karoshi PS Vita VPK (build/Karoshi.vpk) and optionally build/game.apk.

Usage:
    python build.py Karoshi+v1.2.9.apk --no-deps
    python build.py Karoshi+v1.2.9.apk --no-deps --game-apk
    python build.py Karoshi+v1.2.9.apk --no-deps --bundle-apk

Steps:
1. Checks the softfp VitaSDK (--sdk, default C:/vitasdk-softfp on Windows, else $VITASDK) and installed libraries.
   Never modifies C:/vitasdk-softfp or C:/vitasdk-build when --no-deps is passed or when dependencies are already
   installed.
2. Generates LiveArea art into build/livearea/ via scripts/make_livearea.py.
3. Builds TROPHY.TRP + trophies.tsv into build/trophies/ via scripts/make_trophies.py.
4. Optionally prepares build/game.apk via scripts/prepare_apk.py (--game-apk or --bundle-apk).
5. Configures & builds loader/ in build/loader/ -> build/Karoshi.vpk (+ build/eboot.bin).
"""
import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent
WINDOWS = os.name == "nt"
DEFAULT_WINDOWS_SDK = "C:/vitasdk-softfp"
DEFAULT_WINDOWS_DEPS = "C:/vitasdk-build"

REQUIRED_SDK_LIBS = (
    "lib/libopenal.a",
    "include/AL/al.h",
    "lib/libSceShaccCgExt.a",
    "lib/libvitashark.a",
    "include/vitashark.h",
    "lib/libvitaGL.a",
    "include/vitaGL.h",
    "lib/libmpg123.a",
    "include/mpg123.h",
    "lib/libSceNpTrophy_stub_weak.a",
    "lib/libSceNpManager_stub_weak.a",
)

LIVEAREA_FILES = (
    "icon0.png",
    "livearea/contents/bg0.png",
    "livearea/contents/startup.png",
    "livearea/contents/template.xml",
)

TROPHY_FILES = ("TROPHY.TRP", "trophies.tsv")


class BuildError(Exception):
    pass


def log(message: str) -> None:
    print(f"==> {message}", flush=True)


def run(cmd, *, cwd=None, env=None, capture=None):
    str_cmd = [str(c) for c in cmd]
    print("+ " + subprocess.list2cmdline(str_cmd), flush=True)
    if capture is None:
        code = subprocess.run(str_cmd, cwd=cwd, env=env).returncode
    else:
        with subprocess.Popen(
            str_cmd,
            cwd=cwd,
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            errors="replace",
            bufsize=1,
        ) as proc:
            for line in proc.stdout:
                sys.stdout.write(line)
                capture.append(line.rstrip("\n"))
            code = proc.wait()
    if code:
        raise BuildError(f"command failed with exit code {code}: {subprocess.list2cmdline(str_cmd)}")


def find_make() -> Path:
    mingw = shutil.which("mingw32-make") if WINDOWS else None
    if mingw:
        tools = ROOT / "build" / "tools"
        shim = tools / "make.exe"
        if not shim.exists() or shim.stat().st_size != Path(mingw).stat().st_size:
            tools.mkdir(parents=True, exist_ok=True)
            shutil.copy2(mingw, shim)
        return shim
    make = shutil.which("make")
    if make:
        return Path(make)
    raise BuildError("no GNU make on PATH: install MinGW's mingw32-make (Windows) or make")


def git_sh_dir() -> Path | None:
    if shutil.which("sh"):
        return None
    git = shutil.which("git")
    if git:
        for base in (Path(git).resolve().parent.parent, Path(git).resolve().parent.parent.parent):
            if (base / "usr" / "bin" / "sh.exe").exists():
                return base / "usr" / "bin"
    raise BuildError("no sh.exe for make recipes: install Git for Windows")


def build_env(sdk: Path, make_exe: Path) -> dict[str, str]:
    env = dict(os.environ)
    env["VITASDK"] = sdk.as_posix()
    paths = [str(sdk / "bin"), str(make_exe.parent)]
    if WINDOWS:
        sh = git_sh_dir()
        if sh:
            paths.append(str(sh))
    env["PATH"] = os.pathsep.join(paths + [env.get("PATH", "")])
    env["CMAKE_GENERATOR"] = "Unix Makefiles"
    env["CMAKE_POLICY_VERSION_MINIMUM"] = "3.5"
    return env


def default_sdk() -> Path:
    if WINDOWS:
        return Path(DEFAULT_WINDOWS_SDK)
    if os.environ.get("VITASDK"):
        return Path(os.environ["VITASDK"])
    raise BuildError("set VITASDK to a softfp VitaSDK or pass --sdk")


def sdk_installed(sdk: Path) -> bool:
    gcc = sdk / "bin" / ("arm-vita-eabi-gcc.exe" if WINDOWS else "arm-vita-eabi-gcc")
    base = sdk / "arm-vita-eabi"
    return (
        (sdk / "share" / "vita.toolchain.cmake").is_file()
        and gcc.is_file()
        and (base / "include" / "vitasdk.h").is_file()
        and (base / "lib" / "libSceDisplay_stub.a").is_file()
        and (base / "include" / "zlib.h").is_file()
    )


def missing_sdk_libs(sdk: Path) -> list[str]:
    base = sdk / "arm-vita-eabi"
    return [rel for rel in REQUIRED_SDK_LIBS if not (base / rel).is_file()]


def cached_toolchain(out: Path) -> str | None:
    try:
        for line in (out / "CMakeCache.txt").read_text(errors="replace").splitlines():
            if line.startswith("CMAKE_TOOLCHAIN_FILE:"):
                return line.split("=", 1)[1].strip()
    except OSError:
        pass
    return None


def build_loader(sdk: Path, jobs: int, env: dict[str, str], livearea_dir: Path, trophy_dir: Path, bundle_apk: Path | None) -> list[str]:
    out = ROOT / "build" / "loader"
    toolchain = f"{sdk.as_posix()}/share/vita.toolchain.cmake"
    cached = cached_toolchain(out)
    if cached is not None and Path(cached).resolve() != Path(toolchain).resolve():
        log(f"build/loader was configured for {cached}; reconfiguring for {toolchain}")
        shutil.rmtree(out)

    for name in ("Karoshi", "Karoshi.velf", "eboot.bin", "Karoshi.vpk"):
        (out / name).unlink(missing_ok=True)

    cmake_args = [
        "cmake",
        "-S", ROOT / "loader",
        "-B", out,
        f"-DCMAKE_TOOLCHAIN_FILE={toolchain}",
        f"-DLIVEAREA_DIR={livearea_dir.as_posix()}",
        f"-DTROPHY_DIR={trophy_dir.as_posix()}",
        f"-DGAME_APK_PATH={bundle_apk.as_posix() if bundle_apk else ''}",
    ]
    run(cmake_args, env=env)
    lines: list[str] = []
    run(["cmake", "--build", out, "-j", str(jobs)], env=env, capture=lines)
    return [f"build/loader: {line[line.index('Built target'):]}" for line in lines if "Built target" in line]


def main(argv=None) -> int:
    p = argparse.ArgumentParser(
        description="Builds the Karoshi PS Vita app (build/Karoshi.vpk) and optionally build/game.apk."
    )
    p.add_argument(
        "apk",
        nargs="?",
        type=Path,
        default=ROOT / "Karoshi+v1.2.9.apk",
        help="Path to Karoshi Android v1.2.9 APK (default: ./Karoshi+v1.2.9.apk)",
    )
    p.add_argument(
        "--game-apk",
        action="store_true",
        help="produce patched build/game.apk (default when APK is present)",
    )
    p.add_argument(
        "--no-game-apk",
        action="store_true",
        help="skip producing patched build/game.apk (only build Karoshi.vpk)",
    )
    p.add_argument(
        "--game-apk-out",
        type=Path,
        metavar="PATH",
        help="output path for patched game.apk (implies --game-apk)",
    )
    p.add_argument(
        "--bundle-apk",
        action="store_true",
        help="embed patched game.apk inside Karoshi.vpk as app0:game.apk (convenient for Vita3K / single-VPK install)",
    )
    p.add_argument(
        "--sdk",
        type=Path,
        help=f"softfp VitaSDK path (default {DEFAULT_WINDOWS_SDK} on Windows, else $VITASDK)",
    )
    p.add_argument(
        "--no-deps",
        action="store_true",
        help="use installed SDK dependencies as-is without touching the SDK (always honored)",
    )
    p.add_argument(
        "--force-assets",
        action="store_true",
        help="regenerate LiveArea and trophy assets even if already present in build/",
    )
    p.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 1)
    p.add_argument("--check", action="store_true", help="only report build readiness without building")
    args = p.parse_args(argv)

    want_game_apk = (not args.no_game_apk) or args.game_apk or bool(args.game_apk_out) or args.bundle_apk
    game_apk_path = (args.game_apk_out or ROOT / "build" / "game.apk").resolve() if want_game_apk else None

    try:
        sdk = (args.sdk or default_sdk()).resolve()
        if " " in sdk.as_posix():
            raise BuildError(f"SDK path cannot contain spaces: {sdk}")

        livearea_dir = (ROOT / "build" / "livearea").resolve()
        trophy_dir = (ROOT / "build" / "trophies").resolve()
        livearea_missing = [f for f in LIVEAREA_FILES if not (livearea_dir / f).is_file()]
        trophy_missing = [f for f in TROPHY_FILES if not (trophy_dir / f).is_file()]

        if args.check:
            print(f"SDK {sdk}: {'installed' if sdk_installed(sdk) else 'MISSING'}")
            miss_libs = missing_sdk_libs(sdk) if sdk_installed(sdk) else []
            print(f"SDK libraries: {'OK' if not miss_libs else 'missing ' + ', '.join(miss_libs)}")
            deps_stamp = Path(DEFAULT_WINDOWS_DEPS) / ".katana-deps.json"
            if deps_stamp.is_file():
                print(f"Prebuilt deps stamp: {deps_stamp} (present)")
            print(f"APK: {args.apk} ({'found' if args.apk.is_file() else 'MISSING'})")
            print(f"LiveArea ({livearea_dir}): {'present' if not livearea_missing else 'missing ' + ', '.join(livearea_missing)}")
            print(f"Trophies ({trophy_dir}): {'present' if not trophy_missing else 'missing ' + ', '.join(trophy_missing)}")
            return 0

        if not sdk_installed(sdk):
            raise BuildError(f"softfp VitaSDK not found at {sdk}")
        miss_libs = missing_sdk_libs(sdk)
        if miss_libs:
            raise BuildError(f"required softfp SDK libraries missing in {sdk}: {', '.join(miss_libs)}")

        for tool in ("cmake",):
            if not shutil.which(tool):
                raise BuildError(f"{tool} not found on PATH")

        need_apk = bool(livearea_missing or trophy_missing or args.force_assets or want_game_apk)
        if need_apk and not args.apk.is_file():
            raise BuildError(f"APK not found: {args.apk}")

        if args.no_deps:
            log(f"SDK {sdk} (using existing installed libraries, --no-deps)")
        else:
            log(f"SDK {sdk} (all required softfp libraries present)")

        if livearea_missing or args.force_assets:
            log("generating LiveArea assets")
            run([sys.executable, ROOT / "scripts" / "make_livearea.py", "--apk", args.apk, "--out", livearea_dir])
        else:
            log(f"LiveArea assets up to date ({livearea_dir})")

        if trophy_missing or args.force_assets:
            log("building trophy pack (TROPHY.TRP + trophies.tsv)")
            run([sys.executable, ROOT / "scripts" / "make_trophies.py", "build", "--apk", args.apk, "--out", trophy_dir])
        else:
            log(f"trophy pack up to date ({trophy_dir})")

        if game_apk_path is not None:
            log(f"preparing patched game.apk -> {game_apk_path}")
            game_apk_path.parent.mkdir(parents=True, exist_ok=True)
            run([sys.executable, ROOT / "scripts" / "prepare_apk.py", args.apk, game_apk_path])

        make_exe = find_make()
        env = build_env(sdk, make_exe)
        log("building Karoshi Vita loader (KRSH00001)")
        built = build_loader(
            sdk,
            args.jobs,
            env,
            livearea_dir,
            trophy_dir,
            game_apk_path if args.bundle_apk else None,
        )

        vpk_src = ROOT / "build" / "loader" / "Karoshi.vpk"
        eboot_src = ROOT / "build" / "loader" / "eboot.bin"
        vpk_dst = ROOT / "build" / "Karoshi.vpk"
        eboot_dst = ROOT / "build" / "eboot.bin"
        shutil.copy2(vpk_src, vpk_dst)
        shutil.copy2(eboot_src, eboot_dst)

    except BuildError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    print()
    print("\n".join(built))
    outputs = [ROOT / "build" / "Karoshi.vpk", ROOT / "build" / "eboot.bin"]
    if game_apk_path is not None:
        outputs.append(game_apk_path)
    for path in outputs:
        if not path.is_file() or not path.stat().st_size:
            print(f"error: {path} was not produced", file=sys.stderr)
            return 1
        print(f"{path}  {path.stat().st_size:,} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
