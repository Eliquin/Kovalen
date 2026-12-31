// cstests exceptions, gc, hostile and the parts that end the program
// (docs/CSHARP.md section 5).
//
// Exceptions: NativeAOT unwinds with its own tables (.dotnet_eh_table) and
// turns hardware faults into exceptions - a null dereference is a SIGSEGV,
// an integer division by zero a SIGFPE; the runtime's signal handler reads
// the faulting context from the ucontext Kovalen's musl builds and sends
// the thread on to the exception's dispatch by changing it. So these test
// the layer's signal frames as much as .NET.
// GC: the collector's settings for Kovalen (user/csharp/Kovalen.props),
// collections, finalizers, the large-object heap, and running out cleanly.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;

internal sealed class DeliberateException : Exception
{
    public int Code { get; }
    public DeliberateException(string message, int code) : base(message) => Code = code;
}

internal static class ExceptionTests
{
    public static void Run(string[] args)
    {
        // try / catch / finally, in order, across 20 frames.
        var order = new StringBuilder();
        try
        {
            try
            {
                Deep(20, order);
            }
            finally
            {
                order.Append('F');
            }
        }
        catch (DeliberateException e) when (e.Code == 20)
        {
            order.Append('C');
        }
        T.Check(order.ToString() == new string('f', 21) + "FC", $"finally blocks then the filtered catch, in order ({order})");

        // A rethrow keeps the first stack trace; the trace names methods.
        var caught = T.Throws(() =>
        {
            try { Thrower(); }
            catch (InvalidOperationException) { throw; }
        });
        T.Check(caught is InvalidOperationException, "throw; rethrows the same exception");
        T.Check(caught?.StackTrace?.Contains("ExceptionTests.Thrower") == true, "its stack trace names the method that threw");
        T.Check(T.Throws(() => throw new AggregateException(new DeliberateException("inner", 1))) is AggregateException { InnerExceptions.Count: 1 },
                "an exception holding another");

        // Hardware faults become exceptions (signals, the ucontext).
        int[]? nothing = Nothing();
        T.Check(T.Throws(() => _ = nothing![0]) is NullReferenceException, "a null dereference: NullReferenceException (SIGSEGV)");
        object? nobody = NothingObject();
        T.Check(T.Throws(() => _ = nobody!.GetHashCode()) is NullReferenceException, "a call on null: NullReferenceException");
        int zero = Zero();
        T.Check(T.Throws(() => _ = 10 / zero) is DivideByZeroException, "an integer division by zero: DivideByZeroException (SIGFPE)");
        T.Check(T.Throws(() => _ = int.MinValue / (zero - 1)) is OverflowException or ArithmeticException, "int.MinValue / -1: an ArithmeticException");
        // And again, many times: each fault's signal frame is left cleanly.
        int nres = 0;
        for (int i = 0; i < 1000; i++)
            if (T.Throws(() => _ = nothing![i]) is NullReferenceException) nres++;
        T.Check(nres == 1000, $"1000 null dereferences in a row ({nres})");
        int fromThreads = 0;
        SyncTests.RunThreads(8, _ => { for (int i = 0; i < 200; i++) if (T.Throws(() => _ = 1 / zero) is DivideByZeroException) Interlocked.Increment(ref fromThreads); });
        T.Check(fromThreads == 1600, $"faults on 8 threads at once ({fromThreads})");

        // The library's own exceptions.
        var arr = new int[3];
        int bad = 3 + zero;
        T.Check(T.Throws(() => _ = arr[bad]) is IndexOutOfRangeException, "IndexOutOfRangeException");
        object boxed = "text";
        T.Check(T.Throws(() => _ = (int)boxed) is InvalidCastException, "InvalidCastException");
        T.Check(T.Throws(() => _ = checked(int.MaxValue + (1 + zero))) is OverflowException, "checked arithmetic: OverflowException");
        T.Check(T.Throws(() => int.Parse("nope")) is FormatException, "FormatException");
        T.Check(T.Throws(() => new Dictionary<int, int>()[5].ToString()) is KeyNotFoundException, "KeyNotFoundException");

        // Across threads and tasks.
        Exception? onThread = null;
        var t = new Thread(() => { try { Thrower(); } catch (Exception e) { onThread = e; } });
        t.Start();
        t.Join();
        T.Check(onThread is InvalidOperationException, "caught on another thread");
        var task = Task.Run(() => throw new DeliberateException("in a task", 5));
        T.Check(T.Throws(() => task.Wait()) is AggregateException { InnerException: DeliberateException { Code: 5 } }, "a task's exception comes back wrapped");
        T.Check(T.Throws(() => AwaitThrows().GetAwaiter().GetResult()) is DeliberateException { Code: 6 }, "await rethrows the exception itself");

        // using: Dispose runs while an exception passes.
        var res = new Resource();
        T.Throws(() => { using (res) throw new DeliberateException("passing", 7); });
        T.Check(res.Disposed, "Dispose ran on the way out");

        // The cost of a throw and catch (a note).
        var sw = Stopwatch.StartNew();
        for (int i = 0; i < 10_000; i++)
            try { throw new DeliberateException("cheap?", i); } catch (DeliberateException) { }
        T.Note($"a throw and catch: {sw.Elapsed.TotalMilliseconds * 100:F1} us");
        T.Check(true, "10,000 throws");
    }

    private static void Deep(int n, StringBuilder order)
    {
        try
        {
            if (n == 0) throw new DeliberateException("deep", 20);
            Deep(n - 1, order);
        }
        finally
        {
            order.Append('f');
        }
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static void Thrower() => throw new InvalidOperationException("thrown on purpose");

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static int[]? Nothing() => null;

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static object? NothingObject() => null;

    [MethodImpl(MethodImplOptions.NoInlining)]
    internal static int Zero() => 0;

    private static async Task AwaitThrows()
    {
        await Task.Yield();
        throw new DeliberateException("after an await", 6);
    }

    private sealed class Resource : IDisposable
    {
        public bool Disposed;
        public void Dispose() => Disposed = true;
    }
}

internal sealed class Finalized
{
    public static int Count;
    ~Finalized() => Interlocked.Increment(ref Count);
}

// gc-soak: 150 rounds of allocating and dropping 16 MiB (small objects and
// large ones), an aggressive collection - which hands memory back to the
// system by mapping MEMORY_NONE over it - every 5th. The kernel's test
// samples the program's region count meanwhile (K651); here the heap must
// come back down and every round must finish.
internal static class GcSoakTests
{
    public static void Run(string[] args)
    {
        var sw = System.Diagnostics.Stopwatch.StartNew();
        long most = 0;
        for (int round = 0; round < 150; round++)
        {
            var keep = new List<byte[]>();
            long bytes = 0;
            int i = 0;
            while (bytes < 16L << 20)
            {
                // Mostly small, every 16th large (the large object heap).
                int size = (i++ & 15) == 15 ? 200_000 + (round * 4096) % 100_000 : 64 + (i * 37) % 4000;
                var a = new byte[size];
                a[size - 1] = (byte)round;
                keep.Add(a);
                bytes += size;
            }
            most = Math.Max(most, GC.GetTotalMemory(false));
            T.Check(keep[^1][^1] == (byte)round, "the last array of a round holds what was written");
            keep = null;
            if (round % 5 == 4)
                GC.Collect(2, GCCollectionMode.Aggressive, blocking: true, compacting: true);
            else
                GC.Collect();
        }
        GC.Collect(2, GCCollectionMode.Aggressive, blocking: true, compacting: true);
        var info = GC.GetGCMemoryInfo();
        T.Note($"150 rounds in {sw.ElapsedMilliseconds} ms; heap at most {most >> 20} MiB, committed after {info.TotalCommittedBytes >> 20} MiB, " +
               $"{GC.CollectionCount(2)} full collections");
        T.Check(info.TotalCommittedBytes < 32L << 20, $"the committed memory came back down ({info.TotalCommittedBytes >> 20} MiB)");
    }
}

// tools/kovalen_dotnet_gc.c's choice, and the RAM it chose from.
internal static unsafe partial class GcRange
{
    [LibraryImport("kovalen", EntryPoint = "kovalen_gc_range_chosen")]
    private static partial ulong ChosenRange();

    [LibraryImport("libc", EntryPoint = "sysinfo")]
    private static partial int SysInfo(byte* info);

    public static ulong Chosen() => ChosenRange();

    // struct sysinfo (musl, x86-64): totalram at 32, mem_unit at 104.
    public static ulong Ram()
    {
        byte* info = stackalloc byte[512];
        if (SysInfo(info) != 0) return 0;
        uint unit = *(uint*)(info + 104);
        return *(ulong*)(info + 32) * (unit == 0 ? 1u : unit);
    }
}

internal static class GcTests
{
    public static void Run(string[] args)
    {
        // The GC's range (docs/CSHARP.md section 4; audit 14): not baked in
        // any more but chosen at start by tools/kovalen_dotnet_gc.c for
        // this machine - its RAM, at least 1 GiB, at most 4 GiB, whole MiB
        // - unless the environment names one, which is kept as given.
        T.Check(AppContext.GetData("System.GC.RegionRange") == null,
                $"no fixed range baked in: {AppContext.GetData("System.GC.RegionRange")}");
        ulong range = Convert.ToUInt64(GC.GetConfigurationVariables()["GCRegionRange"]);
        ulong chosen = GcRange.Chosen();
        string? given = Environment.GetEnvironmentVariable("DOTNET_GCRegionRange");
        if (given != null)
        {
            ulong want = Convert.ToUInt64(given.StartsWith("0x") ? given[2..] : given, 16);
            T.Check(chosen == 0 && range == want,
                    $"the environment's range is kept: {range:x} (asked {want:x}, chosen here {chosen:x})");
        }
        else
        {
            T.Check(chosen == range, $"the GC uses the range chosen at start ({range:x}, chosen {chosen:x})");
            T.Check(range >= 1UL << 30 && range <= 1UL << 32 && range % (1UL << 20) == 0,
                    $"the range is 1-4 GiB in whole MiB ({range >> 20} MiB)");
            ulong ram = GcRange.Ram();
            ulong expect = Math.Clamp(ram, 1UL << 30, 1UL << 32) & ~((1UL << 20) - 1);
            T.Check(range == expect, $"the range follows the RAM ({range >> 20} MiB for {ram >> 20} MiB)");
            T.Note($"GC range {range >> 20} MiB for {ram >> 20} MiB of RAM");
        }
        T.Check(AppContext.GetData("System.GC.RegionSize") as string == "0x100000", "its region size too");
        T.Check(!GCSettings.IsServerGC, "workstation GC");
        var info0 = GC.GetGCMemoryInfo();
        T.Note($"start: heap {info0.HeapSizeBytes / 1024} KiB, committed {info0.TotalCommittedBytes / 1024} KiB, " +
               $"available {info0.TotalAvailableMemoryBytes / (1024 * 1024)} MiB, latency {GCSettings.LatencyMode}");

        // Many small objects, then every generation collected.
        var keep = new List<object>();
        for (int i = 0; i < 200_000; i++) keep.Add(new int[i % 16 + 1]);
        long allocated = GC.GetTotalAllocatedBytes();
        T.Check(allocated > 200_000 * 24, $"200,000 small objects ({allocated / 1024} KiB allocated)");
        GC.Collect(0);
        GC.Collect(1);
        GC.Collect(2, GCCollectionMode.Forced, blocking: true, compacting: true);
        T.Check(keep.Count == 200_000 && ((int[])keep[199_999]).Length == 16, "live objects survive compacting collections");
        T.Check(GC.CollectionCount(2) >= 1, "a gen-2 collection ran");
        keep.Clear();

        // Finalizers run on the finalizer thread; weak references clear.
        WeakReference weak = MakeGarbage();
        GC.Collect();
        GC.WaitForPendingFinalizers();
        GC.Collect();
        T.Check(Finalized.Count == 1000, $"1000 finalizers ran ({Finalized.Count})");
        T.Check(!weak.IsAlive, "a weak reference to garbage is cleared");

        // Large objects (8 MiB regions): 48 MiB live at once, then freed.
        var large = new List<byte[]>();
        for (int i = 0; i < 12; i++)
        {
            var a = new byte[4 << 20];
            a[^1] = (byte)i;
            large.Add(a);
        }
        T.Check(large.Select((a, i) => a[^1] == (byte)i).All(x => x), "12 large arrays of 4 MiB");
        var mid = GC.GetGCMemoryInfo();
        large.Clear();
        GC.Collect(2, GCCollectionMode.Forced, true, true);
        var after = GC.GetGCMemoryInfo();
        T.Note($"with 48 MiB live: committed {mid.TotalCommittedBytes / (1024 * 1024)} MiB; after: {after.TotalCommittedBytes / (1024 * 1024)} MiB");
        T.Check(after.HeapSizeBytes < mid.HeapSizeBytes, "freed large objects leave the heap");

        // Pinned memory and a no-GC region.
        var pinned = GC.AllocateArray<byte>(4096, pinned: true);
        unsafe
        {
            fixed (byte* p = pinned)
            {
                GC.Collect();
                p[100] = 9;
            }
        }
        T.Check(pinned[100] == 9, "a pinned array written through a pointer across a collection");
        bool noGc = GC.TryStartNoGCRegion(1 << 20);
        int before = GC.CollectionCount(0);
        for (int i = 0; i < 1000; i++) _ = new byte[100];
        bool none = GC.CollectionCount(0) == before;
        if (noGc) GC.EndNoGCRegion();
        T.Check(noGc && none, "a no-GC region of 1 MiB holds");

        // Background collections while 4 threads churn.
        int stop = 0;
        var churn = Enumerable.Range(0, 4).Select(_ => new Thread(() =>
        {
            var ring = new object[512];
            int i = 0;
            while (Volatile.Read(ref stop) == 0) ring[i++ & 511] = new byte[(i & 63) * 32];
        })).ToArray();
        foreach (var c in churn) c.Start();
        for (int i = 0; i < 20; i++) { GC.Collect(2, GCCollectionMode.Optimized, blocking: false); Thread.Sleep(5); }
        Volatile.Write(ref stop, 1);
        foreach (var c in churn) T.Check(c.Join(TimeSpan.FromSeconds(30)), "a churning thread ended");

        // Too big an array: OutOfMemoryException, not a crash.
        // (Kept alive, so the compiler can't drop the allocation; a failure
        // names what happened instead.)
        var big = T.Throws(() => GC.KeepAlive(new byte[Array.MaxLength]));
        T.Check(big is OutOfMemoryException,
                $"a 2 GiB array (more than the GC's range): OutOfMemoryException, got {big?.GetType().Name ?? "no exception"}");
        var bigger = T.Throws(() => GC.KeepAlive(new long[Array.MaxLength]));
        T.Check(bigger is OutOfMemoryException,
                $"a 16 GiB array: OutOfMemoryException, got {bigger?.GetType().Name ?? "no exception"}");
        var again = new byte[1 << 20];
        T.Check(again.Length == 1 << 20, "and the heap still works");
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static WeakReference MakeGarbage()
    {
        for (int i = 0; i < 1000; i++) _ = new Finalized();
        return new WeakReference(new object());
    }
}

// cstests oom: run with a small heap limit by the kernel's test
// (DOTNET_GCHeapHardLimit): allocating until the limit throws
// OutOfMemoryException, the program catches it, frees, and goes on.
internal static class OomTests
{
    public static void Run(string[] args)
    {
        var info = GC.GetGCMemoryInfo();
        T.Note($"heap limit {info.TotalAvailableMemoryBytes / (1024 * 1024)} MiB");
        var hold = new List<byte[]>();
        bool oom = false;
        try
        {
            for (int i = 0; i < 100_000; i++)
            {
                var a = new byte[1 << 20];
                a[0] = 1;
                hold.Add(a);
            }
        }
        catch (OutOfMemoryException)
        {
            oom = true;
        }
        long held = hold.Count;
        T.Check(oom, $"allocating 1 MiB arrays ended in OutOfMemoryException after {held} MiB");
        T.Check(held >= 8 && held <= info.TotalAvailableMemoryBytes / (1 << 20) + 1, "not before 8 MiB, not past the limit");
        hold.Clear();
        GC.Collect();
        var after = new List<byte[]>();
        for (int i = 0; i < 8; i++) after.Add(new byte[1 << 20]);
        T.Check(after.Count == 8, "after freeing, allocation works again");
    }
}

internal static class HostileTests
{
    // cstests hostile FILE...: files the kernel's test wrote, each hostile
    // in its own way (garbage, broken UTF-8, JSON nested 100,000 deep, a
    // truncated document, a number of 10,000 digits, an empty file). Each
    // must be read and refused (or accepted) cleanly: an exception the
    // program expects, never a crash, and the program goes on.
    public static void Run(string[] args)
    {
        T.Check(args.Length > 0, "files were given");
        foreach (string file in args)
        {
            string name = Path.GetFileName(file);
            byte[] bytes;
            try
            {
                bytes = File.ReadAllBytes(file);
            }
            catch (IOException e)
            {
                T.Fail($"{name}: could not be read: {e.Message}");
                continue;
            }
            // As text: broken UTF-8 becomes U+FFFD, nothing throws.
            string text = Encoding.UTF8.GetString(bytes);
            T.Check(text.Length <= bytes.Length, $"{name}: decoded as UTF-8 ({text.Length} chars)");
            var strict = new UTF8Encoding(false, throwOnInvalidBytes: true);
            bool validUtf8 = T.Throws(() => strict.GetString(bytes)) == null;
            // As JSON: a document within the limits, or JsonException.
            string verdict;
            try
            {
                using var doc = JsonDocument.Parse(bytes, new JsonDocumentOptions { MaxDepth = 64 });
                verdict = $"JSON {doc.RootElement.ValueKind}";
                if (doc.RootElement.ValueKind == JsonValueKind.Number)
                    verdict += doc.RootElement.TryGetDouble(out double d) ? $" ({(double.IsInfinity(d) ? "infinite" : "finite")})" : " (unreadable)";
            }
            catch (JsonException e)
            {
                verdict = $"refused as JSON ({e.GetType().Name})";
            }
            // As numbers: TryParse says no, never throws.
            bool number = long.TryParse(text, out _);
            T.Note($"{name}: {bytes.Length} bytes, UTF-8 {(validUtf8 ? "valid" : "broken")}, {verdict}, {(number ? "a number" : "not a long")}");
            T.Check(true, $"{name}: handled");
        }
        // Still alive and well.
        T.Check(new string('a', 1000).Length == 1000, "the program goes on");
    }
}

// The parts that end the program on purpose: the kernel's test checks the
// message and how it ended. Returns null for any other part.
internal static class CrashTests
{
    public const string Names = "crash-unhandled, crash-thread, crash-null, crash-failfast, crash-overflow, crypto-refused, exit CODE, exit-thread CODE, oom";

    public static int? Run(string part, string[] args)
    {
        switch (part)
        {
        case "crash-unhandled":
            Console.Out.WriteLine("cstests crash-unhandled: throwing");
            Console.Out.Flush();
            throw new InvalidOperationException("a deliberate unhandled exception");
        case "crash-thread":
        {
            var t = new Thread(() => throw new DeliberateException("a deliberate exception in a thread", 9)) { Name = "doomed" };
            t.Start();
            t.Join();
            Console.Out.WriteLine("cstests crash-thread: went on");
            return 0;
        }
        case "crash-null":
        {
            int[]? none = null;
            Console.Out.WriteLine("cstests crash-null: dereferencing null");
            Console.Out.Flush();
            return none![ExceptionTests.Zero()];
        }
        case "crash-failfast":
            Environment.FailFast("a deliberate fail-fast");
            return 0;
        case "crash-overflow":
        {
            var t = new Thread(() => Console.Out.WriteLine(Overflow(0)), 1 << 20) { Name = "deep" };
            Console.Out.WriteLine("cstests crash-overflow: recursing");
            Console.Out.Flush();
            t.Start();
            t.Join();
            Console.Out.WriteLine("cstests crash-overflow: went on");
            return 0;
        }
        case "crypto-refused":
        {
            // .NET's crypto classes on Linux are OpenSSL's, which Kovalen
            // hasn't (K644): the runtime says so and stops the program.
            Console.Out.WriteLine("cstests crypto-refused: asking RandomNumberGenerator");
            Console.Out.Flush();
            var bytes = new byte[16];
            System.Security.Cryptography.RandomNumberGenerator.Fill(bytes);
            Console.Out.WriteLine("cstests crypto-refused: went on");
            return 0;
        }
        case "exit" when args.Length == 1 && int.TryParse(args[0], out int code):
            Console.Out.WriteLine($"cstests exit: exiting with {code}");
            Console.Out.Flush();
            return code;
        case "exit-thread" when args.Length == 1 && int.TryParse(args[0], out int tcode):
        {
            // Environment.Exit from another thread while main waits.
            var t = new Thread(() =>
            {
                Console.Out.WriteLine($"cstests exit-thread: exiting with {tcode} from a thread");
                Console.Out.Flush();
                Environment.Exit(tcode);
            });
            t.Start();
            Thread.Sleep(Timeout.Infinite);
            return 0;
        }
        case "oom":
            T.Part = "oom";
            try { OomTests.Run(args); }
            catch (Exception e) { T.Fail($"the part threw {e.GetType().Name}: {e.Message}"); }
            return T.Verdict();
        default:
            return null;
        }
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static long Overflow(long n)
    {
        Span<byte> frame = stackalloc byte[256];
        frame[(int)(n & 255)] = 1;
        return Overflow(n + 1) + frame[0];
    }
}
