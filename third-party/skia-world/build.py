#!/usr/bin/env python3
"""Build Skia (static libraries) for the host platform.

Usage:
    python3 build.py release
    python3 build.py debug

The host OS (Linux or macOS) is detected automatically and the matching GN
args are used:
    Linux  : Vulkan (headless) — bundled freetype/harfbuzz/icu/webp
    macOS  : Metal   — bundled freetype/harfbuzz/icu/webp

This replaces build-linux.{debug,release}.sh + build-linux.sh. The whole
orchestration is done in Python (no shell, and no grep/sort/cat — the target
filtering is a regex); the fetched tools (gn, ninja) and the Skia fetch
scripts are still launched as subprocesses.

The output goes to out/static-{debug,release}, which is the default SKIA_OUT_DIR
of the repo's CMakeLists.txt, so a plain `cmake -S . -B build` picks it up.
"""
from __future__ import annotations

import os
import platform
import re
import shutil
import subprocess
import sys
from pathlib import Path

# Everything is anchored to this script's own location (the skia-world dir),
# so it can be run from any working directory.
WORLD = Path(__file__).resolve().parent
SKIA = WORLD / "skia"

# Static-lib targets to build, straight from `ninja -t targets all`. This is
# the Python equivalent of the original `grep -o "lib[a-z]*\.a"`.
LIB_TARGET_RE = re.compile(r"lib[a-z]*\.a")


def gn_args(host: str, official: bool) -> str:
    """GN args for this host + configuration, as a single `--args=` string.

    Linux and macOS share the base; macOS swaps the Vulkan backend for Metal
    (skia_use_vulkan off, skia_use_metal on). For Linux the result is
    byte-identical to the old build-linux.*.sh `ARGS` value.
    """
    args = [
        f"is_official_build={'true' if official else 'false'}",
        "skia_enable_tools=false",
        "skia_use_system_expat=false",
        "skia_use_system_libwebp=false",
        "skia_use_libwebp_decode=true",
        "skia_use_libwebp_encode=true",
        "skia_use_system_libpng=false",
        "skia_use_system_libjpeg_turbo=false",
        "skia_use_system_zlib=true",
        "skia_use_freetype=true",
        "skia_use_system_freetype2=false",
        "skia_use_egl=false",
        f"skia_use_vulkan={'false' if host == 'Darwin' else 'true'}",
        "skia_use_gl=false",
        "skia_use_x11=false",
        "skia_use_fontconfig=false",
        "skia_use_harfbuzz=true",
        "skia_use_system_harfbuzz=false",
        "skia_use_icu=true",
        "skia_use_system_icu=false",
    ]
    if host == "Darwin":
        args.append("skia_use_metal=true")
    args.append('extra_cflags=["-I../../../prefix/include"]')
    return " ".join(args)


def prepare_env() -> dict:
    """Environment for the child processes.

    python.org Python on macOS ships without a CA bundle until
    "Install Certificates.command" has been run once, so TLS verification in
    the fetch steps fails with CERTIFICATE_VERIFY_FAILED. If that is the case
    here, fall back to certifi's bundle (and say so), or bail out early with
    the exact one-time fix.
    """
    env = os.environ.copy()
    if "SSL_CERT_FILE" in env or "SSL_CERT_DIR" in env:
        return env
    import ssl

    cafile = ssl.get_default_verify_paths().openssl_cafile
    if cafile and os.path.exists(cafile):
        return env
    version = "%d.%d" % sys.version_info[:2]
    fix = f'"/Applications/Python {version}/Install Certificates.command"'
    try:
        import certifi
    except ImportError:
        print(
            "error: Python cannot verify TLS certificates "
            f"({cafile} is missing; python.org Python on macOS ships without "
            "a CA bundle).\n"
            f"Run once, then retry:\n"
            f"    {fix}\n"
            f"(or: {sys.executable} -m pip install certifi)",
            file=sys.stderr,
        )
        raise SystemExit(2)
    env["SSL_CERT_FILE"] = certifi.where()
    print(
        f"note: Python has no CA bundle; using certifi's instead "
        f"({certifi.where()}).\n"
        f"      one-time fix: {fix}"
    )
    return env


def find_ninja() -> Path:
    """The ninja to run: the one on PATH (as the old scripts used), or — if
    there isn't one — the exact version bin/fetch-ninja just downloaded into
    the checkout (skia/third_party/ninja/ninja)."""
    system = shutil.which("ninja")
    if system:
        return Path(system)
    fetched = SKIA / "third_party" / "ninja" / "ninja"
    if fetched.is_file():
        print(f"note: ninja not on PATH; using the fetched one at {fetched}")
        return fetched
    print(
        f"error: ninja not found (not on PATH, and {fetched} does not exist — "
        "run bin/fetch-ninja first)",
        file=sys.stderr,
    )
    raise SystemExit(2)


def run(cmd, cwd: Path, env: dict, capture: bool = False):
    """Run a command (list form, no shell) with `set -e`-like semantics."""
    cmd = [str(c) for c in cmd]
    print("$ " + " ".join(cmd))
    if capture:
        return subprocess.run(
            cmd, cwd=cwd, env=env, capture_output=True, text=True, check=True
        ).stdout
    subprocess.run(cmd, cwd=cwd, env=env, check=True)
    return None


def main() -> int:
    if len(sys.argv) != 2 or sys.argv[1] not in ("release", "debug"):
        print("usage: python3 build.py <release|debug>", file=sys.stderr)
        return 2

    config = sys.argv[1]
    host = platform.system()  # "Linux" | "Darwin"
    if host not in ("Linux", "Darwin"):
        print(
            f"error: unsupported host {host!r} "
            "(only Linux and macOS are supported)",
            file=sys.stderr,
        )
        return 2

    if not SKIA.is_dir():
        print(f"error: Skia checkout not found at {SKIA}", file=sys.stderr)
        return 2

    out = f"out/static-{config}"
    out_dir = WORLD / out
    args = gn_args(host, official=(config == "release"))
    env = prepare_env()  # fail early (with the fix) if TLS can't be verified

    print(f"== Skia build: host={host}  config={config}  out={out} ==")

    out_dir.mkdir(parents=True, exist_ok=True)  # mkdir -p ${OUT}

    # Fetch the build tools (run from inside skia/, like the original script).
    run([sys.executable, "bin/fetch-gn"], cwd=SKIA, env=env)
    run([sys.executable, "tools/git-sync-deps"], cwd=SKIA, env=env)
    run([sys.executable, "bin/fetch-ninja"], cwd=SKIA, env=env)
    ninja = find_ninja()

    # Generate the ninja build.
    run([SKIA / "bin" / "gn", "gen", f"../{out}", f"--args={args}"], cwd=SKIA, env=env)

    # Emit compile_commands.json (in the skia-world dir, as before).
    compdb = run([ninja, "-C", f"../{out}", "-t", "compdb"], cwd=SKIA, env=env, capture=True)
    (WORLD / "compile_commands.json").write_text(compdb)

    # Collect every static-lib target, dedupe, and build exactly those.
    targets = run(
        [ninja, "-C", f"../{out}", "-t", "targets", "all"],
        cwd=SKIA,
        env=env,
        capture=True,
    )
    libs = LIB_TARGET_RE.findall(targets)
    (out_dir / "lib_targets.txt").write_text("".join(t + "\n" for t in libs))
    unique = sorted(set(libs))
    (out_dir / "lib_targets_nodupes.txt").write_text("".join(t + "\n" for t in unique))

    if not unique:
        print(
            "warning: no static-lib targets matched; falling back to the default "
            "ninja target",
            file=sys.stderr,
        )
    run([ninja, "-C", f"../{out}"] + unique, cwd=SKIA, env=env)

    print(f"== done: {out_dir} ==")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as e:
        print(
            f"\nerror: command failed ({e.returncode}): "
            f"{' '.join(str(c) for c in e.cmd)}",
            file=sys.stderr,
        )
        sys.exit(e.returncode)
    except KeyboardInterrupt:
        print("\ninterrupted", file=sys.stderr)
        sys.exit(130)
