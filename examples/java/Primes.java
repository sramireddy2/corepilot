// Counts primes with a parallel stream. Stands in for one JVM job of a sweep.
//
//   java examples/java/Primes.java 0
//
// It sizes nothing itself: the JVM decides how many processors it has, and the common
// pool, the JIT compiler threads and the garbage collector all follow that. CorePilot
// sets it with -XX:ActiveProcessorCount (through JAVA_TOOL_OPTIONS).
import java.util.concurrent.ForkJoinPool;
import java.util.stream.IntStream;

public class Primes {
    static boolean isPrime(int n) {
        if (n < 2) return false;
        for (int d = 2; (long) d * d <= n; d++) {
            if (n % d == 0) return false;
        }
        return true;
    }

    public static void main(String[] args) {
        int seed = args.length >= 1 ? Integer.parseInt(args[0]) : 0;
        int limit = args.length >= 2 ? Integer.parseInt(args[1]) : 6_000_000;
        long start = System.nanoTime();
        long primes = IntStream.range(0, limit).parallel().filter(Primes::isPrime).count();
        System.out.printf("seed=%d processors=%d pool=%d primes=%d time=%.2fs%n", seed,
                Runtime.getRuntime().availableProcessors(), ForkJoinPool.commonPool().getParallelism(),
                primes, (System.nanoTime() - start) / 1e9);
    }
}
