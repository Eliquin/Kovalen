// cshello - the first C# program on Kovalen (docs/CSHARP.md, PLAN.md TK10).
//
// Compiled ahead of time by .NET NativeAOT on the PC and linked against
// Kovalen's own musl (tools/kovalen-dotnet): this proves the start (musl's
// crt1.o with the Kovalen mark, then NativeAOT's runtime: the garbage
// collector reserving its range, the finalizer thread, the class library's
// start-up), formatted output on the console and the exit code. It is also
// what the start-up time of a C# program is measured with
// (src/proc/csharp_test.c), so "quiet" does nothing more than print one
// line. The kernel's test reads its output and its exit code.
using System;
using System.IO;

internal static class Program
{
    private static int Main(string[] args)
    {
        try
        {
            Console.Out.WriteLine("Hello from C# on Kovalen!");
            if (args.Length > 0 && args[0] == "quiet")
                return 0;
            Console.Out.WriteLine($"cshello: {args.Length} argument(s), the first \"{(args.Length > 0 ? args[0] : "")}\"");
            // A little of everything the start set up: the heap (and a
            // collection), a second thread, the clock.
            var bytes = new byte[1 << 20];
            bytes[^1] = 1;
            GC.Collect();
            int fromThread = 0;
            var t = new System.Threading.Thread(() => fromThread = 42);
            t.Start();
            t.Join();
            if (fromThread != 42 || bytes[^1] != 1 || DateTime.UtcNow.Year < 2025)
            {
                Console.Out.WriteLine("cshello: FAIL the heap, a thread or the clock");
                return 1;
            }
            Console.Out.WriteLine("cshello: all checks passed");
            Console.Out.Flush();
            return 0;
        }
        catch (IOException)
        {
            // The console gone: a failure, said by the exit code.
            return 1;
        }
    }
}
