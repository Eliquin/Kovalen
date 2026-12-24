// cstests time and random (docs/CSHARP.md section 5).
//
// Time: Stopwatch reads CLOCK_MONOTONIC, DateTime.UtcNow CLOCK_REALTIME
// (both clock_gettime through musl's fast path); sleeps and time-outs are
// futex waits and nanosleep. Random: Random.Shared is seeded from the
// system's random bytes (System.Native: getrandom, which Kovalen's musl
// turns into SOCKET_RANDOM and which waits for an unseeded generator,
// K466/K584), and every string hash is seeded per process from the same
// source. Secure random bytes come from getrandom directly (SystemRandom
// below): .NET's RandomNumberGenerator on Linux is OpenSSL's, which
// Kovalen hasn't (K644; the crash part crypto-refused checks it says so).
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;

internal static class TimeTests
{
    public static void Run(string[] args)
    {
        // Monotonic: 100,000 samples never go back, on 8 threads too.
        long last = Stopwatch.GetTimestamp();
        bool back = false;
        for (int i = 0; i < 100_000; i++)
        {
            long now = Stopwatch.GetTimestamp();
            if (now < last) back = true;
            last = now;
        }
        T.Check(!back, "Stopwatch never went back over 100,000 samples");
        T.Check(Stopwatch.IsHighResolution && Stopwatch.Frequency == 1_000_000_000,
                $"Stopwatch counts nanoseconds (frequency {Stopwatch.Frequency})");
        int threadsBack = 0;
        SyncTests.RunThreads(8, _ =>
        {
            long l = Stopwatch.GetTimestamp();
            for (int i = 0; i < 20_000; i++)
            {
                long n = Stopwatch.GetTimestamp();
                if (n < l) Interlocked.Increment(ref threadsBack);
                l = n;
            }
        });
        T.Check(threadsBack == 0, "Stopwatch monotonic on 8 threads");
        long stamp = 0;
        var t = new Thread(() => stamp = Stopwatch.GetTimestamp());
        t.Start();
        t.Join();
        T.Check(Stopwatch.GetTimestamp() >= stamp, "Stopwatch monotonic across threads");

        // Sleeps never short: 1, 20, 100 ms; a Task.Delay; a timer.
        foreach (int ms in new[] { 1, 20, 100 })
        {
            var sw = Stopwatch.StartNew();
            Thread.Sleep(ms);
            double took = sw.Elapsed.TotalMilliseconds;
            T.Check(took >= ms, $"Thread.Sleep({ms}) took {took:F2} ms, never less");
        }
        var dsw = Stopwatch.StartNew();
        Task.Delay(50).Wait();
        T.Check(dsw.ElapsedMilliseconds >= 49, $"Task.Delay(50) took {dsw.ElapsedMilliseconds} ms");
        int ticks = 0;
        using (var fired = new CountdownEvent(5))
        using (var timer = new Timer(_ => { Interlocked.Increment(ref ticks); if (fired.CurrentCount > 0) fired.Signal(); }, null, 10, 10))
            T.Check(fired.Wait(TimeSpan.FromSeconds(10)), $"a 10 ms Timer fired 5 times ({ticks})");

        // The wall clock: a real date, and it agrees with the Stopwatch over
        // 200 ms (in one of three tries: Kovalen re-anchors the wall clock to
        // the real-time clock's second each minute, so it may step).
        var utc = DateTime.UtcNow;
        T.Check(utc.Year >= 2025 && utc.Year < 2100, $"the wall clock says {utc:yyyy-MM-dd HH:mm:ss} UTC");
        bool agreed = false;
        for (int attempt = 0; attempt < 3 && !agreed; attempt++)
        {
            var w0 = DateTime.UtcNow;
            var s0 = Stopwatch.StartNew();
            Thread.Sleep(200);
            double wall = (DateTime.UtcNow - w0).TotalMilliseconds, mono = s0.Elapsed.TotalMilliseconds;
            agreed = Math.Abs(wall - mono) < 30;
            if (!agreed) T.Note($"try {attempt + 1}: wall {wall:F1} ms, monotonic {mono:F1} ms");
        }
        T.Check(agreed, "DateTime.UtcNow and Stopwatch agree over 200 ms");
        T.Check(Math.Abs((DateTime.Now - DateTime.UtcNow).TotalHours) <= 14, "DateTime.Now is within a day's zones of UTC");
        T.Note($"local time zone \"{TimeZoneInfo.Local.Id}\", offset {TimeZoneInfo.Local.BaseUtcOffset}");
        T.Check(Environment.TickCount64 > 0, "Environment.TickCount64 counts up");

        // A new file's time is now.
        string file = Path.Combine(Path.GetTempPath(), $"cstests-time-{Environment.ProcessId}");
        File.WriteAllText(file, "now");
        var written = File.GetLastWriteTimeUtc(file);
        File.Delete(file);
        T.Check(Math.Abs((written - DateTime.UtcNow).TotalSeconds) < 5, $"a new file's time is now ({written:HH:mm:ss})");
    }
}

internal static class RandomTests
{
    public static void Run(string[] args)
    {
        // The system's random bytes: not all zero, not repeating.
        var a = new byte[64];
        var b = new byte[64];
        SystemRandom.Fill(a);
        SystemRandom.Fill(b);
        T.Check(a.Any(x => x != 0) && !a.SequenceEqual(b), "getrandom gives fresh bytes");
        var big = new byte[1 << 20];
        SystemRandom.Fill(big);
        var counts = new int[256];
        foreach (var x in big) counts[x]++;
        // 1 MiB over 256 values: 4096 each expected; a broken source would
        // be far off. (A bound loose enough never to fail by chance.)
        T.Check(counts.Min() > 3500 && counts.Max() < 4700, $"1 MiB of random bytes is evenly spread ({counts.Min()}..{counts.Max()})");
        T.Check(Random.Shared.Next(1, 7) is >= 1 and < 7, "Next(1, 7) within its range");

        // Random.Shared and seeded Random.
        var hits = new int[10];
        for (int i = 0; i < 100_000; i++) hits[Random.Shared.Next(10)]++;
        T.Check(hits.Min() > 9000 && hits.Max() < 11000, $"Random.Shared.Next(10) is even ({hits.Min()}..{hits.Max()})");
        var r1 = new Random(1234);
        var r2 = new Random(1234);
        T.Check(Enumerable.Range(0, 100).All(_ => r1.Next() == r2.Next()), "Random(seed) repeats itself");
        double d = Random.Shared.NextDouble();
        T.Check(d >= 0 && d < 1, "NextDouble in [0, 1)");
        int fromThreads = 0;
        SyncTests.RunThreads(8, _ => { for (int i = 0; i < 10_000; i++) if (Random.Shared.Next(2) == 1) Interlocked.Increment(ref fromThreads); });
        T.Check(fromThreads > 35_000 && fromThreads < 45_000, $"Random.Shared from 8 threads ({fromThreads} of 80,000 ones)");

        // Per-process hash seeds: the kernel's test compares two runs.
        string fixedText = "Kovalen: people and AI";
        // (and Random.Shared's seed: both come from the runtime's random
        // bytes, tools/kovalen_dotnet_random.c - two runs in the same
        // second must differ.)
        T.Note($"\"{fixedText}\" hashes to {(uint)fixedText.GetHashCode():x8}; random {Convert.ToHexString(a, 0, 8)}; shared {(ulong)Random.Shared.NextInt64():x16}; cookie {SystemRandom.StackGuardCookie():x16}");
        var set = new HashSet<string>(Enumerable.Range(0, 10_000).Select(i => $"k{i}"));
        T.Check(set.Count == 10_000 && set.Contains("k9999"), "a HashSet of 10,000 strings");
    }
}

// The system's secure random bytes: musl's getrandom (Kovalen's
// SOCKET_RANDOM), which waits until the generator is seeded. Called
// straight from the program (DirectPInvoke libc, cstests.csproj).
internal static unsafe partial class SystemRandom
{
    [LibraryImport("libc", EntryPoint = "getrandom", SetLastError = true)]
    private static partial nint GetRandom(byte* buffer, nuint length, uint flags);

    private const int EINTR = 4;

    // The runtime's stack-guard cookie, as tools/kovalen_dotnet_cookie.c
    // set it from getrandom at start (the kernel's test compares two runs).
    [LibraryImport("kovalen", EntryPoint = "kovalen_cookie_value")]
    private static partial ulong CookieValue();

    public static ulong StackGuardCookie() => CookieValue();

    public static void Fill(Span<byte> into)
    {
        fixed (byte* start = into)
        {
            int done = 0;
            while (done < into.Length)
            {
                nint got = GetRandom(start + done, (nuint)(into.Length - done), 0);
                if (got > 0)
                    done += (int)got;
                else if (got < 0 && Marshal.GetLastPInvokeError() == EINTR)
                    continue;
                else
                    throw new IOException($"getrandom failed (errno {Marshal.GetLastPInvokeError()})");
            }
        }
    }
}
