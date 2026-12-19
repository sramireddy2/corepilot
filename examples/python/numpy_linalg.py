"""Dense linear algebra in NumPy: the time goes into the BLAS library's threads."""
import argparse
import time

import numpy as np

parser = argparse.ArgumentParser()
parser.add_argument("--seed", type=int, default=0)
parser.add_argument("--size", type=int, default=1100)
args = parser.parse_args()

rng = np.random.default_rng(args.seed)
a = rng.standard_normal((args.size, args.size))
start = time.perf_counter()
for _ in range(3):
    a = a @ a.T
    a /= np.linalg.norm(a)
values = np.linalg.eigvalsh(a)
print(f"seed={args.seed} top={values[-1]:.4f} time={time.perf_counter() - start:.2f}s")
