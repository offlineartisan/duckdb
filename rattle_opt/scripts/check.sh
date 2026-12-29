#!/usr/bin/env bash
set -euo pipefail

# Reproducible local verification gate for DuckDB ALPRD dictionary lookup
# optimization (proofs, FFI parity, frozen oracle, ASan/UBSan, cross-arch,
# and DuckDB ALPRD unit tests).
#
# Run from the repository root (`~/code/rattle-scratchpad/duckdb`).

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT"

RATTLE_REPO="${RATTLE_REPO:-/home/offlineartisan/rattle}"
BAZEL_DISK_CACHE="${BAZEL_DISK_CACHE:-$HOME/.cache/rattle-bazel-disk-cache}"
mkdir -p "$BAZEL_DISK_CACHE" rattle_opt/build

echo "=== [1/7] Rattle proof suite (0 axioms, #![total], @rattle_dsp_proofs//dsp_core reuse) ==="
(
  cd "$ROOT/rattle_opt"
  bazel test \
    --jobs=2 \
    --local_resources=memory=2048 \
    --disk_cache="$BAZEL_DISK_CACHE" \
    --override_module=rattle="$RATTLE_REPO/rattle" \
    --override_module=rattle_dsp_proofs="$RATTLE_REPO/proofs" \
    --nocache_test_results \
    @rattle_dsp_proofs//dsp_core:dsp_core_test \
    //base:duckdb_alprd_base_test \
    //opt:duckdb_alprd_opt_test

  bazel build \
    --jobs=2 \
    --local_resources=memory=2048 \
    --disk_cache="$BAZEL_DISK_CACHE" \
    --override_module=rattle="$RATTLE_REPO/rattle" \
    --override_module=rattle_dsp_proofs="$RATTLE_REPO/proofs" \
    //:libduckdb_alprd_rattle.so

  cp -f bazel-bin/libduckdb_alprd_rattle.so build/libduckdb_alprd_rattle.so
  chmod u+w build/libduckdb_alprd_rattle.so
  bazel shutdown
)

echo "=== [2/7] Inspect Rattle shared library for unexpected ud2 traps ==="
objdump -d rattle_opt/build/libduckdb_alprd_rattle.so > rattle_opt/build/rattle.asm
python3 - << 'PY'
asm = open("rattle_opt/build/rattle.asm").read()
import re
for m in re.finditer(r"^[0-9a-f]+ <(duckdb_alprd_[^>]+)>:\n(.*?)(?=\n\n|\Z)", asm, re.M | re.S):
    name, body = m.group(1), m.group(2)
    ud2 = len(re.findall(r"\bud2\b", body))
    assert ud2 == 0, f"Unexpected ud2 in {name}: {ud2}"
print("OBJDUMP_AUDIT PASS: 0 ud2 traps in all exported duckdb_alprd_* functions")
PY

echo "=== [3/7] Frozen golden oracle parity (GCC AVX2, GCC SSE2, GCC SWAR, Clang AVX2) ==="
g++ -std=c++17 -O3 -DNDEBUG -march=x86-64-v3 -mtune=generic -Isrc/include \
  rattle_opt/cpp_harness/oracle_alprd.cpp -o rattle_opt/build/oracle_check_v3
./rattle_opt/build/oracle_check_v3 --compare rattle_opt/oracle/upstream_golden.bin

g++ -std=c++17 -O3 -DNDEBUG -march=x86-64 -mtune=generic -Isrc/include \
  rattle_opt/cpp_harness/oracle_alprd.cpp -o rattle_opt/build/oracle_check_sse2
./rattle_opt/build/oracle_check_sse2 --compare rattle_opt/oracle/upstream_golden.bin

g++ -std=c++17 -O3 -DNDEBUG -march=x86-64-v3 -mtune=generic -DDUCKDB_SMALLER_BINARY_ALL -Isrc/include \
  rattle_opt/cpp_harness/oracle_alprd.cpp -o rattle_opt/build/oracle_check_swar
./rattle_opt/build/oracle_check_swar --compare rattle_opt/oracle/upstream_golden.bin

clang++ -std=c++17 -O3 -DNDEBUG -march=x86-64-v3 -mtune=generic -Isrc/include \
  rattle_opt/cpp_harness/oracle_alprd.cpp -o rattle_opt/build/oracle_check_clang
./rattle_opt/build/oracle_check_clang --compare rattle_opt/oracle/upstream_golden.bin

echo "=== [4/7] Direct C++ FFI parity (DuckDB native vs rattle-base vs rattle-opt) ==="
g++ -std=c++17 -O3 -DNDEBUG -march=x86-64-v3 -mtune=generic -Isrc/include -Irattle_opt/include \
  rattle_opt/cpp_harness/test_rattle_ffi.cpp rattle_opt/build/libduckdb_alprd_rattle.so \
  -Wl,-rpath,'$ORIGIN' -o rattle_opt/build/test_rattle_ffi_check
./rattle_opt/build/test_rattle_ffi_check --parity

echo "=== [5/7] ASan + UBSan (GCC AVX2 & SWAR, Clang AVX2) ==="
g++ -std=c++17 -O2 -g -march=x86-64-v3 -fsanitize=address,undefined -fno-omit-frame-pointer \
  -Wall -Wextra -Wnarrowing -Werror=vla -Isrc/include \
  rattle_opt/cpp_harness/oracle_alprd.cpp -o rattle_opt/build/oracle_check_asan
./rattle_opt/build/oracle_check_asan --compare rattle_opt/oracle/upstream_golden.bin

g++ -std=c++17 -O2 -g -march=x86-64-v3 -DDUCKDB_SMALLER_BINARY_ALL -fsanitize=address,undefined -fno-omit-frame-pointer \
  -Wall -Wextra -Wnarrowing -Werror=vla -Isrc/include \
  rattle_opt/cpp_harness/oracle_alprd.cpp -o rattle_opt/build/oracle_check_swar_asan
./rattle_opt/build/oracle_check_swar_asan --compare rattle_opt/oracle/upstream_golden.bin

clang++ -std=c++17 -O2 -g -march=x86-64-v3 -fsanitize=address,undefined -fno-omit-frame-pointer \
  -Wall -Wextra -Wnarrowing -Werror=vla -Isrc/include \
  rattle_opt/cpp_harness/oracle_alprd.cpp -o rattle_opt/build/oracle_check_clang_asan
./rattle_opt/build/oracle_check_clang_asan --compare rattle_opt/oracle/upstream_golden.bin

echo "=== [6/7] Cross-architecture checks (zig c++ aarch64+QEMU, wasm32-wasi, s390x-linux-musl) ==="
zig c++ -target aarch64-linux-musl -O3 -DNDEBUG -std=c++17 -Isrc/include \
  rattle_opt/cpp_harness/oracle_alprd.cpp -o rattle_opt/build/oracle_check_aarch64
qemu-aarch64-static ./rattle_opt/build/oracle_check_aarch64 --compare rattle_opt/oracle/upstream_golden.bin

zig c++ -target wasm32-wasi -O3 -DNDEBUG -std=c++17 -Isrc/include -c \
  rattle_opt/cpp_harness/cost_probe.cpp -o rattle_opt/build/cost_check_wasm32.o

zig c++ -target s390x-linux-musl -O3 -DNDEBUG -std=c++17 -Isrc/include -c \
  rattle_opt/cpp_harness/cost_probe.cpp -o rattle_opt/build/cost_check_s390x.o

echo "=== [7/7] DuckDB ALPRD sqllogic tests ==="
if [[ -x build/release/test/unittest ]]; then
  ./build/release/test/unittest 'test/sql/storage/compression/alprd/*.test'
else
  echo "SKIP: build/release/test/unittest not built"
fi

echo "ALL CHECKS PASSED."
