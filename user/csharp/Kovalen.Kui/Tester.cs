// Tester.cs - a C# app's self-test without a window (docs/CSHARP.md section
// 7; `PROGRAM --selftest`, run by the kernel tests on Kovalen). The same
// standard checks and the same verbs as a Lua app's (t:press, t:tick,
// t:pixels ...; docs/TOOLKIT.md section 7b): kui_app_create makes the app,
// the tester acts on elements by their key paths as a person (or, with
// AsAgent, an agent) would, and reads back the state, the meaning tree and
// the drawn pixels. Pixels hash with FNV-1a 64 over the 32-bit pixels'
// bytes, as user/include/golden.h and the Lua binding do, so one window
// drawn by C, Lua and C# hashes the same.
using System;
using System.Runtime.InteropServices;
using System.Text;

namespace Kovalen.Kui
{
    /// <summary>Drives an app in its self-test.</summary>
    public sealed unsafe class Tester<TState> where TState : class
    {
        private readonly App<TState> app;
        private readonly string program;
        private void* kuiApp;
        private int width = 640, height = 400;
        private ulong now;
        private bool agent;
        /// <summary>Checks made and failed so far.</summary>
        public int Checks { get; private set; }
        public int Failed { get; private set; }

        internal Tester(App<TState> app, string program)
        {
            this.app = app;
            this.program = program;
        }

        /// <summary>The app's state as it is now.</summary>
        public TState State => app.State;
        /// <summary>The ui (kui_ui*) for the binding's own checks.</summary>
        internal void* KuiUi => Native.kui_app_ui(kuiApp);

        /// <summary>The app's kui_ui*, for C code a self-test links (a reference to compare with).</summary>
        public void* KuiUiForReference => KuiUi;

        /// <summary>Describes one frame with `view` instead of the app's (then the app's again).
        /// Null if kui took it all, else kui's words for what it refused.</summary>
        public string? TryView(Action<Ui> view, int w = 640, int h = 400)
        {
            ArgumentNullException.ThrowIfNull(view);
            int oldW = width, oldH = height;
            app.ViewOverride = view;
            app.OverrideRefusal = null;
            try
            {
                Frame(w, h);
            }
            finally
            {
                app.ViewOverride = null;
            }
            string? why = app.OverrideRefusal;
            app.OverrideRefusal = null;
            Frame(oldW, oldH);
            return why;
        }

        /// <summary>Every element the binding offers, described once (Ui.DescribeEveryElement) in a
        /// tall frame, twice so a list's items are in sight: how many kui took, -1 on a refusal.</summary>
        public int DescribeEveryElement()
        {
            int n = 0;
            string? why = null;
            for (int round = 0; round < 2 && why == null; round++)
                why = TryView(ui => n = ui.DescribeEveryElement(), 640, 4000);
            if (why != null)
            {
                Console.Error.WriteLine($"{program} selftest: kui refused an element: {why}");
                return -1;
            }
            return n;
        }

        /// <summary>A check: counted, and on failure one line on stderr.</summary>
        public bool Check(bool ok, string what)
        {
            Checks++;
            if (!ok)
            {
                Failed++;
                Console.Error.WriteLine($"{program} selftest: FAILED: {what}");
            }
            return ok;
        }

        /// <summary>From now on act as an agent (true) or as the person (false).</summary>
        public void AsAgent(bool on) => agent = on;

        private int SourceNow => agent ? K.KUI_SOURCE_AGENT : K.KUI_SOURCE_PERSON;

        private void Pump()
        {
            KuiEvent e = default;
            e.size = (uint)sizeof(KuiEvent);
            Native.kui_app_event(kuiApp, &e);
            Native.kui_app_frame(kuiApp, width, height);
        }

        // kui's words for a refusal are read before pumping (update may act again).
        private (bool, string?) Acted(int r)
        {
            string? why = null;
            if (r != 0)
            {
                byte* w = Native.kui_refusal(KuiUi);
                why = w != null && w[0] != 0 ? Marshal.PtrToStringUTF8((IntPtr)w) : $"refused ({r})";
            }
            Pump();
            return (r == 0, why);
        }

        /// <summary>Presses the element at `path` ("counter/buttons/add"); false and kui's reason if refused.</summary>
        public (bool Done, string? Why) Press(string path) =>
            Acted(Native.kui_act(KuiUi, ElementId.Path(path).Value, K.KUI_ACT_PRESS, SourceNow, agent ? 1u : 0u));

        /// <summary>Types `text` into the field at `path`.</summary>
        public (bool Done, string? Why) Type(string path, string text)
        {
            byte[] b = Encoding.UTF8.GetBytes(text);
            fixed (byte* p = b)
                return Acted(Native.kui_act_text(KuiUi, ElementId.Path(path).Value, p, (nuint)b.Length,
                                                 SourceNow, agent ? 1u : 0u));
        }

        /// <summary>Sets the value of the slider, spinbox ... at `path`.</summary>
        public (bool Done, string? Why) Set(string path, long value) =>
            Acted(Native.kui_act_value(KuiUi, ElementId.Path(path).Value, value, SourceNow, agent ? 1u : 0u));

        /// <summary>Lets `ms` milliseconds pass (timers fire), then draws a frame.</summary>
        public void Tick(int ms)
        {
            if (ms < 0 || ms > 86_400_000)
                throw new ArgumentOutOfRangeException(nameof(ms), "0 to a day");
            now += (ulong)ms;
            Native.kui_app_tick(kuiApp, now);
            Native.kui_app_frame(kuiApp, width, height);
        }

        /// <summary>Takes back the last undoable step as kui_undo does from outside update.</summary>
        public bool Undo() { bool ok = Native.kui_undo(kuiApp) == 0; Pump(); return ok; }
        public bool Redo() { bool ok = Native.kui_redo(kuiApp) == 0; Pump(); return ok; }

        /// <summary>Describes a frame at this size (and keeps the size); true if kui took it.</summary>
        public bool Frame(int w, int h)
        {
            if (w < 1 || w > 4096 || h < 1 || h > 4096)
                throw new ArgumentOutOfRangeException(nameof(w), "1 to 4096 pixels");
            width = w;
            height = h;
            return Native.kui_app_frame(kuiApp, w, h) == 0 && app.Core.Failure == null;
        }

        /// <summary>The meaning tree (kui_meaning): what an agent or a screen reader reads.</summary>
        public string Meaning()
        {
            nuint need = Native.kui_meaning(KuiUi, null, 0);
            byte[] b = new byte[checked((int)need + 1)];
            fixed (byte* p = b)
                Native.kui_meaning(KuiUi, p, (nuint)b.Length);
            return Encoding.UTF8.GetString(b, 0, (int)need);
        }

        /// <summary>Draws the window at w x h; its pixels (0xAARRGGBB, row by row).</summary>
        public uint[] Paint(int w, int h)
        {
            if (w < 1 || w > 2048 || h < 1 || h > 2048)
                throw new ArgumentOutOfRangeException(nameof(w), "1 to 2048 pixels");
            width = w;
            height = h;
            Native.kui_app_frame(kuiApp, w, h);
            uint[] px = new uint[w * h];
            fixed (uint* p = px)
            {
                GfxSurface s;
                if (Native.gfx_surface_init(&s, p, w, h, w) == 0)
                    throw new InvalidOperationException("no surface");
                Native.kui_paint(KuiUi, &s, 1);
            }
            return px;
        }

        /// <summary>FNV-1a 64 of the pixels' bytes, as 16 hex digits (golden.h's hash).</summary>
        public static string Hash(ReadOnlySpan<uint> pixels)
        {
            ulong hash = 0xcbf29ce484222325ul;
            foreach (byte b in MemoryMarshal.AsBytes(pixels))
            {
                hash ^= b;
                hash *= 0x100000001b3ul;
            }
            return hash.ToString("x16");
        }

        /// <summary>The window drawn at w x h, hashed (Lua's t:pixels).</summary>
        public string Pixels(int w, int h) => Hash(Paint(w, h));

        internal int Run(Action<Tester<TState>> body)
        {
            return app.WithDef(def =>
            {
                void* a;
                int r = Native.kui_app_create((KuiAppDef*)def, &a);
                Check(r == 0, $"the app starts (kui_app_create: {r})");
                if (r != 0)
                    return Report();
                kuiApp = a;
                app.Core.App = a;
                try
                {
                    // Every app: its window at two sizes with no error, and a meaning tree.
                    Check(Frame(640, 400), "the view at 640 x 400");
                    Check(Meaning().Length > 0, "a meaning tree");
                    Check(Frame(320, 240), "the view at 320 x 240");
                    Frame(640, 400);
                    if (app.Core.Failure == null)
                    {
                        try
                        {
                            body(this);
                        }
                        catch (Exception e)
                        {
                            Check(false, $"the self-test ran to its end: {e.GetType().Name}: {e.Message}");
                        }
                    }
                    Check(app.Core.Failure == null, $"no failure ({app.Core.Failure})");
                }
                finally
                {
                    Native.kui_app_destroy(a);
                    kuiApp = null;
                    app.Core.App = null;
                }
                return Report();
            });
        }

        private int Report()
        {
            Console.WriteLine($"{program} selftest: {Checks} checks, {Failed} failed");
            return Failed == 0 ? 0 : 1;
        }
    }
}
