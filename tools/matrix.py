"""Test matrix for SteadyCam: resolution x JPEG quality x target fps x XCLK strategy.

Per case: set parameters, let sensor/AE settle, then record the MJPEG stream for DUR seconds
(capture timestamps from X-Timestamp, arrival times on the PC) and ping the camera in parallel.
Writes one JSON object per line to the output file.

usage: python -I matrix.py out.jsonl [DUR]
"""
import json, re, socket, statistics as st, subprocess, sys, threading, time, urllib.request

HOST = "192.168.4.1"
OUT = sys.argv[1]
DUR = float(sys.argv[2]) if len(sys.argv) > 2 else 6.0

# framesize values are read from the device (/status -> framesizes), never hard-coded
RES = ["QVGA 320x240", "CIF 400x296", "HVGA 480x320", "VGA 640x480", "SVGA 800x600"]
QUALS = [8, 12]
FPS = [30, 25, 20, 18, 15]
CIF_MODE = {"QVGA 320x240", "CIF 400x296"}   # OV2640 CIF window: sensor fps = 2.5 * XCLK[MHz]


def get(path, timeout=10):
    with urllib.request.urlopen(f"http://{HOST}{path}", timeout=timeout) as r:
        return r.read().decode()


def ctl(var, val):
    return get(f"/control?var={var}&val={val}")


def status():
    return json.loads(get("/status"))


def tuned_xclk_khz(res, fps):
    """XCLK so that the sensor rate is an exact multiple of the target (smallest k with 8..24 MHz)."""
    per_mhz = 2.5 if res in CIF_MODE else 1.25
    for k in range(1, 6):
        khz = fps * k / per_mhz * 1000
        if 8000 <= khz <= 24000:
            return int(round(khz)), k
    return None, None


def ping_stats(n):
    out = subprocess.run(["ping", "-n", str(n), "-w", "2000", HOST], capture_output=True,
                         encoding="cp850", errors="ignore").stdout or ""
    t = [int(x) for x in re.findall(r"[Zz]eit[=<](\d+)ms", out)]
    lost = n - len(t)
    return {"ping_avg": round(st.mean(t), 1) if t else None, "ping_max": max(t) if t else None, "ping_lost": lost}


def record(dur):
    s = socket.create_connection((HOST, 81), 5)
    s.settimeout(5)
    s.sendall(b"GET /stream HTTP/1.1\r\nHost: x\r\n\r\n")
    buf, caps, arr, seqs, sizes = b"", [], [], [], []
    t0 = time.perf_counter()
    pat = re.compile(rb"Content-Length: (\d+)\r\nX-Seq: (\d+)\r\nX-Timestamp: (\d+)\r\n\r\n")
    try:
        while time.perf_counter() - t0 < dur:
            buf += s.recv(65536)
            while True:
                m = pat.search(buf)
                if not m or len(buf) < m.end() + int(m[1]):
                    break
                caps.append(int(m[3]) / 1000); seqs.append(int(m[2])); arr.append(time.perf_counter() * 1000)
                sizes.append(int(m[1]))
                buf = buf[m.end() + int(m[1]):]
    except socket.timeout:
        pass
    s.close()
    r = {"frames": len(caps), "rx_fps": round(len(caps) / dur, 2)}
    if len(caps) > 2:
        ci = [b - a for a, b in zip(caps, caps[1:])]
        ai = [b - a for a, b in zip(arr, arr[1:])]
        r.update(cap_mean=round(st.mean(ci), 3), cap_sd=round(st.pstdev(ci), 3), cap_min=round(min(ci), 2),
                 cap_max=round(max(ci), 2), arr_sd=round(st.pstdev(ai), 2), arr_max=round(max(ai), 1),
                 lost=sum(b - a - 1 for a, b in zip(seqs, seqs[1:])), kb=round(st.mean(sizes) / 1024, 1))
    return r


def run_case(res, fsval, q, fps, strategy, khz):
    ctl("framesize", fsval); ctl("quality", q)
    if khz:
        ctl("xclk_khz", khz)
    ctl("fps", fps)
    time.sleep(3.0)
    pr = {}
    th = threading.Thread(target=lambda: pr.update(ping_stats(int(DUR))))
    th.start()
    rec = record(DUR)
    th.join()
    s = status()
    row = dict(res=res, q=q, target=fps, strategy=strategy, xclk_khz=round(s["xclk_hz"] / 1000),
               sensor_fps=round(s["sensor_fps"], 2), dev_fps=round(s["actual_fps"], 2), cam_errors=s["cam_errors"],
               temp=s["temp"], clients=s["clients"], **rec, **pr)
    with open(OUT, "a") as f:
        f.write(json.dumps(row) + "\n")
    print(row, flush=True)


def tuned_oc_khz(res, fps):
    """Overclock variant: XCLK in (24, 32] MHz that makes the target an exact divisor of the sensor rate."""
    per_mhz = 2.5 if res in CIF_MODE else 1.25
    for k in range(1, 8):
        khz = fps * k / per_mhz * 1000
        if 24000 < khz <= 32000:
            return int(round(khz)), k
    return None, None


def main():
    s = status()
    fsmap = {name: val for val, name in s["framesizes"]}
    mode = sys.argv[3] if len(sys.argv) > 3 else "base"
    print("core", s.get("core"), "clients at start", s["clients"], "mode", mode, flush=True)
    if mode == "chan":
        # Is the XCLK interference channel dependent? Same cases on whatever channel the AP is on now.
        ch = s.get("channel")
        for res, fps, khz in (("HVGA 480x320", 30, 24000), ("HVGA 480x320", 25, 20000), ("HVGA 480x320", 20, 16000),
                              ("CIF 400x296", 25, 10000), ("SVGA 800x600", 25, 20000)):
            run_case(res, fsmap[res], 12, fps, f"ch{ch}", khz)
        ctl("xclk_khz", 24000)
        return
    if mode == "frac":
        # Hypothesis: XCLK that divides 80 MHz exactly (10/16/20) jams Wi-Fi; a slightly "crooked" value
        # (fractional LEDC divider -> dithered clock) should not.
        for res, q in (("HVGA 480x320", 12), ("CIF 400x296", 12), ("SVGA 800x600", 12)):
            per_mhz = 2.5 if res in CIF_MODE else 1.25
            for fps in (25, 20):
                for k in (1, 2):
                    base = fps * k / per_mhz * 1000
                    if not 8000 <= base <= 24000:
                        continue
                    for off in (0, 10, -10, 40):
                        run_case(res, fsmap[res], q, fps, f"frac{off:+d}/k{k}", int(base + off))
        ctl("xclk_khz", 24000)
        return
    if mode == "oc":
        for res in RES:
            for q in QUALS:
                for fps in FPS:
                    run_case(res, fsmap[res], q, fps, "oc26", 26000)
                    run_case(res, fsmap[res], q, fps, "oc32", 32000)
                    khz, k = tuned_oc_khz(res, fps)
                    if khz and khz not in (26000, 32000):
                        run_case(res, fsmap[res], q, fps, f"oc-tuned/k{k}", khz)
        ctl("xclk_khz", 24000)   # back to the safe default
        return
    for res in RES:
        for q in QUALS:
            for fps in FPS:
                # A: fixed radio-clean 24 MHz (frames rounded to the 30/60 fps sensor grid)
                run_case(res, fsmap[res], q, fps, "fix24", 24000)
                # B: XCLK tuned so the target is an exact divisor of the sensor rate
                khz, k = tuned_xclk_khz(res, fps)
                if khz and khz != 24000:
                    run_case(res, fsmap[res], q, fps, f"tuned/k{k}", khz)


if __name__ == "__main__":
    main()
