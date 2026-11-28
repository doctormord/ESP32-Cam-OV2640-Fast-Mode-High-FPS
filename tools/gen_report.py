"""Build report/index.html from matrix*.jsonl (base, oc, frac).

usage: python -I gen_report.py
"""
import html, json, os

HERE = os.path.dirname(os.path.abspath(__file__))
OUTDIR = os.path.join(HERE, "..", "report")


def load(name):
    p = os.path.join(HERE, name)
    return [json.loads(l) for l in open(p) if l.strip()] if os.path.exists(p) else []


def verdict(r):
    if r.get("ping_lost") or (r.get("ping_avg") or 0) > 30:
        return "funk"
    if r.get("lost", 99) > 0 or r["rx_fps"] < 0.98 * min(r["target"], r["sensor_fps"] or r["target"]):
        return "verluste"
    if r.get("cap_sd", 99) >= 0.5:
        return "gerundet"
    return "exakt"


base, oc, frac = load("matrix.jsonl"), load("matrix_oc.jsonl"), load("matrix_frac.jsonl")
chan = load("matrix_chan.jsonl")
for r in base + oc + frac + chan:
    r["v"] = verdict(r)
    r["strat"] = r["strategy"].split("/")[0]

RES = ["QVGA 320x240", "CIF 400x296", "HVGA 480x320", "VGA 640x480", "SVGA 800x600"]
FPS = [30, 25, 20, 18, 15]
STRATS = [("fix24", "24 MHz fixed"), ("tuned", "matched 8–24 MHz"), ("oc26", "26 MHz"),
          ("oc32", "32 MHz"), ("oc-tuned", "matched 24–32 MHz")]
LABEL = {"exakt": "exact", "gerundet": "rounded", "verluste": "lost frames", "funk": "Wi-Fi disrupted"}

idx = {}
for r in base + oc:
    idx[(r["res"], r["strat"], r["target"], r["q"])] = r


def tip(r):
    t = (f"q{r['q']} · XCLK {r['xclk_khz']/1000:.2f} MHz · sensor {r['sensor_fps']} fps · received {r['rx_fps']} fps"
         f" · jitter {r.get('cap_sd', '–')} ms · lost {r.get('lost', '–')} · {r.get('kb', '–')} kB/frame"
         f" · ping {r.get('ping_avg')}/{r.get('ping_max')} ms · {r['temp']} °C")
    return html.escape(t)


def chip(r):
    if not r:
        return '<span class="chip none" title="not possible in this range">–</span>'
    sd = r.get("cap_sd")
    sub = f"{sd:.2f}" if isinstance(sd, (int, float)) and r["v"] in ("exakt", "gerundet") else (
        f"{r.get('lost', '?')} lost" if r["v"] == "verluste" else f"{r.get('ping_avg')} ms")
    return f'<span class="chip {r["v"]}" title="{tip(r)}"><b>q{r["q"]}</b>{sub}</span>'


def grid():
    out = []
    for res in RES:
        out.append(f'<section class="res"><h3>{res.split()[0]} <small>{res.split()[1]}</small></h3>'
                   '<div class="scroll"><table class="grid"><thead><tr><th>XCLK</th>'
                   + "".join(f"<th>{f} fps</th>" for f in FPS) + "</tr></thead><tbody>")
        for key, name in STRATS:
            cells = []
            for f in FPS:
                r8, r12 = idx.get((res, key, f, 8)), idx.get((res, key, f, 12))
                any_r = r8 or r12
                mhz = f'<span class="mhz">{any_r["xclk_khz"]/1000:.2f}</span>' if any_r and key in ("tuned", "oc-tuned") else ""
                if key == "fix24" or key in ("oc26", "oc32") or any_r:
                    cells.append(f"<td>{mhz}{chip(r8)}{chip(r12)}</td>" if any_r else '<td class="na">–</td>')
                else:
                    cells.append('<td class="na">–</td>')
            out.append(f"<tr><th>{name}</th>{''.join(cells)}</tr>")
        out.append("</tbody></table></div></section>")
    return "\n".join(out)


def chan_table():
    rows = []
    for r in chan:
        rows.append(f"<tr><td>Channel {r['strategy'][2:]}</td><td>{r['res'].split()[0]}</td><td>{r['target']}</td>"
                    f"<td class='num'>{r['xclk_khz']/1000:.2f}</td><td class='num'>{r['rx_fps']}</td>"
                    f"<td class='num'>{r.get('ping_avg')}</td><td>{chip(r)}</td></tr>")
    return "\n".join(rows)


def frac_table():
    rows = []
    for r in frac:
        rows.append(f"<tr><td>{r['res'].split()[0]}</td><td>{r['target']}</td><td class='num'>{r['xclk_khz']/1000:.2f}</td>"
                    f"<td class='num'>{r['rx_fps']}</td><td class='num'>{r.get('ping_avg')}</td>"
                    f"<td>{chip(r)}</td></tr>")
    return "\n".join(rows)


n_total = len(base) + len(oc) + len(frac) + len(chan)
counts = {}
for r in base + oc + frac + chan:
    counts[r["v"]] = counts.get(r["v"], 0) + 1

REC = [
    # fps, QVGA/CIF, HVGA/VGA, SVGA
    ("30", "24 MHz or 12 MHz → exact", "24 MHz → exact (VGA q8: occasionally 1 frame lost)",
     "24 MHz → only q12 nearly lossless, q8 too much data (19 frames lost in 6 s)"),
    ("25", "30.03 MHz (overclocked) → exact", "not possible exactly: needs 20 MHz = Wi-Fi disrupted. 24 MHz → rounded (jitter 13 ms)",
     "same as HVGA, plus lost frames at q8"),
    ("20", "24 MHz (60 fps ÷ 3) or 8 MHz → exact", "not possible exactly: needs 16 or 32 MHz = disrupted. 24 MHz → rounded (jitter 17 ms)",
     "same as HVGA"),
    ("18", "14.40 MHz or 28.76 MHz → exact", "14.40 MHz or 28.76 MHz → exact", "14.40 MHz or 28.76 MHz → exact"),
    ("15", "24 MHz or 12 MHz → exact", "24 MHz or 12 MHz → exact", "24 MHz or 12 MHz → exact"),
]


def rec_table():
    def cls(t):
        return "ok" if "→ exact" in t and "not possible" not in t else (
            "bad" if "not possible" in t or "lost frames" in t or "too much" in t else "mid")
    return "\n".join(f"<tr><th>{f} fps</th>" + "".join(f'<td class="{cls(c)}">{html.escape(c)}</td>' for c in cs) + "</tr>"
                     for f, *cs in REC)


page = f"""<title>SteadyCam Measurement Series</title>
<meta name="claude:viewport-fit-sides" content="cover">
<link rel="stylesheet" href="https://fonts.googleapis.com/css2?family=IBM+Plex+Sans:wght@400;500;600&family=IBM+Plex+Mono:wght@400;500&display=swap">
<style>
/* Layout: one reading column for findings, full-width scrollable grids per resolution */
:root {{
  --bg: #f6f7f8; --surface: #ffffff; --fg: #1b2228; --muted: #5b6770; --line: #dde2e6; --accent: #0b6e8a;
  --ok: #1f7a4d; --ok-bg: #e2f3ea; --mid: #8a6100; --mid-bg: #fbf0d6; --loss: #b4501a; --loss-bg: #fde6d8;
  --bad: #b3261e; --bad-bg: #fbe1df; --na: #eef0f2;
  --sans: "IBM Plex Sans", system-ui, sans-serif; --mono: "IBM Plex Mono", ui-monospace, monospace;
}}
@media (prefers-color-scheme: dark) {{ :root:not([data-theme="light"]) {{
  --bg: #12171b; --surface: #1a2026; --fg: #e3e8ec; --muted: #94a1ab; --line: #2c353d; --accent: #4fb8d6;
  --ok: #6fd39c; --ok-bg: #173327; --mid: #e7c25c; --mid-bg: #352b12; --loss: #f0a274; --loss-bg: #3a2416;
  --bad: #f2867f; --bad-bg: #3d1c1a; --na: #20272d; color-scheme: dark }} }}
:root[data-theme="dark"] {{
  --bg: #12171b; --surface: #1a2026; --fg: #e3e8ec; --muted: #94a1ab; --line: #2c353d; --accent: #4fb8d6;
  --ok: #6fd39c; --ok-bg: #173327; --mid: #e7c25c; --mid-bg: #352b12; --loss: #f0a274; --loss-bg: #3a2416;
  --bad: #f2867f; --bad-bg: #3d1c1a; --na: #20272d; color-scheme: dark }}
body {{ background: var(--bg); color: var(--fg); font: 15px/1.55 var(--sans); }}
.wrap {{ max-width: 1100px; margin: 0 auto; padding-block: 32px 64px;
  padding-left: max(16px, env(safe-area-inset-left, 0px)); padding-right: max(16px, env(safe-area-inset-right, 0px)); }}
h1 {{ font-size: 1.9rem; font-weight: 600; margin: 0 0 4px; text-wrap: balance; }}
h2 {{ font-size: 1.3rem; font-weight: 600; margin: 40px 0 12px; text-wrap: balance; }}
h3 {{ font-size: 1.05rem; font-weight: 600; margin: 0 0 8px; }}
h3 small {{ font: 400 .85rem var(--mono); color: var(--muted); margin-left: 6px; }}
p, li {{ max-width: 70ch; }}
.meta {{ color: var(--muted); font-size: .9rem; margin: 0 0 24px; }}
.mono, .num, .mhz {{ font-family: var(--mono); font-variant-numeric: tabular-nums; }}
.keys {{ display: grid; grid-template-columns: repeat(auto-fit, minmax(240px, 1fr)); gap: 12px; margin: 16px 0; }}
.key {{ background: var(--surface); border: 1px solid var(--line); border-radius: 8px; padding: 14px 16px; min-width: 0; }}
.key h4 {{ margin: 0 0 4px; font-size: .78rem; letter-spacing: .06em; text-transform: uppercase; color: var(--muted); font-weight: 500; }}
.key p {{ margin: 0; }}
.scroll {{ overflow-x: auto; }}
table {{ border-collapse: collapse; width: 100%; background: var(--surface); }}
th, td {{ border: 1px solid var(--line); padding: 6px 8px; text-align: left; vertical-align: top; }}
thead th {{ font-size: .8rem; letter-spacing: .04em; color: var(--muted); font-weight: 500; background: var(--bg); }}
tbody th {{ font-weight: 500; white-space: nowrap; }}
table.rec td {{ font-size: .9rem; }}
td.ok {{ background: var(--ok-bg); }} td.mid {{ background: var(--mid-bg); }} td.bad {{ background: var(--bad-bg); }}
.grid td {{ white-space: nowrap; min-width: 128px; }}
td.na {{ background: var(--na); color: var(--muted); text-align: center; }}
.res {{ margin: 20px 0; }}
.mhz {{ display: block; font-size: .75rem; color: var(--muted); margin-bottom: 3px; }}
.chip {{ display: inline-flex; gap: 5px; align-items: baseline; font: 500 .78rem var(--mono); padding: 2px 6px; border-radius: 4px; margin: 1px 3px 1px 0; cursor: help; }}
.chip b {{ font-weight: 500; opacity: .7; }}
.chip.exakt {{ background: var(--ok-bg); color: var(--ok); }}
.chip.gerundet {{ background: var(--mid-bg); color: var(--mid); }}
.chip.verluste {{ background: var(--loss-bg); color: var(--loss); }}
.chip.funk {{ background: var(--bad-bg); color: var(--bad); }}
.chip.none {{ background: var(--na); color: var(--muted); }}
.legend {{ display: flex; flex-wrap: wrap; gap: 8px 16px; font-size: .88rem; color: var(--muted); margin: 8px 0 4px; }}
.legend span.chip {{ cursor: default; }}
.band {{ display: flex; flex-wrap: wrap; gap: 6px; margin: 8px 0; }}
.band span {{ font: 500 .85rem var(--mono); padding: 3px 8px; border-radius: 4px; }}
.band .ok {{ background: var(--ok-bg); color: var(--ok); }} .band .bad {{ background: var(--bad-bg); color: var(--bad); }}
code {{ font-family: var(--mono); font-size: .88em; background: var(--na); padding: 1px 4px; border-radius: 3px; }}
.open {{ border-left: 3px solid var(--mid); padding: 4px 0 4px 14px; }}
</style>
<div class="wrap">
<h1>SteadyCam Measurement Series</h1>
<p class="meta">ESP32-CAM (OV2640, 4 MB PSRAM) · SteadyCam firmware, Arduino core 3.3.7 / IDF 5.5 · {n_total} measurements of 6 s each ·
quality 8 and 12 · 5 resolutions · target 30/25/20/18/15 fps · XCLK 8–32 MHz</p>

<h2>Results</h2>
<div class="keys">
  <div class="key"><h4>Exact</h4><p><b>18 and 15 fps</b> at every resolution, <b>30 fps</b> up to VGA, each with a matching clock. Frame-interval jitter below 0.2 ms.</p></div>
  <div class="key"><h4>25 fps</h4><p>Exact only at QVGA/CIF with <b>30.03 MHz</b> (overclocked). From HVGA up only rounded (alternating 33/50 ms).</p></div>
  <div class="key"><h4>20 fps</h4><p>Exact at QVGA/CIF (24 MHz). From HVGA up, 16 or 32 MHz would be needed, and both disrupt the Wi-Fi.</p></div>
  <div class="key"><h4>Bandwidth</h4><p>SVGA q8 (≈22 kB/frame) cannot reach 30 fps over Wi-Fi. q12 barely does.</p></div>
</div>

<h3>Recommendation per target fps</h3>
<div class="scroll"><table class="rec">
<thead><tr><th>Target</th><th>QVGA, CIF</th><th>HVGA, VGA</th><th>SVGA</th></tr></thead>
<tbody>{rec_table()}</tbody></table></div>

<h2>Which clocks disrupt the Wi-Fi</h2>
<p>At some XCLK values the radio link collapses: ping rises to 100–1000 ms and the stream delivers 0–5 fps. This is not a camera fault;
the camera delivers its frames on time. Slightly shifted values (±10 kHz, +40 kHz) do not help: a whole range around each value is disrupted.</p>
<div class="band">
  <span class="ok">8</span><span class="bad">10</span><span class="ok">12</span><span class="ok">14.4</span><span class="bad">16</span>
  <span class="bad">20</span><span class="ok">24</span><span class="ok">26</span><span class="ok">28.76</span><span class="ok">30.03</span><span class="bad">32</span>
</div>
<p>Values in MHz. 32 MHz is unreliable: some cases work, most do not. The disruption does not depend on the Wi-Fi channel:
on a second board it was the same on channel 6 and channel 11 (see below). So switching channels does not make 20 and 25 fps possible from HVGA up.</p>

<h2>All measurements</h2>
<p>Each cell shows quality 8 and 12. The number in the chip is the frame-interval jitter in ms (exact, rounded),
the number of lost frames (lost frames), or the mean ping (Wi-Fi disrupted). With a matching clock, the frequency in MHz is shown above.
Hover over a chip to see all measured values.</p>
<div class="legend">
  <span><span class="chip exakt">exact</span> all frames, jitter &lt; 0.5 ms</span>
  <span><span class="chip gerundet">rounded</span> all frames, but rounded to the sensor's frame grid</span>
  <span><span class="chip verluste">lost frames</span> frames missing</span>
  <span><span class="chip funk">Wi-Fi disrupted</span> ping &gt; 30 ms or packets lost</span>
</div>
{grid()}

<h2>Cross-check: slightly shifted clocks</h2>
<p>The hypothesis was that only clocks that divide 80 MHz evenly (10, 16, 20) cause disruption, and that a slightly shifted value would help.
Disproved: everything around 10, 16 and 20 MHz stays disrupted, 8 MHz stays clean.</p>
<div class="scroll"><table>
<thead><tr><th>Resolution</th><th>Target</th><th>XCLK MHz</th><th>rx fps</th><th>Ping ms</th><th>Verdict</th></tr></thead>
<tbody>{frac_table()}</tbody></table></div>

<h2>Cross-check: different Wi-Fi channel, second board</h2>
<p>Second ESP32-CAM board (OV2640, its own Wi-Fi network <code>CORIOLIS-CAM2</code>), same firmware. The same five cases on channel 6 and channel 11:
24 MHz is clean on both channels, while 10, 16 and 20 MHz disrupt on both. So the disruption comes neither from a particular channel
nor from a single board.</p>
<div class="scroll"><table>
<thead><tr><th>Channel</th><th>Resolution</th><th>Target</th><th>XCLK MHz</th><th>rx fps</th><th>Ping ms</th><th>Verdict</th></tr></thead>
<tbody>{chan_table()}</tbody></table></div>

<h2>Miscellaneous</h2>
<div class="open">
<p><b>Temperature.</b> 67–81 °C during the series, without a heatsink. No camera errors.</p>
<p><b>First board.</b> Hangs after a channel 1 attempt and has to be reset to automatic channel selection on site.
The firmware on the second board already includes a fallback: with a fixed channel and no connection, it restarts with automatic channel selection after 90 s.</p>
</div>
</div>
"""

os.makedirs(OUTDIR, exist_ok=True)
with open(os.path.join(OUTDIR, "index.html"), "w", encoding="utf-8") as f:
    f.write(page)
print("written", os.path.join(OUTDIR, "index.html"), n_total, counts)
