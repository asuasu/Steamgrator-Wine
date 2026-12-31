#!/bin/bash
# Builds Wine's unix side for Horizon. Run inside the devkit container, offline:
#   podman run --rm --network none -v "<repo>:/work" -w /work steamgrator-switch bash -c 'source $DEVKITPRO/switch2vars.sh && horizon/build.sh [stage...]'
# Needs py -3 horizon/fetch.py first. The pe stages need the steamgrator-switch-pe image (horizon/Containerfile.pe).
# Logs: horizon/build/wine-horizon/logs/<stage>.log
set -u
ROOT=$(cd "$(dirname "$0")" && pwd)
WSRC=$(cd "$ROOT/.." && pwd)
HT=$ROOT/build/wine-hosttools
TOOLS=$ROOT/build/wine-tools
OUT=$ROOT/build/wine-horizon
LOGS=$OUT/logs
JOBS=${JOBS:-$(nproc)}
mkdir -p "$LOGS"
export PATH=$HT/prefix/bin:$PATH

log() { echo "== $*"; }
# native builds must not see the cross CC/CFLAGS/LDFLAGS from switch2vars.sh
native() { env -u CC -u CXX -u CFLAGS -u CXXFLAGS -u CPPFLAGS -u LDFLAGS -u LIBS -u ARCH CC=gcc CXX=g++ "$@"; }

stage_hosttools() {
    [ -x "$HT/prefix/bin/autoconf" ] && [ -x "$HT/prefix/bin/flex" ] && [ -x "$HT/prefix/bin/bison" ] && { log "hosttools: present"; return 0; }
    local b=/tmp/hosttools; rm -rf "$b"; mkdir -p "$b"
    for t in m4-1.4.19 autoconf-2.72 bison-3.8.2 flex-2.6.4; do
        log "hosttools: $t"
        local f; f=$(ls "$HT/dl/$t".tar.* 2>/dev/null | head -1)
        [ -n "$f" ] || { echo "missing $HT/dl/$t.tar.*: run py -3 horizon/fetch.py on the host"; return 1; }
        tar -C "$b" -xf "$f" || return 1
        (cd "$b/$t" && native ./configure --prefix="$HT/prefix" --disable-nls >"$LOGS/hosttools-$t.log" 2>&1 \
            && make -j"$JOBS" >>"$LOGS/hosttools-$t.log" 2>&1 && make install >>"$LOGS/hosttools-$t.log" 2>&1) \
            || { echo "failed, see $LOGS/hosttools-$t.log"; return 1; }
    done
    rm -rf "$b"
}

stage_autoconf() {
    log "autoconf"
    # autogen.sh minus aclocal, Wine's aclocal.m4 is hand-written.
    (cd "$WSRC" && tools/make_requests && tools/make_specfiles &&
        dlls/winevulkan/make_vulkan -x vk.xml -X video.xml &&
        autoconf -f && autoheader -f && rm -rf autom4te.cache) >"$LOGS/autoconf.log" 2>&1 \
        || { tail -20 "$LOGS/autoconf.log"; return 1; }
}

stage_tools() {
    log "tools (native)"
    mkdir -p "$TOOLS"
    (cd "$TOOLS" && native "$WSRC/configure" --enable-win64 --without-mingw --without-x --without-freetype \
        --without-gstreamer --without-vulkan --without-wayland --disable-tests \
        >"$LOGS/tools-configure.log" 2>&1) || { tail -30 "$LOGS/tools-configure.log"; return 1; }
    native make -C "$TOOLS" -j"$JOBS" __tooldeps__ >"$LOGS/tools-make.log" 2>&1 || { tail -30 "$LOGS/tools-make.log"; return 1; }
}

# --prefix is the SD tree, LIBDIR/DATADIR must point at it
stage_configure() { log "configure (aarch64-none-elf, __horizon__)"; configure_into obj configure --without-mingw --prefix=/steamgrator/wine; }
# Own build dir. Needs the steamgrator-switch-pe image. PEOBJ=pe-wow PEARCHS=i386,arm64ec,aarch64 adds the
# 32-bit DLLs.
PEOBJ=${PEOBJ:-pe-obj}
PEARCHS=${PEARCHS:-arm64ec,aarch64}
stage_peconfigure() {
    log "configure PE ($PEARCHS via llvm-mingw) in $PEOBJ"
    command -v arm64ec-w64-mingw32-clang >/dev/null || { echo "no llvm-mingw: use the steamgrator-switch-pe image (horizon/Containerfile.pe)"; return 1; }
    # configure can't find OSS or our GStreamer, so force both
    configure_into "$PEOBJ" "peconfigure-$PEOBJ" --with-mingw --enable-archs="$PEARCHS" --enable-wineoss.drv --enable-winegstreamer
}

configure_into() {  # build dir under $OUT, log name, configure args
    local dir=$OUT/$1 logname=$2; shift 2
    : "${DEVKITPRO:?source \$DEVKITPRO/switch2vars.sh first}"
    mkdir -p "$dir"
    # Same flags as switch2vars.sh plus initial-exec TLS. switch.specs is for configure's link tests.
    local cpu="-mcpu=cortex-a78c+crypto -mtp=soft"
    local cppflags="-D__horizon__ -D__SWITCH__ -D__SWITCH2__ -I$ROOT/include -include horizon.h"
    cppflags="$cppflags -I$ROOT/hzposix/include -I$DEVKITPRO/portlibs/switch2/include -isystem $DEVKITPRO/libounce/include"
    local cflags="$cpu -O2 -g -fPIC -ftls-model=initial-exec -ffunction-sections -fdata-sections"
    local ldflags="-specs=$DEVKITPRO/libounce/switch.specs $cpu -L$DEVKITPRO/portlibs/switch2/lib -L$DEVKITPRO/libounce/lib"
    (cd "$dir" && CC=aarch64-none-elf-gcc CXX=aarch64-none-elf-g++ AR=aarch64-none-elf-ar \
        RANLIB=aarch64-none-elf-ranlib STRIP=aarch64-none-elf-strip \
        CONFIG_SITE="$ROOT/config.site" \
        CPPFLAGS="$cppflags" CFLAGS="$cflags" LDFLAGS="$ldflags" LIBS="-lounce" \
        "$WSRC/configure" --host=aarch64-none-elf --build=x86_64-linux-gnu \
        --with-wine-tools="$TOOLS" "$@" --disable-tests --disable-win16 \
        --without-x --without-wayland --without-freetype --without-fontconfig --without-gstreamer \
        --without-alsa --without-pulse --without-oss --without-cups --without-dbus --without-gnutls \
        --without-krb5 --without-gssapi --without-sane --without-usb --without-v4l2 --without-pcap \
        --without-netapi --without-opencl --without-osmesa --without-sdl --without-udev --without-unwind \
        --without-capi --without-gphoto --without-inotify --without-pcsclite --without-ffmpeg \
        --without-coreaudio --without-opengl --without-xcomposite --without-xcursor --without-xfixes \
        --without-xinerama --without-xinput --without-xinput2 --without-xrandr --without-xrender \
        --without-xshape --without-xshm --without-xxf86vm --with-vulkan \
        >"$LOGS/$logname.log" 2>&1) || { tail -40 "$LOGS/$logname.log"; return 1; }
}

stage_ntdll() {
    log "ntdll unix side"
    # Always from scratch: makedep does not know about the forced horizon.h.
    rm -f "$OUT/obj/dlls/ntdll/unix/"*.o
    make -C "$OUT/obj" -k -j"$JOBS" $(cd "$OUT/obj" && grep -oE '^dlls/ntdll/unix/[a-z0-9_]+\.o' Makefile | sort -u) \
        >"$LOGS/ntdll.log" 2>&1
    echo "ntdll: $(grep -c ' error: ' "$LOGS/ntdll.log") errors; objects built:"
    ls "$OUT/obj/dlls/ntdll/unix/"*.o 2>/dev/null | xargs -n1 basename
}

compile_module() {  # name, Makefile target regex
    local name=$1 re=$2 targets
    targets=$(cd "$OUT/obj" && grep -oE "^$re" Makefile | sort -u)
    (cd "$OUT/obj" && rm -f $targets)
    make -C "$OUT/obj" -k -j"$JOBS" $targets >"$LOGS/$name.log" 2>&1
    local built=0 total=0 t
    for t in $targets; do total=$((total + 1)); [ -f "$OUT/obj/$t" ] && built=$((built + 1)); done
    echo "$name: $built/$total objects, $(grep -c ' error: ' "$LOGS/$name.log") errors (log: $LOGS/$name.log)"
}

stage_server()   { log "wineserver"; compile_module server 'server/[a-z0-9_]+\.o'; }
# From the Switch 1 portlib. It's static, so configure can't find its SONAME.
freetype_setup() {
    local cfg="$OUT/obj/include/config.h" mk="$OUT/obj/Makefile"
    sed -i 's|^/\* #undef HAVE_FT2BUILD_H \*/|#define HAVE_FT2BUILD_H 1|;
            s|^/\* #undef SONAME_LIBFREETYPE \*/|#define SONAME_LIBFREETYPE "libfreetype.so.6"|' "$cfg"
    # makedep inlined the empty FREETYPE_CFLAGS, so add the include to the rule
    grep -q "freetype.c -isystem" "$mk" ||
        sed -i "/^dlls\/win32u\/freetype.o: .*freetype\.c\$/{n;s|freetype\.c |freetype.c -isystem $DEVKITPRO/portlibs/switch/include/freetype2 |}" "$mk"
}
# No libEGL.so to find, so set the SONAME here.
egl_setup() {
    sed -i 's|^/\* #undef SONAME_LIBEGL \*/|#define SONAME_LIBEGL "libEGL.so.1"|' "$OUT/obj/include/config.h"
}
stage_win32u()   { log "win32u unix side"; freetype_setup; egl_setup; compile_module win32u 'dlls/win32u/(dibdrv/)?[a-z0-9_]+\.o' | sed 's/^/(main.o is the PE side, not built here) /'; }
stage_vulkan()   { log "winevulkan unix side"; compile_module winevulkan 'dlls/winevulkan/vulkan(_thunks)?\.o'; }
stage_ws2_32()   { log "ws2_32 unix side"; compile_module ws2_32 'dlls/ws2_32/unixlib\.o'; }
# horizon/net replaces these, there is no libresolv, /proc or netlink. Name, source, extra include dir:
compile_net_unixlib() {  # name, source, extra include dir
    : "${DEVKITPRO:?source \$DEVKITPRO/switch2vars.sh first}"
    mkdir -p "$OUT/net"
    (cd "$OUT/obj" && aarch64-none-elf-gcc -c -o "$OUT/net/$1_unix.o" "$ROOT/net/$2" \
        -I"$3" -I"$ROOT/net" -Iinclude -I"$WSRC/include" -D__WINESRC__ -DWINE_UNIX_LIB -Wall -pipe \
        -fcf-protection=none -fvisibility=hidden -fno-stack-protector -fno-strict-aliasing -Wdeclaration-after-statement \
        -Wstrict-prototypes -Wwrite-strings -gdwarf-4 -fPIC -fasynchronous-unwind-tables \
        -D__horizon__ -D__SWITCH__ -D__SWITCH2__ -I"$ROOT/include" -include horizon.h \
        -I"$ROOT/hzposix/include" -I"$DEVKITPRO/portlibs/switch2/include" -isystem "$DEVKITPRO/libounce/include" \
        -mcpu=cortex-a78c+crypto -mtp=soft -O2 -g -ftls-model=initial-exec -ffunction-sections -fdata-sections) \
        >"$LOGS/$1.log" 2>&1 || { grep -E 'error' "$LOGS/$1.log" | head -20; return 1; }
    echo "$1: $OUT/net/$1_unix.o built ($(grep -c 'warning:' "$LOGS/$1.log") warnings, log: $LOGS/$1.log)"
}
stage_dnsapi()   { log "dnsapi unix side (horizon/net)"; compile_net_unixlib dnsapi dnsapi_unix.c "$WSRC/dlls/dnsapi"; }
stage_nsiproxy() { log "nsiproxy.sys unix side (horizon/net)"; compile_net_unixlib nsiproxy nsiproxy_unix.c "$WSRC/dlls/nsiproxy.sys"; }
stage_opengl32() { log "opengl32 unix side"; compile_module opengl32 'dlls/opengl32/unix_[a-z]+\.o'; }
# mbedTLS instead of GnuTLS, from the Switch 1 portlib. Name, source, Wine dll dir, extra defines:
compile_crypto_unixlib() {  # name, source, Wine dll dir, extra defines
    : "${DEVKITPRO:?source \$DEVKITPRO/switch2vars.sh first}"
    mkdir -p "$OUT/crypto"
    (cd "$OUT/obj" && aarch64-none-elf-gcc -c -o "$OUT/crypto/$1_unix.o" "$ROOT/crypto/$2" ${4:-} \
        -I"$3" -I"$ROOT/crypto" -Iinclude -I"$WSRC/include" -D__WINESRC__ -DWINE_UNIX_LIB -Wall -pipe \
        -fcf-protection=none -fvisibility=hidden -fno-stack-protector -fno-strict-aliasing -Wdeclaration-after-statement \
        -Wstrict-prototypes -Wwrite-strings -gdwarf-4 -fPIC -fasynchronous-unwind-tables \
        -D__horizon__ -D__SWITCH__ -D__SWITCH2__ -I"$ROOT/include" -include horizon.h \
        -I"$ROOT/hzposix/include" -I"$DEVKITPRO/portlibs/switch2/include" -isystem "$DEVKITPRO/libounce/include" \
        -isystem "$DEVKITPRO/portlibs/switch/include" \
        -mcpu=cortex-a78c+crypto -mtp=soft -O2 -g -ftls-model=initial-exec -ffunction-sections -fdata-sections) \
        >"$LOGS/$1.log" 2>&1 || { grep -E 'error' "$LOGS/$1.log" | head -20; return 1; }
    echo "$1: $OUT/crypto/$1_unix.o built ($(grep -c 'warning:' "$LOGS/$1.log") warnings, log: $LOGS/$1.log)"
}
stage_crypt32()  { log "crypt32 unix side (horizon/crypto, mbedTLS)"; compile_crypto_unixlib crypt32 crypt32_mbedtls.c "$WSRC/dlls/crypt32" -D_CRYPT32_; }
stage_bcrypt()   { log "bcrypt unix side (horizon/crypto, mbedTLS)"; compile_crypto_unixlib bcrypt bcrypt_mbedtls.c "$WSRC/dlls/bcrypt"; }
stage_secur32()  { log "secur32 schannel unix side (horizon/crypto, mbedTLS)"; compile_crypto_unixlib secur32 schannel_mbedtls.c "$WSRC/dlls/secur32"; }
stage_crypto()   { stage_crypt32 && stage_bcrypt && stage_secur32; }

stage_horizon() {
    log "horizon glue (horizon/src)"
    mkdir -p "$OUT/horizon"
    local ok=0
    for f in "$ROOT"/src/*.c; do
        aarch64-none-elf-gcc -mcpu=cortex-a78c+crypto -mtp=soft -O2 -g -fPIC -ftls-model=initial-exec -Wall \
            -D__SWITCH__ -D__SWITCH2__ -I"$ROOT/hzposix/include" -isystem "$DEVKITPRO/libounce/include" \
            -isystem "$DEVKITPRO/portlibs/switch2/include" -isystem "$DEVKITPRO/portlibs/switch/include/freetype2" \
            -c "$f" -o "$OUT/horizon/$(basename "${f%.c}").o" || ok=1
    done
    mkdir -p "$OUT/instance"
    aarch64-none-elf-gcc -mcpu=cortex-a78c+crypto -mtp=soft -O2 -g -fPIC -Wall -I"$ROOT/hzposix/include" \
        -c "$ROOT/instance/horizon_instance.c" -o "$OUT/instance/horizon_instance.o" || ok=1
    return $ok
}

stage_drv() {
    # Linked with win32u, same flags without _WIN32U_.
    log "horizon display driver (horizon/drv)"
    : "${DEVKITPRO:?source \$DEVKITPRO/switch2vars.sh first}"
    mkdir -p "$OUT/horizon"
    (cd "$OUT/obj" && aarch64-none-elf-gcc -c -o "$OUT/horizon/horizon_drv.o" "$ROOT/drv/horizon_drv.c" \
        -Iinclude -I"$WSRC/include" -D__WINESRC__ -DWINE_UNIX_LIB -Wall -pipe -fcf-protection=none \
        -fvisibility=hidden -fno-stack-protector -fno-strict-aliasing -Wdeclaration-after-statement \
        -Wstrict-prototypes -Wwrite-strings -gdwarf-4 -fPIC -fasynchronous-unwind-tables \
        -D__horizon__ -D__SWITCH__ -D__SWITCH2__ -I"$ROOT/include" -include horizon.h \
        -I"$ROOT/hzposix/include" -I"$DEVKITPRO/portlibs/switch2/include" -isystem "$DEVKITPRO/libounce/include" \
        -mcpu=cortex-a78c+crypto -mtp=soft -O2 -g -ftls-model=initial-exec -ffunction-sections -fdata-sections) &&
        echo "drv: horizon_drv.o built"
}

stage_audio() {
    # No rule for it in the obj tree, so use win32u's flags.
    log "audio: wineoss unix side (oss.c)"
    : "${DEVKITPRO:?source \$DEVKITPRO/switch2vars.sh first}"
    mkdir -p "$OUT/horizon/audio"
    (cd "$OUT/obj" && aarch64-none-elf-gcc -c -o "$OUT/horizon/audio/oss.o" "$WSRC/dlls/wineoss.drv/oss.c" \
        -I"$WSRC/dlls/wineoss.drv" -Iinclude -I"$OUT/pe-obj/include" -I"$WSRC/include" -D__WINESRC__ -DWINE_UNIX_LIB -Wall -pipe \
        -fcf-protection=none -fvisibility=hidden -fno-stack-protector -fno-strict-aliasing -gdwarf-4 -fPIC \
        -fasynchronous-unwind-tables \
        -D__horizon__ -D__SWITCH__ -D__SWITCH2__ -I"$ROOT/include" -include horizon.h \
        -I"$ROOT/hzposix/include" -I"$DEVKITPRO/portlibs/switch2/include" -isystem "$DEVKITPRO/libounce/include" \
        -mcpu=cortex-a78c+crypto -mtp=soft -O2 -g -ftls-model=initial-exec -ffunction-sections -fdata-sections) \
        >"$LOGS/audio.log" 2>&1 || { grep -E 'error' "$LOGS/audio.log" | head -20; return 1; }
    echo "audio: oss.o built ($(grep -c 'warning:' "$LOGS/audio.log") warnings)"
}

stage_gst() {
    # gst-gl isn't built, gst/compat/include has a stub gl.h.
    log "gst: winegstreamer unix side"
    : "${DEVKITPRO:?source \$DEVKITPRO/switch2vars.sh first}"
    local g=$ROOT/build/gst-horizon s=$WSRC/dlls/winegstreamer f o gstflags failed=0
    [ -f "$g/libgstreamer-full-1.0.a" ] || { echo "no $g: run horizon/gst/build.sh"; return 1; }
    gstflags=$(PKG_CONFIG_LIBDIR="$g/meson-uninstalled:$DEVKITPRO/portlibs/switch2/lib/pkgconfig:$DEVKITPRO/portlibs/switch/lib/pkgconfig" \
        pkg-config --cflags gstreamer-1.0 gstreamer-base-1.0 gstreamer-video-1.0 gstreamer-audio-1.0 gstreamer-tag-1.0 gstreamer-app-1.0) ||
        return 1
    rm -rf "$OUT/horizon/gst" && mkdir -p "$OUT/horizon/gst"
    : >"$LOGS/gst.log"
    for f in $(cd "$s" && grep -l 'makedep unix' *.c media-converter/*.c); do
        o=$OUT/horizon/gst/$(echo "$f" | tr / _ | sed 's/\.c$/.o/')
        (cd "$OUT/obj" && aarch64-none-elf-gcc -c -o "$o" "$s/$f" \
            -I"$s" -I"$s/media-converter" -Idlls/winegstreamer -Iinclude -I"$OUT/pe-obj/include" -I"$WSRC/include" \
            -D__WINESRC__ -DWINE_UNIX_LIB -Wall -pipe \
            -fcf-protection=none -fvisibility=hidden -fno-stack-protector -fno-strict-aliasing -gdwarf-4 -fPIC \
            -fasynchronous-unwind-tables \
            -D__horizon__ -D__SWITCH__ -D__SWITCH2__ -I"$ROOT/include" \
            -include "$ROOT/gst/compat/include/hz_gst_compat.h" -I"$ROOT/gst/compat/include" $gstflags \
            -I"$ROOT/hzposix/include" -I"$DEVKITPRO/portlibs/switch2/include" -isystem "$DEVKITPRO/libounce/include" \
            -mcpu=cortex-a78c+crypto -mtp=soft -O2 -g -ftls-model=initial-exec -ffunction-sections -fdata-sections) \
            >>"$LOGS/gst.log" 2>&1 || { echo "  failed: $f"; failed=1; }
    done
    [ $failed = 0 ] || { grep -E 'error' "$LOGS/gst.log" | sort | uniq -c | sort -rn | head -30; return 1; }
    echo "gst: $(ls "$OUT/horizon/gst" | wc -l) objects ($(grep -c 'warning:' "$LOGS/gst.log") warnings)"
}

stage_fex() {
    # Only the JIT object, the emulator DLL needs llvm-mingw.
    log "fex unix JIT (FEXUnixLibHorizonJit)"
    : "${DEVKITPRO:?source \$DEVKITPRO/switch2vars.sh first}"
    local S=$ROOT/fex/src/Source
    [ -f "$S/Windows/UnixLib/FEXUnixLibHorizonJit.cpp" ] || { echo "no fex/src: run py -3 horizon/fex/fetch.py on the host"; return 1; }
    mkdir -p "$OUT/fex"
    aarch64-none-elf-g++ -mcpu=cortex-a78c+crypto -mtp=soft -O2 -g -fPIE -ffunction-sections -std=gnu++20 -Wall -Wextra \
        -D__SWITCH__ -D__SWITCH2__ -isystem "$DEVKITPRO/libounce/include" -isystem "$DEVKITPRO/portlibs/switch2/include" \
        -I "$S/Windows/UnixLib" -I "$S/Windows/Common" -I "$ROOT/fex/src/FEXCore/include" -I "$ROOT/fex/src" \
        -c "$S/Windows/UnixLib/FEXUnixLibHorizonJit.cpp" -o "$OUT/fex/FEXUnixLibHorizonJit.o" \
        >"$LOGS/fex.log" 2>&1 || { tail -30 "$LOGS/fex.log"; return 1; }
    echo "fex: FEXUnixLibHorizonJit.o built"
}

# FEX's DLLs, where stage sd takes them: ARM64EC for 64-bit games, WoW64 for 32-bit ones. Needs the steamgrator-switch-pe image.
stage_fexdll() {
    local S=$ROOT/fex/src t arch dir lib b
    command -v arm64ec-w64-mingw32-clang >/dev/null || { echo "no llvm-mingw: use the steamgrator-switch-pe image (horizon/Containerfile.pe)"; return 1; }
    [ -f "$S/Data/CMake/toolchain_mingw.cmake" ] || { echo "no fex/src: run py -3 horizon/fex/fetch.py on the host"; return 1; }
    for t in arm64ec:fex-arm64ec:libarm64ecfex aarch64:fex-wow64:libwow64fex; do
        IFS=: read -r arch dir lib <<<"$t"
        b=$ROOT/build/$dir
        log "fexdll: $lib.dll ($arch)"
        # Without RPMALLOC_SMALL_SPANS FEX takes far more memory. The physical counter is the one Horizon lets us read.
        { native env -u CC -u CXX cmake -S "$S" -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Release \
              -DCMAKE_TOOLCHAIN_FILE="$S/Data/CMake/toolchain_mingw.cmake" -DMINGW_TRIPLE="$arch-w64-mingw32" \
              -DENABLE_LTO=False -DBUILD_TESTING=False -DENABLE_JEMALLOC_GLIBC_ALLOC=False -DENABLE_CCACHE=False \
              -DBUILD_FEXCONFIG=False -DTUNE_CPU=cortex-a78c -DFEX_PHYSICAL_COUNTER=TRUE \
              -DCMAKE_C_FLAGS=-DRPMALLOC_SMALL_SPANS &&
          native env -u CC -u CXX ninja -C "$b" -j"$JOBS"; } >"$LOGS/$dir.log" 2>&1 ||
            { grep -E 'error|FAILED' "$LOGS/$dir.log" | head -20; tail -5 "$LOGS/$dir.log"; return 1; }
        [ -f "$b/Bin/$lib.dll" ] || { echo "no $lib.dll (log: $LOGS/$dir.log)"; return 1; }
        echo "fexdll: $b/Bin/$lib.dll ($(stat -c %s "$b/Bin/$lib.dll") bytes)"
    done
}

stage_linkcheck() {
    # Look for undefined symbols here, a real link would hide them.
    log "link check (ntdll unix)"
    local objs="$OUT/obj/dlls/ntdll/unix/*.o $OUT/horizon/horizon_*.o" t=$OUT/horizon libdir
    local server_objs; server_objs=$(ls "$OUT"/obj/server/*.o 2>/dev/null)
    [ -n "$server_objs" ] || echo "(no server objects: run the server stage first)"
    libdir=$(dirname "$(aarch64-none-elf-gcc -mcpu=cortex-a78c+crypto -print-file-name=libc.a)")
    aarch64-none-elf-nm -u $objs 2>/dev/null | awk 'NF==2{print $2}' | sort -u >"$t/need.txt"
    { aarch64-none-elf-nm --defined-only $objs $server_objs "$DEVKITPRO/libounce/lib/libounce.a" "$libdir/libc.a" "$libdir/libm.a" \
        "$libdir/libsysbase.a" \
        "$(aarch64-none-elf-gcc -print-libgcc-file-name)" 2>/dev/null | awk 'NF==3{print $3}'; } | sort -u >"$t/have.txt"
    comm -23 "$t/need.txt" "$t/have.txt" >"$LOGS/undefined.txt"
    echo "undefined: $(grep -vc '^hz_' "$LOGS/undefined.txt") (+ $(grep -c '^hz_' "$LOGS/undefined.txt") hz_* from hzposix)"
    grep -v '^hz_' "$LOGS/undefined.txt" | paste -sd' '
    # hz_* missing from the hzposix library as built now
    local hz=$ROOT/hzposix/build/horizon/libhzposix.a
    if [ -f "$hz" ]; then
        aarch64-none-elf-nm --defined-only "$hz" 2>/dev/null | awk 'NF==3{print $3}' | sort -u >"$t/hz.txt"
        grep '^hz_' "$LOGS/undefined.txt" | comm -23 - "$t/hz.txt" >"$LOGS/undefined_hz.txt"
        echo "hz_* not in $(basename "$hz") ($(date -r "$hz" '+%F %T')): $(wc -l <"$LOGS/undefined_hz.txt")"
        paste -sd' ' "$LOGS/undefined_hz.txt"
    else
        echo "(no $hz: hz_* not checked)"
    fi
}

stage_pe() {
    # Wine's first boot needs far more than ntdll/kernel32. -k: report what fails, keep the rest.
    log "PE side (aarch64-windows)"
    command -v arm64ec-w64-mingw32-clang >/dev/null || { echo "no llvm-mingw: use the steamgrator-switch-pe image (horizon/Containerfile.pe)"; return 1; }
    local o=$OUT/$PEOBJ targets built=0 total=0 t
    [ -f "$o/Makefile" ] || { echo "run stage peconfigure first"; return 1; }
    # wrc/wmc load these from <tools>/nls and the tools-only build has none
    make -C "$o" nls/locale.nls >"$LOGS/pe-$PEOBJ.log" 2>&1 || { tail -20 "$LOGS/pe-$PEOBJ.log"; return 1; }
    mkdir -p "$TOOLS/nls" && cp "$WSRC"/nls/*.nls "$TOOLS/nls/"
    targets=$(cd "$o" && grep -oE '^[a-z]+/[^ :/]+/(aarch64|i386)-windows/[^ :]+\.(dll|exe|drv|sys|ocx|acm|cpl|tlb|ax|msstyles|com)' Makefile | sort -u)
    make -C "$o" -k -j"$JOBS" $targets >>"$LOGS/pe-$PEOBJ.log" 2>&1
    for t in $targets; do total=$((total + 1)); [ -f "$o/$t" ] && built=$((built + 1)); done
    echo "pe: $built/$total modules (log: $LOGS/pe.log)"
    for t in $targets; do [ -f "$o/$t" ] || echo "  missing: $t"; done | head -40
    mkdir -p "$OUT/pe" && x86_64-w64-mingw32-clang -O2 -nostdlib -e entry -o "$OUT/pe/hello.exe" \
        "$ROOT/test/hello.c" -lkernel32 || return 1
    # relocatable, so Wine moves it off 0x400000 by itself
    i686-w64-mingw32-clang -O2 -nostdlib -e _entry@0 -o "$OUT/pe/hello32.exe" "$ROOT/test/hello.c" -lkernel32 || return 1
    # run.txt on the SD picks it
    x86_64-w64-mingw32-clang -O2 -nostdlib -e entry -o "$OUT/pe/wintest.exe"         "$ROOT/test/wintest.c" -lkernel32
    x86_64-w64-mingw32-clang -O2 -nostdlib -e entry -o "$OUT/pe/proctest.exe" "$ROOT/test/proctest.c" -lkernel32
    # 64-bit division needs compiler-rt's builtins without the CRT
    i686-w64-mingw32-clang -O2 -nostdlib -e _entry@0 -o "$OUT/pe/wintest32.exe" "$ROOT/test/wintest.c" \
        -lkernel32 "$(i686-w64-mingw32-clang -print-libgcc-file-name)"
}

stage_sd() {
    # SD layout the NRO expects. wine.nro stays out of switch/ or homebrew launchers would list it as an app.
    log "sd tree"
    local o=$OUT/$PEOBJ sd=$OUT/sd fex=$ROOT/build/fex-arm64ec/Bin/libarm64ecfex.dll t
    local fexwow=$ROOT/build/fex-wow64/Bin/libwow64fex.dll
    local pe=$sd/steamgrator/wine/lib/wine/aarch64-windows share=$sd/steamgrator/wine/share/wine
    local pe32=$sd/steamgrator/wine/lib/wine/i386-windows
    [ -f "$OUT/nro/wine.nro" ] || { echo "run stage nro first"; return 1; }
    make -C "$o" loader/wine.inf >>"$LOGS/pe-$PEOBJ.log" 2>&1 || { echo "loader/wine.inf failed (log: $LOGS/pe.log)"; return 1; }
    rm -rf "$sd" && mkdir -p "$pe" "$share/nls" "$sd/steamgrator/relocs"
    cp "$OUT/nro/wine.nro" "$sd/steamgrator/wine/"
    for t in $(cd "$o" && grep -oE '^[a-z]+/[^ :/]+/aarch64-windows/[^ :]+\.(dll|exe|drv|sys|ocx|acm|cpl|tlb|ax|msstyles|com)' Makefile | sort -u); do
        [ -f "$o/$t" ] && cp "$o/$t" "$pe/"
    done
    [ -f "$fex" ] && cp "$fex" "$pe/" || echo "(no $fex: build FEX ARM64EC first)"
    if grep -q '/i386-windows/' "$o/Makefile"; then
        mkdir -p "$pe32"
        for t in $(cd "$o" && grep -oE '^[a-z]+/[^ :/]+/i386-windows/[^ :]+\.(dll|exe|drv|sys|ocx|acm|cpl|tlb|ax|msstyles|com)' Makefile | sort -u); do
            [ -f "$o/$t" ] && cp "$o/$t" "$pe32/"
        done
        [ -f "$fexwow" ] && cp "$fexwow" "$pe/" || echo "(no $fexwow: build FEX WOW64 first)"
    fi
    # DWARF makes the tree ~1.5 GB, unstripped modules stay in pe-obj
    llvm-strip --strip-debug "$pe"/* || return 1
    [ -d "$pe32" ] && { llvm-strip --strip-debug "$pe32"/* || return 1; }
    cp "$o/loader/wine.inf" "$share/" && cp "$WSRC"/nls/*.nls "$share/nls/"
    # Wine's prebuilt fonts, FreeType loads them for GDI text
    mkdir -p "$share/fonts" && cp "$WSRC"/fonts/*.ttf "$share/fonts/"
    cp "$OUT/pe/hello.exe" "$sd/steamgrator/wine/"
    [ -f "$OUT/pe/hello32.exe" ] && cp "$OUT/pe/hello32.exe" "$sd/steamgrator/wine/"
    [ -f "$OUT/pe/wintest32.exe" ] && cp "$OUT/pe/wintest32.exe" "$sd/steamgrator/wine/"
    [ -f "$OUT/pe/wintest.exe" ] && cp "$OUT/pe/wintest.exe" "$sd/steamgrator/wine/"
    # FEX must be in the prefix too, its full path has no builtin fallback
    mkdir -p "$sd/steamgrator/prefix/drive_c/windows/system32"
    [ -f "$pe/libarm64ecfex.dll" ] && cp "$pe/libarm64ecfex.dll" "$sd/steamgrator/prefix/drive_c/windows/system32/"
    # init_registry only makes syswow64 with a new prefix
    [ -d "$pe32" ] && mkdir -p "$sd/steamgrator/prefix/drive_c/windows/syswow64"
    # 32-bit DXVK for WoW64 games, d3d9=n needs it in syswow64
    if [ -d "$pe32" ] && [ -d "$ROOT/build/dxvk-i386/install/i386-windows" ]; then
        cp "$ROOT"/build/dxvk-i386/install/i386-windows/*.dll "$sd/steamgrator/prefix/drive_c/windows/syswow64/"
    fi
    # vkd3d-proton in place of Wine's d3d12, see dxvk/build-vkd3d.sh
    [ -d "$ROOT/build/vkd3d-arm64ec/install/aarch64-windows" ] && cp "$ROOT"/build/vkd3d-arm64ec/install/aarch64-windows/*.dll "$pe/"
    # loaded by full path too, so no builtin fallback
    for t in libwow64fex.dll wow64.dll wow64win.dll; do
        [ -d "$pe32" ] && [ -f "$pe/$t" ] && cp "$pe/$t" "$sd/steamgrator/prefix/drive_c/windows/system32/"
    done
    echo "sd: $(find "$sd" -type f | wc -l) files, $(du -sh "$sd" | cut -f1) in $sd"
}

stage_nro() {
    # Everything goes into one NRO, so names that clash are renamed. Needs stages ntdll server horizon fex
    # and `make -C horizon/hzposix lib`.
    log "nro (wine.nro)"
    : "${DEVKITPRO:?source \$DEVKITPRO/switch2vars.sh first}"
    local hz=$ROOT/hzposix/build/horizon/libhzposix.a d=$OUT/nro cpu="-mcpu=cortex-a78c+crypto -mtp=soft"
    [ -f "$hz" ] || { echo "no $hz: run make -C horizon/hzposix lib"; return 1; }
    [ -f "$OUT/fex/FEXUnixLibHorizonJit.o" ] || { echo "no FEX object: run stage fex"; return 1; }
    mkdir -p "$d"
    # ntdll and the server share names. Keep only the server's entry global.
    aarch64-none-elf-ld -r -o "$d/server.o" "$OUT"/obj/server/*.o &&
        aarch64-none-elf-objcopy -G horizon_wineserver_main --redefine-sym exit=horizon_server_exit "$d/server.o" || return 1
    # Names it shares with ntdll must stay separate, so make them local.
    aarch64-none-elf-ld -r -o "$d/win32u.o" $(ls "$OUT"/obj/dlls/win32u/*.o "$OUT"/obj/dlls/win32u/dibdrv/*.o | grep -v '/main\.o$') &&
        aarch64-none-elf-objcopy --redefine-sym __wine_unix_call_funcs=win32u_unix_call_funcs --redefine-sym __wine_unix_call_wow64_funcs=win32u_unix_call_wow64_funcs "$d/win32u.o" || return 1
    aarch64-none-elf-nm -g --defined-only "$d/win32u.o" | awk '{print $3}' | sort -u >"$d/win32u.syms"
    aarch64-none-elf-nm -g --defined-only "$OUT"/obj/dlls/ntdll/unix/*.o 2>/dev/null | awk 'NF==3 {print $3}' | sort -u >"$d/ntdll.syms"
    comm -12 "$d/win32u.syms" "$d/ntdll.syms" >"$d/win32u.local"
    [ -s "$d/win32u.local" ] && { aarch64-none-elf-objcopy --localize-symbols="$d/win32u.local" "$d/win32u.o" || return 1; }
    echo "nro: win32u globals made local (also in ntdll): $(tr '\n' ' ' <"$d/win32u.local")"
    # same for winevulkan (OunceVK is -lvulkan)
    aarch64-none-elf-ld -r -o "$d/winevulkan.o" "$OUT"/obj/dlls/winevulkan/vulkan.o "$OUT"/obj/dlls/winevulkan/vulkan_thunks.o &&
        aarch64-none-elf-objcopy --redefine-sym __wine_unix_call_funcs=winevulkan_unix_call_funcs --redefine-sym __wine_unix_call_wow64_funcs=winevulkan_unix_call_wow64_funcs "$d/winevulkan.o" || return 1
    aarch64-none-elf-nm -g --defined-only "$d/winevulkan.o" | awk '{print $3}' | sort -u >"$d/winevulkan.syms"
    cat "$d/ntdll.syms" "$d/win32u.syms" | sort -u >"$d/other.syms"
    comm -12 "$d/winevulkan.syms" "$d/other.syms" >"$d/winevulkan.local"
    [ -s "$d/winevulkan.local" ] && { aarch64-none-elf-objcopy --localize-symbols="$d/winevulkan.local" "$d/winevulkan.o" || return 1; }
    echo "nro: winevulkan globals made local: $(tr '\n' ' ' <"$d/winevulkan.local")"
    # needed even without a GL driver, d3dcompiler_47 gets here through wined3d
    aarch64-none-elf-ld -r -o "$d/opengl32.o" "$OUT"/obj/dlls/opengl32/unix_wgl.o "$OUT"/obj/dlls/opengl32/unix_thunks.o &&
        aarch64-none-elf-objcopy --redefine-sym __wine_unix_call_funcs=opengl32_unix_call_funcs --redefine-sym __wine_unix_call_wow64_funcs=opengl32_unix_call_wow64_funcs "$d/opengl32.o" || return 1
    aarch64-none-elf-nm -g --defined-only "$d/opengl32.o" | awk '{print $3}' | sort -u >"$d/opengl32.syms"
    cat "$d/ntdll.syms" "$d/win32u.syms" "$d/winevulkan.syms" | sort -u >"$d/other.syms"
    comm -12 "$d/opengl32.syms" "$d/other.syms" >"$d/opengl32.local"
    [ -s "$d/opengl32.local" ] && { aarch64-none-elf-objcopy --localize-symbols="$d/opengl32.local" "$d/opengl32.o" || return 1; }
    echo "nro: opengl32 globals made local: $(tr '\n' ' ' <"$d/opengl32.local")"
    # renamed tables, registered in horizon/src
    for m in crypt32 bcrypt secur32; do
        [ -f "$OUT/crypto/${m}_unix.o" ] || { echo "no $OUT/crypto/${m}_unix.o: run stage crypto"; return 1; }
        aarch64-none-elf-objcopy --redefine-sym __wine_unix_call_funcs=${m}_unix_call_funcs             --redefine-sym __wine_unix_call_wow64_funcs=${m}_unix_call_wow64_funcs "$OUT/crypto/${m}_unix.o" "$d/${m}_unix.o" || return 1
    done
    for m in dnsapi nsiproxy; do
        [ -f "$OUT/net/${m}_unix.o" ] || { echo "no $OUT/net/${m}_unix.o: run stage $m"; return 1; }
        aarch64-none-elf-objcopy --redefine-sym __wine_unix_call_funcs=${m}_unix_call_funcs             --redefine-sym __wine_unix_call_wow64_funcs=${m}_unix_call_wow64_funcs "$OUT/net/${m}_unix.o" "$d/${m}_unix.o" || return 1
    done
    aarch64-none-elf-objcopy --redefine-sym __wine_unix_call_funcs=ws2_32_unix_call_funcs --redefine-sym __wine_unix_call_wow64_funcs=ws2_32_unix_call_wow64_funcs         "$OUT/obj/dlls/ws2_32/unixlib.o" "$d/ws2_32_unix.o" || return 1
    [ -f "$OUT/horizon/audio/oss.o" ] || { echo "no oss.o: run stage audio"; return 1; }
    aarch64-none-elf-objcopy --redefine-sym __wine_unix_call_funcs=wineoss_unix_call_funcs --redefine-sym __wine_unix_call_wow64_funcs=wineoss_unix_call_wow64_funcs "$OUT/horizon/audio/oss.o" "$d/wineoss.o" || return 1
    aarch64-none-elf-nm -g --defined-only "$d/wineoss.o" | awk '{print $3}' | grep -v '^wineoss_unix_call' | sort -u >"$d/wineoss.syms"
    cat "$d/ntdll.syms" "$d/win32u.syms" "$d/winevulkan.syms" "$d/opengl32.syms" | sort -u >"$d/other.syms"
    comm -12 "$d/wineoss.syms" "$d/other.syms" >"$d/wineoss.local"
    [ -s "$d/wineoss.local" ] && { aarch64-none-elf-objcopy --localize-symbols="$d/wineoss.local" "$d/wineoss.o" || return 1; }
    echo "nro: wineoss globals made local: $(tr '\n' ' ' <"$d/wineoss.local")"
    # same for winegstreamer
    ls "$OUT"/horizon/gst/*.o >/dev/null 2>&1 || { echo "no winegstreamer objects: run stage gst"; return 1; }
    aarch64-none-elf-ld -r -o "$d/winegstreamer.o" "$OUT"/horizon/gst/*.o &&
        aarch64-none-elf-objcopy --redefine-sym __wine_unix_call_funcs=winegstreamer_unix_call_funcs --redefine-sym __wine_unix_call_wow64_funcs=winegstreamer_unix_call_wow64_funcs "$d/winegstreamer.o" || return 1
    aarch64-none-elf-nm -g --defined-only "$d/winegstreamer.o" | awk '{print $3}' | grep -v '^winegstreamer_unix_call' | sort -u >"$d/winegstreamer.syms"
    cat "$d/ntdll.syms" "$d/win32u.syms" "$d/winevulkan.syms" "$d/opengl32.syms" "$d/wineoss.syms" | sort -u >"$d/other.syms"
    comm -12 "$d/winegstreamer.syms" "$d/other.syms" >"$d/winegstreamer.local"
    [ -s "$d/winegstreamer.local" ] && { aarch64-none-elf-objcopy --localize-symbols="$d/winegstreamer.local" "$d/winegstreamer.o" || return 1; }
    echo "nro: winegstreamer globals made local: $(tr '\n' ' ' <"$d/winegstreamer.local")"
    local gstlibs p=$DEVKITPRO/portlibs/switch/lib
    gstlibs="$(find "$ROOT/build/gst-horizon" -name '*.a' -not -path '*.p/*' -not -path '*girepository*' | sort | tr '\n' ' ')
        $p/libavfilter.a $p/libavcodec.a $p/libavformat.a $p/libswresample.a $p/libavutil.a $p/libdav1d.a $p/libpcre2-8.a $p/libvorbisenc.a $p/libvorbis.a $p/libtheoraenc.a $p/libtheoradec.a $p/libogg.a $p/libswscale.a $p/libpostproc.a $p/libass.a $p/libfribidi.a"
    # Rename in every archive that can allocate or free media memory, so no block reaches plain free().
    local media=(--redefine-sym malloc=hz_media_malloc --redefine-sym calloc=hz_media_calloc
        --redefine-sym realloc=hz_media_realloc --redefine-sym free=hz_media_free --redefine-sym memalign=hz_media_memalign
        --redefine-sym aligned_alloc=hz_media_aligned_alloc --redefine-sym posix_memalign=hz_media_posix_memalign)
    aarch64-none-elf-objcopy "${media[@]}" "$d/winegstreamer.o" || return 1
    mkdir -p "$d/media" || return 1
    local a n=0 renamed=
    for a in $gstlibs; do
        case "$a" in
        "$ROOT"/build/gst-horizon/*|*/libavutil.a|*/libdav1d.a)
            if [ "$(head -c 7 "$a")" = '!<arch>' ]; then
                n=$((n + 1))
                # slow, so only again when the archive or this script changed
                if [ ! "$d/media/$n-$(basename "$a")" -nt "$a" ] || [ ! "$d/media/$n-$(basename "$a")" -nt "$ROOT/build.sh" ]; then
                    aarch64-none-elf-objcopy "${media[@]}" "$a" "$d/media/$n-$(basename "$a")" || return 1
                fi
                a=$d/media/$n-$(basename "$a")
            fi ;;
        esac
        renamed="$renamed $a"
    done
    gstlibs=$renamed
    echo "nro: $n video archives allocate through hz_media_*"
    # The driver's memory goes through hz_gpu_*. libouncevk-gl.a already has the Vulkan driver.
    aarch64-none-elf-objcopy --redefine-sym memalign=hz_gpu_memalign --redefine-sym aligned_alloc=hz_gpu_aligned_alloc \
        --redefine-sym _memalign_r=hz_gpu_memalign_r --redefine-sym free=hz_gpu_free --redefine-sym realloc=hz_gpu_realloc \
        --redefine-sym malloc=hz_gpu_malloc --redefine-sym calloc=hz_gpu_calloc \
        --redefine-sym heapGetFreeSize=hz_gpu_heap_free --redefine-sym heapGetTotalSize=hz_gpu_heap_total \
        --redefine-sym nvIoctl=hz_gpu_nvIoctl --redefine-sym nvIoctl2=hz_gpu_nvIoctl2 \
        --redefine-sym gsvGpuRegisterMemory=hz_gpu_gsvGpuRegisterMemory --redefine-sym gsvGpuUnregisterMemory=hz_gpu_gsvGpuUnregisterMemory \
        --redefine-sym gsvGpuMap=hz_gpu_gsvGpuMap --redefine-sym gsvGpuUnmap=hz_gpu_gsvGpuUnmap \
        "${OUNCEVK_GL:-$DEVKITPRO/portlibs/switch2/lib/libouncevk-gl.a}" "$d/libouncevk_hz.a" || return 1
    # kaiHEN's buffers go through horizon_jitbuf.c, a full heap would end the game
    aarch64-none-elf-objcopy --redefine-sym malloc=hz_jit_malloc --redefine-sym free=hz_jit_free \
        --redefine-sym kaihenJitPublishRanges=kaihenJitPublishRanges_real \
        "$DEVKITPRO/portlibs/switch2/lib/kaihen-jit.o" "$d/kaihen-jit.o" || return 1
    # libounce's allocator with horizon/libounce-malloc.patch, instead of the one in libounce.a.
    local ounce=${LIBOUNCE_SRC:-$ROOT/build/src/libounce/nx}
    if [ ! -f "$ounce/source/switch2/malloc/malloc.c" ]; then
        echo "nro: no libounce source at $ounce (run fetch.py, or set LIBOUNCE_SRC)"; return 1
    fi
    rm -rf "$d/ounce" && mkdir -p "$d/ounce/external" "$d/ounce/source/switch2" &&
        cp -r "$ounce/include" "$d/ounce/" && cp -r "$ounce/external/mimalloc" "$d/ounce/external/" &&
        cp -r "$ounce/source/switch2/malloc" "$d/ounce/source/switch2/" &&
        patch -s -d "$d/ounce" -p1 <"$ROOT/libounce-malloc.patch" &&
        aarch64-none-elf-gcc -g -O2 -DNDEBUG=1 $cpu -mtp=soft -fPIC -ftls-model=local-exec -ffunction-sections -fdata-sections \
            -ffile-prefix-map="$d/ounce"=libounce -D__SWITCH__ -D__SWITCH2__ -DLIBNX_NO_DEPRECATION \
            -I"$d/ounce/include" -I"$d/ounce/external/mimalloc/include" -iquote "$d/ounce/include/switch" \
            -c "$d/ounce/source/switch2/malloc/malloc.c" -o "$d/ounce_malloc.o" &&
        aarch64-none-elf-objcopy --wildcard --localize-symbol='mi_*' --localize-symbol='_mi_*' --localize-symbol='__mi_*' "$d/ounce_malloc.o" || return 1
    # One copy of Wine's unix side per Windows program, see horizon_process.h. The rest of the NRO is shared.
    local k own shared="" insts=""
    own=" horizon_drv.o horizon_unixlibs_net.o horizon_unixlibs_crypto.o fex_unixlib.o "
    aarch64-none-elf-ld -r -d -T "$ROOT/instance/instance.ld" -o "$d/instance.o" \
        "$OUT"/obj/dlls/ntdll/unix/*.o "$d/win32u.o" "$d/winevulkan.o" "$d/opengl32.o" "$d/wineoss.o" "$d/winegstreamer.o" \
        "$d/ws2_32_unix.o" "$d/dnsapi_unix.o" "$d/nsiproxy_unix.o" "$d/crypt32_unix.o" "$d/bcrypt_unix.o" "$d/secur32_unix.o" \
        $(for a in $own; do echo "$OUT/horizon/$a"; done) "$OUT/instance/horizon_instance.o" "$OUT/fex/FEXUnixLibHorizonJit.o" || return 1
    for k in 0 1 2; do
        # only the first keeps its debug info, 90 MB each
        aarch64-none-elf-objcopy $([ $k = 0 ] || echo --strip-debug) --redefine-sym horizon_instance=horizon_instance_$k -G horizon_instance_$k \
            --redefine-sym exit=horizon_instance_exit --redefine-sym _exit=horizon_instance__exit "$d/instance.o" "$d/instance_$k.o" || return 1
        insts="$insts $d/instance_$k.o"
    done
    for a in "$OUT"/horizon/*.o; do case "$own" in *" $(basename "$a") "*) ;; *) shared="$shared $a" ;; esac; done
    # report-all shows undefined symbols. -fPIE picks the right newlib, else -z text fails.
    aarch64-none-elf-g++ -specs="$DEVKITPRO/libounce/switch.specs" $cpu -fPIE -g -Wl,--gc-sections \
        -Wl,--unresolved-symbols=report-all -Wl,--wrap=pthread_create -Wl,--wrap=threadCreate -Wl,--wrap=_write_r -Wl,--wrap=condvarWaitTimeout -Wl,--wrap=svcSignalProcessWideKey -Wl,--wrap=__nx_gpu_exit -Wl,--wrap=__nx_win_exit -Wl,--wrap=virtmemFindCodeMemory -Wl,-Map,"$d/wine.map" -o "$d/wine.elf" \
        $insts "$d/server.o" $shared \
        "$hz" "$ROOT/relocgen/build/switch2/librelocgen.a" -Wl,--start-group $gstlibs "$DEVKITPRO"/portlibs/switch/lib/libfreetype.a "$DEVKITPRO"/portlibs/switch/lib/libharfbuzz.a \
        "$DEVKITPRO"/portlibs/switch/lib/libpng16.a "$DEVKITPRO"/portlibs/switch/lib/libbz2.a "$DEVKITPRO"/portlibs/switch/lib/libz.a         "$DEVKITPRO"/portlibs/switch/lib/libmbedtls.a "$DEVKITPRO"/portlibs/switch/lib/libmbedx509.a "$DEVKITPRO"/portlibs/switch/lib/libmbedcrypto.a -Wl,--end-group \
        -L"$DEVKITPRO/portlibs/switch2/lib" -L"$DEVKITPRO/libounce/lib" "$d/libouncevk_hz.a" -lstdc++ "$d/kaihen-jit.o" "$d/ounce_malloc.o" -lounce -lm \
        >"$LOGS/nro.log" 2>&1 || { grep -E 'undefined reference|multiple definition|error' "$LOGS/nro.log" | sort -u | head -40; return 1; }
    nacptool --create "Wine test" steamgrator 0.0.1 "$d/wine.nacp" >>"$LOGS/nro.log" 2>&1 &&
        elf2nro "$d/wine.elf" "$d/wine.nro" --nacp="$d/wine.nacp" >>"$LOGS/nro.log" 2>&1 ||
        { tail -20 "$LOGS/nro.log"; return 1; }
    echo "nro: $d/wine.nro ($(stat -c %s "$d/wine.nro") bytes)"
}

stages=${*:-hosttools autoconf tools configure horizon ntdll}
for s in $stages; do
    "stage_$s" || { echo "stage $s FAILED"; exit 1; }
done
