# PrioritizedTPN Architecture & Optimization Roadmap (RFC Proposals)

This directory contains architectural proposals (RFCs) for post-audit extensions and optimizations of **PrioritizedTPN (`ptpn`)**. These proposals are intended for design review and staged implementation after (or alongside) resolution of the semantic and security audit issues (`#81`–`#88`).

> **Scope note**: This proposal set introduces design specifications only—no runtime C++, Python, CMake, or CI implementation changes are included.

---

## Proposal Index

| RFC | Area | Title | Primary Dependencies / Related Audit Issues |
| :--- | :--- | :--- | :--- |
| [RFC-001](001-strict-bound-dbm.md) | `engine/dbm`, `model/ptpn`, `verify` | Strict-Bound Encoded DBMs (`(value << 1) \| is_weak`) for Exact Dense-Time Semantics | Unblocks full dense-time solutions for `#82`, `#83` |
| [RFC-002](002-permutation-labeled-symmetry.md) | `passes/symmetry`, `engine`, `verify` | Permutation-Labeled Symmetry Quotient Edges (`FiringEdge::sym_perm_id`) & Color-Refinement Discovery | Directly resolves architectural root cause of `#81` (symmetry) |
| [RFC-003](003-scheduling-and-resource-extensions.md) | `passes/ext_schedulers`, `lower`, `engine` | EDF+SRP Composition, Multicore MSRP/MPCP, Arbitrary-Deadline Job Queues ($D_i > P_i$), Multi-Server Jitter ($J \ge P$), Pipelined Channels, & MLLF | Builds on `#84`, `#85`; MLLF builds on RFC-001 |
| [RFC-004](004-engine-and-verification-performance.md) | `engine`, `verify`, `model/tdg`, `passes` | Zero-Copy SCG Hot Loop, Sparse Window-LP Product Graph, Antichain Subsumption, ARM NEON Vectorization, & Thread-Safe Scheduler Rules | Directly complements `#86` (memory amplification & thread safety) |
| [RFC-005](005-security-and-ci-hardening.md) | `.github`, `Dockerfile`, `CMakeLists.txt`, `test` | ASan/UBSan CI Matrix, TDG JSON Fuzzing Harness, Least-Privilege Workflows, & Non-Root Container Runtime | Guardrails preventing regressions of `#86`, `#87`, `#88` |
| [RFC-006](006-streaming-io-and-diagnostics-protocol.md) | `io`, `cli`, `common`, `benchmarks` | Zero-Roundtrip Diagnostics Envelope, Streaming Atomic Exporters, Total Machine-Readable CLI Errors, & Structured Benchmark Telemetry | Complements `#87`, `#88` |

---

## Recommended Phased Rollout

```mermaid
flowchart LR
    B["Audit Bug Fixes (#81-#88)"] --> P1["Phase 1: RFC-005 (Sanitizers & Fuzzing) + RFC-006 (Atomic/Streaming IO)"]
    B --> P2["Phase 2: RFC-004 (Engine/LP Performance & Thread Safety)"]
    P1 --> P3["Phase 3: RFC-001 (Strict-Bound DBM) + RFC-002 (Permutation-Labeled Symmetry)"]
    P2 --> P3
    P3 --> P4["Phase 4: RFC-003 (EDF+SRP, MSRP/MPCP, D_i > P_i, J >= P, MLLF)"]
```

1. **Phase 1 (Safety & Tooling Foundation)**: Land `#81`–`#88` together with **RFC-005** (ASan/UBSan CI + fuzz corpus) and **RFC-006** (streaming atomic exporters + total JSON diagnostics) so all subsequent algorithmic refactors run under continuous sanitizer and fuzz verification.
2. **Phase 2 (Scalability & Memory Architecture)**: Land **RFC-004** to reduce peak RSS and hot-loop overhead before introducing wider DBM entries or larger multi-job state spaces.
3. **Phase 3 (Exact Symbolic Core)**: Land **RFC-001** (strict `<` DBM bounds) and **RFC-002** (permutation-labeled symmetry quotients) to lift closed-integer and unlabeled-quotient soundness barriers permanently.
4. **Phase 4 (RTOS Expressiveness)**: Land **RFC-003** (EDF+SRP, MSRP/MPCP, $D_i > P_i$, $J \ge P$, pipelined delayed channels, MLLF) on top of the hardened, strict-bound engine.
