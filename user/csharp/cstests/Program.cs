// cstests - what of .NET works on Kovalen, one part per run (docs/CSHARP.md
// section 5, PLAN.md TK10). The kernel's tests (src/proc/csharp_test.c)
// run `cstests PART [args]` and read its output: one "FAIL: ..." line per
// failed check, then "cstests PART: PASS (N checks)" and exit 0, or
// "cstests PART: FAILED (F of N checks)" and exit 1. Lines starting with
// "cstests PART: " are notes for the log (counts, timings).
//
// The parts: threads, sync, time, random, files, console, exceptions, gc,
// gc-soak, env, hostile, sockets, http, mapped, pipes, watcher (Io.cs);
// and the ones that end the program on purpose (crash-*,
// exit). Each is in its own file.
using System;
using System.Collections.Generic;
using System.IO;

internal static class Program
{
    private static readonly Dictionary<string, Action<string[]>> Parts = new()
    {
        ["threads"] = ThreadTests.Run,
        ["sync"] = SyncTests.Run,
        ["time"] = TimeTests.Run,
        ["random"] = RandomTests.Run,
        ["files"] = FileTests.Run,
        ["console"] = ConsoleTests.Run,
        ["exceptions"] = ExceptionTests.Run,
        ["gc"] = GcTests.Run,
        ["gc-soak"] = GcSoakTests.Run,
        ["env"] = EnvTests.Run,
        ["hostile"] = HostileTests.Run,
        ["sockets"] = SocketTests.Run,
        ["http"] = HttpTests.Run,
        ["mapped"] = MappedTests.Run,
        ["pipes"] = PipeTests.Run,
        ["watcher"] = WatcherTests.Run,
    };

    private static int Main(string[] args)
    {
        if (args.Length == 0)
            return Usage();
        string part = args[0];
        string[] rest = args[1..];
        // The parts that end the program themselves (Crash.cs).
        int? ended = CrashTests.Run(part, rest);
        if (ended is int code)
            return code;
        if (!Parts.TryGetValue(part, out var run))
            return Usage();
        T.Part = part;
        try
        {
            run(rest);
        }
        catch (Exception e)
        {
            // A part must not throw: that is a failure, with its story.
            T.Fail($"the part threw {e.GetType().Name}: {e.Message}\n{e.StackTrace}");
        }
        return T.Verdict();
    }

    private static int Usage()
    {
        Console.Error.WriteLine("usage: cstests PART [args]; PART is one of: " +
                                string.Join(", ", Parts.Keys) + ", " + CrashTests.Names);
        return 2;
    }
}

// The checks' bookkeeping, shared by every part.
internal static class T
{
    public static string Part = "";
    private static int checks, failures;
    private static readonly object Gate = new();

    public static void Check(bool ok, string what)
    {
        lock (Gate)
        {
            checks++;
            if (!ok)
            {
                failures++;
                Console.Out.WriteLine($"FAIL: {what}");
            }
        }
    }

    public static void Fail(string what) => Check(false, what);

    public static void Note(string what) => Console.Out.WriteLine($"cstests {Part}: {what}");

    public static int Verdict()
    {
        if (failures == 0 && checks > 0)
        {
            Console.Out.WriteLine($"cstests {Part}: PASS ({checks} checks)");
            Console.Out.Flush();
            return 0;
        }
        Console.Out.WriteLine($"cstests {Part}: FAILED ({failures} of {checks} checks)");
        Console.Out.Flush();
        return 1;
    }

    // The exception `action` throws, or null.
    public static Exception? Throws(Action action)
    {
        try
        {
            action();
        }
        catch (Exception e)
        {
            return e;
        }
        return null;
    }
}
