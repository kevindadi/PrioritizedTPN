# CLI Examples (`benchmarks/examples`)

Minimal standalone TDG JSON examples used by CLI smoke checks (`python run.py smoke`) and documentation quick-starts, cleanly isolated from performance benchmarks:

- `demo.json`: 4-task multi-core AND-fork/join pipeline with one mutex (`mutex1`).
- `demo-pending.json`: Same pipeline with a pending WCET measurement (`wcet_kind: "pending"`) for `ptpn check`.
- `deadline-miss.json`: Minimal single-core deadline-miss diagnostic example.
