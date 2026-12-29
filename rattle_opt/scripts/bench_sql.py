#!/usr/bin/env python3
"""End-to-end DuckDB SQL ALPRD compression benchmark (pinned core, ABAB optional)."""
import os
import statistics
import subprocess
import sys

CORE = os.environ.get("BENCH_CORE", "8")

# Materialize an uncompressed TEMP TABLE `src` first (untimed), then time
# `CREATE TABLE dst AS SELECT x FROM src;` + `CHECKPOINT;` with
# `SET force_compression='alprd'` and `SET threads=1`.
WORKLOADS = [
    (
        "f64_10m_ds1_exc0",
        "CREATE TEMP TABLE src AS SELECT (10.0 + (i % 1000003) * 1.123456789012e-7)::DOUBLE AS x FROM range(10000000) tbl(i);",
    ),
    (
        "f64_10m_ds8_exc5",
        """CREATE TEMP TABLE src AS SELECT (
            CASE WHEN i % 20 = 0
                 THEN pow(2.0, ((i * 7) % 100) - 50) * (1.0 + (i % 997) * 1e-4)
                 ELSE pow(2.0, (i % 8)) * (1.0 + (i % 9973) * 1e-5)
            END
        )::DOUBLE AS x FROM range(10000000) tbl(i);""",
    ),
    (
        "f64_10m_ds8_exc50",
        """CREATE TEMP TABLE src AS SELECT (
            CASE WHEN i % 2 = 0
                 THEN pow(2.0, ((i * 13) % 120) - 60) * (1.0 + (i % 997) * 1e-4)
                 ELSE pow(2.0, (i % 8)) * (1.0 + (i % 9973) * 1e-5)
            END
        )::DOUBLE AS x FROM range(10000000) tbl(i);""",
    ),
    (
        "f32_10m_ds8_exc5",
        """CREATE TEMP TABLE src AS SELECT (
            CASE WHEN i % 20 = 0
                 THEN pow(2.0, ((i * 7) % 60) - 30) * (1.0 + (i % 997) * 1e-4)
                 ELSE pow(2.0, (i % 8)) * (1.0 + (i % 9973) * 1e-5)
            END
        )::FLOAT AS x FROM range(10000000) tbl(i);""",
    ),
]


def run_one(shell: str, db_path: str, src_sql: str) -> tuple[float, float, str]:
    for p in (db_path, db_path + ".wal"):
        if os.path.exists(p):
            os.remove(p)
    sql = f"""
SET threads=1;
SET checkpoint_threshold='10GB';
{src_sql}
SET force_compression='alprd';
.timer on
CREATE TABLE dst AS SELECT x FROM src;
CHECKPOINT;
.timer off
SELECT segment_type, compression, count(*) FROM pragma_storage_info('dst') WHERE segment_type IN ('DOUBLE', 'FLOAT') GROUP BY ALL ORDER BY ALL;
"""
    cmd = ["taskset", "-c", CORE, shell, db_path]
    p = subprocess.run(cmd, input=sql, text=True, capture_output=True, check=True)
    reals = []
    users = []
    comp_lines = []
    for line in (p.stdout + "\n" + p.stderr).splitlines():
        if "Run Time (s):" in line and "real" in line and "user" in line:
            parts = line.split()
            reals.append(float(parts[parts.index("real") + 1]))
            users.append(float(parts[parts.index("user") + 1]))
        elif "ALPRD" in line or "Uncompressed" in line:
            comp_lines.append(line.strip())
    if len(reals) < 2:
        raise RuntimeError(f"Expected >=2 timer lines, got {len(reals)}:\n{p.stdout}\n{p.stderr}")
    # Sum CREATE TABLE + CHECKPOINT
    return reals[0] + reals[1], users[0] + users[1], " | ".join(comp_lines)


def main() -> None:
    os.makedirs("rattle_opt/build/sql_tmp", exist_ok=True)
    db_path = "rattle_opt/build/sql_tmp/bench.duckdb"
    if len(sys.argv) == 4:
        # ABAB comparison mode: bench_sql.py <shell_a> <shell_b> <rounds>
        shell_a, shell_b, rounds = sys.argv[1], sys.argv[2], int(sys.argv[3])
        print(f"ABAB SQL Benchmark on core {CORE} ({rounds} rounds + 1 warmup, SET threads=1)")
        print(f"  A (upstream): {shell_a}")
        print(f"  B (patched):  {shell_b}")
        for name, sql in WORKLOADS:
            _, _, info_a = run_one(shell_a, db_path, sql)
            _, _, info_b = run_one(shell_b, db_path, sql)
            ra, ua, rb, ub = [], [], [], []
            for r in range(rounds):
                if r % 2 == 0:
                    t_r, t_u, _ = run_one(shell_a, db_path, sql)
                    ra.append(t_r); ua.append(t_u)
                    t_r, t_u, _ = run_one(shell_b, db_path, sql)
                    rb.append(t_r); ub.append(t_u)
                else:
                    t_r, t_u, _ = run_one(shell_b, db_path, sql)
                    rb.append(t_r); ub.append(t_u)
                    t_r, t_u, _ = run_one(shell_a, db_path, sql)
                    ra.append(t_r); ua.append(t_u)
            mra, mrb = statistics.median(ra), statistics.median(rb)
            mua, mub = statistics.median(ua), statistics.median(ub)
            print(
                f"SQL_ABAB {name:<20}  "
                f"real: {mra*1000:6.1f} -> {mrb*1000:6.1f} ms ({mra/mrb:4.2f}x)  |  "
                f"user: {mua*1000:6.1f} -> {mub*1000:6.1f} ms ({mua/mub:4.2f}x)  "
                f"[A: {info_a} | B: {info_b}]"
            )
    else:
        shell = sys.argv[1] if len(sys.argv) > 1 else "./build/release/duckdb"
        rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 5
        print(f"Single-arm SQL Benchmark on core {CORE} ({rounds} rounds + 1 warmup, SET threads=1): {shell}")
        for name, sql in WORKLOADS:
            _, _, info = run_one(shell, db_path, sql)
            rs, us = [], []
            for _ in range(rounds):
                t_r, t_u, _ = run_one(shell, db_path, sql)
                rs.append(t_r); us.append(t_u)
            print(
                f"SQL {name:<20}  "
                f"real={statistics.median(rs)*1000:6.1f} ms  user={statistics.median(us)*1000:6.1f} ms  [{info}]"
            )
    for p in (db_path, db_path + ".wal"):
        if os.path.exists(p):
            os.remove(p)


if __name__ == "__main__":
    main()
