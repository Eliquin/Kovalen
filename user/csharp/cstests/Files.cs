// cstests files, console and env (docs/CSHARP.md section 5).
//
// Files: System.IO through System.Native's open, read, write, pwrite,
// fstat, lseek, ftruncate, fsync, rename, readdir, unlink... on Kovalen's
// musl. Console: .NET writes to fds 1 and 2 with write(); a redirected
// console (the tests' file) has no terminal. Env: arguments, the
// environment, the working folder, what .NET says about the machine, and
// System.Diagnostics.Process, which needs vfork - Kovalen has no fork
// (K240): it must fail cleanly, with an exception.
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;

internal static class FileTests
{
    public static void Run(string[] args)
    {
        string root = Path.Combine(Path.GetTempPath(), $"cstests-files-{Environment.ProcessId}");
        if (Directory.Exists(root)) Directory.Delete(root, true);
        string deep = Path.Combine(root, "a", "b", "c");
        Directory.CreateDirectory(deep);
        T.Check(Directory.Exists(deep), "Directory.CreateDirectory made three levels");

        // Write, read, append; UTF-8 both ways.
        string f = Path.Combine(deep, "text.txt");
        File.WriteAllText(f, "first line\nüñï ✓\n");
        File.AppendAllText(f, "appended\n");
        T.Check(File.ReadAllText(f) == "first line\nüñï ✓\nappended\n", "write, append and read back UTF-8 text");
        T.Check(File.ReadAllLines(f).Length == 3, "ReadAllLines splits into 3 lines");

        // A FileStream: 3 MiB in uneven pieces, seek, SetLength both ways,
        // Flush(true) (fsync), read back.
        string bin = Path.Combine(root, "big.bin");
        var rnd = new Random(7);
        var expect = new byte[3 << 20];
        rnd.NextBytes(expect);
        using (var fs = new FileStream(bin, FileMode.CreateNew, FileAccess.ReadWrite, FileShare.None, 4096))
        {
            int at = 0;
            while (at < expect.Length)
            {
                int n = Math.Min(rnd.Next(1, 70_000), expect.Length - at);
                fs.Write(expect, at, n);
                at += n;
            }
            fs.Flush(true);
            T.Check(fs.Length == expect.Length, "3 MiB written in uneven pieces");
            fs.Seek(-10, SeekOrigin.End);
            var tail = new byte[10];
            fs.ReadExactly(tail);
            T.Check(tail.SequenceEqual(expect[^10..]), "Seek from the end and read");
            fs.Seek(1000, SeekOrigin.Begin);
            fs.Seek(24, SeekOrigin.Current);
            T.Check(fs.ReadByte() == expect[1024], "Seek from the start and the current place");
            fs.SetLength(5000);
            T.Check(fs.Length == 5000, "SetLength shortens");
            fs.SetLength(9000);
            fs.Seek(5000, SeekOrigin.Begin);
            var zeros = new byte[4000];
            fs.ReadExactly(zeros);
            T.Check(fs.Length == 9000 && zeros.All(z => z == 0), "SetLength lengthens with zeros");
        }
        var back = File.ReadAllBytes(bin);
        T.Check(back.Length == 9000 && back.AsSpan(0, 5000).SequenceEqual(expect.AsSpan(0, 5000)), "the file reads back");
        T.Check(T.Throws(() => new FileStream(bin, FileMode.CreateNew)) is IOException, "CreateNew on an existing file: IOException");

        // Metadata.
        var info = new FileInfo(bin);
        T.Check(info.Exists && info.Length == 9000 && !info.Attributes.HasFlag(FileAttributes.Directory), "FileInfo: a 9000-byte file");
        T.Check(new DirectoryInfo(deep).Attributes.HasFlag(FileAttributes.Directory), "DirectoryInfo: a folder");
        T.Check(Math.Abs((info.LastWriteTimeUtc - DateTime.UtcNow).TotalMinutes) < 2, "its write time is now");

        // Copy, move (plain, over a file), enumerate, delete.
        string copy = Path.Combine(root, "copy.bin");
        File.Copy(bin, copy);
        T.Check(File.ReadAllBytes(copy).SequenceEqual(back), "File.Copy copies every byte");
        T.Check(T.Throws(() => File.Copy(bin, copy)) is IOException, "File.Copy onto an existing file: IOException");
        File.Copy(f, copy, overwrite: true);
        T.Check(File.ReadAllText(copy).StartsWith("first line"), "File.Copy with overwrite");
        string moved = Path.Combine(deep, "moved.bin");
        File.Move(bin, moved);
        T.Check(!File.Exists(bin) && File.Exists(moved), "File.Move");
        File.Move(copy, moved, overwrite: true);
        T.Check(!File.Exists(copy) && File.ReadAllText(moved).StartsWith("first line"), "File.Move over a file");
        var names = Directory.EnumerateFileSystemEntries(deep).Select(Path.GetFileName).OrderBy(n => n, StringComparer.Ordinal).ToArray();
        T.Check(names.SequenceEqual(new[] { "moved.bin", "text.txt" }), $"listing: {string.Join(", ", names)}");
        T.Check(Directory.GetDirectories(root).Length == 1, "one folder at the top");
        string full = Path.GetFullPath(Path.Combine(deep, "..", "c", ".", "text.txt"));
        T.Check(full == f, $"GetFullPath folds .. and . ({full})");

        // Error kinds.
        T.Check(T.Throws(() => File.ReadAllText(Path.Combine(root, "none"))) is FileNotFoundException, "a missing file: FileNotFoundException");
        T.Check(T.Throws(() => File.ReadAllText(Path.Combine(root, "no", "where"))) is DirectoryNotFoundException, "a missing folder: DirectoryNotFoundException");
        T.Check(T.Throws(() => Directory.Delete(Path.Combine(root, "a"))) is IOException, "deleting a folder that isn't empty: IOException");
        T.Check(T.Throws(() => File.ReadAllText(deep)) is UnauthorizedAccessException or IOException, "reading a folder as a file fails");

        // A file shared between two streams, and a lot of small files.
        using (var w = new FileStream(f, FileMode.Append, FileAccess.Write, FileShare.Read))
        using (var r = new FileStream(f, FileMode.Open, FileAccess.Read, FileShare.ReadWrite))
        {
            w.Write(Encoding.UTF8.GetBytes("shared\n"));
            w.Flush();
            T.Check(new StreamReader(r).ReadToEnd().EndsWith("shared\n"), "a second stream sees the first's write");
        }
        for (int i = 0; i < 200; i++)
            File.WriteAllText(Path.Combine(root, $"small-{i}"), i.ToString());
        T.Check(Directory.GetFiles(root, "small-*").Length == 200, "200 small files");
        T.Check(File.ReadAllText(Path.Combine(root, "small-199")) == "199", "and they hold what was written");

        Directory.Delete(root, recursive: true);
        T.Check(!Directory.Exists(root), "Directory.Delete(recursive) removes the tree");
    }
}

internal static class ConsoleTests
{
    public static void Run(string[] args)
    {
        T.Check(Console.IsOutputRedirected, "the console's output is redirected (to the test's file)");
        Console.Out.WriteLine("cstests console: UTF-8 out: üñï ✓ Ω");
        Console.Error.WriteLine("cstests console: to the error stream");
        // 1 MiB in many lines: none lost, none torn (the test counts them).
        var line = new string('x', 1000);
        for (int i = 0; i < 1000; i++)
            Console.Out.WriteLine($"{i:D4} {line}");
        Console.Out.Flush();
        T.Check(true, "1000 lines of 1005 bytes written");
        // No input given: reading ends at once with nothing.
        T.Check(Console.In.ReadLine() == null, "Console.In at its end reads null");
        // Colours and the cursor do nothing on a file, and throw nothing.
        T.Check(T.Throws(() => { Console.ForegroundColor = ConsoleColor.Red; Console.ResetColor(); }) == null,
                "console colours on a file are ignored");
        var sb = new StringBuilder();
        using (var sw = new StringWriter(sb))
        {
            var old = Console.Out;
            Console.SetOut(sw);
            Console.WriteLine("into a StringWriter");
            Console.SetOut(old);
        }
        T.Check(sb.ToString() == "into a StringWriter\n", "Console.SetOut redirects and comes back");
        T.Check(Console.OutputEncoding.WebName == "utf-8", $"the console writes UTF-8 ({Console.OutputEncoding.WebName})");
    }
}

internal static class EnvTests
{
    public static void Run(string[] args)
    {
        // The arguments as the kernel's test gave them: alpha, "two words", ünï.
        string[] expected = { "alpha", "two words", "\u00fcn\u00ef" };
        T.Check(args.SequenceEqual(expected), $"arguments as given: [{string.Join("|", args)}]");
        string[] all = Environment.GetCommandLineArgs();
        T.Check(all.Length == 5 && all[1] == "env", $"GetCommandLineArgs has the program and the part ({all.Length})");

        Environment.SetEnvironmentVariable("CSTESTS_VALUE", "set by me");
        T.Check(Environment.GetEnvironmentVariable("CSTESTS_VALUE") == "set by me", "SetEnvironmentVariable / Get");
        string? fromThread = null;
        var t = new System.Threading.Thread(() => fromThread = Environment.GetEnvironmentVariable("CSTESTS_VALUE"));
        t.Start();
        t.Join();
        T.Check(fromThread == "set by me", "another thread sees it");
        Environment.SetEnvironmentVariable("CSTESTS_VALUE", null);
        T.Check(Environment.GetEnvironmentVariable("CSTESTS_VALUE") == null, "and it can be removed");
        T.Check(Environment.GetEnvironmentVariables().Count >= 1, "GetEnvironmentVariables lists them");

        T.Check(Environment.CurrentDirectory == "/", $"the working folder is / ({Environment.CurrentDirectory})");
        string tmp = Path.GetTempPath();
        T.Check(tmp == "/tmp/", $"Path.GetTempPath is /tmp/ ({tmp})");
        Environment.CurrentDirectory = tmp;
        File.WriteAllText("cstests-env-relative", "here");
        T.Check(File.Exists("/tmp/cstests-env-relative"), "a relative name follows the working folder");
        File.Delete("cstests-env-relative");
        Environment.CurrentDirectory = "/";

        T.Check(Environment.ProcessId > 0, $"Environment.ProcessId {Environment.ProcessId}");
        T.Check(RuntimeInformation.IsOSPlatform(OSPlatform.Linux), "the class library takes its Linux paths (linux-musl-x64)");
        T.Note($"OS: {RuntimeInformation.OSDescription}; machine {Environment.MachineName}; {RuntimeInformation.RuntimeIdentifier}; {RuntimeInformation.FrameworkDescription}");
        T.Check(RuntimeInformation.OSArchitecture == Architecture.X64, "x86-64");
        T.Check(Environment.Is64BitProcess, "a 64-bit process");
        T.Check(!System.Runtime.CompilerServices.RuntimeFeature.IsDynamicCodeSupported, "no dynamic code (no JIT: NativeAOT)");
        T.Check(System.Globalization.CultureInfo.CurrentCulture.Name == "", "the invariant culture (no ICU on Kovalen)");

        // System.Diagnostics.Process needs vfork: Kovalen has no fork
        // (K240). It must fail with an exception, not end the program.
        var e = T.Throws(() => Process.Start(new ProcessStartInfo("/bin/echo", "hi") { RedirectStandardOutput = true, UseShellExecute = false }));
        T.Check(e is Win32Exception, $"Process.Start fails cleanly ({e?.GetType().Name}: {e?.Message})");
        T.Check(Process.GetCurrentProcess().Id == Environment.ProcessId, "Process.GetCurrentProcess knows itself");
    }
}
