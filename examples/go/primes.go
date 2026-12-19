// Counts primes with one goroutine per GOMAXPROCS. Stands in for one Go job of a sweep.
//
//	go build -o build/goprimes examples/go/primes.go
//
// It never calls runtime.GOMAXPROCS(n): the Go runtime then takes the value from the
// GOMAXPROCS variable, which CorePilot sets.
package main

import (
	"flag"
	"fmt"
	"runtime"
	"sync"
	"time"
)

func isPrime(n int) bool {
	if n < 2 {
		return false
	}
	for d := 2; d*d <= n; d++ {
		if n%d == 0 {
			return false
		}
	}
	return true
}

func main() {
	seed := flag.Int("seed", 0, "job number")
	limit := flag.Int("limit", 6_000_000, "count primes below this")
	flag.Parse()

	workers := runtime.GOMAXPROCS(0)
	start := time.Now()
	counts := make([]int, workers)
	var wg sync.WaitGroup
	for w := 0; w < workers; w++ {
		wg.Add(1)
		go func(w int) {
			defer wg.Done()
			// Interleaved, so every goroutine gets the same mix of small and large numbers.
			for n := w; n < *limit; n += workers {
				if isPrime(n) {
					counts[w]++
				}
			}
		}(w)
	}
	wg.Wait()
	total := 0
	for _, c := range counts {
		total += c
	}
	fmt.Printf("seed=%d gomaxprocs=%d numcpu=%d primes=%d time=%.2fs\n",
		*seed, workers, runtime.NumCPU(), total, time.Since(start).Seconds())
}
