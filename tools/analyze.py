"""Summarise matrix.jsonl: one row per case plus a verdict.

verdict:
  exakt     - all frames delivered (lost 0, rx within 2 % of target) and capture sd < 0.5 ms
  gerundet  - delivered, but intervals alternate between sensor frames (capture sd >= 0.5 ms)
  verluste  - frames lost / rx fps below target (Wi-Fi or camera can't keep up)
  funk      - ping avg > 30 ms or ping loss (XCLK disturbs Wi-Fi)
usage: python -I analyze.py matrix.jsonl [out.json]
"""
import json, sys

rows = [json.loads(l) for l in open(sys.argv[1]) if l.strip()]


def verdict(r):
    if r.get("ping_lost") or (r.get("ping_avg") or 0) > 30:
        return "funk"
    if r.get("lost", 99) > 0 or r["rx_fps"] < 0.98 * min(r["target"], r["sensor_fps"] or r["target"]):
        return "verluste"
    if r.get("cap_sd", 99) >= 0.5:
        return "gerundet"
    return "exakt"


for r in rows:
    r["verdict"] = verdict(r)
    r["eff_fps"] = round(1000 / r["cap_mean"], 2) if r.get("cap_mean") else None

hdr = f"{'res':14} {'q':>2} {'ziel':>4} {'strategie':10} {'xclk':>6} {'sensor':>6} {'rx':>6} {'eff':>6} {'cap_sd':>7} {'arr_sd':>6} {'lost':>4} {'kB':>5} {'ping':>9} {'temp':>5}  urteil"
print(hdr)
for r in rows:
    print(f"{r['res']:14} {r['q']:>2} {r['target']:>4} {r['strategy']:10} {r['xclk_khz']/1000:>6.2f} {r['sensor_fps']:>6} "
          f"{r['rx_fps']:>6} {str(r['eff_fps']):>6} {r.get('cap_sd', '-'):>7} {r.get('arr_sd', '-'):>6} {r.get('lost', '-'):>4} "
          f"{r.get('kb', '-'):>5} {str(r.get('ping_avg'))+'/'+str(r.get('ping_max')):>9} {r['temp']:>5}  {r['verdict']}")

if len(sys.argv) > 2:
    json.dump(rows, open(sys.argv[2], "w"), indent=1)
