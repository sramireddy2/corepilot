// Counts primes with Rayon. Stands in for one Rust job of a sweep.
//
//   cargo build --release --manifest-path examples/rust/Cargo.toml --target-dir build/rust
//
// It never builds its own thread pool: Rayon's global pool then takes its size from
// RAYON_NUM_THREADS, which CorePilot sets.
use rayon::prelude::*;
use std::time::Instant;

fn is_prime(n: u32) -> bool {
    if n < 2 {
        return false;
    }
    let mut d = 2u32;
    while (d as u64) * (d as u64) <= n as u64 {
        if n % d == 0 {
            return false;
        }
        d += 1;
    }
    true
}

fn main() {
    let mut args = std::env::args().skip(1);
    let seed: u32 = args.next().and_then(|a| a.parse().ok()).unwrap_or(0);
    let limit: u32 = args.next().and_then(|a| a.parse().ok()).unwrap_or(6_000_000);
    let start = Instant::now();
    let primes = (0..limit).into_par_iter().filter(|&n| is_prime(n)).count();
    let cpus = std::thread::available_parallelism().map(|n| n.get()).unwrap_or(0);
    println!(
        "seed={} rayon={} cpus={} primes={} time={:.2}s",
        seed,
        rayon::current_num_threads(),
        cpus,
        primes,
        start.elapsed().as_secs_f64()
    );
}
