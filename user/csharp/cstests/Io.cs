// cstests sockets, http, mapped, pipes and watcher (docs/CSHARP.md
// section 5; PLAN.md K645): the parts of .NET's base library that sit on
// Kovalen's sockets, mappings and pipes.
//
// Sockets: TCP and UDP over IPv4 on 127.0.0.1 through System.Native's
// socket, bind, listen, accept, connect, send and recv on Kovalen's musl
// (SYS_SOCKET), and .NET's async engine, which waits with epoll (musl's
// events.c). HttpClient: a GET and a POST to a small server of the test's
// own on 127.0.0.1 (plain HTTP: HTTPS needs OpenSSL, refused, K644).
// Mapped: MemoryMappedFile over a file (MAP_SHARED: what one view writes
// another sees, and the file holds it after the views close) and an
// anonymous one. Pipes: anonymous pipes (pipe2) between two threads; a
// named pipe is a Unix-domain socket on Linux, which Kovalen hasn't
// (AF_UNIX is EAFNOSUPPORT): it must be refused with an exception.
// Watcher: FileSystemWatcher needs inotify, which Kovalen hasn't (ENOSYS):
// turning it on must throw, never pretend to watch.
using System;
using System.IO;
using System.IO.MemoryMappedFiles;
using System.IO.Pipes;
using System.Linq;
using System.Net;
using System.Net.Http;
using System.Net.Sockets;
using System.Text;
using System.Threading;
using System.Threading.Tasks;

internal static class SocketTests
{
    public static void Run(string[] args)
    {
        // The CPU an idle program uses, before any socket: the yardstick
        // for the idle-connection check below.
        {
            var before = Environment.CpuUsage.TotalTime;
            var clock = System.Diagnostics.Stopwatch.StartNew();
            Thread.Sleep(500);
            var used = Environment.CpuUsage.TotalTime - before;
            T.Note($"idle, no sockets: {used.TotalMilliseconds:F0} ms of CPU in {clock.ElapsedMilliseconds} ms");
            var t0 = Environment.CpuUsage.TotalTime;
            clock.Restart();
            Task.Delay(500).Wait();
            T.Note($"idle in Task.Delay, no sockets: {(Environment.CpuUsage.TotalTime - t0).TotalMilliseconds:F0} ms of CPU in {clock.ElapsedMilliseconds} ms");
        }

        // TCP: a listener on a port the kernel picks, a client, 1 MiB each
        // way in uneven pieces, echoed back whole and in order.
        var listener = new TcpListener(IPAddress.Loopback, 0);
        listener.Start();
        int port = ((IPEndPoint)listener.LocalEndpoint).Port;
        T.Check(port > 0, $"the listener has a port of its own ({port})");
        var data = new byte[1 << 20];
        new Random(11).NextBytes(data);
        var server = Task.Run(() =>
        {
            using var peer = listener.AcceptTcpClient();
            using var s = peer.GetStream();
            var buffer = new byte[50_000];
            int total = 0, n;
            while (total < data.Length && (n = s.Read(buffer, 0, buffer.Length)) > 0)
            {
                s.Write(buffer, 0, n);
                total += n;
            }
            return total;
        });
        using (var client = new TcpClient())
        {
            client.Connect(IPAddress.Loopback, port);
            T.Check(client.Connected, "the client is connected");
            var local = (IPEndPoint)client.Client.LocalEndPoint!;
            var remote = (IPEndPoint)client.Client.RemoteEndPoint!;
            T.Check(local.Address.Equals(IPAddress.Loopback) && remote.Port == port,
                    $"its ends are {local} and {remote}");
            client.NoDelay = true;
            T.Check(client.NoDelay, "TCP_NODELAY set and read back");
            using var s = client.GetStream();
            var back = new byte[data.Length];
            var reader = Task.Run(() => { s.ReadExactly(back); });
            var rnd = new Random(5);
            for (int at = 0; at < data.Length;)
            {
                int n = Math.Min(rnd.Next(1, 40_000), data.Length - at);
                s.Write(data, at, n);
                at += n;
            }
            T.Check(reader.Wait(TimeSpan.FromSeconds(60)), "the echo came back within 60 s");
            T.Check(back.SequenceEqual(data), "1 MiB echoed back whole and in order");
        }
        T.Check(server.Wait(TimeSpan.FromSeconds(30)) && server.Result == data.Length,
                "the server read the whole MiB");

        // The async engine (epoll), step by step: each step must finish
        // within 10 s (a step that doesn't is named, and the rest skipped).
        {
            var acceptTask = listener.AcceptSocketAsync();
            using var c = new Socket(AddressFamily.InterNetwork, SocketType.Stream, ProtocolType.Tcp);
            var connectTask = c.ConnectAsync(IPAddress.Loopback, port);
            bool connected = connectTask.Wait(TimeSpan.FromSeconds(10));
            T.Check(connected, "step: ConnectAsync completes");
            bool accepted = connected && acceptTask.Wait(TimeSpan.FromSeconds(10));
            T.Check(accepted, "step: AcceptSocketAsync completes");
            if (accepted)
            {
                using var p = acceptTask.Result;
                var sendTask = c.SendAsync(new byte[] { 1, 2, 3 }, SocketFlags.None);
                T.Check(sendTask.Wait(TimeSpan.FromSeconds(10)), "step: SendAsync completes");
                var got = new byte[8];
                var recvTask = p.ReceiveAsync(got, SocketFlags.None);
                T.Check(recvTask.Wait(TimeSpan.FromSeconds(10)) && recvTask.Result == 3,
                        "step: ReceiveAsync of data already there completes");
                var later = p.ReceiveAsync(got, SocketFlags.None);
                Thread.Sleep(200);
                c.Send(new byte[] { 4 });
                T.Check(later.Wait(TimeSpan.FromSeconds(10)) && later.Result == 1,
                        "step: ReceiveAsync waiting for data completes when it comes");
            }
        }

        // The async engine (epoll): accept, connect, send and receive with
        // await, then the peer's close read as the end (0 bytes).
        var asyncRun = Task.Run(async () =>
        {
            var acceptTask = listener.AcceptSocketAsync();
            using var c = new Socket(AddressFamily.InterNetwork, SocketType.Stream, ProtocolType.Tcp);
            await c.ConnectAsync(IPAddress.Loopback, port);
            using var p = await acceptTask;
            var hello = Encoding.UTF8.GetBytes("hello, Kovalen");
            await c.SendAsync(hello, SocketFlags.None);
            var got = new byte[64];
            int n = await p.ReceiveAsync(got, SocketFlags.None);
            bool ok = Encoding.UTF8.GetString(got, 0, n) == "hello, Kovalen";
            c.Shutdown(SocketShutdown.Send);
            int end = await p.ReceiveAsync(got, SocketFlags.None);
            return ok && end == 0;
        });
        T.Check(asyncRun.Wait(TimeSpan.FromSeconds(30)) && asyncRun.Result,
                "async accept, connect, send, receive and the peer's close");

        // An idle connection known to the async engine costs no CPU: the
        // engine registers its sockets edge-triggered (EPOLLET), and a
        // connected socket is always writable, so an epoll that reported
        // it level-triggered would wake the engine without end.
        var idle = Task.Run(async () =>
        {
            var acceptTask = listener.AcceptSocketAsync();
            using var c = new Socket(AddressFamily.InterNetwork, SocketType.Stream, ProtocolType.Tcp);
            await c.ConnectAsync(IPAddress.Loopback, port);
            using var p = await acceptTask;
            await c.SendAsync(new byte[] { 1 }, SocketFlags.None);
            await p.ReceiveAsync(new byte[1], SocketFlags.None);
            var before = Environment.CpuUsage.TotalTime;
            var clock = System.Diagnostics.Stopwatch.StartNew();
            await Task.Delay(1000);
            var used = Environment.CpuUsage.TotalTime - before;
            T.Note($"idle connected sockets: {used.TotalMilliseconds:F0} ms of CPU in {clock.ElapsedMilliseconds} ms");
            return used;
        });
        T.Check(idle.Wait(TimeSpan.FromSeconds(30)) && idle.Result < TimeSpan.FromMilliseconds(250),
                "idle connected sockets cost (almost) no CPU");

        // A receive with nothing coming times out with an exception.
        using (var c = new TcpClient())
        {
            c.Connect(IPAddress.Loopback, port);
            using var p = listener.AcceptTcpClient();
            c.Client.ReceiveTimeout = 200;
            var e = T.Throws(() => c.Client.Receive(new byte[8]));
            T.Check(e is SocketException se && se.SocketErrorCode == SocketError.TimedOut,
                    $"a receive with nothing coming times out ({e?.GetType().Name})");
        }
        listener.Stop();

        // Nobody listening: the connection is refused, as an exception.
        var refused = T.Throws(() => { using var c = new TcpClient(); c.Connect(IPAddress.Loopback, port); });
        T.Check(refused is SocketException rs && rs.SocketErrorCode == SocketError.ConnectionRefused,
                $"a closed port refuses the connection ({(refused as SocketException)?.SocketErrorCode})");

        // UDP: datagrams keep their edges.
        using (var a = new UdpClient(new IPEndPoint(IPAddress.Loopback, 0)))
        using (var b = new UdpClient(new IPEndPoint(IPAddress.Loopback, 0)))
        {
            var to = (IPEndPoint)b.Client.LocalEndPoint!;
            a.Send(new byte[] { 1, 2, 3 }, 3, to);
            a.Send(new byte[1000], 1000, to);
            b.Client.ReceiveTimeout = 5000;
            IPEndPoint? from = null;
            var first = b.Receive(ref from);
            var second = b.Receive(ref from);
            T.Check(first.Length == 3 && first[2] == 3 && second.Length == 1000,
                    $"two datagrams arrive with their edges ({first.Length}, {second.Length})");
            T.Check(from != null && from.Port == ((IPEndPoint)a.Client.LocalEndPoint!).Port,
                    "the sender's address comes with them");
        }

        // What Kovalen hasn't: IPv6 and Unix-domain sockets are refused.
        var v6 = T.Throws(() => new Socket(AddressFamily.InterNetworkV6, SocketType.Stream, ProtocolType.Tcp).Dispose());
        T.Check(v6 is SocketException, $"an IPv6 socket is refused ({v6?.GetType().Name})");
        var unix = T.Throws(() => new Socket(AddressFamily.Unix, SocketType.Stream, ProtocolType.Unspecified).Dispose());
        T.Check(unix is SocketException, $"a Unix-domain socket is refused ({unix?.GetType().Name})");
        T.Note($"TCP on 127.0.0.1:{port}, UDP, async and the refusals checked");
    }
}

internal static class HttpTests
{
    // A one-connection-at-a-time HTTP/1.1 server: answers GET / with a
    // fixed text and POST /echo with what it was sent, then closes.
    private static async Task Serve(TcpListener listener, int requests)
    {
        for (int i = 0; i < requests; i++)
        {
            using var peer = await listener.AcceptTcpClientAsync();
            using var s = peer.GetStream();
            var head = new StringBuilder();
            var one = new byte[1];
            while (!head.ToString().EndsWith("\r\n\r\n"))
            {
                if (await s.ReadAsync(one) == 0)
                    return;
                head.Append((char)one[0]);
                if (head.Length > 8192)
                    return;
            }
            string text = head.ToString();
            int length = 0;
            foreach (var line in text.Split("\r\n"))
                if (line.StartsWith("Content-Length:", StringComparison.OrdinalIgnoreCase))
                    length = int.Parse(line.Substring(15).Trim());
            var body = new byte[length];
            await s.ReadExactlyAsync(body);
            byte[] answer = text.StartsWith("POST /echo ")
                ? body
                : Encoding.UTF8.GetBytes("Kovalen answers over HTTP/1.1");
            var reply = Encoding.ASCII.GetBytes(
                $"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: {answer.Length}\r\n" +
                "Connection: close\r\n\r\n");
            await s.WriteAsync(reply);
            await s.WriteAsync(answer);
        }
    }

    public static void Run(string[] args)
    {
        var listener = new TcpListener(IPAddress.Loopback, 0);
        listener.Start();
        int port = ((IPEndPoint)listener.LocalEndpoint).Port;
        var server = Serve(listener, 2);
        // No proxy: the test's server is on this machine.
        using var http = new HttpClient(new SocketsHttpHandler { UseProxy = false })
        {
            Timeout = TimeSpan.FromSeconds(30),
        };
        string got = http.GetStringAsync($"http://127.0.0.1:{port}/").GetAwaiter().GetResult();
        T.Check(got == "Kovalen answers over HTTP/1.1", $"a GET gets the server's text ({got})");
        var sent = new byte[200_000];
        new Random(3).NextBytes(sent);
        using (var response = http.PostAsync($"http://127.0.0.1:{port}/echo", new ByteArrayContent(sent))
                                  .GetAwaiter().GetResult())
        {
            T.Check(response.StatusCode == HttpStatusCode.OK, $"the POST is answered ({response.StatusCode})");
            var back = response.Content.ReadAsByteArrayAsync().GetAwaiter().GetResult();
            T.Check(back.SequenceEqual(sent), $"200 kB posted come back whole ({back.Length})");
        }
        T.Check(server.Wait(TimeSpan.FromSeconds(30)), "the server answered both");
        listener.Stop();

        // Nobody there: an HttpRequestException, not a hang.
        var e = T.Throws(() => http.GetStringAsync($"http://127.0.0.1:{port}/").GetAwaiter().GetResult());
        T.Check(e is HttpRequestException, $"a closed port gives HttpRequestException ({e?.GetType().Name})");
        T.Note($"GET and POST on 127.0.0.1:{port}");
    }
}

internal static class MappedTests
{
    public static void Run(string[] args)
    {
        string root = Path.Combine(Path.GetTempPath(), $"cstests-mapped-{Environment.ProcessId}");
        Directory.CreateDirectory(root);
        string file = Path.Combine(root, "mapped.bin");
        const int size = 3 * 4096 + 100;        // not a whole number of pages
        try
        {
            using (var mmf = MemoryMappedFile.CreateFromFile(file, FileMode.CreateNew, null, size))
            {
                using (var view = mmf.CreateViewAccessor(0, size))
                {
                    for (int i = 0; i < size; i += 512)
                        view.Write(i, (byte)(i / 512 + 1));
                    view.Write(size - 4, 0x4B4F5641);       // "AVOK", the last word
                    view.Flush();                           // msync
                }
                using (var other = mmf.CreateViewAccessor(4096, 4096))
                    T.Check(other.ReadByte(0) == 4096 / 512 + 1, "a second view sees the first one's bytes");
                using (var stream = mmf.CreateViewStream(0, 0))
                {
                    var head = new byte[2];
                    stream.ReadExactly(head);
                    T.Check(head[0] == 1 && stream.Length >= size, "a view stream reads it too");
                }
            }
            var bytes = File.ReadAllBytes(file);
            T.Check(bytes.Length == size, $"the file has the mapping's size ({bytes.Length})");
            T.Check(bytes.Length == size && bytes[512] == 2 && bytes[12288] == 12288 / 512 + 1 &&
                    BitConverter.ToInt32(bytes, size - 4) == 0x4B4F5641,
                    "the file holds what the views wrote after they closed");

            // Read-only: writing through it is refused.
            using (var ro = MemoryMappedFile.CreateFromFile(file, FileMode.Open, null, 0, MemoryMappedFileAccess.Read))
            using (var view = ro.CreateViewAccessor(0, 0, MemoryMappedFileAccess.Read))
            {
                T.Check(view.ReadByte(0) == 1, "a read-only mapping reads");
                var e = T.Throws(() => view.Write(0, (byte)9));
                T.Check(e is NotSupportedException || e is UnauthorizedAccessException,
                        $"writing a read-only view is refused ({e?.GetType().Name})");
            }

            // Anonymous memory (no file, no name): .NET makes a file in
            // the temporary folder and removes its name while it is open,
            // which Kovalen's RAM file system refuses (EBUSY; K760). It
            // must fail with an exception; the file it leaves is removed
            // here (a 32-hex-digit name that wasn't there before).
            string temp = Path.GetTempPath();
            var before = Directory.GetFiles(temp).ToHashSet();
            var anon = T.Throws(() =>
            {
                using var m = MemoryMappedFile.CreateNew(null, 1 << 20);
                using var view = m.CreateViewAccessor();
                view.Write(12345, 0x1122334455667788L);
                if (view.ReadInt64(12345) != 0x1122334455667788L)
                    throw new InvalidDataException("the anonymous mapping lost a write");
            });
            T.Check(anon == null || anon is IOException,
                    $"an anonymous mapping works or is refused with IOException ({anon?.GetType().Name}: {anon?.Message})");
            if (anon != null)
                T.Note($"an anonymous mapping is refused: {anon.Message} (K760)");
            foreach (var left in Directory.GetFiles(temp).Where(f => !before.Contains(f)))
                if (Path.GetFileName(left).Length == 32 && Path.GetFileName(left).All(Uri.IsHexDigit))
                    File.Delete(left);

            // A named one needs shm_open between processes: Kovalen keeps
            // those to one program, and .NET refuses names on Unix anyway.
            var named = T.Throws(() => MemoryMappedFile.CreateNew("cstests-named", 4096).Dispose());
            T.Check(named is PlatformNotSupportedException,
                    $"a named mapping is refused ({named?.GetType().Name})");
        }
        finally
        {
            Directory.Delete(root, true);
        }
        T.Note($"a {size}-byte file mapped, written, read back; anonymous; refusals");
    }
}

internal static class PipeTests
{
    public static void Run(string[] args)
    {
        // An anonymous pipe: 256 kB through it, more than it holds at once,
        // read on another thread; the writer's close is the reader's end.
        using (var server = new AnonymousPipeServerStream(PipeDirection.Out))
        using (var client = new AnonymousPipeClientStream(PipeDirection.In, server.ClientSafePipeHandle))
        {
            var data = new byte[256 * 1024];
            new Random(9).NextBytes(data);
            var reader = Task.Run(() =>
            {
                using var ms = new MemoryStream();
                client.CopyTo(ms);
                return ms.ToArray();
            });
            server.Write(data, 0, data.Length);
            server.Dispose();
            T.Check(reader.Wait(TimeSpan.FromSeconds(30)), "the reader finished within 30 s");
            T.Check(reader.Result.SequenceEqual(data), $"256 kB through a pipe, whole ({reader.Result.Length})");
        }

        // A named pipe is a Unix-domain socket in .NET on Linux: refused,
        // with an exception, not a hang.
        var e = T.Throws(() =>
        {
            using var named = new NamedPipeServerStream("cstests-pipe", PipeDirection.InOut, 1);
        });
        T.Check(e is IOException || e is SocketException || e is PlatformNotSupportedException,
                $"a named pipe is refused ({e?.GetType().Name}: {e?.Message})");
        var c = T.Throws(() =>
        {
            using var named = new NamedPipeClientStream(".", "cstests-pipe", PipeDirection.InOut);
            named.Connect(500);
        });
        T.Check(c != null, $"connecting a named pipe is refused ({c?.GetType().Name})");
        T.Note("anonymous pipes work; named pipes are refused");
    }
}

internal static class WatcherTests
{
    public static void Run(string[] args)
    {
        string root = Path.Combine(Path.GetTempPath(), $"cstests-watch-{Environment.ProcessId}");
        Directory.CreateDirectory(root);
        try
        {
            using var w = new FileSystemWatcher(root);
            int events = 0;
            w.Created += (_, _) => Interlocked.Increment(ref events);
            var e = T.Throws(() => w.EnableRaisingEvents = true);
            T.Check(e != null, $"turning a watcher on is refused: Kovalen has no inotify ({e?.GetType().Name}: {e?.Message})");
            T.Check(!w.EnableRaisingEvents, "and it doesn't claim to watch");
            File.WriteAllText(Path.Combine(root, "new.txt"), "x");
            Thread.Sleep(100);
            T.Check(events == 0, "no made-up events");
        }
        finally
        {
            Directory.Delete(root, true);
        }

        // The console's keys and size on a redirected console (the tests'
        // file, no terminal): ReadKey refuses, the size is the default.
        T.Check(Console.IsInputRedirected, "the console's input is redirected");
        var k = T.Throws(() => Console.ReadKey(true));
        T.Check(k is InvalidOperationException, $"ReadKey without a terminal is refused ({k?.GetType().Name})");
        var size = T.Throws(() => { _ = Console.WindowWidth; _ = Console.WindowHeight; });
        T.Check(size == null || size is IOException, $"the window size without a terminal ({size?.GetType().Name})");
    }
}
