"""One CatBoost fit on synthetic data. Stands in for one experiment of a sweep.

CatBoost sizes its thread pool from the machine and reads no variable, so the script
passes the count itself, from COREPILOT_THREADS, which CorePilot sets for every job.
--ignore-corepilot leaves CatBoost to itself, to show what happens then. The script
prints how many cores the fit kept busy.
"""
import argparse
import os
import time

import numpy as np
from catboost import CatBoostClassifier

parser = argparse.ArgumentParser()
parser.add_argument("--seed", type=int, default=0)
parser.add_argument("--rows", type=int, default=60_000)
parser.add_argument("--rounds", type=int, default=150)
parser.add_argument("--ignore-corepilot", action="store_true")
args = parser.parse_args()

rng = np.random.default_rng(args.seed)
X = rng.standard_normal((args.rows, 40), dtype=np.float32)
y = (X[:, :5].sum(axis=1) + 0.5 * rng.standard_normal(args.rows) > 0).astype(np.int32)

given = None if args.ignore_corepilot else os.environ.get("COREPILOT_THREADS")
options = {"thread_count": int(given)} if given else {}
model = CatBoostClassifier(iterations=args.rounds, depth=6, learning_rate=0.1, random_seed=args.seed,
                           verbose=False, allow_writing_files=False, **options)
wall, cpu = time.perf_counter(), time.process_time()
model.fit(X, y)
wall, cpu = time.perf_counter() - wall, time.process_time() - cpu
print(f"seed={args.seed} threads={given or 'default'} busy={cpu / wall:.1f} trees={model.tree_count_} "
      f"fit={wall:.2f}s")
