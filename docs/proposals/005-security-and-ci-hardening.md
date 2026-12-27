# RFC-005: Security & CI Hardening (ASan/UBSan Matrix, TDG JSON Fuzzing, Least-Privilege Workflows, Non-Root Docker)

- **Status**: Proposed
- **Areas**: `area:tests`, `area:io-cli`
- **Related Issues**: `#86`, `#87`, `#88`

---

## 1. Problem & Motivation

Several critical memory-safety, undefined-behavior, and untrusted-input DoS defects uncovered in the final audit (`#86`–`#88`)—including `INT_MIN - 1` signed overflow UB, `Net::fire()` and `lcm_ll` signed integer overflow UB, unbounded call-stack recursion (`STATUS_STACK_OVERFLOW`), and tiny-JSON amplification DoS—are invisible to a single uninstrumented Release CI job. Additionally:

1. `.github/workflows/ci.yml` runs only a plain Release build, omits an explicit `permissions:` block (inheriting repository default token permissions), and pins actions by mutable tag (`actions/checkout@v4`).
2. `Dockerfile` runs the `runtime` container image as `root` with no `USER` directive.
3. `CMakeLists.txt:73-75` passes `/arch:AVX2` unconditionally on MSVC regardless of target CPU architecture, breaking Windows ARM64 builds unless `PTPN_ENABLE_AVX2=OFF` is passed manually.

---

## 2. Proposed Architecture

### 2.1 Sanitizer & Hardened CI Matrix (`.github/workflows/ci.yml`)
- Set explicit least-privilege workflow permissions:
  ```yaml
  permissions:
    contents: read
  ```
- Pin third-party GitHub Actions (e.g., `actions/checkout`) to full 40-character commit SHAs with version comments.
- Add a dedicated `sanitize-and-test` job alongside `build-and-test`:
  - Compiles with Clang or GCC `-fsanitize=address,undefined -fno-omit-frame-pointer -O1 -g` (via a CMake preset such as `sanitize` in `CMakePresets.json`).
  - Runs full CTest suite and CLI smoke checks with:
    - `ASAN_OPTIONS=detect_leaks=1:abort_on_error=1:strict_string_checks=1`
    - `UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1`

### 2.2 Fuzzing Harness & Deterministic Security Corpus (`CMakeLists.txt`, `test/`)
- Add an opt-in CMake option `PTPN_ENABLE_FUZZING` (default `OFF`) building a Clang libFuzzer target (`ptpn_fuzz_tdg`) that exercises:
  ```cpp
  read_tdg_json_string(data, "fuzz.json", opts, &diags)
    -> validate_graph(...)
    -> lower_tdg(...)          // guarded by tight caps
    -> format_tdg_mermaid(...)
    -> format_ptpn_dot(...)
    -> StateClassExplorer::build(/*max_states=*/64)
  ```
- Commit a lightweight, deterministic security seed corpus (`test/corpus/security/`) covering:
  - Boundary integers (`INT_MIN`, `INT_MAX`, `kInfTime`, `0`, `-1`) in `num_cpus`, `cores[].id`, `period`, `deadline`, `buffer_size`, `start.tokens`, and intervals.
  - Deeply nested JSON structures, control characters (`\u0000`–`\u001f`), and Mermaid/DOT injection payloads (`%%{init:...}%%`, `|`, `<script>`, `<!--`).
  - Run the entire seed corpus inside standard CTest (fast, <1 s) so sanitizer CI continuously verifies zero crashes, zero UB, and bounded memory/CPU.

### 2.3 Container & Build Portability Hardening (`Dockerfile`, `CMakeLists.txt`)
- **`Dockerfile`**: In the `runtime` stage, create a dedicated unprivileged user/group (`useradd --create-home --shell /usr/sbin/nologin ptpn`), set ownership of `/results` to `ptpn:ptpn`, and switch to `USER ptpn` before `ENTRYPOINT`.
- **`CMakeLists.txt`**: Guard MSVC `/arch:AVX2` behind an x86_64 architecture check (`CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|x86_64|x64)$"` and not ARM64) so cross/native Windows ARM64 builds work out of the box.

---

## 3. Code Touchpoints

- `.github/workflows/ci.yml`
- `CMakeLists.txt`, `CMakePresets.json`, `test/CMakeLists.txt`
- `Dockerfile`
- `test/fuzz/fuzz_tdg.cpp` (new), `test/corpus/security/*` (new)

---

## 4. Acceptance Criteria

- [ ] CI executes both `Release` and `ASan+UBSan` jobs cleanly on push and pull requests with zero sanitizer findings.
- [ ] `.github/workflows/ci.yml` declares `permissions: { contents: read }` and uses commit-SHA-pinned actions.
- [ ] Security seed corpus runs cleanly under CTest + ASan/UBSan; `PTPN_ENABLE_FUZZING=ON` builds and runs with Clang libFuzzer.
- [ ] Docker `runtime` image runs as non-root `ptpn` user (`id -u != 0`) and passes `--probe` and `ptpn analyze` checks.
- [ ] MSVC `/arch:AVX2` is gated strictly to x86_64 targets.
