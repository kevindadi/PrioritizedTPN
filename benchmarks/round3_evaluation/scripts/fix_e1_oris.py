#!/usr/bin/env python3
"""Refresh E1 Oris TPN Reset rows from saved raw_logs/E1/E1_W*_oris_tpn_restart.stdout.log."""

import csv
import json
from pathlib import Path

from harness import CSV_DIR, RAW_LOGS_DIR

CSV_P = CSV_DIR / "E1_slice_six_tools.csv"

rows = list(csv.DictReader(CSV_P.open(encoding="utf-8")))
for r in rows:
    if r["tool"] == "oris" and r["mode"] == "tpn_restart":
        wid = r["workload_id"]
        log_p = RAW_LOGS_DIR / "E1" / f"E1_{wid}_oris_tpn_restart.stdout.log"
        if not log_p.is_file():
            continue
        oj = json.loads(log_p.read_text(encoding="utf-8"))
        rmin = oj.get("resp_min")
        rmax = oj.get("resp_max")
        ffmax = oj.get("first_firing_max")
        if isinstance(rmax, (int, float)) and isinstance(ffmax, (int, float)) and float(rmax) > float(ffmax) + 2.0:
            rmax = "inf"
        r["resp_min"] = int(round(float(rmin))) if isinstance(rmin, (int, float)) else rmin
        r["resp_max"] = int(round(float(rmax))) if isinstance(rmax, (int, float)) else rmax

with CSV_P.open("w", newline="", encoding="utf-8") as f:
    w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
    w.writeheader()
    w.writerows(rows)

print("Updated E1 Oris tpn_restart rows successfully.")
