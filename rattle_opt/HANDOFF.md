# Handoff — `duckdb/duckdb` ALPRD 8-Entry Dictionary Lookup

- **Status:** `STAGED` (Draft PR opened ONLY on fork `offlineartisan/duckdb`; NOT submitted to `duckdb/duckdb`)
- **Fork Draft PR:** https://github.com/offlineartisan/duckdb/pull/1
- **PR Title:** `Replace ALPRD per-value unordered_map lookup with SIMD/SWAR dictionary scan`
- **PR Body File:** `rattle_opt/pr_body.md` (strictly linted with `untificate`: `2.95 -> 0.55` violations/100 words, `passed: true`, `next_step: stop`, 0 em-dashes/semicolons/banned words)
- **Branches & SHAs:**
  - Base (`upstream/main` / `origin/upstream-main`): `963fdefcd1046f08835a685cf7ededad2c471994`
  - Clean topic branch (`origin/perf/alprd-dict-lookup`): `b13957153ded6bbdbc24846458ce2fac3fa00870` (`3` files, `+242/-31`, zero `rattle_opt/` / `.rt` / `.antt` / Bazel leakage)
  - Proof & harness branch (`origin/rattle-opt`): committed separately on `offlineartisan/duckdb` (MIT license throughout)
- **Target Upstream Repo & Base:** `duckdb/duckdb` (`main`)

## Upstream Submission Gates (Human Action Required)

1. **`AI_POLICY.md` (Mandatory Human-in-the-Loop):**
   - *"This project requires a human in the loop who understands the work produced by AI. **Autonomous agents are not allowed to be used for contributing to this project.**"*
   - *"If you are opening a pull request, you are expected to be able to explain the proposed changes in your own words. This includes the pull request body and responses to questions."*
   - **Action:** Review https://github.com/offlineartisan/duckdb/pull/1 (`alprd.hpp`, `alprd_compress.hpp`, `alprd_dict_lookup_edge_cases.test`), review/personalize the PR description in your own words, and submit manually from your own GitHub session if satisfied.
2. **`CONTRIBUTING.md` ("Outside Contributors"):**
   - Asks outside contributors to discuss intended changes with the core team on GitHub, run CI on the fork + branch first, and avoid opening Draft PRs on `duckdb/duckdb`.
   - **Action:** Decide whether to trigger GitHub Actions CI on `offlineartisan/duckdb` (`perf/alprd-dict-lookup`) first and/or open a brief discussion before opening a non-draft PR on `duckdb/duckdb`.
3. **Effective License:** MIT (both root `LICENSE` and `src/include/duckdb/storage/compression/alprd/algorithm/LICENSE`). No copyleft restrictions.

## Proof & Verification Summary

- **Rattle Proof Verdict (`rattle-opt` branch, x86-64 Linux Rattle kernels only):**
  - `bazel test --jobs=2 --local_resources=memory=2048 ... @rattle_dsp_proofs//dsp_core:dsp_core_test //base:duckdb_alprd_base_test //opt:duckdb_alprd_opt_test` -> **3/3 PASSED (exit 0)**, `#![total]`, `proved = True`, **0 axioms**, reuses `@rattle_dsp_proofs//dsp_core` (`SortSearch`, `IntSimdLanes`, `SimdLanes`, `load_u64x4`/`store_u64x4`/`load_u32x8`), `dup_scan.py --min 2`: `0` duplicates.
  - Rattle planted-bug rejections: `2/2` refused by prover (`lookup_dict8_base` miss return mutation; `lookup_dict8_simd` active mask mutation).
  - `objdump -d` on `libduckdb_alprd_rattle.so`: `0` `ud2` traps across all exported `duckdb_alprd_*` functions.
  - Direct C++ FFI parity (`test_rattle_ffi.cpp --parity`): `0` diffs across exhaustive `9 * 65536` single-key lookups + `272` `f64`/`f32` `Compress` vectors (`cpp`, `rattle-base`, `rattle-opt`).
  - **Honesty note:** Formal proof covers the x86-64 Linux Rattle kernels in `rattle_opt/` only; the native C++ backport on `perf/alprd-dict-lookup` is NOT formally verified and is checked via tests, golden-oracle parity, and sanitizers.
- **Native Backport Verification (`perf/alprd-dict-lookup`):**
  - DuckDB fast ALPRD tests: **21/21 passed** (`0` skipped) including `test/sql/storage/compression/alprd/alprd_dict_lookup_edge_cases.test`.
  - DuckDB slow ALPRD tests: **8/8 runnable passed** (`1` skipped for `require httpfs`).
  - Frozen golden oracle (`158` `f64`+`f32` cases, `122,304` compressed bytes, `SHA256 = 5fcf96c91a7c8ff2cf996bc6ac39524b7108a1bfaf3faa52e6c169e52b18bfba`): `0` differing bytes across GCC AVX2, GCC SSE2, GCC SWAR (`DUCKDB_SMALLER_BINARY_ALL`), Clang 23 AVX2, ASan+UBSan (GCC & Clang, AVX2 & SWAR), and `zig c++` `aarch64-linux-musl` under `qemu-aarch64-static`.
  - Cross-target compile checks (`zig c++ 0.17.1`): `wasm32-wasi` PASS, big-endian `s390x-linux-musl` PASS.
  - Native planted-bug checks: `4/4` caught (`SWAR hi shift`, `SWAR tail`, `SIMD exc_mask`, `SIMD index off-by-one`).
  - Formatting: `clang-format==11.0.1 --sort-includes=0 -style=file` (`0` diffs).
  - Full gate runner: `bash rattle_opt/scripts/check.sh` -> **PASS (exit 0)**.

## Measured Speedups (`AMD Ryzen 9 7900X3D`, `taskset -c 8`, GCC 16.2.1 `-O3 -DNDEBUG -march=x86-64-v3 -mtune=generic`)

- **End-to-end DuckDB SQL (`CREATE TABLE dst AS SELECT x FROM src; CHECKPOINT;`, `SET threads=1`, `SET force_compression='alprd'`, 10M rows, 7 AB/BA rounds):**
  - `DOUBLE`, `ds=1`, `0%` exc: `150.0 -> 121.0 ms` real (**1.24x**) / `109.2 -> 78.5 ms` user (**1.39x**), `245` ALPRD segments
  - `DOUBLE`, `ds=8`, `5%` exc: `169.0 -> 141.0 ms` real (**1.20x**) / `110.0 -> 90.9 ms` user (**1.21x**), `326` ALPRD segments
  - `DOUBLE`, `ds=8`, `50%` exc: `169.0 -> 142.0 ms` real (**1.19x**) / `113.2 -> 84.6 ms` user (**1.34x**), `326` ALPRD segments
  - `FLOAT`, `ds=8`, `5%` exc: `133.0 -> 113.0 ms` real (**1.18x**) / `94.7 -> 71.9 ms` user (**1.32x**), `163` ALPRD segments
- **`AlpRDCompression::Compress` microbenchmark (1024-value vectors, median ns/val):**
  - GCC AVX2: **3.26x – 7.54x** (`0.431 – 1.722 ns/val` vs `3.249 – 7.034 ns/val`)
  - GCC SSE2: **2.56x – 5.23x** (`0.672 – 2.007 ns/val`)
  - Clang 23 AVX2: `0.483 – 1.220 ns/val` (direct ABAB **3.19x – 5.55x**)
  - Pure SWAR (`DUCKDB_SMALLER_BINARY_ALL`, `DUCKDB_AUTOVEC=0`): **1.28x – 2.10x** (`2.406 – 4.510 ns/val`, zero regressions)
- **Complete Cost (`cost_probe.cpp`):** `.text` `+1,921 B` (`+0.39%`), `_Hashtable` symbols `13 -> 6`, `AlpRDCompressionData` `-56 B` + zero per-rowgroup heap allocations, `FindBestDictionary` stack `-32 B`, `Compress` stack `+256 B` (`+192 B` net wrapper frame).

## Ready-to-Run Upstream Command (ONLY after human review & fork CI)

```bash
# Review and customize the PR body in your own words first (per DuckDB AI_POLICY.md),
# and verify fork CI passes before opening a non-draft PR upstream:
gh pr create --repo duckdb/duckdb \
  --base main \
  --head offlineartisan:perf/alprd-dict-lookup \
  --title "Replace ALPRD per-value unordered_map lookup with SIMD/SWAR dictionary scan" \
  --body-file /home/offlineartisan/code/rattle-scratchpad/duckdb/rattle_opt/pr_body.md
```
