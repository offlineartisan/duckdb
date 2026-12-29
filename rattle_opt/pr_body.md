### Summary

`AlpRDConstants::MAX_DICTIONARY_SIZE` is `8` (`16` bytes of `uint16_t`). The ALPRD left-part dictionary fits in one 128-bit vector register or two `uint64_t` words. Previously, `AlpRDCompressionData` stored a heap-allocated `unordered_map<uint16_t, uint16_t> left_parts_dict_map`. `BuildLeftPartsDictionary` populated that map per rowgroup, and `AlpRDCompressionState` moved it. `AlpRDCompression::Compress` then ran two hash lookups (`find` and `operator[]`) for every input float or double.

This PR removes `left_parts_dict_map`. It encodes left parts directly against `left_parts_dict[0..actual_dictionary_size-1]` via `AlpRDDictionaryEncoder::EncodeLeftParts`:

- **Vector path (`DUCKDB_AUTOVEC`):** Handles `16` lanes per step on x86-64 AVX2 using 256-bit vectors and `__builtin_ia32_pmovmskb256`. Uses `8` lanes with 128-bit vectors on x86-64 SSE2 (`__builtin_ia32_pmovmskb128`) and AArch64 NEON, matching `duckdb/common/autovec.hpp`. Scanning `dict_size - 1` down to `0` picks the lowest matching index and never reads past `actual_dictionary_size`. Exception lanes come from the packed mask via `CountZeros<uint32_t>::Trailing` before writing encoded indices back to `left_parts`.
- **Tail and portable fallback:** Handles `< LANES` tails and non-autovec targets (MSVC, WASM, big-endian, `DUCKDB_SMALLER_BINARY`). Packs up to `8` dictionary entries into two `uint64_t` words using arithmetic shifts. Each key uses branchless SWAR matching and `CountZeros<uint32_t>::Trailing`.
- **Compression cut loop:** Hoists `right_bit_width` and `right_mask` out of the per-value split loop in `AlpRDCompression::Compress`.
- **Regression test:** Adds `test/sql/storage/compression/alprd/alprd_dict_lookup_edge_cases.test`. It tests unsampled `+0.0` exceptions with partial dictionaries (`< 8`), tails under `16`, and full 8-entry dictionaries for `DOUBLE` and `FLOAT`.

### Parity Scope

All dictionary hits, `right_parts_encoded`, `exceptions`, `exceptions_positions`, `exceptions_count`, `RequiredSpace()`, `left_parts_dict`, and all decoded float/double bits match unmodified `main` (`963fdefcd1`).

One dead-bit normalization happens when `actual_dictionary_size == 8` (`left_bit_width == 3`) and an exception appeared at rank `j >= 9` during analyze. Upstream inserted `{key, j}` into `left_parts_dict_map`, skipping `j == 8` because of `actual_dictionary_size + 1`. Upstream then packed `j & 7` into `left_parts_encoded`, which `AlpRDDecompression::Decompress` always overwrites from `exceptions`. This patch always stores `actual_dictionary_size` (`8`, packed as `0`), matching the comment in `alprd.hpp`.

### Benchmarks

Benchmarks ran on Linux x86-64 (AMD Ryzen 9 7900X3D, `taskset -c 8`). Builds used GCC 16.2.1 with DuckDB's release flags (`-O3 -DNDEBUG -march=x86-64-v3 -mtune=generic`) against unmodified `main` (`963fdefcd1`).

#### End-to-End SQL (`SET threads=1`, `SET force_compression='alprd'`, `CREATE TABLE dst AS SELECT x FROM src`, `CHECKPOINT`, 10M rows, 7 AB/BA rounds)

| Workload (10M rows) | Upstream real / user | Patched real / user | Speedup (real / user) | ALPRD segments |
|---|---:|---:|---:|---:|
| `DOUBLE`, `ds=1`, `0%` exc | 150.0 / 109.2 ms | 121.0 / 78.5 ms | 1.24x / 1.39x | 245 / 245 |
| `DOUBLE`, `ds=8`, `5%` exc | 169.0 / 110.0 ms | 141.0 / 90.9 ms | 1.20x / 1.21x | 326 / 326 |
| `DOUBLE`, `ds=8`, `50%` exc | 169.0 / 113.2 ms | 142.0 / 84.6 ms | 1.19x / 1.34x | 326 / 326 |
| `FLOAT`, `ds=8`, `5%` exc | 133.0 / 94.7 ms | 113.0 / 71.9 ms | 1.18x / 1.32x | 163 / 163 |

#### `AlpRDCompression::Compress` Microbenchmark (1024-value vectors, median ns/val, 25 rounds)

| Workload | Upstream GCC AVX2 | Patched GCC AVX2 | Patched GCC SSE2 | Patched Clang 23 AVX2 | Patched GCC SWAR (`SMALLER_BINARY`) |
|---|---:|---:|---:|---:|---:|
| `f64`, `ds=1`, `0%` exc | 3.514 | 0.705 (4.98x) | 0.672 (5.23x) | 0.483 | 2.664 (1.32x) |
| `f64`, `ds=4`, `5%` exc | 3.641 | 0.764 (4.77x) | 0.768 (4.74x) | 0.548 | 2.834 (1.28x) |
| `f64`, `ds=8`, `0%` exc | 3.472 | 0.861 (4.03x) | 1.358 (2.56x) | 0.658 | 2.717 (1.28x) |
| `f64`, `ds=8`, `5%` exc | 3.729 | 0.901 (4.14x) | 1.399 (2.67x) | 0.695 | 2.824 (1.32x) |
| `f64`, `ds=8`, `50%` exc | 7.034 | 1.191 (5.91x) | 1.667 (4.22x) | 0.985 | 4.510 (1.56x) |
| `f64`, `ds=8`, `100%` exc | 5.610 | 1.722 (3.26x) | 2.007 (2.80x) | 1.220 | 2.869 (1.96x) |
| `f32`, `ds=8`, `5%` exc | 3.249 | 0.431 (7.54x) | 1.183 (2.75x) | 0.493 | 2.449 (1.33x) |
| `f32`, `ds=8`, `100%` exc | 5.050 | 1.262 (4.00x) | 1.801 (2.80x) | 1.025 | 2.406 (2.10x) |

Direct Clang 23 AVX2 ABAB runs showed 3.19x-5.55x speedups. Direct GCC SSE2 ABAB runs showed 2.60x-4.29x speedups. Direct `DUCKDB_SMALLER_BINARY_ALL` SWAR ABAB runs showed 1.22x-1.82x speedups with zero regressions.

### Code Size and Stack Cost

Measured on a minimal probe instantiating `AlpRDCompression::{FindBestDictionary, Compress}` for `double` and `float` (GCC 16.2.1 `-O3 -DNDEBUG -march=x86-64-v3`):

- Linked `.text`: `489,396 B` -> `491,317 B` (`+1,921 B`, `+0.39%`). `.data` and `.bss` stayed unchanged.
- `std::_Hashtable` symbol count drops from `13` to `6`.
- `AlpRDCompressionData` shrinks by `56 B` and stops allocating hash-table nodes on the heap per rowgroup.
- Stack usage (`-fstack-usage`): `FindBestDictionary` drops `320 B` -> `288 B` (`-32 B`). `Compress` adds `256 B` for `dict_vecs[8]` (`+192 B` net in the wrapper frame).

### Verification

- `./build/release/test/unittest 'test/sql/storage/compression/alprd/*.test'`: 21 passed, 0 skipped.
- Slow ALPRD storage tests (`alprd_many_segments`, `alprd_many_segments_float`, `alprd_middle_flush`, `alprd_read`, `alprd_skip`, `alprd_stress_test`, `alprd_uncompressed_mode_{v1_4_0,v1_5_0,regression}`): 8 passed, 1 skipped (`require httpfs`).
- Golden-oracle parity across 158 deterministic `f64`/`f32` vectors (`122,304` compressed bytes, dictionary sizes `1..8`, lengths `1..1024`, unsampled `0.0` exceptions, special IEEE-754 patterns): `0` differing bytes across GCC AVX2, GCC SSE2, GCC SWAR (`DUCKDB_SMALLER_BINARY_ALL`), Clang 23 AVX2, and ASan+UBSan (GCC and Clang, AVX2 and SWAR).
- Cross-target checks via `zig c++ 0.17.1`: `aarch64-linux-musl` under `qemu-aarch64-static` produced `0` differing bytes against the golden oracle (correctness only, no ARM timing claims). `wasm32-wasi` and big-endian `s390x-linux-musl` compiled cleanly.
- Formatted with `clang-format==11.0.1 --sort-includes=0 -style=file`.

### Disclosure and Proof Scope

AI coding tools assisted in prototyping, benchmarking, and testing this change. Per `AI_POLICY.md`, this draft is staged on the fork for human review and ownership before any upstream submission. An independent x86-64 Linux Rattle/AnTT specification and SIMD equivalence proof (0 axioms, `#![total]`) for the 8-entry lookup lives on the fork's `rattle-opt` branch and is excluded from this PR. That proof covers only the x86-64 Linux Rattle kernels. The C++ code in this PR is not formally verified and relies on the tests, oracle parity, and sanitizers above.
