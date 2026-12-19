"""One LightGBM fit on synthetic data. Stands in for one experiment of a sweep.

It does not set num_threads: LightGBM then follows OMP_NUM_THREADS, which CorePilot sets.
LightGBM does not report the size it settled on, so the script prints how many cores the
fit kept busy.
"""
import argparse
import time

import lightgbm as lgb
import numpy as np

parser = argparse.ArgumentParser()
parser.add_argument("--seed", type=int, default=0)
parser.add_argument("--rows", type=int, default=120_000)
parser.add_argument("--rounds", type=int, default=80)
args = parser.parse_args()

rng = np.random.default_rng(args.seed)
X = rng.standard_normal((args.rows, 40), dtype=np.float32)
y = (X[:, :5].sum(axis=1) + 0.5 * rng.standard_normal(args.rows) > 0).astype(np.float32)

data = lgb.Dataset(X, label=y)
data.construct()
wall, cpu = time.perf_counter(), time.process_time()
params = {"objective": "binary", "num_leaves": 63, "learning_rate": 0.1, "seed": args.seed, "verbose": -1}
model = lgb.train(params, data, num_boost_round=args.rounds)
wall, cpu = time.perf_counter() - wall, time.process_time() - cpu
print(f"seed={args.seed} busy={cpu / wall:.1f} trees={model.num_trees()} fit={wall:.2f}s")
