"""A moving-average crossover backtest in plain Python: one core, whatever is set."""
import argparse
import random
import time
from collections import deque

parser = argparse.ArgumentParser()
parser.add_argument("--seed", type=int, default=0)
parser.add_argument("--steps", type=int, default=400_000)
args = parser.parse_args()

random.seed(args.seed)
fast, slow = deque(maxlen=20), deque(maxlen=100)
price, position, pnl = 100.0, 0, 0.0
start = time.perf_counter()
for _ in range(args.steps):
    step = random.gauss(0.0, 0.5)
    pnl += position * step
    price += step
    fast.append(price)
    slow.append(price)
    if len(slow) == slow.maxlen:
        position = 1 if sum(fast) / len(fast) > sum(slow) / len(slow) else -1
print(f"seed={args.seed} pnl={pnl:.2f} time={time.perf_counter() - start:.2f}s")
