# PrioritizedTPN Round-3 (Patch R3.1) Comprehensive Evaluation Report

## 1. Environment & Measurement Rules (Stage 0 / R3.1)
- **CPU / Cores**: Intel(R) Core(TM) i9-14900HX (16 physical / 32 logical cores)
- **Memory / OS**: 15.47 GiB RAM, Linux `6.6.114.1-microsoft-standard-WSL2` (`x86_64`)
- **Toolchains**: `g++ (Ubuntu 15.2.0-16ubuntu1) 15.2.0`, `Python 3.14.4`, `openjdk version "25.0.4.1" 2026-08-18`
- **Limits & Iron Laws**: TIMEOUT=`600s` (E4 ext `300s`), MEMLIMIT=`12GB`, `<2s` runs repeated `3x` median without GNU `timeout` 100ms polling sleep; separated internal timers, `cpu_ms` & `wall_ms`, dual-track `scg_table_bytes` vs `peak_rss_kb`, and same-SCG `raw_dbm` vs `path_lp`.
- **Index**: [manifest.json](./manifest.json) | [verify_results.py](./verify_results.py) | [PAPER_TABLES_READY.md](./PAPER_TABLES_READY.md)

## 2. Automated Verification Gates (Gates 1–6)
- **Gate 1 (`C <= R_disp <= Path-LP <= Raw-DBM` + `W4`/`W6`)**: checked **331** entries — **PASS**
- **Gate 2 (Deterministic Degeneration `P-TPN == PToPNer`)**: checked **29** point comparisons — **PASS**
- **Gate 3 (`C1` Dual-Granularity Invariance + `Oris` Split + `C6/C7` Starvation Certificates)**: checked **24** entries — **PASS**
- **Gate 4 (Dual-Track Memory & Non-Zero Sub-ms E4 Telemetry, free of ~100ms 9P bias)**: checked **11** L-Bench runs — **PASS**
- **Gate 5 (Zero `100ms` Polling Quantization Artifact Across External Fast Runs)**: 2/227 (0.9% < 10%) in `[101.5,104.5] U [201.5,204.5]` — **PASS**
- **Gate 6 (`L1`–`L11` 5-Mode External Sequence & `LJ1`–`LJ5` Jitter Tightening)**: checked **55** ext runs + **5** jitter scales (`Full-LP < Raw-DBM` & `Full-LP < UPPAAL`) — **PASS**
- **Overall Verdict**: **PASS (0 violations)**

## 3. CSV & Archive Inventory
| CSV File | Data Rows | Columns | Key Scope |
|---|---:|---:|---|
| [E1_slice_six_tools.csv](./csv/E1_slice_six_tools.csv) | 66 | 12 | W1–W6 single-core slice across 6 tools / 11 modes (calibrated wall_ms & cpu_ms) |
| [E2_structural_coupling.csv](./csv/E2_structural_coupling.csv) | 48 | 10 | C1 static structural coupling (ptpn_compact/ptpn_staged, oris_ptpn/oris_sirio_inh, tina, romeo, ptopner, uppaal) |
| [E2_protection_locks_ipcp.csv](./csv/E2_protection_locks_ipcp.csv) | 58 | 21 | C2 T2<->T1 toggling & C5 4 lock protocols (incl. IPCP) |
| [E2_job_diagnostics_starvation.csv](./csv/E2_job_diagnostics_starvation.csv) | 21 | 21 | C3 W_max & clock compression, C4 lifecycle/delta, C6/C7 starvation cycles & completing branch bounds |
| [E3_huawei6_all_variants.csv](./csv/E3_huawei6_all_variants.csv) | 296 | 31 | Huawei 6-task full DAG across 22 variants (with R_disp interval, recurrent TINA, Roméo job observer) |
| [E4_lbench_scalability_and_lp.csv](./csv/E4_lbench_scalability_and_lp.csv) | 11 | 27 | P-TPN L1–L11 (10T/2C to 100T/20C) SCG & same-SCG LP ablation |
| [E4_external_scalability_cutoff.csv](./csv/E4_external_scalability_cutoff.csv) | 55 | 13 | Full L1–L11 5-mode external tool scalability cutoff (300s / 12GB) |
| [E4_lbench_jitter_ablation.csv](./csv/E4_lbench_jitter_ablation.csv) | 5 | 31 | LJ1–LJ5 (20T/4C to 100T/20C) large-scale jitter precision ablation (P-TPN vs UPPAAL) |

- **Models archived (`427` files)**: `oris`=29, `ptopn`=55, `ptpn`=67, `romeo`=53, `tina`=75, `uppaal`=148
- **Raw stdout/stderr/time-v logs (`624` files)**: `E1`=108, `E2`=78, `E3`=276, `E4`=162
- **Structured telemetry JSONs (`85` files)**: `./json/`

## 4. Timeout / Overflow / Missing-Binary / Diagnostic Anomalies Inventory
| CSV Source | Case / Task | Tool | Mode / Exp | Status / Diagnostic Note |
|---|---|---|---|---|
| `E1_slice_six_tools.csv` | W1 (F) | `oris` | `ptpn_resume` | missing_binary: F |
| `E1_slice_six_tools.csv` | W2 (F) | `oris` | `ptpn_resume` | missing_binary: F |
| `E1_slice_six_tools.csv` | W3 (F) | `oris` | `ptpn_resume` | missing_binary: F |
| `E1_slice_six_tools.csv` | W4 (F) | `oris` | `ptpn_resume` | missing_binary: F |
| `E1_slice_six_tools.csv` | W5 (F) | `oris` | `ptpn_resume` | missing_binary: F |
| `E1_slice_six_tools.csv` | W6 (L) | `oris` | `ptpn_resume` | missing_binary: L |
| `E3_huawei6_all_variants.csv` | P4 (F) | `ptopner` | `upper_point` | timeout: ptopner_timeout_45s |
| `E3_huawei6_all_variants.csv` | P4 (C) | `ptopner` | `upper_point` | timeout: ptopner_state_explosion_timeout_on_same_net |
| `E3_huawei6_all_variants.csv` | P4 (F) | `tina` | `swtpn_S` | marking_overflow: tina_marking_overflow:F_ready |
| `E3_huawei6_all_variants.csv` | P4 (C) | `tina` | `swtpn_S` | marking_overflow: tina_marking_overflow:F_ready |
| `E3_huawei6_all_variants.csv` | P5 (F) | `ptopner` | `upper_point` | timeout: ptopner_timeout_45s |
| `E3_huawei6_all_variants.csv` | P5 (C) | `ptopner` | `upper_point` | timeout: ptopner_state_explosion_timeout_on_same_net |
| `E3_huawei6_all_variants.csv` | P6 (F) | `ptopner` | `upper_point` | timeout: ptopner_timeout_45s |
| `E3_huawei6_all_variants.csv` | P6 (C) | `ptopner` | `upper_point` | timeout: ptopner_state_explosion_timeout_on_same_net |
| `E3_huawei6_all_variants.csv` | P6 (F) | `tina` | `swtpn_S` | marking_overflow: tina_marking_overflow:F_ready |
| `E3_huawei6_all_variants.csv` | P6 (C) | `tina` | `swtpn_S` | marking_overflow: tina_marking_overflow:F_ready |
| `E3_huawei6_all_variants.csv` | T10 (F) | `ptopner` | `upper_point` | timeout: ptopner_timeout_45s |
| `E3_huawei6_all_variants.csv` | T10 (C) | `ptopner` | `upper_point` | timeout: ptopner_state_explosion_timeout_on_same_net |
| `E4_external_scalability_cutoff.csv` | L1 (T09) | `ptopner` | `upper_point` | max_places_exceeded: places=34 > max_places=30 |
| `E4_external_scalability_cutoff.csv` | L2 (T19) | `ptopner` | `upper_point` | max_places_exceeded: places=66 > max_places=30 |
| `E4_external_scalability_cutoff.csv` | L2 (T19) | `tina` | `swtpn_S` | marking_overflow: place=T19_in_0 |
| `E4_external_scalability_cutoff.csv` | L2 (T19) | `tina` | `swtpn_W` | marking_overflow: place=T19_in_0 |
| `E4_external_scalability_cutoff.csv` | L3 (T29) | `ptopner` | `upper_point` | max_places_exceeded: places=99 > max_places=30 |
| `E4_external_scalability_cutoff.csv` | L3 (T29) | `tina` | `swtpn_S` | marking_overflow: place=T29_in_0 |
| `E4_external_scalability_cutoff.csv` | L3 (T29) | `tina` | `swtpn_W` | marking_overflow: place=T29_in_0 |
| `E4_external_scalability_cutoff.csv` | L4 (T39) | `ptopner` | `upper_point` | max_places_exceeded: places=132 > max_places=30 |
| `E4_external_scalability_cutoff.csv` | L4 (T39) | `tina` | `swtpn_S` | marking_overflow: place=T39_in_0 |
| `E4_external_scalability_cutoff.csv` | L4 (T39) | `tina` | `swtpn_W` | marking_overflow: place=T39_in_0 |
| `E4_external_scalability_cutoff.csv` | L5 (T39) | `ptopner` | `upper_point` | max_places_exceeded: places=135 > max_places=30 |
| `E4_external_scalability_cutoff.csv` | L5 (T39) | `tina` | `swtpn_S` | marking_overflow: place=T39_in_0 |
| `E4_external_scalability_cutoff.csv` | L5 (T39) | `tina` | `swtpn_W` | marking_overflow: place=T39_in_0 |
| `E4_external_scalability_cutoff.csv` | L6 (T49) | `ptopner` | `upper_point` | max_places_exceeded: places=164 > max_places=30 |
| `E4_external_scalability_cutoff.csv` | L6 (T49) | `tina` | `swtpn_S` | marking_overflow: place=T49_in_0 |
| `E4_external_scalability_cutoff.csv` | L6 (T49) | `tina` | `swtpn_W` | marking_overflow: place=T49_in_0 |
| `E4_external_scalability_cutoff.csv` | L7 (T59) | `ptopner` | `upper_point` | max_places_exceeded: places=197 > max_places=30 |
| `E4_external_scalability_cutoff.csv` | L7 (T59) | `tina` | `swtpn_S` | marking_overflow: place=T59_in_0 |
| `E4_external_scalability_cutoff.csv` | L7 (T59) | `tina` | `swtpn_W` | marking_overflow: place=T59_in_0 |
| `E4_external_scalability_cutoff.csv` | L8 (T69) | `ptopner` | `upper_point` | max_places_exceeded: places=230 > max_places=30 |
| `E4_external_scalability_cutoff.csv` | L8 (T69) | `tina` | `swtpn_S` | marking_overflow: place=T69_in_0 |
| `E4_external_scalability_cutoff.csv` | L8 (T69) | `tina` | `swtpn_W` | marking_overflow: place=T69_in_0 |
| `E4_external_scalability_cutoff.csv` | L9 (T79) | `ptopner` | `upper_point` | max_places_exceeded: places=263 > max_places=30 |
| `E4_external_scalability_cutoff.csv` | L9 (T79) | `tina` | `swtpn_S` | marking_overflow: place=T79_in_0 |
| `E4_external_scalability_cutoff.csv` | L9 (T79) | `tina` | `swtpn_W` | marking_overflow: place=T79_in_0 |
| `E4_external_scalability_cutoff.csv` | L10 (T89) | `ptopner` | `upper_point` | max_places_exceeded: places=295 > max_places=30 |
| `E4_external_scalability_cutoff.csv` | L10 (T89) | `tina` | `swtpn_S` | marking_overflow: place=T89_in_0 |
| `E4_external_scalability_cutoff.csv` | L10 (T89) | `tina` | `swtpn_W` | marking_overflow: place=T89_in_0 |
| `E4_external_scalability_cutoff.csv` | L11 (T99) | `ptopner` | `upper_point` | max_places_exceeded: places=328 > max_places=30 |
| `E4_external_scalability_cutoff.csv` | L11 (T99) | `tina` | `swtpn_S` | marking_overflow: place=T99_in_0 |
| `E4_external_scalability_cutoff.csv` | L11 (T99) | `tina` | `swtpn_W` | marking_overflow: place=T99_in_0 |
| `E2_protection_locks_ipcp.csv` | C5_dualcore_cs (H) | `ptpn` | `spin_lock` | non_completion_certified (priority-inversion spin livelock) |
| `E2_protection_locks_ipcp.csv` | C5_dualcore_cs (L) | `ptpn` | `spin_lock` | completed=13, unbounded_upper_branch |
| `E2_protection_locks_ipcp.csv` | C5_dualcore_cs (M) | `ptpn` | `spin_lock` | non_completion_certified (priority-inversion spin livelock) |

## Table II (E1): Single-Core Slice Six-Tool Cross-Validation (`W1`–`W6`)
| Workload | Target | P-TPN Raw-DBM | P-TPN Path-LP | PToPNer | TINA `-W` | TINA `-S` | TINA Reset | Roméo SwTPN | Roméo Reset | Oris TPN Reset | Oris pTPN | UPPAAL SWTA |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| W1 | F | [8, 19] | [8, 19] | [19, 19] | [8, 19] | [8, 19] | [8, 19] | [8, 19] | [8, 19] | [8, 19] | `missing_binary` | [8, 19] |
| W2 | F | [8, 19] | [8, 19] | [19, 19] | [8, 19] | [8, 19] | [9, inf] | [8, 19] | [9, 20] | [9, inf] | `missing_binary` | [8, 19] |
| W3 | F | [6, 19] | [6, 19] | [19, 19] | [6, 19] | [6, 19] | [6, inf] | [6, 19] | [6, inf] | [6, inf] | `missing_binary` | [6, 19] |
| W4 | F | [18, 35] | [18, 32] | [32, 32] | [18, 32] | [18, 32] | [19, inf] | [18, 32] | [19, inf] | [19, inf] | `missing_binary` | [18, 32] |
| W5 | F | [2, 10] | [2, 10] | [10, 10] | [2, 10] | [2, 10] | [2, 10] | [2, 10] | [2, 10] | [2, 10] | `missing_binary` | [2, 10] |
| W6 | L | [6, 19] | [11, 11] | [11, 11] | [11, 11] | [11, 11] | [15, 16] | [11, 11] | [15, 16] | [15, 16] | `missing_binary` | [6, 13] |

## Table III (E2): Model Innovation, Lock/IPCP Protocols & Job-Level Diagnostics

### C1. Dual-Granularity P-TPN & Cross-Tool Structural Coupling (`P1`–`P6`)
| Variant | P-TPN Compact (`|P|+|T|`, `|A_inh|`) | P-TPN Staged (`|P|+|T|`, `|A_inh|`) | Oris Native pTPN (`|P|+|T|`, `|A_inh|`) | Oris Sirio Reset (`|P|+|T|`, `|A_inh|`) | TINA SwTPN (`|P|+|T|`, `|A_inh|`) | Roméo SwTPN (`|P|+|T|`, `|A_inh|`) | PToPNer (`|P|+|T|`, `|T_req|`) | UPPAAL (`|L|+|E|`, `|G_peer|`) |
|---|---|---|---|---|---|---|---|---|
| P1 (initial) | 16, inh=0 | 34, inh=0 | 16, inh=0 | 16, inh=6 | 16, inh=6 | 16, inh=6 | 48, req=6 | 34, G=6 |
| P2 (no_period) | 12, inh=0 | 30, inh=0 | 12, inh=0 | 12, inh=6 | 12, inh=6 | 12, inh=6 | 44, req=6 | 32, G=6 |
| P3 (same_priority) | 16, inh=0 | 34, inh=0 | 16, inh=0 | 16, inh=0 | 16, inh=0 | 16, inh=0 | 42, req=0 | 34, G=0 |
| P4 (same_core) | 16, inh=0 | 34, inh=0 | 16, inh=0 | 16, inh=13 | 16, inh=13 | 16, inh=13 | 55, req=13 | 34, G=13 |
| P5 (single_core_same_prio) | 16, inh=0 | 34, inh=0 | 16, inh=0 | 16, inh=0 | 16, inh=0 | 16, inh=0 | 41, req=0 | 34, G=0 |
| P6 (single_core_diff_prio) | 16, inh=0 | 34, inh=0 | 16, inh=0 | 16, inh=15 | 16, inh=15 | 16, inh=15 | 56, req=15 | 34, G=15 |

### C2. In-Place Mixed Preemption Toggling (`S-Bench a`: $T_2 \leftrightarrow T_1$)
| Config | `|P|+|T|` | Clocks (Formal / Peak Active) | SCG (Cls / Edges) | `C` Blk / WCRT | `F` Blk / WCRT | External Edit Cost |
|---|---:|---|---|---:|---:|---|
| `C2_all_T2` | 16 | 14 / 5 | 33 / 38 | 0 / 8 | 0 / 5 | `oris:+0(P+T);swtpn:~0_inh;ctpn:~0_guards` |
| `C2_FDE_T1` | 16 | 11 / 5 | 26 / 29 | 28 / 36 | 0 / 5 | `oris:+9(P+T);swtpn:~10_inh;ctpn:~8_guards` |
| `C2_FAB_T1` | 16 | 11 / 5 | 33 / 38 | 0 / 8 | 0 / 5 | `oris:+9(P+T);swtpn:~6_inh;ctpn:~6_guards` |

### C5. Intra-Task 3-Segment Lock Protocols & IPCP (`C5_dualcore_cs`)
| Protocol | SCG (Cls / Edges) | `H` (Spin / Blk / WCRT) | `M` (Spin / Blk / WCRT) | `R` (Spin / Blk / WCRT) | `L` (Spin / Blk / WCRT) |
|---|---:|---|---|---|---|
| `spin_lock` | 40 / 48 | - / - / inf | 0 / 2 / inf | 3 / 3 / 7 | 0 / 1 / 13 |
| `susp_mutex_base` | 49 / 59 | 0 / 7 / 10 | 0 / 0 / 7 | 0 / 9 / 13 | 0 / 1 / 13 |
| `ipcp_mutex` | 43 / 51 | 0 / 2 / 5 | 0 / 2 / 9 | 0 / 3 / 7 | 0 / 1 / 13 |
| `npcs_T1` | 43 / 51 | 0 / 2 / 5 | 0 / 2 / 9 | 0 / 3 / 7 | 0 / 1 / 13 |

### C3 / C4 / C6 / C7 Job Diagnostics, Recovery Jump & Periodic Local Starvation Certificates
| Exp | Case | Tool | Target | Summary | Cycle Dur / Transitions | Completing Branch | Engine / Wall (ms) |
|---|---|---|---|---|---|---|---|
| C3_susp | `C3_01_deadline_met_susp_violated` | `ptpn` | L | wcrt=6<=7, Wmax=2.0, raw_clock_ub=None, verdict=violated | - | - | 1.62 / 38.49 |
| C3_susp | `C3_04_zero_duration_merge` | `ptpn` | L | wcrt=6<=7, Wmax=2.0, raw_clock_ub=1.0, verdict=violated | - | - | 2.99 / 40.01 |
| C3_clocks | `W2_hw` | `ptpn` | ALL | 2|T|=10, |T1|+2|T2|=8, kept_peak_dim=5, dyn_peak_active=3 | - | - | 0.3285 / 42.26 |
| C3_clocks | `S_Bench_a` | `ptpn` | ALL | 2|T|=16, |T1|+2|T2|=14, kept_peak_dim=7, dyn_peak_active=5 | - | - | 0.3877 / 214.59 |
| C4_decomp | `W2_hw` | `ptpn` | F | Q=6.0, C=10.0, S=3.0, R_disp=13.0, WCRT=19.0 | - | - | 1.87 / 40.95 |
| C4_decomp | `S_Bench_a` | `ptpn` | F | Q=2.0, C=3.0, S=0.0, R_disp=3.0, WCRT=5.0 | - | - | 7.41 / 48.37 |
| C4_decomp | `S_Bench_a` | `ptpn` | C | Q=0.0, C=8.0, S=0.0, R_disp=8.0, WCRT=8.0 | - | - | 7.34 / 48.29 |
| C4_recovery | `C4_hw_abf_x2_delta=0.0` | `ptpn` | F | delta=0.0, WCRT=19.0, rec_time=0.0, true_resum=1 | - | - | 2.03 / 34.51 |
| C4_recovery | `C4_hw_abf_x2_delta=0.5` | `ptpn` | F | delta=0.5, WCRT=19.5, rec_time=0.5, true_resum=1 | - | - | 1.93 / 40.38 |
| C4_recovery | `C4_hw_abf_x2_delta=1.0` | `ptpn` | F | delta=1.0, WCRT=20.0, rec_time=1.0, true_resum=1 | - | - | 2.02 / 33.32 |
| C4_recovery | `C4_boundary_x2_delta=0.0` | `ptpn` | L | delta=0.0, WCRT=5.0, rec_time=0.0, true_resum=1 | - | - | 2.21 / 37.56 |
| C4_recovery | `C4_boundary_x2_delta=0.5` | `ptpn` | L | delta=0.5, WCRT=5.5, rec_time=0.5, true_resum=1 | - | - | 3.2 / 286.76 |
| C4_recovery | `C4_boundary_x2_delta=1.0` | `ptpn` | L | delta=1.0, WCRT=8.0, rec_time=2.0, true_resum=2 | - | - | 2.33 / 46.21 |
| C6 | `e5_starvation_positive` | `ptpn_scc_lp` | L | raw_dbm=[4,None], cand_scc=1, local_dl=True, cycle_dur=2.0, cyc=H_exec -> H_fire, comp_branch=none | 2.0 (H_exec -> H_fire) | none | 1.93 / 41.1 |
| C6 | `e5_starvation_positive` | `tina_global_dl` | L | global_dead_classes=0 (false_negative_starvation_missed) | - | - | 46.91 / 46.91 |
| C6 | `e5_starvation_positive` | `romeo_global_dl` | L | no_global_deadlock (global progress via H; AF_L_done=false) | - | - | 18.65 / 18.65 |
| C6 | `e5_starvation_positive` | `uppaal_global_dl` | L | A[]_not_deadlock=True (false_negative_starvation_missed) | - | - | 66.25 / 66.25 |
| C7 | `e5_separated_lb_vs_starvation` | `ptpn_scc_lp` | L | raw_dbm=[2,None], cand_scc=1, local_dl=True, cycle_dur=2.0, cyc=H_exec -> H_fire, comp_branch=[2.0, 4.0] | 2.0 (H_exec -> H_fire) | [2.0, 4.0] | 3.61 / 39.05 |
| C7 | `e5_separated_lb_vs_starvation` | `tina_global_dl` | L | global_dead_classes=0 (false_negative_starvation_missed) | - | - | 47.9 / 47.9 |
| C7 | `e5_separated_lb_vs_starvation` | `romeo_global_dl` | L | no_global_deadlock (global progress via H; AF_L_done=false) | - | - | 20.68 / 20.68 |
| C7 | `e5_separated_lb_vs_starvation` | `uppaal_global_dl` | L | A[]_not_deadlock=True (false_negative_starvation_missed) | - | - | 137.92 / 137.92 |

## Table IV (E3): Huawei 6-Task Multi-Dimensional Variants (`P1`–`P6`, `S1`–`S6`, `T1`–`T10`)

### `P1`–`P6` & `S1`–`S6`: Stage Decomposition & Calibrated Cross-Tool Bounds
| Variant | `F` (`Q_max`, `R_disp`, `Raw-DBM`, `Path-LP`) | `C` (`Q_max`, `R_disp`, `Raw-DBM`, `Path-LP`) | PToPNer (`F`, `C`) | TINA `-S` (`F`, `C`) | Roméo (`F`, `C`) | UPPAAL (`F`, `C`) | Notes |
|---|---|---|---|---|---|---|---|
| P1 (initial) | Q=5, R_d=[3, 3], DBM=[3, 8], LP=[3, 8] | Q=0, R_d=[8, 8], DBM=[8, 8], LP=[8, 8] | [8, 8] / [8, 8] | [3, 8] / [8, 8] | [3, 8] / [8, 8] | [3, 8] / [8, 8] | - |
| P2 (no-period) | Q=5, R_d=[3, 3], DBM=[8, 8], LP=[8, 8] | Q=0, R_d=[8, 8], DBM=[8, 8], LP=[8, 8] | [8, 8] / [8, 8] | [8, 8] / [8, 8] | [8, 8] / [8, 8] | [8, 8] / [8, 8] | - |
| P3 (same-priority) | Q=5, R_d=[3, 3], DBM=[3, 8], LP=[3, 8] | Q=23, R_d=[8, 8], DBM=[8, 31], LP=[8, 31] | [8, 8] / [31, 31] | [3, 3] / [8, 8] | [3, 3] / [8, 8] | [3, 8] / [8, 8] | swtpn_no_core_place_allows_equal_prio_parallelism |
| P4 (same-core) | Q=, R_d=[3, inf], DBM=[39, inf], LP=[39, inf] | Q=0, R_d=[8, 8], DBM=[8, 8], LP=[8, 8] | `timeout` / `timeout` | `marking_overflow` / `marking_overflow` | [inf, inf] / [8, 8] | [39, 39] / [8, 8] | non_completion_certified; tina_marking_overflow:F_ready |
| P5 (single-core-same-priority) | Q=, R_d=[3, inf], DBM=[3, inf], LP=[3, inf] | Q=434, R_d=[8, 8], DBM=[8, 442], LP=[8, 442] | `timeout` / `timeout` | [3, 3] / [8, 8] | [3, 3] / [8, 8] | [39, 47] / [8, 8] | non_completion_certified; swtpn_no_core_place_allows_equal_prio_parallelism |
| P6 (single-core-diff-priority) | Q=686, R_d=[3, 3], DBM=[39, 689], LP=[39, 689] | Q=36, R_d=[8, 44], DBM=[8, 44], LP=[8, 44] | `timeout` / `timeout` | `marking_overflow` / `marking_overflow` | [39, 689] / [8, 44] | [39, 39] / [8, 44] | tina_marking_overflow:F_ready |
| S1 (a) | Q=2, R_d=[3, 3], DBM=[3, 5], LP=[3, 5] | Q=0, R_d=[8, 8], DBM=[8, 12], LP=[8, 8] | N/A | [3, 5] / [8, 8] | [3, 5] / [8, 8] | [3, 5] / [8, 8] | - |
| S2 (b) | Q=8, R_d=[3, 3], DBM=[3, 11], LP=[3, 11] | Q=0, R_d=[8, 8], DBM=[8, 12], LP=[8, 8] | N/A | [3, 11] / [8, 8] | [3, 11] / [8, 8] | [3, 11] / [8, 8] | - |
| S3 (c) | Q=5, R_d=[3, 3], DBM=[3, 8], LP=[3, 8] | Q=0, R_d=[7, 9], DBM=[7, 11], LP=[7, 9] | N/A | [3, 8] / [7, 9] | [3, 8] / [7, 9] | [3, 8] / [7, 9] | - |
| S4 (d) | Q=6, R_d=[3, 3], DBM=[3, 9], LP=[3, 9] | Q=0, R_d=[8, 8], DBM=[8, 9], LP=[8, 8] | N/A | [3, 9] / [8, 8] | [3, 9] / [8, 8] | [3, 9] / [8, 8] | - |
| S5 (e) | Q=5, R_d=[3, 3], DBM=[3, 8], LP=[3, 8] | Q=0, R_d=[8, 8], DBM=[8, 22], LP=[8, 8] | N/A | [3, 8] / [8, 8] | [3, 8] / [8, 8] | [3, 8] / [8, 8] | - |
| S6 (f) | Q=5, R_d=[10, 12], DBM=[10, 17], LP=[10, 17] | Q=0, R_d=[8, 8], DBM=[8, 8], LP=[8, 8] | N/A | [10, 17] / [8, 8] | [10, 17] / [8, 8] | [10, 17] / [8, 8] | - |

### `T1`–`T10`: 700x Period Scaling (`D.period`: 100 to 70,000)
| Variant | `D.period` | P-TPN (Cls / SCG ms / RSS KiB) | PToPNer `F` (Cls / Wall ms / RSS KiB / Status) | Roméo (Cls / Wall ms / `F`, `C`) | TINA `-S` (Cls / Eng ms / Wall ms / `F`, `C`) | UPPAAL (States / Wall ms / `F`, `C`) |
|---|---:|---|---|---|---|---|
| T1 | d-100 | 12 / 0.3194 / 10240 | 32 / 652.41 / 1738752 / `ok` | 20 / 35.76 / [8, 8], [8, 8] | 12 / 0.0 / 83.52 / [8, 8], [8, 8] | 18 / 62.54 / [8, 8], [8, 8] |
| T2 | d-500 | 28 / 0.3623 / 10500 | 72 / 786.26 / 1738752 / `ok` | 51 / 20.79 / [8, 8], [8, 8] | 28 / 1.0 / 96.13 / [8, 8], [8, 8] | 48 / 75.53 / [8, 8], [8, 8] |
| T3 | d-1000 | 48 / 0.4007 / 10756 | 122 / 578.69 / 1738752 / `ok` | 91 / 46.38 / [8, 8], [8, 8] | 48 / 1.0 / 143.19 / [8, 8], [8, 8] | 88 / 74.87 / [8, 8], [8, 8] |
| T4 | d-2000 | 88 / 0.4755 / 11524 | 222 / 889.63 / 1738752 / `ok` | 171 / 26.78 / [8, 8], [8, 8] | 88 / 1.0 / 52.05 / [8, 8], [8, 8] | 168 / 63.78 / [8, 8], [8, 8] |
| T5 | d-3000 | 128 / 0.4842 / 11776 | 322 / 827.41 / 1738496 / `ok` | 251 / 69.9 / [8, 8], [8, 8] | 128 / 2.0 / 186.19 / [8, 8], [8, 8] | 248 / 69.74 / [8, 8], [8, 8] |
| T6 | d-4000 | 168 / 0.5605 / 12764 | 422 / 887.87 / 1739008 / `ok` | 331 / 96.64 / [8, 8], [8, 8] | 168 / 2.0 / 149.62 / [8, 8], [8, 8] | 328 / 80.4 / [8, 8], [8, 8] |
| T7 | d-10000 | 408 / 0.9173 / 25292 | 1022 / 825.55 / 1739264 / `ok` | 811 / 110.73 / [8, 8], [8, 8] | 408 / 6.0 / 320.81 / [8, 8], [8, 8] | 808 / 81.19 / [8, 8], [8, 8] |
| T8 | d-30000 | 1208 / 1.8511 / 10756 | 3022 / 5849.25 / 1741568 / `ok` | 2411 / 570.85 / [8, 8], [8, 8] | 1208 / 10.0 / 50.76 / [8, 8], [8, 8] | 2408 / 156.74 / [8, 8], [8, 8] |
| T9 | d-50000 | 2008 / 2.8448 / 11012 | 5022 / 27061.78 / 1743360 / `ok` | 4011 / 1212.36 / [8, 8], [8, 8] | 2008 / 16.0 / 76.94 / [8, 8], [8, 8] | 4008 / 119.25 / [8, 8], [8, 8] |
| T10 | d-70000 | 2808 / 3.9848 / 11520 | - / 45068.33 / 0 / `timeout` | 5611 / 2178.86 / [8, 8], [8, 8] | 2808 / 21.0 / 72.81 / [8, 8], [8, 8] | 5608 / 188.38 / [8, 8], [8, 8] |

## Table V (E4): Multicore Locked DAG Scalability (`L1`–`L11`), External Cutoff & Large-Scale Jitter Ablation

### Part A: P-TPN Full Scalability & Target-Task LP Ablation (`L1`–`L11`)
| ID | Model | Clocks (Formal->Active) | Cls / Edges | SCG (B) | RSS (KiB) | SCG (ms) | DBM (ms) | Loc-LP (ms) | Full-LP (ms) | Bounds (`DBM`/`Loc`/`Full`) | Prefix |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---|---|
| L1 | pipeline-10t-2c | 31 -> 3 | 20 / 22 | 18344 | 10504 | 0.33 | 0.0004 | 0.0801 | 0.3884 | 2 / 2 / 2 | `verified` |
| L2 | pipeline-20t-4c | 51 -> 5 | 99 / 131 | 92296 | 11020 | 0.58 | 0.001 | 0.0849 | 0.5181 | 2 / 2 / 2 | `verified` |
| L3 | pipeline-30t-6c | 72 -> 8 | 410 / 613 | 311508 | 12304 | 1.88 | 0.0013 | 0.0871 | 0.7291 | 2 / 2 / 2 | `verified` |
| L4 | pipeline-40t-8c | 102 -> 10 | 588 / 1033 | 649348 | 13596 | 3.06 | 0.0009 | 0.0736 | 0.6878 | 2 / 2 / 2 | `verified` |
| L5 | pipeline-40t-8c-5l | 132 -> 10 | 426 / 815 | 870676 | 14612 | 3.52 | 0.0009 | 0.0723 | 0.8674 | 2 / 2 / 2 | `verified` |
| L6 | pipeline-50t-10c | 122 -> 12 | 953 / 1803 | 1091388 | 14876 | 6.14 | 0.0011 | 0.0748 | 0.9174 | 2 / 2 / 2 | `verified` |
| L7 | pipeline-60t-12c | 152 -> 14 | 1409 / 3152 | 2149660 | 17192 | 12.9 | 0.0018 | 0.087 | 1.4091 | 2 / 2 / 2 | `verified` |
| L8 | pipeline-70t-14c | 173 -> 17 | 2621 / 6652 | 4709900 | 20408 | 34.95 | 0.0024 | 0.084 | 2.4907 | 2 / 2 / 2 | `verified` |
| L9 | pipeline-80t-16c | 203 -> 19 | 5145 / 17048 | 12602828 | 30532 | 106.19 | 0.0033 | 0.1008 | 2.8601 | 2 / 2 / 2 | `verified` |
| L10 | pipeline-90t-18c | 223 -> 21 | 6001 / 19995 | 16036200 | 34776 | 148.6 | 0.0045 | 0.1219 | 3.4686 | 2 / 2 / 2 | `verified` |
| L11 | pipeline-100t-20c | 253 -> 23 | 15442 / 70882 | 60044336 | 91152 | 697.2 | 0.0083 | 0.1226 | 6.958 | 2 / 2 / 2 | `verified` |

### Part B: Complete `L1`–`L11` External Tool Scalability Cutoff (`TIMEOUT=300s`, `MEMLIMIT=12GB`)
| ID | Scale | PToPNer | TINA `-S` (Cls / Wall ms / Status) | TINA `-W` (Cls / Wall ms / Status) | Roméo SwTPN (Cls / Wall ms / RSS KiB / Status) | UPPAAL SWTA (States / Wall ms / RSS KiB / Status) |
|---|---|---|---|---|---|---|
| L1 | pipeline-10t-2c | `max_places_exceeded` (places=34 > max_places=30) | 21 / 50.83 / `ok` | 21 / 49.09 / `ok` | 39 / 22.17 / 6912 / `ok` | 36 / 126.35 / 19872 / `ok` bound=[2,2] |
| L2 | pipeline-20t-4c | `max_places_exceeded` (places=66 > max_places=30) | 142 / 46.13 / `marking_overflow` | 142 / 50.16 / `marking_overflow` | 80 / 22.87 / 7424 / `ok` | 80 / 74.21 / 20572 / `ok` bound=[2,2] |
| L3 | pipeline-30t-6c | `max_places_exceeded` (places=99 > max_places=30) | 566 / 309.39 / `marking_overflow` | 566 / 63.91 / `marking_overflow` | 245 / 57.92 / 8960 / `ok` | 210 / 73.85 / 21680 / `ok` bound=[2,2] |
| L4 | pipeline-40t-8c | `max_places_exceeded` (places=132 > max_places=30) | 765 / 87.4 / `marking_overflow` | 765 / 69.29 / `marking_overflow` | 321 / 91.07 / 9984 / `ok` | 321 / 86.55 / 23140 / `ok` bound=[2,2] |
| L5 | pipeline-40t-8c-5l | `max_places_exceeded` (places=135 > max_places=30) | 570 / 185.79 / `marking_overflow` | 570 / 189.48 / `marking_overflow` | 215 / 64.19 / 9216 / `ok` | 376 / 92.63 / 23676 / `ok` bound=[2,2] |
| L6 | pipeline-50t-10c | `max_places_exceeded` (places=164 > max_places=30) | 1138 / 151.28 / `marking_overflow` | 1138 / 92.97 / `marking_overflow` | 467 / 141.68 / 12288 / `ok` | 450 / 104.62 / 25444 / `ok` bound=[2,2] |
| L7 | pipeline-60t-12c | `max_places_exceeded` (places=197 > max_places=30) | 1641 / 207.61 / `marking_overflow` | 1641 / 151.08 / `marking_overflow` | 552 / 203.38 / 14080 / `ok` | 719 / 225.88 / 27972 / `ok` bound=[2,2] |
| L8 | pipeline-70t-14c | `max_places_exceeded` (places=230 > max_places=30) | 3402 / 570.85 / `marking_overflow` | 3402 / 409.77 / `marking_overflow` | 849 / 442.58 / 19456 / `ok` | 1307 / 242.38 / 31892 / `ok` bound=[2,2] |
| L9 | pipeline-80t-16c | `max_places_exceeded` (places=263 > max_places=30) | 6220 / 1388.23 / `marking_overflow` | 6220 / 968.08 / `marking_overflow` | 931 / 523.08 / 22152 / `ok` | 2907 / 575.05 / 35748 / `ok` bound=[2,2] |
| L10 | pipeline-90t-18c | `max_places_exceeded` (places=295 > max_places=30) | 7387 / 1896.06 / `marking_overflow` | 7387 / 1149.62 / `marking_overflow` | 1004 / 656.05 / 24576 / `ok` | 3344 / 808.43 / 39112 / `ok` bound=[2,2] |
| L11 | pipeline-100t-20c | `max_places_exceeded` (places=328 > max_places=30) | 19313 / 7840.45 / `marking_overflow` | 19313 / 4865.63 / `marking_overflow` | 1067 / 830.32 / 27704 / `ok` | 10902 / 3615.85 / 45760 / `ok` bound=[2,2] |

### Part C: Large-Scale Multicore Jitter Precision Ablation (`LJ1` 20T/4C -> `LJ5` 100T/20C)
| ID | Scale | Clocks (F->A) | SCG Cls / Edges | SCG (ms) | Raw-DBM (ms / `[min,max]`) | Loc-LP (ms / UB) | Full-LP (ms / `[min,max]` / Prefix) | UPPAAL SWTA (States / Wall ms / `[min,max]` / Status) |
|---|---|---|---:|---:|---|---|---|---|
| LJ1 | pipeline-20t-4c-jitter (20T/4C) | 54 -> 5 | 94 / 121 | 0.54 | 0.0003 / [6,15] | 0.1777 / 11 | 0.6814 / [11,11] / `verified=True` | 112 / 66.22 / [6,13] / `ok` |
| LJ2 | pipeline-40t-8c-jitter (40T/8C) | 105 -> 10 | 550 / 920 | 2.87 | 0.0005 / [6,15] | 0.4059 / 11 | 2.06 / [11,11] / `verified=True` | 415 / 86.94 / [6,13] / `ok` |
| LJ3 | pipeline-60t-12c-jitter (60T/12C) | 155 -> 14 | 1307 / 2842 | 11.95 | 0.0006 / [6,15] | 0.4934 / 11 | 3.6739 / [11,11] / `verified=True` | 802 / 188.53 / [6,13] / `ok` |
| LJ4 | pipeline-80t-16c-jitter (80T/16C) | 206 -> 19 | 4609 / 15059 | 101.18 | 0.002 / [6,15] | 0.5565 / 11 | 7.089 / [11,11] / `verified=True` | 3071 / 579.55 / [6,13] / `ok` |
| LJ5 | pipeline-100t-20c-jitter (100T/20C) | 256 -> 23 | 14362 / 66381 | 666.71 | 0.0064 / [6,15] | 0.8025 / 11 | 11.1327 / [11,11] / `verified=True` | 10962 / 3645.67 / [6,13] / `ok` |
