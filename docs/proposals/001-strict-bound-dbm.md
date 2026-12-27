# RFC-001: Strict-Bound Encoded DBMs (`(value << 1) | is_weak`) for Exact Dense-Time Semantics

- **Status**: Proposed
- **Areas**: `area:engine-dbm`, `area:verification-lp`, `formal-semantics`
- **Related Issues**: `#82`, `#83`

---

## 1. Problem & Motivation

`ptpn::engine::DBM` currently represents difference constraints as plain signed 32-bit integers encoding non-strict inequalities $x_i - x_j \le c$ (`src/engine/dbm/dbm.h`, `src/engine/dbm/dbm_internal.h`). As documented in `src/model/ptpn/interval.h` and `src/engine/dbm/dbm.h`, the lack of a strictness bit (`<` vs `<=`) is the shared architectural root cause of five limitations:

1. **Open Firing Intervals (`src/model/ptpn/interval.h`)**: Open endpoints `(e, l)`, `[e, l)`, and `(e, l]` must be contracted to `[e + 1, l - 1]`, under-approximating dense-time $\mathbb{R}_{\ge 0}$ semantics and forcing fail-closed rejection in `src/verify/workflows.cpp` (and previously missed in `src/verify/allocation.cpp`, `#82`).
2. **Non-Monotone Zone Subsumption (`src/engine/explorer.cpp`, `#83`)**: `force_completed_transitions()` and CRPD `at_exact_completion` currently trigger only on point zones $\min(h_u) = \max(h_u) = \text{latest}(u)$ because closed DBMs cannot split a mixed zone into the exact completion facet $\{h_u = \text{latest}(u)\}$ versus the strict interior $\{h_u < \text{latest}(u)\}$.
3. **Mixed-Zone CRPD & `TieMode::Fifo` Over-Approximation (`src/engine/semantics.cpp`, `src/engine/explorer.cpp`)**: Positive-progress sub-branches ($h_u > 0$) cannot tighten $0 - h_u < 0$ directly on the branch DBM and fall back to closed $[0, \max h_u]$.
4. **`Extra_M` Boundary Approximation (`src/engine/dbm/dbm_relations.cpp`)**: Behrmann-Bouyer-Larsen strict lower bounds $(-k, <)$ are approximated as $\le -(k + 1)$, which cannot represent dense-time open strips $k < x_j - x_i < k + 1$.
5. **32-Bit Saturation Ceiling (`~10^9`)**: Finite bounds above $10^9$ risk saturation during pairwise addition; upgrading to 64-bit packed entries raises the safe finite ceiling well beyond $10^{15}$ without sacrificing single-instruction comparisons.

---

## 2. Proposed Architecture

### 2.1 Bound Representation (`src/engine/dbm/clock_state.h`, `dbm_internal.h`)

Adopt the canonical UPPAAL-style encoded bound representation:

```cpp
// Encoded bound representing (value, is_weak):
//   bit 0 == 1 => non-strict (<= value)
//   bit 0 == 0 => strict     (<  value)
// Ordering: (v, <) < (v, <=) < (v + 1, <) maps directly to signed integer `<`.
using RawBound = std::int64_t; // or int32_t with checked range; int64_t eliminates ~10^9 saturation
inline constexpr RawBound kRawInf = std::numeric_limits<RawBound>::max();
inline constexpr RawBound kRawZeroWeak = 1; // (0, <=)
```

Algebraic rules on encoded bounds:
- **Order & Min**: Standard signed integer comparison (`a < b`, `std::min(a, b)`).
- **Addition**: $(c_1, w_1) + (c_2, w_2) = (c_1 + c_2, w_1 \land w_2)$. On raw encodings:
  $$\text{raw\_add}(a, b) = (a - (a \& 1)) + (b - (b \& 1)) + (a \& b \& 1) = a + b - ((a \lor b) \& 1)$$
  with absorbing `kRawInf` and overflow/underflow saturation.
- **Emptiness Witness**: Negative cycle detection checks `D[i, i] < kRawZeroWeak` (covering both `< 0` and `<= -1`).

### 2.2 SIMD Kernels (`src/engine/dbm/dbm_simd.h`)

Update `relax_row_scalar`, AVX2 (`_mm256_add_epi64` / `_mm256_min_epi64` or AVX2 32-bit lane comparison emulation / 64-bit blend), and ARM NEON kernels so encoded addition and strictness propagation stay branchless and bit-exact with scalar.

### 2.3 DBM Operations (`src/engine/dbm/dbm*.cpp`)

- **`minimize()` / `tighten()`**: Enforce `D[d, d] == kRawZeroWeak` on canonical non-empty zones and detect strict-zero negative cycles `D[d, d] < kRawZeroWeak`.
- **`restrict_clock()`**: Accept explicit `(alpha, left_open, beta, right_open)` bounds.
- **`extrapolate(k)`**: Implement exact Behrmann-Bouyer-Larsen `Extra_M`:
  - `bound > (k, <=)` $\to$ `kRawInf`
  - `bound < (-k, <)` $\to$ `(-k, <)`
  preserving frozen stopwatches and dense-time region equivalence.
- **Serialization & Formatting**: Extend `MinimalConstraint` with `bool strict`, and render `<` vs `<=` in `DBM::to_string()` and `src/io/dot_writers.cpp`.

### 2.4 Engine & Verifier Integration

1. **Native Open Intervals**: Remove integer endpoint contraction in `TimeInterval` DBM guards and lift the fail-closed open-interval block in `workflows.cpp` and `allocation.cpp`.
2. **Monotone Facet Splitting (`explorer.cpp`, `semantics.cpp`)**:
   - Split mixed completion boundaries into exact `{h_u == latest(u)}` (urgent completion) vs `{h_u < latest(u)}` (suspended interior), restoring $Z_1 \subseteq Z_2 \implies \text{Post}(Z_1) \subseteq \text{Post}(Z_2)$ for `UpperBound` / `MaxLowerBound` / `Intersection`.
   - Attach strict `h_u > 0` (`D[0, h_u] = (0, <)`) to CRPD positive-progress and `TieMode::Fifo` `PossiblyAdmitted` branches.
3. **Path-LP Strict Inequalities (`src/verify/path_witness_lp.cpp`)**:
   - Represent strict path constraints $a^\top x < b$ via an auxiliary margin variable $\epsilon \ge 0$ (`a^T x + eps <= b`, certifying feasibility iff $\max \epsilon > \epsilon_{\text{tol}}$) while keeping supremum WCRT/infimum BCRT exact.

---

## 3. Code Touchpoints

- `src/engine/dbm/clock_state.h`, `dbm_internal.h`, `dbm_simd.h`, `dbm.h`, `dbm.cpp`, `dbm_clocks.cpp`, `dbm_relations.cpp`
- `src/engine/arena.h`, `arena.cpp`, `zone_graph.h`, `zone_graph.cpp`
- `src/model/ptpn/interval.h`, `interval.cpp`
- `src/engine/explorer.cpp`, `semantics.cpp`
- `src/verify/path_witness_lp.cpp`, `workflows.cpp`, `allocation.cpp`
- `src/io/dot_writers.cpp`

---

## 4. Risks & Mitigations

- **Memory Footprint (`int64_t` vs `int32_t`)**: Switching DBM entries from `int32_t` to `int64_t` doubles `ZoneArena` slab bytes. Mitigate by (a) pairing with RFC-004's zero-copy expansion and antichain pruning, or (b) benchmarking `int32_t` packed bounds (31-bit signed range `[-10^9, 10^9]`) vs `int64_t` packed bounds on `benchmarks/scalability`.
- **LP Tolerance at Strict Facets**: Open-interval supremum WCRT can be approached arbitrarily closely without being attained; `MetricsReport` should distinguish attained vs supremum bounds when strict inequalities are active.

---

## 5. Acceptance Criteria

- [ ] Encoded `(value, is_weak)` DBM passes all existing unit tests with bit-exact SIMD vs scalar parity.
- [ ] Open-interval nets `(e, l)`, `[e, l)`, `(e, l]` verify soundly under dense-time semantics in both `analyze` and `allocate`.
- [ ] `extrapolate(k)` satisfies exact Behrmann-Bouyer-Larsen `Extra_M` invariants (including dense-time open strips and frozen stopwatches).
- [ ] Subsumption modes (`UpperBound`, `MaxLowerBound`, `Intersection`) satisfy monotonicity across completion-boundary and CRPD splits.
- [ ] Performance and memory impact benchmarked on `benchmarks/scalability` and `benchmarks/hw_mutations`.
