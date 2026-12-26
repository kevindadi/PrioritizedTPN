# Multi-Dimensional Scalability Benchmark (`benchmarks/scalability`)

Isolated benchmark suite measuring **PrioritizedTPN** scalability across four orthogonal dimensions:

1. **`pipelines`** (11 cases): Multi-lane task/core pipelines scaling from `10T / 2C / 1L` up to `100T / 20C / 5L` (plus high-lock `40T / 8C / 5L`).
2. **`time_scale`** (10 cases): Period & time-horizon magnitude scaling from `P=100` to `P=70000` (verifying symbolic DBM insensitivity to clock magnitude).
3. **`symmetry`** (3 cases): Symmetric multi-core task graphs (`4T/4C`, `6T/6C`, `8T/8C`) evaluated under symmetry quotient reduction (`--reduction symmetry`).
4. **`topology`** (5 cases): Structural stress shapes — deep precedence chains (`16T/2C`, `32T/4C`), wide parallel fan-out/fan-in (`12T/4C`), and dense mutex contention (`8T/2C/2L`, `12T/4C/4L`).

## Standalone Execution

```bash
# Run all scalability groups
python benchmarks/scalability/run.py

# Run individual dimensions
python benchmarks/scalability/run.py --group topology symmetry
python benchmarks/scalability/run.py --group time_scale
python benchmarks/scalability/run.py --group pipelines --case pipeline_10t_2c pipeline_40t_8c_5l

# Or via root runner
python run.py bench scalability --group topology symmetry
```

All outputs are isolated in `out/benchmarks/scalability/`.
