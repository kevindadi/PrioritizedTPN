# RFC-006: Streaming Atomic Exporters, Zero-Roundtrip Diagnostics JSON & Total Machine-Readable CLI Errors

- **Status**: Proposed
- **Areas**: `area:io-cli`
- **Related Issues**: `#87`, `#88`

---

## 1. Problem & Motivation

Audit of `src/common/diagnostics.*`, `src/common/platform.*`, `src/io/`, `src/cli/main.cpp`, and `benchmarks/_common/runner.py` highlighted four structural I/O and ergonomics improvements:

1. **Redundant JSON Round-Trip in `Diagnostics` (`src/common/diagnostics.h:89`, `src/io/static_analysis_json.cpp:1824`)**: Every subcommand running with `--diagnostics` constructs an `OrderedJson`, serializes it via `.dump()` into `Diagnostics::result_json_`, and then `build_diagnostics_envelope_json()` immediately re-parses the entire payload with `OrderedJson::parse()` only to serialize it a second time.
2. **Peak Memory Doubling & Non-Atomic File Overwrites (`src/common/platform.cpp:89-97`, `src/io/dot_writers.cpp`, `static_analysis_json.cpp`, `#87`)**: `format_scg_dot()` and `format_static_analysis_json()` materialize entire multi-hundred-MB exports in a single `std::string` before calling `std::ofstream(..., std::ios::trunc)` in-place. On 100k+-state SCGs this doubles peak RSS and can leave half-written files on mid-write failure or follow symlinks unexpectedly.
3. **Incomplete Machine-Readable `--diagnostics json` Contract (`src/cli/main.cpp:119`)**: When an automated caller (CI script or LLM tool) invokes `ptpn ... --diagnostics json` with an invalid flag or malformed CLI option value, `CLI11_PARSE(app, argc, argv)` prints plain stderr text and exits with raw CLI11 status codes instead of emitting a versioned `ptpn-diagnostics` v1 JSON envelope.
4. **Brittle Regex Scraping in Benchmarks (`benchmarks/_common/runner.py:68-75`, `#88`)**: Lower-only benchmark runs extract place/transition/arc counts by regex-matching Graphviz `.dot` output, which is fragile whenever labels contain `->` or `shape=box`.

---

## 2. Proposed Architecture

### 2.1 Zero-Roundtrip `Diagnostics` Result Emission
- Avoid `dump() -> parse() -> dump()` for `Diagnostics::result_json_`:
  - **Option A (Stream-level splice)**: Keep `Diagnostics` pure C++ (zero `nlohmann/json` dependency in `ptpn_common`), validate/tag `result_json_` as canonical JSON at `set_result_json()`, and write the outer `ptpn-diagnostics` envelope directly to an `std::ostream`, splicing `"result": <raw>` without re-parsing (with indentation helper for pretty mode).
  - **Option B (Typed callback / opaque payload)**: Pass an optional `const OrderedJson*` result directly to `write_diagnostics_json(diagnostics, result, path)` in `ptpn_io`, keeping `Diagnostics::result_json_` only as a backwards-compatible fallback.

### 2.2 RAII Streaming Atomic File Writer (`src/common/platform.{h,cpp}`)
- Introduce an `AtomicFileWriter` utility:
  - Creates a unique sibling temp file in the destination directory (`<dest>.tmp.<pid>.<counter>`), refusing to overwrite via dangling symlinks and honoring special device outputs (`/dev/null`, `NUL`) when requested.
  - Exposes a buffered `std::ostream&` for direct streaming without materializing full-file strings.
  - `commit()` flushes, checks `stream.good()`, closes, and atomically replaces the target path (`MoveFileExW(..., MOVEFILE_REPLACE_EXISTING)` on Windows; `rename(2)` on POSIX). Destructor unlinks the temp file automatically if `commit()` was not called or failed.
- Implement streaming `write_scg_dot`, `write_ptpn_dot`, `write_tdg_mermaid`, `write_metrics_json`, `write_static_analysis_json`, and `write_diagnostics_json` directly on top of `AtomicFileWriter` while preserving string-returning `format_*` APIs for unit tests and library consumers.

### 2.3 Total `--diagnostics json` Handling for CLI Parse Errors (`src/cli/main.cpp`)
- Replace `CLI11_PARSE(app, argc, argv)` with explicit exception handling:
  ```cpp
  try {
      app.parse(argc, argv);
  } catch (const CLI::ParseError &e) {
      if (e.get_exit_code() == 0) { // --help / --version
          return app.exit(e);
      }
      // Pre-scan argv for `--diagnostics json` / `--diagnostics-file PATH`
      // and emit a valid `ptpn-diagnostics` v1 envelope with `E-SYN-003` (exit code 2).
  }
  ```
- Ensures machine consumers receive structured JSON on *every* failure mode (CLI parse, JSON syntax, validation, unsupported class, analysis failure, or internal error).

### 2.4 Structured Lowering Metadata for Benchmarks (`src/io/static_analysis_json.cpp`, `benchmarks/_common/runner.py`)
- Include exact `net_places`, `net_transitions`, and `net_arcs` in `--no-analysis --diagnostics json` (`build_analysis_diagnostics_result_json`) and telemetry JSON.
- Update `benchmarks/_common/runner.py` to read structural counts directly from structured JSON output rather than regex-parsing `.dot` files.

---

## 3. Code Touchpoints

- `src/common/platform.{h,cpp}`, `src/common/diagnostics.{h,cpp}`
- `src/io/dot_writers.{h,cpp}`, `mermaid_writer.{h,cpp}`, `json_writers.{h,cpp}`, `static_analysis_json.{h,cpp}`
- `src/cli/main.cpp`
- `benchmarks/_common/runner.py`

---

## 4. Acceptance Criteria

- [ ] `write_diagnostics_json` / `format_diagnostics_json` avoid redundant `OrderedJson::parse` round-tripping.
- [ ] `AtomicFileWriter` streams directly to disk and atomically commits on Windows and Linux; failed writes never corrupt pre-existing output files.
- [ ] Streaming `write_*` outputs match `format_*` outputs byte-for-byte.
- [ ] Invalid CLI invocations with `--diagnostics json` emit a valid `ptpn-diagnostics` v1 JSON envelope with `E-SYN-003` and exit code `2`.
- [ ] `benchmarks/_common/runner.py` consumes structured JSON counts without `.dot` regex scraping.
