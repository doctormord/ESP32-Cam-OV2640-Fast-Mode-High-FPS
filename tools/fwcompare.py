"""Firmware comparison: python tools/fwcompare.py steady|easy <label> ; appends JSON lines to cmp_results.jsonl"""
import socket, time, re, json, sys, io, statistics, urllib.request
from PIL import Image
H = "192.168.4.1"
def get(p, t=10): return urllib.request.urlopen(f"http://{H}{p}", timeout=t).read()
def ctl(k, v):
    try: get(f"/control?var={k}&val={v}"); return True
    except Exception as e: print("  ctl fail", k, v, e); return False

def read_stream(path, dur):
    s = socket.create_connection((H, 81), 5); s.settimeout(5)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
    s.sendall(f"GET {path} HTTP/1.1\r\nHost: x\r\n\r\n".encode())
    raw = bytearray(); hdr = None
    while hdr is None:
        raw += s.recv(65536); i = raw.find(b"\r\n\r\n")
        if i >= 0: hdr = bytes(raw[:i]); raw = raw[i + 4:]
    chunked = b"chunked" in hdr.lower()
    buf = bytearray(); frames = []; t0 = time.perf_counter(); pend = raw
    def feed(data):
        nonlocal pend
        pend += data
        if not chunked: buf.extend(pend); pend = bytearray(); return
        while True:
            j = pend.find(b"\r\n")
            if j < 0: return
            line = pend[:j].strip()
            if not line: del pend[:j + 2]; continue
            n = int(line.split(b";")[0], 16)
            if len(pend) < j + 2 + n + 2: return
            buf.extend(pend[j + 2:j + 2 + n]); del pend[:j + 2 + n + 2]
    feed(b"")
    while time.perf_counter() - t0 < dur:
        try: d = s.recv(65536)
        except socket.timeout: break
        if not d: break
        feed(d)
        while True:
            m = re.search(rb"Content-Length: *(\d+)\r\n(?:[^\r\n]*\r\n)*?\r\n", buf)
            if not m: break
            n = int(m.group(1)); st = m.end()
            if len(buf) < st + n: break
            seq = re.search(rb"X-Seq: *(\d+)", buf[m.start():st])
            frames.append((time.perf_counter(), n, int(seq.group(1)) if seq else None))
            del buf[:st + n]
    s.close()
    return frames

def metrics(frames, skip=1.0):
    t_start = frames[0][0] + skip if frames else 0
    fr = [f for f in frames if f[0] >= t_start]
    if len(fr) < 3: return {"fps": 0}
    iv = [(b[0] - a[0]) * 1000 for a, b in zip(fr, fr[1:])]
    dur = fr[-1][0] - fr[0][0]
    seqs = [f[2] for f in fr if f[2] is not None]
    return {"fps": round((len(fr) - 1) / dur, 2), "iv_mean_ms": round(statistics.mean(iv), 1),
            "iv_sd_ms": round(statistics.pstdev(iv), 1), "iv_p95_ms": round(sorted(iv)[int(len(iv) * .95)], 1),
            "iv_max_ms": round(max(iv), 1), "kB": round(statistics.mean(f[1] for f in fr) / 1024, 1),
            "mbit": round(sum(f[1] for f in fr) * 8 / dur / 1e6, 2),
            "skipped": sum(b - a - 1 for a, b in zip(seqs, seqs[1:])) if seqs else None}

FS = {"steady": {"HVGA": 9, "VGA": 10, "SVGA": 11}, "easy": {"HVGA": 7, "VGA": 8, "SVGA": 9}}
def setup(fw, res, q, xclk, fps):
    ctl("framesize", FS[fw][res]); ctl("quality", q)
    if fw == "steady":
        if xclk == 0: ctl("xclk_auto", 1)
        else: ctl("xclk_auto", 0); ctl("xclk", xclk)
        ctl("fps", fps or 60)
    else:
        ctl("xclk", xclk); ctl("min_frame_time", int(1000 / fps) if fps else 0)
    time.sleep(4)
    b = get("/capture"); im = Image.open(io.BytesIO(b)); im.load()
    return f"{im.size[0]}x{im.size[1]}"

if __name__ == "__main__":
    fw, label = sys.argv[1], sys.argv[2]
    path = "/stream" if fw == "steady" else "/"
    cases = [("HVGA", 12, 24, 0), ("SVGA", 12, 24, 0), ("SVGA", 4, 24, 0), ("SVGA", 4, 24, 20), ("HVGA", 12, 24, 20),
             ("HVGA", 12, 24, 30), ("SVGA", 12, 24, 30), ("HVGA", 12, 24, 15), ("SVGA", 4, 24, 15)]
    if len(sys.argv) > 3: cases = [tuple(int(x) if x.isdigit() else x for x in c.split(",")) for c in sys.argv[3:]]
    if fw == "easy": cases = [("HVGA", 12, 8, 0), ("SVGA", 12, 8, 0)] + cases
    for res, q, xclk, fps in cases:
        dims = setup(fw, res, q, xclk, fps)
        fr = read_stream(path, 16)
        m = metrics(fr)
        r = {"fw": label, "res": res, "dims": dims, "q": q, "xclk": xclk, "target_fps": fps or "max", **m}
        print(json.dumps(r), flush=True)
        open("cmp_results.jsonl", "a").write(json.dumps(r) + "\n")
        time.sleep(2)
