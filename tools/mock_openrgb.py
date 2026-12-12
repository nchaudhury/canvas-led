"""Fake OpenRGB SDK server (protocol <= 4) for testing Canvas LED without hardware.

Serves a keyboard, a mouse, an ARGB controller, a motherboard and RAM, and asserts that every
packet the client sends is well formed and that RAM gets at most 33 fps. 3 s and 6 s after the first
connection starts getting frames it sends an unrelated packet (id 160, must be ignored) and then a device
list change (id 100, must make the client reconnect once); a run of 8 s or more checks that.
With "scan" it starts like an OpenRGB that has not found its devices yet: the first connection is told there
are none and gets the id 100 after 1 s; the next ones see them all.
Usage: python tools/mock_openrgb.py [seconds] [fps the keyboard must get at least] [scan]
Exits non-zero if any check fails; prints per-controller frame rates.
"""
import socket, struct, sys, time

def s(x):
    b = x.encode() + b"\0"
    return struct.pack("<H", len(b)) + b

def mode(name, color_mode, proto):
    b = s(name) + struct.pack("<iIII", 0, 0, 0, 0)
    if proto >= 3: b += struct.pack("<II", 0, 100)
    b += struct.pack("<III", 0, 0, 0)
    if proto >= 3: b += struct.pack("<I", 100)
    return b + struct.pack("<IIH", 0, color_mode, 0)

# (name, type, [(zone name, zone type, min, max, count, matrix or None)])
KB = [[r * 18 + c if not (r == 5 and c in (4, 5, 7, 8, 9)) else 0xFFFFFFFF for c in range(18)] for r in range(6)]
KB_N = sum(v != 0xFFFFFFFF for row in KB for v in row)
idx = 0
for row in KB:  # renumber so indices are dense 0..KB_N-1
    for c, v in enumerate(row):
        if v != 0xFFFFFFFF: row[c] = idx; idx += 1
CTRLS = [
    ["Corsair K65 RGB Lux", 5, [["Keyboard", 2, KB_N, KB_N, KB_N, KB]]],
    ["Razer DeathAdder V3 Pro", 6, [["Logo", 0, 1, 1, 1, None]]],
    ["Razer Addressable RGB Controller", 4, [["ARGB Header 1", 1, 0, 80, 42, None],
                                             ["ARGB Header 2", 1, 0, 80, 18, None],
                                             ["ARGB Header 3", 1, 0, 80, 0, None]]],
    ["GIGABYTE Motherboard LED Controller", 0, [["Back I/O", 0, 1, 1, 1, None], ["PCH", 0, 1, 1, 1, None],
                                                ["D_LED1", 1, 0, 120, 30, None]]],
    ["Corsair MM700", 7, [["Mousemat", 1, 3, 3, 3, None]]],
    ["ENE DRAM", 1, [["DRAM", 1, 8, 8, 8, None]]],
]

def total(c): return sum(z[4] for z in c[2])

def blob(c, proto):
    b = struct.pack("<i", c[1]) + s(c[0])
    if proto >= 1: b += s("Mock")
    b += s("desc") + s("1.0") + s("") + s("HID: mock/" + c[0])
    modes = [mode("Spectrum", 0, proto), mode("Direct", 1, proto), mode("Static", 2, proto)]
    b += struct.pack("<Hi", len(modes), 0) + b"".join(modes)
    b += struct.pack("<H", len(c[2]))
    for name, t, lo, hi, n, mat in c[2]:
        b += s(name) + struct.pack("<iIII", t, lo, hi, n)
        if mat:
            flat = [v for row in mat for v in row]
            b += struct.pack("<HII", 8 + 4 * len(flat), len(mat), len(mat[0])) + struct.pack(f"<{len(flat)}I", *flat)
        else:
            b += struct.pack("<H", 0)
        if proto >= 4: b += struct.pack("<H", 0)
    n = total(c)
    b += struct.pack("<H", n) + b"".join(s(f"LED {i}") + struct.pack("<I", i) for i in range(n))
    b += struct.pack("<H", n) + b"\0" * (4 * n)
    return struct.pack("<I", len(b) + 4) + b

def recv_all(c, n):
    b = b""
    while len(b) < n:
        k = c.recv(n - len(b))
        if not k: raise ConnectionError
        b += k
    return b

def pkt(dev, pid, data=b""): return b"ORGB" + struct.pack("<III", dev, pid, len(data)) + data

def main():
    secs = float(sys.argv[1]) if len(sys.argv) > 1 else 1e9
    kb_min = float(sys.argv[2]) if len(sys.argv) > 2 else 0
    scan = sys.argv[3:] == ["scan"]
    srv = socket.socket(); srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", 6742)); srv.listen(1); srv.settimeout(0.5)
    end, frames, errors, events, extras = time.time() + secs, {}, [], [], []
    print("mock OpenRGB listening on 127.0.0.1:6742", flush=True)
    while time.time() < end:
        try: c, _ = srv.accept()
        except socket.timeout: continue
        c.settimeout(0.5); proto = 0; events.append("connect"); conn = {}
        scanning, since = scan and events.count("connect") == 1, time.time()
        try:
            while time.time() < end:
                if scanning and not extras and time.time() - since > 1: extras.append(100); c.sendall(pkt(0, 100))
                if conn and events.count("connect") == 1:   # only on the first connection, once each
                    t = time.time() - min(f[1] for f in conn.values())
                    if t > 3 and len(extras) == 0: extras.append(160); c.sendall(pkt(0, 160, b"\0" * 2000))
                    if t > 6 and len(extras) == 1: extras.append(100); c.sendall(pkt(0, 100))
                try: h = recv_all(c, 16)
                except socket.timeout: continue
                assert h[:4] == b"ORGB", "bad magic"
                dev, pid, size = struct.unpack("<III", h[4:])
                d = recv_all(c, size) if size else b""
                if pid == 40: proto = min(4, struct.unpack("<I", d)[0]); c.sendall(pkt(0, 40, struct.pack("<I", 4)))
                elif pid == 50: assert d.endswith(b"\0"); events.append("name=" + d[:-1].decode())
                elif pid == 0: c.sendall(pkt(0, 0, struct.pack("<I", 0 if scanning else len(CTRLS))))
                elif pid == 1: assert struct.unpack("<I", d)[0] == proto; c.sendall(pkt(dev, 1, blob(CTRLS[dev], proto)))
                elif pid == 1100: events.append(f"custom{dev}")
                elif pid == 1101:
                    ds, mi = struct.unpack_from("<Ii", d); nl = struct.unpack_from("<H", d, 8)[0]
                    assert ds == size and mi == 1 and d[10:10 + nl - 1] == b"Direct", f"bad UPDATEMODE {d[:40]!r}"
                    events.append(f"direct{dev}")
                elif pid == 1000:
                    z, n = struct.unpack("<ii", d); CTRLS[dev][2][z][4] = n; events.append(f"resize{dev}.{z}={n}")
                elif pid == 1050:
                    ds, n = struct.unpack_from("<IH", d)
                    if not (ds == size == 6 + 4 * n and n == total(CTRLS[dev]) and all(d[6 + 4 * i + 3] == 0 for i in range(n))):
                        errors.append(f"bad UPDATELEDS dev={dev} size={size} ds={ds} n={n} want={total(CTRLS[dev])}")
                    f = conn.setdefault(dev, [0, time.time(), b"", 0]); f[0] += 1; f[2] = d[6:10]; f[3] = time.time()
                else: errors.append(f"unexpected packet {pid}")
        except (ConnectionError, OSError): events.append("disconnect")
        except AssertionError as e: errors.append(str(e))
        for dev, (n, t0, last, t1) in conn.items():   # frame rates count only the time a connection was sending
            f = frames.setdefault(dev, [0, 0.0, b""]); f[0] += n; f[1] += t1 - t0; f[2] = last
        c.close()
    print("events:", " ".join(events))
    for dev, (n, secs_on, first) in sorted(frames.items()):
        fps, kind = n / max(secs_on, 1), CTRLS[dev][1]
        print(f"  {CTRLS[dev][0]:38s} frames={n:5d}  ~{fps:5.1f} fps  led0=#{first[:3].hex()}")
        if (kind == 1 and fps > 33) or (kind == 5 and fps < kb_min): errors.append(f"{CTRLS[dev][0]}: {fps:.1f} fps")
    if secs >= 8 and events.count("connect") != 2: errors.append(f"expected exactly one reconnect after the device list change, saw {events.count('connect') - 1}")
    if errors or not frames: print("FAIL", errors[:5] or "no frames received"); sys.exit(1)
    print("OK")

main()
