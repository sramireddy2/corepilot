"""A Numba parallel loop: a Monte Carlo estimate spread over prange. Stands in for one
simulation job.

It never calls numba.set_num_threads: Numba then sizes its pool from NUMBA_NUM_THREADS,
which CorePilot sets. Each job compiles the loop first, on one thread, as any Numba
script does on its first run.
"""
import argparse
import time

import numba
import numpy as np
from numba import njit, prange

parser = argparse.ArgumentParser()
parser.add_argument("--seed", type=int, default=0)
parser.add_argument("--paths", type=int, default=4_000_000)
parser.add_argument("--steps", type=int, default=600)
args = parser.parse_args()


@njit(parallel=True)
def simulate(paths, steps, seed):
    total = 0.0
    for p in prange(paths):
        # A small generator per path, so the result does not depend on the thread count.
        state = np.uint64(seed * 1_000_003 + p * 2_654_435_761 + 1)
        x = 0.0
        for _ in range(steps):
            state = state * np.uint64(6364136223846793005) + np.uint64(1442695040888963407)
            x += (np.float64(state >> np.uint64(11)) / 9007199254740992.0) - 0.5
        total += x * x
    return total / paths


simulate(8, 2, 0)  # compile
wall = time.perf_counter()
value = simulate(args.paths, args.steps, args.seed)
print(f"seed={args.seed} threads={numba.get_num_threads()} layer={numba.threading_layer()} "
      f"value={value:.4f} loop={time.perf_counter() - wall:.2f}s")
