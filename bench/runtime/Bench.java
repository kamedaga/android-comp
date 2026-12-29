import java.util.concurrent.CountDownLatch;

public final class Bench {
    private static native long work(int test, int count, int seed);
    private static native void memory();
    private static native void layout();
    private static native long ticks();
    private static volatile int sink;

    // JNI 側と同じ xorshift32。各反復が直前の結果に依存する。
    private static int mix(int n, int x) {
        for (int i = 0; i < n; i++) {
            x ^= x << 13;
            x ^= x >>> 17;
            x ^= x << 5;
        }
        return x;
    }

    private static void report(String name, int threads, int count, long cycles, long result) {
        System.out.println("BENCH " + name + " " + threads + " " + count + " " + cycles + " " + result);
    }

    private static final class Worker extends Thread {
        final CountDownLatch ready, go, completed;
        final int test, count, seed;
        long result;

        Worker(CountDownLatch ready, CountDownLatch go, CountDownLatch completed,
               int test, int count, int seed) {
            this.ready = ready;
            this.go = go;
            this.completed = completed;
            this.test = test;
            this.count = count;
            this.seed = seed;
        }

        public void run() {
            ready.countDown();
            try {
                go.await();
                result = test == 0 ? mix(count, seed) : work(test, count, seed);
            } catch (InterruptedException e) {
                result = Long.MIN_VALUE;
            } finally {
                completed.countDown();
            }
        }
    }

    // 総仕事量を固定し、スレッド生成と join は測定から除く。
    private static long parallel(String name, int test, int threads, int total) throws Exception {
        CountDownLatch ready = new CountDownLatch(threads);
        CountDownLatch go = new CountDownLatch(1);
        CountDownLatch completed = new CountDownLatch(threads);
        Worker[] workers = new Worker[threads];
        for (int i = 0; i < threads; i++) {
            workers[i] = new Worker(ready, go, completed, test, total / threads, i + 1);
            workers[i].start();
        }
        ready.await();
        long t = ticks();
        go.countDown();
        completed.await();
        long elapsed = ticks() - t;
        long sum = 0;
        for (Worker w : workers) {
            w.join();
            if (w.result == Long.MIN_VALUE) throw new AssertionError(name);
            sum += w.result;
        }
        report(name, threads, total, elapsed, sum);
        return sum;
    }

    private static void allocate(int n) {
        byte[][] live = new byte[4096][];
        long t = ticks();
        for (int i = 0; i < n; i++) {
            byte[] b = new byte[128];
            b[0] = (byte)i;
            live[i & 4095] = b;
        }
        long elapsed = ticks() - t;
        int sum = 0;
        for (byte[] b : live) sum += b[0] & 255;
        report("java_alloc", 1, n, elapsed, sum);
    }

    private static void classes() throws Exception {
        String[] names = new String[4096];
        try (java.io.BufferedReader r = new java.io.BufferedReader(
                new java.io.FileReader("/system/etc/preloaded-classes"))) {
            for (int n = 0; n < names.length; ) {
                String line = r.readLine().trim();
                if (line.startsWith("android.")) names[n++] = line;
            }
        }
        for (int pass = 0; pass < 2; pass++) {
            int found = 0;
            long t = ticks();
            for (String name : names) {
                try {
                    Class.forName(name, false, null);
                    found++;
                } catch (ClassNotFoundException ignored) {}
            }
            report(pass == 0 ? "class_first" : "class_again", 1, names.length, ticks() - t, found);
        }
    }

    public static void main(String[] args) throws Exception {
        if (args.length > 1) Thread.sleep(Long.parseLong(args[1]));
        System.out.println("BENCH begin");
        System.load(args[0]);
        long start = System.nanoTime();
        long first = ticks();
        int x = 1;
        long t = ticks();
        for (int i = 0; i < 1000; i++) x = mix(1000, x);
        report("java_first", 1, 1000000, ticks() - t, x);
        for (int i = 0; i < 10000; i++) x = mix(1000, x);
        sink = x;
        work(1, 1000, 1);
        for (int threads : new int[] {1, 2, 4, 6}) {
            long a = parallel("native", 1, threads, 120000000);
            long b = parallel("java", 0, threads, 120000000);
            if (a != b) throw new AssertionError("checksum");
            parallel("gettid", 2, threads, 120000);
            parallel("open_close", 3, threads, 6000);
        }
        allocate(400000);
        memory();
        classes();
        long cycles = ticks() - first;
        System.out.println("BENCH calibration " + cycles + " " + (System.nanoTime() - start));
        layout();
        System.out.println("BENCH done");
    }
}
