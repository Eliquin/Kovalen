// Program.cs - calls raw.c's raw system call, so the function is linked in
// (csharp-check-test expects tools/csharp_check_program.sh to refuse it).
using System.Runtime.InteropServices;

internal static class Program
{
    [DllImport("raw")]
    private static extern long raw_linux_getpid();

    private static int Main() => (int)raw_linux_getpid();
}
