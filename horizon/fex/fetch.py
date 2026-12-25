#!/usr/bin/env python3
"""Fetches FEX at the pinned commit into fex/src and applies fex/patches/*.patch.

Run on the host (it needs network); the build container runs with --network none.

    python3 fex/fetch.py            # clone (if missing), check out the pin, apply the patches
    python3 fex/fetch.py --reset    # discard fex/src changes and local commits, then do the same
    python3 fex/fetch.py --no-am    # apply the patches to the working tree only (git apply), no commits

The patches are applied with `git am` onto a local branch `horizon`, so fex/src stays a normal
git checkout: edit, commit, then regenerate the patches with
    git -C fex/src format-patch <PIN>..horizon -o ../patches
"""
import argparse
import os
import subprocess
import sys

# Upstream FEX main, FEX-2612-61-g9e48af430 (2026-12-16). Was efe2bb7c6 (Proton experimental_11.0). See fex/README.md.
FEX_URL = "https://github.com/FEX-Emu/FEX.git"
FEX_COMMIT = "9e48af430ede0a47ed31fad0d76e1aebe8e1549e"
BRANCH = "horizon"

# Submodules a build needs (the fex-*-tests-bins ones are test data and very large).
SUBMODULES = [
    "External/Catch2",
    "External/Vulkan-Headers",
    "External/drm-headers",
    "External/fmt",
    "External/jemalloc_glibc",
    "External/range-v3",
    "External/rpmalloc",
    "External/tracy",
    "External/unordered_dense",
    "External/vixl",
    "External/xxhash",
    "External/zydis",
    "Source/Common/cpp-optparse",
]

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "src")
PATCHES = os.path.join(HERE, "patches")
IDENTITY = ["-c", "user.name=Steamgrator Switch 2 port",
            "-c", "user.email=steamgrator-switch2@users.noreply.github.com"]


def git(*args, cwd=SRC, check=True):
    print("+ git " + " ".join(args), flush=True)
    return subprocess.run(["git", *IDENTITY, *args], cwd=cwd, check=check)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--reset", action="store_true", help="discard local changes in fex/src first")
    ap.add_argument("--no-am", action="store_true", help="use git apply instead of git am")
    args = ap.parse_args()

    if not os.path.isdir(os.path.join(SRC, ".git")):
        os.makedirs(SRC, exist_ok=True)
        git("init", "-q")
        git("remote", "add", "origin", FEX_URL)

    git("fetch", "--depth", "1", "origin", FEX_COMMIT)

    status = subprocess.run(["git", "status", "--porcelain", "--untracked-files=no"], cwd=SRC,
                            capture_output=True, text=True).stdout.strip()
    if status and not args.reset:
        sys.exit("fex/src has local changes; commit them or rerun with --reset")

    git("checkout", "-q", "-B", BRANCH, FEX_COMMIT, *(["-f"] if args.reset else []))
    if args.reset:
        git("reset", "-q", "--hard", FEX_COMMIT)
    git("submodule", "update", "--init", "--depth", "1", "--", *SUBMODULES)

    # patches/rpmalloc/*.patch: changes inside the rpmalloc submodule (git apply there, no commits)
    sub_dir = os.path.join(PATCHES, "rpmalloc")
    if os.path.isdir(sub_dir):
        for p in sorted(os.listdir(sub_dir)):
            if p.endswith(".patch"):
                git("apply", "--whitespace=nowarn", os.path.join(sub_dir, p),
                    cwd=os.path.join(SRC, "External", "rpmalloc"))

    patches = sorted(os.path.join(PATCHES, p) for p in os.listdir(PATCHES) if p.endswith(".patch"))
    if patches:
        if args.no_am:
            git("apply", "--whitespace=nowarn", *patches)
        else:
            git("am", "-q", "--keep-cr", *patches)

    head = subprocess.run(["git", "rev-parse", "--short", "HEAD"], cwd=SRC, capture_output=True, text=True).stdout.strip()
    print(f"fex/src: {FEX_COMMIT[:12]} + {len(patches)} patches (HEAD {head})")


if __name__ == "__main__":
    main()
