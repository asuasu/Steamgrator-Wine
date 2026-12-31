#!/bin/bash
# Host test (Linux, gcc): horizon/test/registry_modules_test.sh, needs build.sh's native Wine tree in build/wine-tools
set -e
R=$(cd "$(dirname "$0")/../../.." && pwd); W=$R/wine/src; O=$R/build/wine-tools; T=$(mktemp -d)
CF="-w -g -DHAVE_CONFIG_H -D__WINESRC__ -D_GNU_SOURCE -I$O/include -I$O/server -I$W/include -I$W/server -I$W/include/wine"
CF="$CF -DBINDIR=\"/x\" -DDATADIR=\"$T/share\" -DLIBDIR=\"/x\""
for c in "$W"/server/*.c; do
    case $c in */registry.c) continue;; esac
    gcc $CF -c -o "$T/$(basename "$c" .c).o" "$c" &
done
wait
mkdir -p "$T/share/wine"; ln -s "$W/nls" "$T/share/wine/nls"
objcopy --redefine-sym main=server_main "$T/main.o"
gcc $CF -fsanitize=undefined -fno-sanitize=alignment -c -o "$T/test.o" "$R/horizon/test/registry_modules_test.c"
gcc -fsanitize=undefined -o "$T/test" "$T"/*.o -lrt
mkdir "$T/p"; cd "$T/p"
"$T/test" make
"$T/test" run >"$T/plain"; "$T/test" run >"$T/plain2"; cmp "$T/plain" "$T/plain2"
"$T/test" check a b >/dev/null
"$T/test" run >"$T/after"
diff "$T/plain" "$T/after"
echo "ok: a launch with modules leaves the same registry files"
"$T/test" serialize >"$T/s1"; "$T/test" serialize a b >"$T/s2"; diff "$T/s1" "$T/s2"
echo "ok: NtFlushKey gets the same tree with and without them"
"$T/test" write a b >/dev/null
"$T/test" run >"$T/written"
diff "$T/plain" "$T/written" | grep '^[<>]' | sed 's/\] [0-9]*$/]/' >"$T/d" || true
diff "$T/d" - <<'X'
< [Software\\Leaf]
> [Software\\Leaf\\Deep\\new]
> "n"=dword:00000007
< [Software\\Prefix]
< "both"=dword:00000001
> [Software\\Mod]
> "x"=dword:0000000a
> [Software\\Prefix]
> "both"=dword:00000007
X
echo "ok: what a program writes over a module's keys is kept, the rest of the module isn't"
mkdir modules/mono; cp "$R/modules/mono.reg" modules/mono/system.reg
"$T/test" serialize mono 2>&1 >/dev/null | grep mono && exit 1
"$T/test" values mono | tr '\n' ' '
echo; echo "ok: modules/mono.reg is read without errors"
rm -r "$T"
