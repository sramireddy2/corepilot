# A threaded count and a matrix product. Stands in for one Julia job of a sweep.
#
# It is started without -t: Julia then takes its thread count from JULIA_NUM_THREADS, and
# its OpenBLAS from OPENBLAS_NUM_THREADS. CorePilot sets both.
using LinearAlgebra
using Random

seed = length(ARGS) >= 1 ? parse(Int, ARGS[1]) : 0
limit = length(ARGS) >= 2 ? parse(Int, ARGS[2]) : 4_000_000
Random.seed!(seed)

isprime(n) = n >= 2 && all(n % d != 0 for d in 2:isqrt(n))

start = time()
# One task per thread, each counting an interleaved share of the numbers.
workers = Threads.nthreads()
tasks = [Threads.@spawn count(isprime, w:workers:limit) for w in 1:workers]
primes = sum(fetch.(tasks))
a = rand(800, 800)
b = a * a
println("seed=$seed threads=$(Threads.nthreads()) blas=$(BLAS.get_num_threads()) primes=$primes ",
        "time=$(round(time() - start, digits = 2))s")
