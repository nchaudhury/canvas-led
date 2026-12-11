"""One-time import of a SignalRGB layout into Canvas LED's canvas-led.cfg.

Reads SignalRGB's settings from the registry (HKCU\\Software\\WhirlwindFX\\SignalRgb), matches its
devices to the controllers a running OpenRGB server reports (by USB VID/PID, then serial), and writes:
  - one item per OpenRGB zone placed where SignalRGB had the device,
  - ARGB channel components (fans, strips) with their LED shapes as 'shape' lines,
  - the current effect's colors and brightness.
Both apps use the same 320x200 canvas, so coordinates carry over directly.

Usage (Canvas LED must be closed, OpenRGB running with its SDK server):
  python tools/import_signalrgb.py [path\\to\\canvas-led.cfg]
"""
import colorsys, glob, json, os, re, socket, struct, subprocess, sys, winreg

ROOT = r"Software\WhirlwindFX\SignalRgb"
SKIP = {"1532:00b6"}  # Razer DeathAdder V3 Pro: left out on purpose
PLUGINS = os.path.expandvars(r"%LOCALAPPDATA%\WhirlwindFX\SignalRgb\cache\plugin_cdn\main\Plugins")

# ------------------------------------------------------------------ registry
def key(path):
    try: return winreg.OpenKey(winreg.HKEY_CURRENT_USER, ROOT + ("\\" + path if path else ""))
    except OSError: return None

def values(path):
    k, out = key(path), {}
    if not k: return out
    i = 0
    while True:
        try: n, v, _ = winreg.EnumValue(k, i)
        except OSError: return out
        out[n] = v; i += 1

def subkeys(path):
    k, out = key(path), []
    if not k: return out
    i = 0
    while True:
        try: out.append(winreg.EnumKey(k, i)); i += 1
        except OSError: return out

def variant_bytes(v):  # QSettings stores QVariant blobs as one byte per UTF-16 code unit
    if isinstance(v, bytes): v = v.decode("utf-16-le", "replace")
    return bytes(ord(ch) & 0xFF for ch in v)

def as_json(v):
    if isinstance(v, (int, float)): return v
    if isinstance(v, bytes): v = variant_bytes(v).decode("latin-1")
    s = str(v); a, b = s.find("{"), s.rfind("}")
    if s.startswith("["): return json.loads(s)
    try: return json.loads(s[a:b + 1]) if a >= 0 else float(s)
    except ValueError: return None

def qcolor(v):
    b = variant_bytes(v); i = b.find(b"\x00\x00\x00\x43")  # QVariant type 67 = QColor
    if i < 0: return None
    spec = b[i + 4]; a, c1, c2, c3 = struct.unpack(">HHHH", b[i + 5:i + 13])
    if spec == 1: r, g, bl = c1 / 65535, c2 / 65535, c3 / 65535
    elif spec in (2, 4):  # HSV / HSL, hue in centidegrees, 0xFFFF = achromatic
        h = 0 if c1 == 0xFFFF else c1 / 36000
        r, g, bl = colorsys.hsv_to_rgb(h, c2 / 65535, c3 / 65535) if spec == 2 else colorsys.hls_to_rgb(h, c3 / 65535, c2 / 65535)
    else: return None
    return "%02x%02x%02x" % (round(r * 255), round(g * 255), round(bl * 255))

# ------------------------------------------------------------------ OpenRGB (protocol 4)
def openrgb_controllers():
    s = socket.create_connection(("127.0.0.1", 6742), timeout=5)
    def send(dev, pid, data=b""): s.sendall(b"ORGB" + struct.pack("<III", dev, pid, len(data)) + data)
    def rx(n):
        b = b""
        while len(b) < n:
            k = s.recv(n - len(b))
            if not k: raise ConnectionError("OpenRGB closed the connection")
            b += k
        return b
    def recv(want):
        while True:
            h = rx(16); _, pid, n = struct.unpack("<III", h[4:]); d = rx(n) if n else b""
            if pid == want: return d
    send(0, 40, struct.pack("<I", 4)); proto = min(4, struct.unpack("<I", recv(40)[:4])[0])
    send(0, 0); out = []
    for i in range(struct.unpack("<I", recv(0)[:4])[0]):
        send(i, 1, struct.pack("<I", proto)); d = recv(1); o = [8]
        def u16(): v = struct.unpack_from("<H", d, o[0])[0]; o[0] += 2; return v
        def u32(): v = struct.unpack_from("<I", d, o[0])[0]; o[0] += 4; return v
        def st(): n = u16(); v = d[o[0]:o[0] + n].rstrip(b"\0").decode("utf-8", "replace"); o[0] += n; return v
        name = st(); st(); st(); st(); serial = st().strip(); loc = st()
        nm = u16(); u32()
        for _ in range(nm):
            st(); o[0] += 16 + (8 if proto >= 3 else 0) + 12 + (4 if proto >= 3 else 0) + 8; nc = u16(); o[0] += 4 * nc
        zones = []
        for _ in range(u16()):
            zn = st(); t, lo, hi, cnt = u32(), u32(), u32(), u32(); ml = u16(); h = w = 1
            if ml: h, w = u32(), u32(); o[0] += ml - 8
            if proto >= 4:
                for _ in range(u16()): st(); o[0] += 12
            zones.append(dict(name=zn, type=t, lmin=lo, lmax=hi, n=cnt, w=w if t == 2 else max(cnt, 1), h=h if t == 2 else 1))
        out.append(dict(name=name, serial=serial, loc=loc, zones=zones))
    s.close()
    return out

def clean(x):  # mirrors rdstr() in main.c, so keys match byte for byte
    return re.sub(r"[\n\r\t|#]", " ", x)

# ------------------------------------------------------------------ geometry
def plugin_size(vid, pid):
    pat = re.compile(r"0x%s\b" % pid, re.I)
    for f in glob.glob(os.path.join(PLUGINS, "**", "*.js"), recursive=True):
        t = open(f, encoding="utf-8", errors="ignore").read()
        if pat.search(t) and re.search(r"0x%s\b" % vid, t, re.I):
            m = re.search(r"function Size\(\)\s*\{\s*return\s*\[\s*(\d+)\s*,\s*(\d+)", t)
            if m: return int(m.group(1)), int(m.group(2))
    return None

def place(x, y, w0, h0, deg):
    """SignalRGB: (x,y) is the unrotated box's top-left, rotation about its center.
    Canvas LED: (x,y) is the rotated box's top-left. Returns (x, y, quarter_turns)."""
    q = int(round((deg or 0) / 90)) % 4
    w1, h1 = (h0, w0) if q & 1 else (w0, h0)
    return x + w0 / 2 - w1 / 2, y + h0 / 2 - h1 / 2, q

def scale_xy(sc):
    if isinstance(sc, dict): return float(sc.get("x", 1)), float(sc.get("y", 1))
    if isinstance(sc, (int, float)): return float(sc), float(sc)
    return None

# ------------------------------------------------------------------ main
def main():
    cfg = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "canvas-led.cfg")
    cfg = os.path.abspath(cfg)
    if b"canvas-led.exe" in subprocess.run(["tasklist"], capture_output=True).stdout.lower():
        sys.exit("Close Canvas LED first (it saves its layout on exit and would overwrite the import).")
    ctrls = openrgb_controllers()

    current = values("layouts").get("currentLayout", "")
    layout = {k: as_json(v) for k, v in values("layouts\\" + current).items() if k != "LayoutBrightness"}
    endpoints = {k: values("lighting\\endpoint\\" + k) for k in subkeys("lighting\\endpoint")}
    def pose(eid):  # (x, y, (sx, sy), rotation) from the current layout, else the global endpoint settings
        if isinstance(layout.get(eid), dict):
            L = layout[eid]; return L.get("x", 0), L.get("y", 0), scale_xy(L.get("scale")), L.get("rotation", 0)
        e, p = endpoints.get(eid, {}), values("lighting\\endpoint\\" + eid + "\\position")
        if "x" not in p: return None
        return float(p["x"]), float(p["y"]), scale_xy(as_json(e.get("scale", 1))), float(e.get("rotation", 0) or 0)
    def enabled(eid): return str(endpoints.get(eid, {}).get("enabled", "true")).lower() != "false"

    devices = {d: values("devices\\" + d) for d in subkeys("devices")}
    sig_ids = set(devices) | set(layout) | set(endpoints)
    items, shapes, report = [], [], []
    for c in ctrls:
        m = re.search(r"VID_([0-9A-F]{4})&PID_([0-9A-F]{4})", c["loc"], re.I)
        smb = re.search(r"address 0x([0-9A-F]+)", c["loc"], re.I)
        if m:
            vid, pid = m.group(1).lower(), m.group(2).lower()
            if f"{vid}:{pid}" in SKIP: continue
            cands = sorted(i for i in sig_ids if i.lower().startswith(f"{vid}:{pid}:") and i.count(":") == 2)
            if not cands: report.append(f"  not in SignalRGB: {c['name']}"); continue
            sid = next((i for i in cands if c["serial"] and i.split(":")[2] == c["serial"]), None) \
                or next((i for i in cands if i in layout), cands[0])
        elif smb and f"I2CBUS:{int(smb.group(1), 16)}" in sig_ids:   # SMBus devices (RAM): SignalRGB keys them by address
            vid = pid = None; sid = f"I2CBUS:{int(smb.group(1), 16)}"
        else: report.append(f"  no USB/SMBus id in SignalRGB, left for auto-placement: {c['name']}"); continue
        if not enabled(sid): report.append(f"  disabled in SignalRGB, left for auto-placement: {c['name']}"); continue
        base = f"{clean(c['name'])}|{clean(c['loc'])}"
        channels = {k: as_json(v) for k, v in devices.get(sid, {}).items() if isinstance(v, str) and v.startswith("[")}
        plain = []
        for zi, z in enumerate(c["zones"]):
            zkey = f"{base}|{clean(z['name'])}"
            ch = channels.get(z["name"])
            if ch is None and z["lmax"] > z["lmin"]:   # e.g. "5v ARGB Header 1" <-> "D_LED1": match the trailing number
                num = re.search(r"(\d+)$", z["name"])
                ch = next((v for k, v in channels.items() if num and re.search(r"(\d+)$", k) and re.search(r"(\d+)$", k).group(1) == num.group(1)), None)
            if ch is None:
                if z["n"]: plain.append(z)
                continue
            for k, comp in enumerate(ch):
                cid, n, w, h = comp["ComponentId"], comp["LedCount"], comp["Width"], comp["Height"]
                coords = [None] * n
                for i, (xy, phys) in enumerate(zip(comp["LedCoordinates"], comp.get("LedMapping", range(n)))):
                    if 0 <= phys < n: coords[phys] = xy
                coords = [xy or [i % w, 0] for i, xy in enumerate(coords)]
                name = endpoints.get(cid, {}).get("alias") or comp.get("DisplayName", f"Component {k + 1}")
                shapes.append((f"{zkey}#{k}", clean(name), w, h, coords))
                p = pose(cid)
                if p and p[2]:
                    sx, sy = p[2]; x, y, q = place(p[0], p[1], w * sx, h * sy, p[3])
                    items.append((x, y, sx, sy, q, f"{zkey}#{k}"))
                report.append(f"  {c['name']} / {z['name']} #{k}: {name} ({n} LEDs)")
        p, size = pose(sid), plugin_size(vid, pid) if vid else None
        if len(plain) == 1 and plain[0]["h"] == 1 and plain[0]["w"] > 1 and (size is None or size == (1, plain[0]["w"])):
            # A strip SignalRGB models vertically (RAM sticks: 1 x n). Our grid is n x 1, so swap the scales and add a quarter turn.
            z = plain[0]; size = (1, z["w"])
            if p and p[2]:
                x, y, q = place(p[0], p[1], p[2][0], z["w"] * p[2][1], p[3])
                items.append((x, y, p[2][1], p[2][0], (q + 1) % 4, f"{base}|{clean(z['name'])}"))
                report.append(f"  {c['name']} ({sid}): {z['w']} LEDs placed as in SignalRGB")
            plain = []
        if plain and p and p[2] and size:
            W0, H0 = size[0] * p[2][0], size[1] * p[2][1]
            for i, z in enumerate(plain):   # the zones share the device's box, side by side
                cw = W0 / len(plain); sx, sy = cw / z["w"], H0 / z["h"]
                x, y, q = place(p[0] + i * cw, p[1], cw, H0, p[3])
                items.append((x, y, sx, sy, q, f"{base}|{clean(z['name'])}"))
            report.append(f"  {c['name']}: {len(plain)} zone(s) placed in SignalRGB's {W0:.0f}x{H0:.0f} box")

    eff = values("effects\\Side To Side.html"); sel = values("effects\\selected")
    c1, c2 = qcolor(eff.get("color1", "")) or "ff0000", qcolor(eff.get("color2", "")) or "ffffff"
    bright = float(values("layouts").get("brightness", 100)) / 100
    if os.path.exists(cfg): os.replace(cfg, cfg + ".bak")
    with open(cfg, "w", encoding="utf-8", newline="\n") as f:
        f.write(f"effect\t2\nspeed\t1.000\nbright\t{bright:.3f}\nc1\t{c1}\nc2\t{c2}\nrainbow\t{1 if str(eff.get('rainbow')).lower() == 'true' else 0}\nfps\t60\n")
        for it in items: f.write("item\t%.2f\t%.2f\t%.3f\t%.3f\t%d\t%s\n" % it)
        for k, name, w, h, coords in shapes:
            f.write(f"shape\t{k}\t{name}\t{w}\t{h}\t" + " ".join(f"{x},{y}" for x, y in coords) + "\n")
    print(f"Imported layout '{current}' -> {cfg}")
    print(f"  effect: Side to Side, colors #{c1} / #{c2}, rainbow={eff.get('rainbow')}, brightness {bright:.0%}; SignalRGB selected effect: {sel.get('name', sel)}")
    print("\n".join(report))

main()
