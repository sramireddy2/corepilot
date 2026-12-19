"""A small scikit-learn grid search that asks joblib for every CPU (n_jobs=-1).

Each grid point is fitted in a joblib worker process, and the estimator itself uses
OpenMP. That is two levels of parallelism inside one job; CorePilot has to keep their
product at the job's thread count.
"""
import argparse
import time

import numpy as np
from sklearn.ensemble import HistGradientBoostingClassifier
from sklearn.model_selection import GridSearchCV

parser = argparse.ArgumentParser()
parser.add_argument("--seed", type=int, default=0)
parser.add_argument("--rows", type=int, default=6_000)
args = parser.parse_args()

rng = np.random.default_rng(args.seed)
X = rng.standard_normal((args.rows, 20))
y = (X[:, :4].sum(axis=1) + 0.5 * rng.standard_normal(args.rows) > 0).astype(int)

start = time.perf_counter()
grid = {"max_depth": [3, 5], "learning_rate": [0.05, 0.1, 0.2], "max_iter": [40, 80]}
search = GridSearchCV(HistGradientBoostingClassifier(random_state=args.seed), grid, cv=2, n_jobs=-1)
search.fit(X, y)
print(f"seed={args.seed} best={search.best_score_:.3f} fit={time.perf_counter() - start:.2f}s")
