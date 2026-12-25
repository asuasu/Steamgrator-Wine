#!/usr/bin/env python3
"""Downloads what the Horizon build needs besides this repository, all at pinned versions. Run on the host (the build
container has no network):

    py -3 horizon/fetch.py            # everything below; what is already there is left alone

  build/wine-hosttools/dl   m4, autoconf, bison, flex (horizon/build.sh hosttools compiles them)
  build/tools/meson         Meson, for GStreamer
  build/src/capstone        for horizon/relocgen
  build/src/gstreamer       with its GLib, libffi and proxy-libintl subprojects, for horizon/gst
  fex/src                   FEX with horizon/fex/patches (horizon/fex/fetch.py)
"""
import hashlib
import os
import pathlib
import subprocess
import sys
import urllib.request

HERE = pathlib.Path(__file__).resolve().parent
BUILD = HERE / "build"
HOST_TOOLS = [
    ("https://ftp.gnu.org/gnu/m4/m4-1.4.19.tar.xz",
     "63aede5c6d33b6d9b13511cd0be2cac046f2e70fd0a07aa9573a04a82783af96"),
    ("https://ftp.gnu.org/gnu/autoconf/autoconf-2.72.tar.xz",
     "ba885c1319578d6c94d46e9b0dceb4014caafe2490e437a0dbca3f270a223f5a"),
    ("https://ftp.gnu.org/gnu/bison/bison-3.8.2.tar.xz",
     "9bba0214ccf7f1079c5d59210045227bcf619519840ebfa80cd3849cff5a5bf2"),
    ("https://github.com/westes/flex/releases/download/v2.6.4/flex-2.6.4.tar.gz",
     "e87aae032bf07c26f85ac0ed3250998c37621d95f8bd748b31f15b33c45ee995"),
]
MESON = "1.6.1"
SOURCES = [
    ("capstone", "https://github.com/capstone-engine/capstone", "52c66920fc7bfa15fd9626dfd9f646c698aaa99b"),
    ("gstreamer", "https://github.com/GStreamer/gstreamer.git", "fea5694389465beb0db27ded66e40c9be4e705bf"),
]


def host_tools():
    dl = BUILD / "wine-hosttools" / "dl"
    dl.mkdir(parents=True, exist_ok=True)
    for url, sha in HOST_TOOLS:
        dst = dl / url.rsplit("/", 1)[1]
        if not dst.exists():
            print("downloading", url)
            urllib.request.urlretrieve(url, dst)
        if hashlib.sha256(dst.read_bytes()).hexdigest() != sha:
            dst.unlink()
            sys.exit(f"{dst.name}: wrong sha256, deleted")


def meson():
    dst = BUILD / "tools" / "meson"
    if not (dst / "mesonbuild").exists():
        subprocess.run([sys.executable, "-m", "pip", "install", "--no-deps", "--target", str(dst), f"meson=={MESON}"],
                       check=True)


def sources():
    for name, url, commit in SOURCES:
        d = BUILD / "src" / name
        git = ["git", "-c", "core.autocrlf=false", "-C", str(d)]
        if not d.exists():
            d.mkdir(parents=True)
            subprocess.run([*git, "init", "-q"], check=True)
            subprocess.run([*git, "config", "core.autocrlf", "false"], check=True)
        head = subprocess.run([*git, "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
        if head != commit:
            subprocess.run([*git, "fetch", "-q", "--depth", "1", url, commit], check=True)
            subprocess.run([*git, "checkout", "-q", commit], check=True)
    subprocess.run([sys.executable, "-m", "mesonbuild.mesonmain", "subprojects", "download", "glib", "libffi",
                    "proxy-libintl"], cwd=BUILD / "src" / "gstreamer", check=True,
                   env={**os.environ, "PYTHONPATH": str(BUILD / "tools" / "meson")})


if __name__ == "__main__":
    host_tools()
    meson()
    sources()
    if not (HERE / "fex" / "src" / ".git").exists():
        subprocess.run([sys.executable, str(HERE / "fex" / "fetch.py")], check=True)
    print("ok")
