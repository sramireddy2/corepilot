"""One XGBoost fit on synthetic data. Stands in for one experiment of a sweep.

It does not set nthread: XGBoost then follows OMP_NUM_THREADS, which CorePilot sets.
"""
import argparse
import os
import time

import numpy as np
import xgboost as xgb

parser = argparse.ArgumentParser()
parser.add_argument("--seed", type=int, default=0)
parser.add_argument("--rows", type=int, default=60_000)
parser.add_argument("--rounds", type=int, default=60)
args = parser.parse_args()

rng = np.random.default_rng(args.seed)
X = rng.standard_normal((args.rows, 40), dtype=np.float32)
y = (X[:, :5].sum(axis=1) + 0.5 * rng.standard_normal(args.rows) > 0).astype(np.float32)

start = time.perf_counter()
params = {"objective": "binary:logistic", "tree_method": "hist", "max_depth": 6, "eta": 0.1, "seed": args.seed}
model = xgb.train(params, xgb.DMatrix(X, label=y), num_boost_round=args.rounds)
print(f"seed={args.seed} threads={os.environ.get('OMP_NUM_THREADS', 'default')} "
      f"fit={time.perf_counter() - start:.2f}s")
