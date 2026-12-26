#!/bin/bash
# Static GStreamer for winegstreamer's unix side. Get the sources with py -3 horizon/fetch.py on the host.
# Needs horizon/build.sh's stage horizon and make -C horizon/hzposix lib first (the link probes use them):
#   podman run --rm --network none -v <repo>:/work -w /work steamgrator-switch bash horizon/gst/build.sh
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SRC=$ROOT/build/src/gstreamer
OUT=$ROOT/build/gst-horizon
export PYTHONPATH=$ROOT/build/tools/meson
meson() { python3 -m mesonbuild.mesonmain "$@"; }
: "${DEVKITPRO:=/opt/devkitpro}"
export PATH=$DEVKITPRO/devkitA64/bin:$DEVKITPRO/tools/bin:$PATH

# What winegstreamer creates, plus demuxers and decoders for the formats games ship.
# gst-libav leaves Vorbis and Theora to their own plugins. For AV1, patch-sources.py lets it use libdav1d.

# newlib has <iconv.h> but no iconv. Goes into the probes and wine.nro.
mkdir -p "$OUT/compat"
for c in "$ROOT"/gst/compat/*.c; do
    aarch64-none-elf-gcc -c -O2 -mcpu=cortex-a78c+crypto -mtp=soft -fPIC -ftls-model=initial-exec         -ffunction-sections -fdata-sections -Wall -I"$ROOT/gst/compat/include" -isystem "$DEVKITPRO/libounce/include" -o "$OUT/compat/$(basename "${c%.c}").o" "$c"
done
rm -f "$OUT/compat/libgstcompat.a"
aarch64-none-elf-gcc-ar rcs "$OUT/compat/libgstcompat.a" "$OUT"/compat/*.o

python3 "$ROOT/gst/patch-sources.py" "$SRC"

# options.txt holds the last list, a change here reconfigures the build.
options=(
        --buildtype release --default-library static --wrap-mode nodownload
        -Dauto_features=disabled
        -Dbase=enabled -Dgood=enabled -Dbad=enabled -Dugly=enabled -Dlibav=enabled
        -Ddevtools=disabled -Dges=disabled -Drtsp_server=disabled -Dpython=disabled
        -Dtls=disabled -Dlibnice=disabled -Dgst-examples=disabled -Dtools=disabled
        -Dtests=disabled -Dexamples=disabled -Dintrospection=disabled -Dnls=disabled
        -Dorc=disabled -Dwebrtc=disabled -Dqt5=disabled -Dqt6=disabled -Dbenchmarks=disabled
        -Dgst-full=enabled -Dgst-full-target-type=static_library
        -Dgst-full-libraries=app,video,audio,pbutils,tag
        -Dgst-full-plugins='*'
        -Dglib:tests=false -Dglib:xattr=false -Dglib:selinux=disabled -Dglib:libmount=disabled
        -Dglib:sysprof=disabled -Dglib:introspection=disabled -Dglib:man-pages=disabled
        -Dglib:documentation=false -Dglib:dtrace=disabled -Dglib:systemtap=disabled
        -Dglib:nls=disabled -Dglib:installed_tests=false
        -Dgstreamer:check=disabled -Dgstreamer:gst_parse=false -Dgstreamer:registry=false -Dgstreamer:ptp-helper=disabled -Dgstreamer:libunwind=disabled
        -Dgstreamer:libdw=disabled -Dgstreamer:dbghelp=disabled -Dgstreamer:coretracers=disabled
        -Dgst-plugins-base:app=enabled -Dgst-plugins-base:playback=enabled
        -Dgst-plugins-base:typefind=enabled -Dgst-plugins-base:audioconvert=enabled
        -Dgst-plugins-base:audioresample=enabled -Dgst-plugins-base:videoconvertscale=enabled
        -Dgst-plugins-base:volume=enabled -Dgst-plugins-base:ogg=enabled
        -Dgst-plugins-good:videofilter=enabled -Dgst-plugins-good:deinterlace=enabled
        -Dgst-plugins-good:debugutils=enabled -Dgst-plugins-good:isomp4=enabled
        -Dgst-plugins-good:matroska=enabled -Dgst-plugins-good:wavparse=enabled
        -Dgst-plugins-good:audioparsers=enabled -Dgst-plugins-good:id3demux=enabled
        -Dgst-plugins-bad:audiobuffersplit=enabled -Dgst-plugins-bad:mpegdemux=enabled
        -Dgst-plugins-bad:mpegtsdemux=enabled -Dgst-plugins-bad:videoparsers=enabled
        -Dgst-plugins-ugly:asfdemux=enabled
        -Dgst-plugins-base:vorbis=enabled -Dgst-plugins-base:theora=enabled
        -Dgst-plugins-base:videorate=enabled
        -Dgst-plugins-good:avi=enabled -Dgst-plugins-good:flv=enabled -Dgst-plugins-good:auparse=enabled
        -Dgst-plugins-good:apetag=enabled
        -Dgst-plugins-bad:ivfparse=enabled -Dgst-plugins-bad:aiff=enabled -Dgst-plugins-bad:jpegformat=enabled
        -Dgst-plugins-ugly:realmedia=enabled
)
set -o pipefail
sed "s|@ROOT@|$ROOT|g" "$ROOT/gst/cross-horizon.txt" > "$ROOT/build/gst-cross.txt"
probe=$OUT/compat/probe_stubs.o  # for the link probes only, see the file
probe_stubs() {
    aarch64-none-elf-gcc -c -O2 -mcpu=cortex-a78c+crypto -mtp=soft -fPIC -o "$probe" "$ROOT/gst/compat/probe/probe_stubs.c"
    aarch64-none-elf-gcc-ar rs "$OUT/compat/libgstcompat.a" "$probe"
    trap 'aarch64-none-elf-gcc-ar d "$OUT/compat/libgstcompat.a" probe_stubs.o' EXIT
}
if [ ! -f "$OUT/build.ninja" ]; then
    probe_stubs
    meson setup "$OUT" "$SRC" --cross-file "$ROOT/build/gst-cross.txt" "${options[@]}" \
        2>&1 | tee "$ROOT/build/gst-setup.log" | tail -40
    printf '%s\n' "${options[@]}" > "$OUT/options.txt"
elif [ "$(printf '%s\n' "${options[@]}")" != "$(cat "$OUT/options.txt" 2>/dev/null)" ]; then
    probe_stubs
    meson setup --reconfigure "$OUT" "$SRC" "${options[@]}" 2>&1 | tee "$ROOT/build/gst-setup.log" | tail -40
    printf '%s\n' "${options[@]}" > "$OUT/options.txt"
fi
# gstreamer-full only registers the plugins, it doesn't contain them, so build every static library.
targets=$(ninja -C "$OUT" -t targets all | sed -n 's/^\([^:]*\.a\): .*/\1/p')
ninja -C "$OUT" -k 0 $targets > "$ROOT/build/gst-build.log" 2>&1 && echo "gst: build ok" ||
    { grep -E "error:|FAILED" "$ROOT/build/gst-build.log" | sed 's/^.*subprojects\///' | sort | uniq -c | sort -rn | head -40; exit 1; }
