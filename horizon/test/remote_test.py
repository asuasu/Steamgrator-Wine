#!/usr/bin/env python3
"""Host test of horizon_remote.c (Linux, gcc):  python3 horizon/test/remote_test.py
Plays the PC (the protocol of proxy/library.cpp), including going away in the middle of a read."""
import os, socket, subprocess, sys, tempfile, threading, time

here = os.path.dirname(os.path.abspath(__file__))
big = bytes(((i * 2654435761 & 0xffffffff) >> 13) & 255 for i in range(5000001))
FILES = {"game.exe": b"MZgame", "empty.txt": b"", "cfg/game.ini": b"value=1"[:3] + b"ue=1", "cfg/other.ini": b"o", "Data/a.txt": b"aaa",
         "Data/b.txt": b"bbb", "Data/Ação.txt": b"utf8", "Data/big.pak": big, "Data/sub/t.txt": b"ttt", "Data/sub/u.txt": b"uuu"}
low = lambda s: bytes(c + 32 if 65 <= c <= 90 else c for c in s.encode())


def tree():
    out, dirs = [], [""]
    for d in dirs:
        kids = {}
        for p in [*FILES, "vazia/"]:
            if p.startswith(d):
                name, sep, _ = p[len(d):].partition("/")
                if name:
                    kids[name] = bool(sep)
        for k in sorted(kids, key=low):
            out.append(f"D\t0\t5\t{d}{k}" if kids[k] else f"F\t{len(FILES[d + k])}\t1700000000\t{d}{k}")
            if kids[k]:
                dirs.append(d + k + "/")
    return "".join(l + "\n" for l in out).encode()


class PC:
    def __init__(self, port=0):
        self.l = socket.create_server(("127.0.0.1", port), reuse_port=False)
        self.port, self.socks, self.mute, self.up = self.l.getsockname()[1], [], False, True
        threading.Thread(target=self.run, daemon=True).start()

    def run(self):
        while True:
            try:
                s = self.l.accept()[0]
            except OSError:
                return
            self.socks.append(s)
            threading.Thread(target=self.one, args=(s,), daemon=True).start()

    def one(self, s):
        try:
            with s, s.makefile("rb") as f:
                assert f.readline() == b"SGLIB 1\n"
                s.sendall(b"OK 0\n")
                for line in f:
                    a = line.decode().rstrip("\n").split(" ", 6)
                    while self.mute:
                        time.sleep(0.05)
                    if a[0] == "PING":
                        r = b""
                    elif a[0] == "TREE":
                        r = tree()
                    elif a[0] == "ACF":
                        r = b"acf"
                    else:
                        d = FILES[a[6]]
                        assert a[0] == "READ" and a[1] == "10" and int(a[2]) == len(d) and a[3] == "1700000000", a
                        r = d[int(a[4]):int(a[4]) + int(a[5])]
                        assert len(r) == int(a[5])
                    s.sendall(b"OK %d\n" % len(r) + r)
        except OSError:
            pass

    def close(self):
        self.l.shutdown(socket.SHUT_RDWR)
        self.l.close()
        for s in self.socks:
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass


def main():
    with tempfile.TemporaryDirectory() as t:
        exe = os.path.join(t, "remote_test")
        subprocess.run(["gcc", "-g", "-O1", "-Wall", "-Wno-unused-parameter", "-Wno-format-truncation", *sys.argv[1:], "-I", here, "-o", exe,
                        os.path.join(here, "remote_test.c"), "-lpthread"], check=True)
        os.makedirs(os.path.join(t, "sd/steamgrator/library/10"))
        pc = PC()

        def run(step, act=None, port=None):
            p = subprocess.Popen([exe, str(step)], env={**os.environ, "SD": t + "/sd", "SG_REMOTE": f"127.0.0.1:{port or pc.port}", "SG_REMOTE_APPID": "10",
                                 "SG_REMOTE_DIR": "/steamgrator/library/10/common/Jogo"}, stdout=subprocess.PIPE, text=True)
            for line in p.stdout:
                if line.startswith("ok"):
                    print(line, end="", flush=True)
                elif act:
                    act(line.strip())
            assert p.wait() == 0, (step, p.returncode)
        run(0)
        run(1)
        run(2)

        def drop(what):   # the program was closed: connections refused, then it is opened again
            nonlocal pc
            if what == "READY":
                pc.close()
            else:
                pc = PC(pc.port)
        run(3, drop)

        def mute(what):   # the Wi-Fi went away: nobody answers, nothing is closed
            pc.mute = what == "READY"
        run(3, mute)
        run(5, lambda w: pc.close())
        run(4, port=9)
    print("remote ok")


main()
