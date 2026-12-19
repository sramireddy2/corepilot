"""A stretch of TensorFlow linear algebra on the CPU. Stands in for one experiment of a sweep.

It never calls tf.config.threading: TensorFlow then sizes its pools from
TF_NUM_INTRAOP_THREADS and TF_NUM_INTEROP_THREADS, which CorePilot sets. TensorFlow does
not report the size it settled on, so the script prints how many cores it kept busy.
"""
import argparse
import os
import time

os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import tensorflow as tf  # noqa: E402

parser = argparse.ArgumentParser()
parser.add_argument("--seed", type=int, default=0)
parser.add_argument("--steps", type=int, default=25)
parser.add_argument("--size", type=int, default=1200)
args = parser.parse_args()

x = tf.random.stateless_normal((args.size, args.size), seed=[args.seed, 1])
wall, cpu = time.perf_counter(), time.process_time()
for _ in range(args.steps):
    x = tf.linalg.matmul(x, x)
    x = x / tf.norm(x)
checksum = float(tf.reduce_sum(x))
wall, cpu = time.perf_counter() - wall, time.process_time() - cpu
print(f"seed={args.seed} busy={cpu / wall:.1f} checksum={checksum:.4f} matmul={wall:.2f}s")
