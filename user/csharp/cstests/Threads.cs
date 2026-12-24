// cstests threads and sync - threads and locks (docs/CSHARP.md section 5).
//
// .NET's threads are musl's pthreads (stacks from mmap with MAP_STACK, so
// promised as they are touched, K586); its locks and waits sit on futexes
// through musl's syscall() and on pthread condition variables. The garbage
// collector stops every thread with a signal (thread hijacking) while
// they allocate, so many threads allocating at once is a test of signals,
// the ucontext the layer builds and reads back, and futexes together.
using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Linq;
using System.Threading;
using System.Threading.Channels;
using System.Threading.Tasks;

internal static class ThreadTests
{
    [ThreadStatic] private static int perThread;

    public static void Run(string[] args)
    {
        // 64 threads at once, each with its own [ThreadStatic] value and
        // its own allocations; every one runs and is joined.
        const int many = 64;
        var seen = new int[many];
        var ids = new ConcurrentDictionary<int, bool>();
        using (var go = new ManualResetEventSlim(false))
        {
            var threads = new Thread[many];
            for (int i = 0; i < many; i++)
            {
                int me = i;
                threads[i] = new Thread(() =>
                {
                    go.Wait();
                    perThread = me * 7;
                    var junk = new List<int[]>();
                    for (int k = 0; k < 200; k++)
                        junk.Add(new int[64]);
                    Thread.Yield();
                    ids[Environment.CurrentManagedThreadId] = true;
                    seen[me] = perThread == me * 7 && junk.Count == 200 ? 1 : -1;
                }) { Name = $"worker {i}" };
                threads[i].Start();
            }
            go.Set();
            foreach (var t in threads)
                T.Check(t.Join(TimeSpan.FromSeconds(60)), $"{t.Name} joined within 60 s");
        }
        T.Check(seen.All(v => v == 1), "every thread ran with its own [ThreadStatic] value");
        T.Check(ids.Count == many, $"{many} different managed thread ids (got {ids.Count})");
        T.Check(perThread == 0, "the main thread's [ThreadStatic] value untouched");

        // ThreadLocal<T>: a value per thread, all of them listed.
        using (var local = new ThreadLocal<int>(() => Environment.CurrentManagedThreadId, trackAllValues: true))
        {
            var ts = Enumerable.Range(0, 8).Select(_ => new Thread(() => _ = local.Value)).ToArray();
            foreach (var t in ts) t.Start();
            foreach (var t in ts) t.Join();
            _ = local.Value;
            T.Check(local.Values.Distinct().Count() == 9, "ThreadLocal: 9 threads, 9 values");
        }

        // Stack sizes: a thread asked for 16 MiB recurses 8 MiB deep; one
        // asked for 256 KiB runs too (the default is 1.5 MiB on musl).
        int depth = 0;
        var deep = new Thread(() => depth = Recurse(8 << 20, 0), 16 << 20);
        deep.Start();
        T.Check(deep.Join(TimeSpan.FromSeconds(60)) && depth > 8000 && depth < 9000, "a 16 MiB stack takes 8 MiB of recursion");
        bool small = false;
        var little = new Thread(() => small = Recurse(64 << 10, 0) == 65, 256 << 10);
        little.Start();
        T.Check(little.Join(TimeSpan.FromSeconds(30)) && small, "a 256 KiB stack works");

        // Threads making threads; Join with a time-out that expires.
        int grand = 0;
        var parent = new Thread(() =>
        {
            var kids = Enumerable.Range(0, 4).Select(_ => new Thread(() => Interlocked.Increment(ref grand))).ToArray();
            foreach (var k in kids) k.Start();
            foreach (var k in kids) k.Join();
        });
        parent.Start();
        parent.Join();
        T.Check(grand == 4, "threads start threads");
        using (var never = new ManualResetEventSlim(false))
        {
            var waiter = new Thread(() => never.Wait()) { IsBackground = true };
            waiter.Start();
            T.Check(!waiter.Join(50), "Join(50 ms) on a waiting thread times out");
            never.Set();
            T.Check(waiter.Join(TimeSpan.FromSeconds(10)), "and it ends once released");
        }

        // The thread pool, tasks and async/await.
        int pooled = 0;
        using (var done = new CountdownEvent(1000))
        {
            for (int i = 0; i < 1000; i++)
                ThreadPool.QueueUserWorkItem(_ => { Interlocked.Increment(ref pooled); done.Signal(); });
            T.Check(done.Wait(TimeSpan.FromSeconds(60)) && pooled == 1000, "1000 thread-pool work items ran");
        }
        var tasks = Enumerable.Range(0, 200).Select(i => Task.Run(() => i * 2)).ToArray();
        T.Check(Task.WaitAll(tasks, TimeSpan.FromSeconds(60)) && tasks.Sum(t => t.Result) == 199 * 200,
                "200 tasks returned their results");
        T.Check(AwaitChain(50).Wait(TimeSpan.FromSeconds(60)), "an async chain of 50 awaits with Task.Delay finished");
        long sum = 0;
        Parallel.For(0, 10000, i => Interlocked.Add(ref sum, i));
        T.Check(sum == 9999L * 10000 / 2, "Parallel.For over 10,000 items");
        T.Check(Environment.ProcessorCount >= 1, $"Environment.ProcessorCount is {Environment.ProcessorCount}");
        T.Note($"{Environment.ProcessorCount} processor(s)");

        // Rounds of threads, to see that ending threads give everything
        // back (their stacks, their GC allocation contexts).
        for (int round = 0; round < 20; round++)
        {
            var batch = Enumerable.Range(0, 16).Select(_ => new Thread(() => { var a = new byte[100_000]; a[0] = 1; })).ToArray();
            foreach (var t in batch) t.Start();
            foreach (var t in batch) t.Join();
        }
        T.Check(true, "20 rounds of 16 threads");
    }

    // Recurse until about `bytes` of stack are used: each frame holds a
    // 1 KiB buffer that is read after the call returns, so the frames stay.
    // Returns the depth; a corrupted frame makes it huge.
    private static int Recurse(int bytes, int used)
    {
        Span<byte> frame = stackalloc byte[1024];
        frame.Fill((byte)used);
        if (used >= bytes)
            return 1;
        return Recurse(bytes, used + 1024) + (frame[512] == (byte)used ? 1 : 1_000_000);
    }

    private static async Task AwaitChain(int n)
    {
        for (int i = 0; i < n; i++)
            await Task.Delay(1).ConfigureAwait(false);
    }
}

internal static class SyncTests
{
    public static void Run(string[] args)
    {
        // lock (Monitor) from 16 threads.
        var gate = new object();
        long counter = 0;
        RunThreads(16, _ => { for (int i = 0; i < 20000; i++) lock (gate) counter++; });
        T.Check(counter == 16 * 20000, $"lock from 16 threads counts exactly ({counter})");

        // Monitor.Wait/Pulse: a bounded queue, 4 producers, 4 consumers.
        var queue = new Queue<int>();
        long consumed = 0;
        int produced = 0;
        const int each = 5000;
        var producers = Enumerable.Range(0, 4).Select(p => new Thread(() =>
        {
            for (int i = 0; i < each; i++)
                lock (queue)
                {
                    while (queue.Count >= 16) Monitor.Wait(queue);
                    queue.Enqueue(1);
                    produced++;
                    Monitor.PulseAll(queue);
                }
        })).ToArray();
        var consumers = Enumerable.Range(0, 4).Select(c => new Thread(() =>
        {
            for (int i = 0; i < each; i++)
                lock (queue)
                {
                    while (queue.Count == 0) Monitor.Wait(queue);
                    consumed += queue.Dequeue();
                    Monitor.PulseAll(queue);
                }
        })).ToArray();
        foreach (var t in producers.Concat(consumers)) t.Start();
        foreach (var t in producers.Concat(consumers)) T.Check(t.Join(TimeSpan.FromSeconds(60)), "a queue thread ended");
        T.Check(consumed == 4 * each && produced == 4 * each, "Monitor.Wait/PulseAll bounded queue moved every item");
        lock (gate)
        {
            var start = System.Diagnostics.Stopwatch.StartNew();
            bool woken = Monitor.Wait(gate, 30);
            T.Check(!woken && start.ElapsedMilliseconds >= 29, "Monitor.Wait(30 ms) times out, not early");
        }

        // SemaphoreSlim: never more than 3 inside.
        using (var sem = new SemaphoreSlim(3))
        {
            int inside = 0, most = 0;
            RunThreads(12, _ =>
            {
                for (int i = 0; i < 200; i++)
                {
                    sem.Wait();
                    int now = Interlocked.Increment(ref inside);
                    int seen;
                    while ((seen = Volatile.Read(ref most)) < now && Interlocked.CompareExchange(ref most, now, seen) != seen) { }
                    Thread.SpinWait(50);
                    Interlocked.Decrement(ref inside);
                    sem.Release();
                }
            });
            T.Check(most <= 3 && most >= 1, $"SemaphoreSlim(3) let at most 3 in (most {most})");
        }

        // ReaderWriterLockSlim: readers share, writers keep the invariant.
        var rw = new ReaderWriterLockSlim();
        int a = 0, b = 0, readersTogether = 0, mostReaders = 0;
        bool broken = false;
        var rwThreads = new List<Thread>();
        for (int r = 0; r < 4; r++)
            rwThreads.Add(new Thread(() =>
            {
                for (int i = 0; i < 2000; i++)
                {
                    rw.EnterReadLock();
                    int now = Interlocked.Increment(ref readersTogether);
                    if (now > Volatile.Read(ref mostReaders)) Volatile.Write(ref mostReaders, now);
                    if (a != b) broken = true;
                    Thread.SpinWait(20);
                    Interlocked.Decrement(ref readersTogether);
                    rw.ExitReadLock();
                }
            }));
        for (int w = 0; w < 2; w++)
            rwThreads.Add(new Thread(() =>
            {
                for (int i = 0; i < 2000; i++)
                {
                    rw.EnterWriteLock();
                    a++;
                    Thread.SpinWait(5);
                    b++;
                    rw.ExitWriteLock();
                }
            }));
        foreach (var t in rwThreads) t.Start();
        foreach (var t in rwThreads) t.Join();
        T.Check(!broken && a == 4000 && b == 4000, "ReaderWriterLockSlim kept the writers' invariant");
        T.Note($"at most {mostReaders} readers inside together");
        rw.Dispose();

        // Barrier, CountdownEvent, Interlocked, Lazy<T>.
        int phases = 0;
        using (var barrier = new Barrier(4, _ => phases++))
            RunThreads(4, _ => { for (int i = 0; i < 50; i++) barrier.SignalAndWait(); });
        T.Check(phases == 50, $"Barrier: 50 phases of 4 ({phases})");
        int made = 0;
        var lazy = new Lazy<int>(() => Interlocked.Increment(ref made), LazyThreadSafetyMode.ExecutionAndPublication);
        RunThreads(16, _ => _ = lazy.Value);
        T.Check(made == 1 && lazy.Value == 1, "Lazy<T> made once under 16 threads");

        // BlockingCollection and a Channel: every item once.
        using (var bc = new BlockingCollection<int>(8))
        {
            long got = 0;
            var consumer = Task.Run(() => { foreach (var v in bc.GetConsumingEnumerable()) got += v; });
            Parallel.For(1, 1001, i => bc.Add(i));
            bc.CompleteAdding();
            T.Check(consumer.Wait(TimeSpan.FromSeconds(30)) && got == 1000L * 1001 / 2, "BlockingCollection moved 1000 items");
        }
        var channel = Channel.CreateBounded<int>(4);
        var reader = Task.Run(async () =>
        {
            long s = 0;
            await foreach (var v in channel.Reader.ReadAllAsync()) s += v;
            return s;
        });
        var writers = Enumerable.Range(0, 8).Select(w => Task.Run(async () =>
        {
            for (int i = 0; i < 500; i++) await channel.Writer.WriteAsync(1);
        })).ToArray();
        Task.WaitAll(writers);
        channel.Writer.Complete();
        T.Check(reader.Wait(TimeSpan.FromSeconds(30)) && reader.Result == 4000, "a bounded Channel from 8 writers");

        // A wait handle with a time-out, and many threads allocating while
        // the GC stops them over and over (signals, hijacking).
        using (var evt = new ManualResetEventSlim(false))
            T.Check(!evt.Wait(20), "ManualResetEventSlim.Wait(20 ms) times out");
        // (A ninth thread asks for 20 collections meanwhile: how often the GC
        // runs on its own depends on the machine's cache size.)
        int before = GC.CollectionCount(0);
        var collector = new Thread(() =>
        {
            for (int i = 0; i < 20; i++)
            {
                GC.Collect(0);
                Thread.Sleep(2);
            }
        });
        collector.Start();
        RunThreads(8, _ =>
        {
            var keep = new List<object>();
            for (int i = 0; i < 200_000; i++)
            {
                keep.Add(new byte[(i % 7) * 16 + 8]);
                if (keep.Count > 1000) keep.Clear();
            }
        });
        T.Check(collector.Join(TimeSpan.FromSeconds(60)), "the collecting thread ends");
        int collections = GC.CollectionCount(0) - before;
        T.Check(collections >= 20, $"8 threads allocating: {collections} collections stopped them all");
        T.Note($"{collections} gen-0 collections while 8 threads allocated");
    }

    internal static void RunThreads(int n, Action<int> body)
    {
        var ts = Enumerable.Range(0, n).Select(i => new Thread(() => body(i))).ToArray();
        foreach (var t in ts) t.Start();
        foreach (var t in ts)
            if (!t.Join(TimeSpan.FromSeconds(120)))
                T.Fail("a thread did not end within 120 s");
    }
}
