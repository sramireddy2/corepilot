"""One DuckDB aggregation over synthetic data. Stands in for one analytics job.

DuckDB sizes its thread pool from the machine and reads no variable, so the script sets
it itself, from COREPILOT_THREADS, which CorePilot sets for every job. --ignore-corepilot
leaves DuckDB to itself, to show what happens then.
"""
import argparse
import os
import time

import duckdb

parser = argparse.ArgumentParser()
parser.add_argument("--seed", type=int, default=0)
parser.add_argument("--rows", type=int, default=6_000_000)
parser.add_argument("--ignore-corepilot", action="store_true")
args = parser.parse_args()

con = duckdb.connect()
given = None if args.ignore_corepilot else os.environ.get("COREPILOT_THREADS")
if given:
    con.execute(f"SET threads = {int(given)}")
threads = con.execute("SELECT current_setting('threads')").fetchone()[0]
con.execute(f"SELECT setseed({(args.seed % 1000) / 1000.0})")
con.execute(f"""
    CREATE TABLE t AS
    SELECT (random() * 50000)::INTEGER AS key, random() AS a, random() AS b
    FROM range({args.rows})
""")

wall, cpu = time.perf_counter(), time.process_time()
for _ in range(3):
    groups = con.execute("""
        SELECT count(*) FROM (
            SELECT key, avg(a), stddev(a * b), quantile_cont(b, 0.9), count(DISTINCT (a * 1000)::INTEGER)
            FROM t GROUP BY key
        )
    """).fetchone()[0]
wall, cpu = time.perf_counter() - wall, time.process_time() - cpu
print(f"seed={args.seed} threads={threads} busy={cpu / wall:.1f} groups={groups} query={wall:.2f}s")
