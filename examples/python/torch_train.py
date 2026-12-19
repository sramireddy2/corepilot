"""A short PyTorch training run on the CPU. Stands in for one experiment of a sweep.

It never calls torch.set_num_threads: PyTorch then sizes its intra-op pool from
OMP_NUM_THREADS, which CorePilot sets.
"""
import argparse
import time

import torch
from torch import nn

parser = argparse.ArgumentParser()
parser.add_argument("--seed", type=int, default=0)
parser.add_argument("--steps", type=int, default=6)
args = parser.parse_args()

torch.manual_seed(args.seed)
X = torch.randn(16_384, 512)
y = (X[:, :8].sum(dim=1, keepdim=True) > 0).float()
model = nn.Sequential(nn.Linear(512, 1024), nn.ReLU(), nn.Linear(1024, 1024), nn.ReLU(), nn.Linear(1024, 1))
optimizer = torch.optim.SGD(model.parameters(), lr=0.05)
loss_fn = nn.BCEWithLogitsLoss()

start = time.perf_counter()
for step in range(args.steps):
    batch = torch.randint(0, X.shape[0], (2048,))
    optimizer.zero_grad()
    loss = loss_fn(model(X[batch]), y[batch])
    loss.backward()
    optimizer.step()
print(f"seed={args.seed} threads={torch.get_num_threads()} interop={torch.get_num_interop_threads()} "
      f"loss={loss.item():.3f} train={time.perf_counter() - start:.2f}s")
