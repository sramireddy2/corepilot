"""One Polars group-by over synthetic data. Stands in for one feature-engineering job.

Polars sizes its thread pool once, at import, from POLARS_MAX_THREADS, which CorePilot sets.
"""
import argparse
import time

import numpy as np
import polars as pl

parser = argparse.ArgumentParser()
parser.add_argument("--seed", type=int, default=0)
parser.add_argument("--rows", type=int, default=3_000_000)
args = parser.parse_args()

rng = np.random.default_rng(args.seed)
df = pl.DataFrame({
    "key": rng.integers(0, 50_000, args.rows),
    "a": rng.standard_normal(args.rows),
    "b": rng.standard_normal(args.rows),
})

start = time.perf_counter()
for _ in range(3):
    out = (
        df.lazy()
        .with_columns((pl.col("a") * pl.col("b")).alias("ab"))
        .group_by("key")
        .agg(pl.col("a").mean(), pl.col("ab").std(), pl.col("b").quantile(0.9))
        .sort("key")
        .collect()
    )
print(f"seed={args.seed} threads={pl.thread_pool_size()} groups={out.height} "
      f"query={time.perf_counter() - start:.2f}s")
