# One data.table aggregation and one matrix product. Stands in for one R job of a sweep.
#
# It sets no thread counts: data.table then follows R_DATATABLE_NUM_THREADS, the parallel
# package's default worker count follows MC_CORES, and the BLAS behind %*% follows its own
# variables. CorePilot sets all of them.
suppressPackageStartupMessages({
  library(data.table)
  library(parallel)
})

args <- commandArgs(trailingOnly = TRUE)
seed <- if (length(args) >= 1) as.integer(args[1]) else 0L
rows <- if (length(args) >= 2) as.integer(args[2]) else 2000000L
set.seed(seed)

dt <- data.table(grp = sample.int(50000L, rows, replace = TRUE), a = rnorm(rows), b = rnorm(rows))
start <- proc.time()
out <- dt[, .(mean_a = mean(a), sd_ab = sd(a * b), q = quantile(b, 0.9)), by = grp]
setorder(out, grp)

# R does not say how many threads its BLAS uses, so report how many cores a product kept busy.
m <- matrix(rnorm(1200 * 1200), 1200)
t0 <- proc.time()
for (i in 1:6) m <- crossprod(m) / 1200
used <- proc.time() - t0
busy <- (used[["user.self"]] + used[["sys.self"]]) / max(used[["elapsed"]], 1e-9)

cat(sprintf("seed=%d dt_threads=%d mc_cores=%s blas_busy=%.1f groups=%d time=%.2fs\n", seed, getDTthreads(),
            format(getOption("mc.cores", NA)), busy, nrow(out), (proc.time() - start)[["elapsed"]]))
