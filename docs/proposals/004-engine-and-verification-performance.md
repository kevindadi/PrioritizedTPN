# RFC-004: Engine & Verification Performance Optimization (Zero-Copy SCG, Sparse LP Graph, Antichains, ARM NEON, Thread-Safe Rules)

- **Status**: Proposed
- **Areas**: `area:engine-dbm`, `area:verification-lp`, `area:schedulers-locks`
- **Related Issues**: `#86`

---

## 1. Problem & Motivation

Our code-wide audit identified six concrete CPU, memory, and concurrency bottlenecks that limit scalability on 100k+-state SCGs, long end-to-end chains, and ARM64 platforms:

1. **Hot-Loop Copy & Allocation Pressure (`src/engine/explorer.cpp`, `zone_graph.cpp`, `arena.{h,cpp}`)**:
   - `expand_vertex()` calls `graph_.vertex(u)` on every popped state, copying 10+ `std::vector` fields into a temporary `StateClass`.
   - `time_elapse()` and `fire_all()` repeatedly allocate and copy DBM matrices (`prepared`, `fired`, `successor`).
   - `DiscreteLayout` stores full copies of `marking` and `priority_enabled` despite `DiscreteLayoutTable` already interning them in `markings_` and `active_sets_`.
2. **Memory Amplification in Prefix Search & Window-LP (`src/verify/metrics.cpp`, `metrics_timing.cpp`, `#86`)**:
   - `find_simple_prefixes()` deep-copies the full `std::vector<ScgPathStep>` (up to 1024 elements) on every A* `priority_queue` push.
   - `evaluate_window_lp()` pre-allocates dense `total_states = num_vertices * num_modes` (`num_modes = 3 * k` for chains) vectors of vectors (>2.5 GB on 500k states x 20-task chain) before BFS discovers the reachable subset.
3. **Quadratic Linear Scans (`explorer.cpp`, `graph.cpp`, `edf_fifo_llf.cpp`)**:
   - `find_match()` (under subsumption modes) and `response_dominated()` linearly scan every vertex in `vertices_by_layout_[lid]` in $O(|V_{\text{lid}}| \cdot n^2)$ without pruning dominated zones or using unary-bound pre-filters.
   - `Graph::core_spec()`, `lock_kind_of()`, `lock_capacity_of()`, `lock_disables_irq()`, and `period_of()` linearly scan vectors on every query, and `effective_used_locks` / `effective_has_suspend_segments` / `effective_compute_segment_count` copy and FMA-scale segment vectors unnecessarily.
   - `EdfRule`, `FifoRule`, and `LlfRule` rebuild `probe_ordinal` via $O(N^2)$ string comparisons on every state expansion (`edf_fifo_llf.cpp:372-386, 578-591, 809-823`).
4. **ARM NEON Vectorization Gap (`src/engine/dbm/dbm_simd.h:150-165`)**:
   - AVX2 vectorizes `ik == 0`, `ik > 0`, and `ik < 0`, whereas ARM NEON vectorizes only `ik == 0` and falls back to scalar for all `ik != 0`.
5. **Redundant Cone Work & Missing Cone Lock Metrics (`src/verify/workflows.cpp`)**:
   - `run_cone_mode` and `run_screen_mode` forward global `check_max_suspension` and `ablate_target_task` into every task's cone (causing $O(N^2)$ redundant LP work) and leave `merged.locks` unpopulated.
6. **Unsynchronized `mutable` Rule Caches (`src/engine/semantics.h`, `passes/ext_schedulers/pip_pcp_srp.h`, `#86`)**:
   - `ISchedulerRule::ensure_admission_index`, `PipRule`, and `PcpRule` mutate `mutable` cache fields inside `const` methods, preventing thread-safe concurrent queries and future parallel SCG exploration.

---

## 2. Proposed Architecture

### 2.1 Zero-Copy SCG Expansion & Compact `DiscreteLayout`
- Store `marking_id` and `marking_active_id` views in `DiscreteLayout` (referencing `DiscreteLayoutTable::markings_[id]` / `active_sets_[id]`) instead of duplicating both vectors per layout.
- Refactor `expand_vertex()` to operate directly on `const DiscreteLayout&` + `graph_.zone_data(u)` and thread-local reusable DBM scratch buffers (`time_elapse_into`, `fire_all_into`).

### 2.2 Sparse Product Graph & Parent-Pointer Prefix Arena
- **`find_simple_prefixes()` (`src/verify/metrics.cpp`)**: Store search nodes in an append-only `std::vector<ParentStepNode>` (`{parent_idx, ScgPathStep}`) and push lightweight `(cost, depth, node_idx)` tuples into the A* heap—reducing per-push memory from ~24 KB to 24 bytes (~1000x reduction).
- **`evaluate_window_lp()` (`src/verify/metrics_timing.cpp`)**: Run forward BFS first using an `ankerl::unordered_dense::map<std::uint64_t, std::size_t>` assigning compact IDs `0..R-1` to reachable `(v, mode)` states, then size `adj`, `rev_adj`, Tarjan, and DP tables strictly to `R`.
- **Direct `SCVertex` Indexing (`src/verify/metrics.cpp`)**: Index `out_edges_`, `discrete_of_`, and `ScgPathStep` directly by dense `SCVertex` (eliminating `scvertex_of_` indirection and sparse-ID null-dereference hazards).
- **Scoped Cone Work (`src/verify/workflows.cpp`)**: Pass `ablate_target_task` and `suspension_focus_task` only to the matching task's cone, and aggregate `cone_report.locks` across cones.

### 2.3 Maximal-Zone Antichain Subsumption (`src/engine/explorer.cpp`)
- In `UpperBound` / `MaxLowerBound` / `Intersection` modes, store a compact unary-bound fingerprint (e.g., max upper bound / min lower bound summary) alongside each layout bucket entry for O(1) rejection before calling `zone_included_in()`.
- Optionally evict existing bucket entries strictly subsumed by a newly inserted larger zone (maintaining a maximal-zone antichain per `layout_id`).

### 2.4 Indexed `tdg::Graph` & Cached Scheduler Ordinals
- Maintain lazy or eagerly-updated index maps for `cores`, `resources`, and `periodic_bindings` inside `tdg::Graph` (`O(1)` lookup; `O(|cores|)` `effective_allowed_cores`).
- Split `raw_segments_for_core()` / `raw_time_for_core()` (returning `const std::vector<...>*` without copying or FMA scaling) for structural metadata queries (`effective_used_locks`, `effective_has_suspend_segments`, `effective_compute_segment_count`).
- Precompute and cache transition/task -> `probe_ordinal` lookup tables in `EdfRule`, `FifoRule`, and `LlfRule`.

### 2.5 Full ARM NEON `relax_row` Vectorization (`src/engine/dbm/dbm_simd.h`)
- Implement `ik > 0` (`vqaddq_s32` / overflow-to-`INF_TIME` blend via `vcgtq_s32` + `vbslq_s32`) and `ik < 0` (`INF_TIME` preservation + `INT_MIN` saturation via `vcgtq_s32` + `vbslq_s32`) matching `relax_row_scalar` bit-for-bit on all inputs.

### 2.6 Thread-Safe `ISchedulerRule` Interface
- Move `admission_task_` and PIP/PCP dynamic-state caches out of `mutable` rule members into immutable construction-time tables (built once from `(Net, probes)`) or caller-owned `PolicyScratch` passed via `PolicyContext`.

---

## 3. Code Touchpoints

- `src/engine/{arena.*,zone_graph.*,explorer.{h,cpp},semantics.{h,cpp},dbm/dbm_simd.h}`
- `src/verify/{metrics.{h,cpp},metrics_timing.cpp,workflows.cpp}`
- `src/model/tdg/graph.{h,cpp}`
- `src/passes/ext_schedulers/{edf_fifo_llf,pip_pcp_srp}.{h,cpp}`

---

## 4. Acceptance Criteria

- [ ] All CTest unit tests and benchmark verification gates pass with zero semantic changes.
- [ ] `benchmarks/scalability` (`pipelines`, `topology`, `time_scale`) and `benchmarks/hw_mutations` show measurable reductions in wall-clock time and peak RSS.
- [ ] ARM NEON `relax_row` passes exhaustive boundary parity tests against `relax_row_scalar` (including `INT_MIN`, `INF_TIME`, and saturation edges).
- [ ] `ISchedulerRule`, `PipRule`, and `PcpRule` pass concurrent multi-thread stress tests cleanly under ThreadSanitizer (TSan).
