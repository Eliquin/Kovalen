// App.cs - a Kovalen UI app in C# (docs/CSHARP.md section 7): state, view,
// update, as kui's own model (docs/TOOLKIT.md section 2), run in a window by
// kui_run_app or driven without one by the self-test (--selftest).
//
//   sealed class Counter : App<CounterState> {
//       protected override CounterState Init() => new();
//       protected override void View(Ui ui, CounterState s) { ... }
//       protected override void Update(CounterState s, Message m, Control ctl) { ... }
//   }
//   static int Main(string[] args) => new Counter().Run(args);
//
// Messages are named ("add"); the binding numbers them for kui. Undo, when
// the app asks for it (Undo => true), follows kui's own undo (TOOLKIT.md
// "UNDO"): kui's state is an 8-byte generation number and the binding keeps
// a Copy() of the app's state for every generation kui can bring back -
// the Lua binding's design (user/musl/kuilua/binding.c), so both behave
// alike. kui's undo history stays the one source of truth: when kui says a
// state is gone (kui_undo_states), its copy goes too.
//
// A view or update that throws doesn't take the program down: the window
// shows "This app stopped working" with the reason and a Quit button (as a
// Lua app's does), Run returns 1 and the reason goes to stderr. kui calls
// view and update through [UnmanagedCallersOnly] functions; no exception
// ever crosses back into C.
using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;

namespace Kovalen.Kui
{
    /// <summary>Who caused a message.</summary>
    public enum MessageSource
    {
        /// <summary>The person: the pointer or the keyboard.</summary>
        Person = K.KUI_SOURCE_PERSON,
        /// <summary>The program itself: a timer, kui_act.</summary>
        Program = K.KUI_SOURCE_PROGRAM,
        /// <summary>An AI agent acting for the person (Agent says which).</summary>
        Agent = K.KUI_SOURCE_AGENT,
    }

    /// <summary>A message from an element or a timer.</summary>
    public sealed class Message
    {
        /// <summary>The name the element's Msg (or the timer) gave.</summary>
        public string Name { get; init; } = "";
        /// <summary>What happened (kui's KUI_WHAT_*: 0 press, 1 activate, 4 close, 10 key, 11 text ...).</summary>
        public int What { get; init; }
        /// <summary>The element's value, a list's item, a timer's id.</summary>
        public long Value { get; init; }
        /// <summary>A range's end (RANGE, RANGE_ADD).</summary>
        public long Last { get; init; }
        /// <summary>The element that sent it (default for a timer).</summary>
        public ElementId Element { get; init; }
        public MessageSource Source { get; init; }
        /// <summary>For Source.Agent: the agent's id.</summary>
        public uint Agent { get; init; }
        /// <summary>A field's text (TEXT), else null.</summary>
        public string? Text { get; init; }
        public int X { get; init; }
        public int Y { get; init; }
    }

    internal unsafe interface IHosted
    {
        void ViewFromKui(void* ui);
        void UpdateFromKui(void* app, KuiMsg* m);
    }

    // kui calls these (view and update of kui_app_def); `user` is a GCHandle of
    // the app. Not in App<TState>: [UnmanagedCallersOnly] can't be generic.
    internal static unsafe class Thunks
    {
        [UnmanagedCallersOnly]
        public static void View(void* kuiUi, void* st, void* user)
        {
            if (GCHandle.FromIntPtr((IntPtr)user).Target is IHosted h)
                h.ViewFromKui(kuiUi);
        }

        [UnmanagedCallersOnly]
        public static void Update(void* app, void* st, KuiMsg* m, void* user)
        {
            if (GCHandle.FromIntPtr((IntPtr)user).Target is IHosted h)
                h.UpdateFromKui(app, m);
        }
    }

    /// <summary>What update may ask of kui.</summary>
    public sealed unsafe class Control
    {
        private readonly AppCore core;
        internal Control(AppCore core) { this.core = core; }

        /// <summary>This message can be taken back (the app must have Undo on).</summary>
        public void Undoable()
        {
            int r = Native.kui_undoable(core.App);
            if (r != 0)
                throw new KuiException(r, "kui_undoable: only in update, with Undo on, once per message");
            core.UndoableCalled = true;
        }
        /// <summary>Takes the last undoable message back; false when there is none.</summary>
        public bool Undo() => Native.kui_undo(core.App) == 0;
        /// <summary>Does the last undone message again; false when there is none.</summary>
        public bool Redo() => Native.kui_redo(core.App) == 0;
        /// <summary>A timer: after `ms` (then every `ms` if repeat) the message `name` with Value = the
        /// timer's id, Source Program. Returns the id (&gt; 0).</summary>
        public int Timer(int ms, string name, bool repeat)
        {
            if (ms < 1)
                throw new ArgumentOutOfRangeException(nameof(ms), "at least 1 ms");
            int id = Native.kui_timer_start(core.App, core.Messages.Number(name), (uint)ms, repeat ? (byte)1 : (byte)0);
            if (id <= 0)
                throw new KuiException(id, "kui_timer_start refused the timer");
            return id;
        }
        /// <summary>Stops timer `id`; true if it was running.</summary>
        public bool StopTimer(int id) => Native.kui_timer_stop(core.App, id) != 0;
        /// <summary>Ends the app; Run returns `code`.</summary>
        public void Quit(int code) => Native.kui_quit(core.App, code);
    }

    /// <summary>The non-generic part of an app: kui's handles and the message names.</summary>
    internal sealed unsafe class AppCore
    {
        public void* App;
        public readonly Messages Messages = new();
        public bool UndoableCalled;
        public string? Failure;
        public bool InView, InUpdate;
    }

    /// <summary>A Kovalen UI app: derive from it with the state's type.</summary>
    public abstract unsafe class App<TState> : IHosted where TState : class
    {
        private const uint QuitMessage = 0x7fff0000;    // the failure page's Quit (not a name)
        private readonly AppCore core = new();
        private readonly Control control;
        private Ui? ui;
        private TState? state;
        // Undo: kui keeps the generation number; we keep a copy per generation.
        private ulong* gen;
        private ulong curGen, nextGen;
        private readonly Dictionary<ulong, TState> snaps = new();
        private const int SnapshotsKept = 256;

        protected App() { control = new Control(core); }

        /// <summary>The window's title.</summary>
        protected virtual string Title => "C# app";
        protected virtual int Width => 400;
        protected virtual int Height => 300;
        protected virtual bool Resizable => false;
        /// <summary>Undo on: Control.Undoable works; Copy must make an independent copy.</summary>
        protected virtual bool Undo => false;
        /// <summary>The program's name in self-test lines.</summary>
        protected virtual string ProgramName => Title;

        protected abstract TState Init();
        protected abstract void View(Ui ui, TState state);
        protected abstract void Update(TState state, Message message, Control control);
        /// <summary>An independent copy of the state (needed with Undo on).</summary>
        protected virtual TState Copy(TState state) =>
            throw new NotSupportedException("an app with Undo on overrides Copy");
        /// <summary>The app's own self-test (after the standard checks).</summary>
        protected virtual void SelfTest(Tester<TState> t) { }

        /// <summary>The state as it is now (for a self-test).</summary>
        public TState State => state ?? throw new InvalidOperationException("the app is not running");
        internal AppCore Core => core;
        // The tester's own view for one frame instead of the app's (TryView), and
        // what kui refused in it.
        internal Action<Ui>? ViewOverride;
        internal string? OverrideRefusal;
        internal Ui? CurrentUi => ui;

        /// <summary>Runs the app: no arguments, a window; --selftest, the self-test. The exit code.</summary>
        public int Run(string[] args)
        {
            ArgumentNullException.ThrowIfNull(args);
            if (args.Length == 1 && args[0] == "--selftest")
                return RunSelfTest();
            if (args.Length != 0)
            {
                Console.Error.WriteLine($"usage: {ProgramName} [--selftest]");
                return 2;
            }
            int code = WithDef(def => Native.kui_run_app((KuiAppDef*)def));
            if (core.Failure != null)
            {
                Console.Error.WriteLine($"{ProgramName}: {core.Failure}");
                return 1;
            }
            if (code < 0)
            {
                Console.Error.WriteLine($"{ProgramName}: no window (error {code})");
                return 1;
            }
            return code;
        }

        // Builds kui_app_def around this app for the length of `body`.
        internal int WithDef(Func<IntPtr, int> body)
        {
            if (Native.kui_version() != K.KUI_VERSION || Native.kui_version_minor() < K.KUI_VERSION_MINOR)
                throw new KuiException(-K.EINVAL, $"this binding needs kui {K.KUI_VERSION}.{K.KUI_VERSION_MINOR} or later");
            GCHandle self = GCHandle.Alloc(this);
            byte[] title = Zero(Title);
            gen = Undo ? (ulong*)NativeMemory.AllocZeroed(sizeof(ulong)) : null;
            ui = new Ui(core.Messages);
            try
            {
                state = Init() ?? throw new InvalidOperationException("Init returned null");
                if (Undo)
                {
                    curGen = nextGen = *gen = 1;
                    snaps.Clear();
                    snaps[1] = CopyChecked(state);
                }
                fixed (byte* t = title)
                {
                    KuiAppDef def = default;
                    def.size = (uint)sizeof(KuiAppDef);
                    def.title = t;
                    def.width = Width;
                    def.height = Height;
                    def.resizable = Resizable ? (byte)1 : (byte)0;
                    def.state = gen;
                    def.state_size = Undo ? (nuint)sizeof(ulong) : 0;
                    def.view = &Thunks.View;
                    def.update = &Thunks.Update;
                    def.user = (void*)GCHandle.ToIntPtr(self);
                    return body((IntPtr)(&def));
                }
            }
            finally
            {
                ui.Dispose();
                ui = null;
                if (gen != null)
                    NativeMemory.Free(gen);
                gen = null;
                self.Free();
            }
        }

        private static byte[] Zero(string s)
        {
            byte[] b = new byte[Encoding.UTF8.GetByteCount(s) + 1];
            Encoding.UTF8.GetBytes(s, b);
            if (Array.IndexOf(b, (byte)0) != b.Length - 1)
                throw new ArgumentException("a title can't hold a NUL");
            return b;
        }

        private TState CopyChecked(TState s)
        {
            TState c = Copy(s);
            if (c == null || ReferenceEquals(c, s))
                throw new InvalidOperationException("Copy must return a new, independent state");
            return c;
        }

        void IHosted.ViewFromKui(void* kuiUi)
        {
            Ui u = ui!;
            u.Attach(kuiUi);
            core.InView = true;
            try
            {
                if (core.Failure == null)
                {
                    try
                    {
                        FollowUndo();
                        if (ViewOverride is { } other)
                        {
                            try { other(u); }
                            catch (KuiException e) { OverrideRefusal = e.Message; }
                        }
                        else
                        {
                            View(u, state!);
                        }
                    }
                    catch (Exception e)
                    {
                        core.Failure = $"the view failed: {e.GetType().Name}: {e.Message}";
                    }
                }
                if (core.Failure != null)
                    FailurePage(kuiUi, core.Failure);
            }
            finally
            {
                core.InView = false;
                u.Detach();
            }
        }

        void IHosted.UpdateFromKui(void* app, KuiMsg* m)
        {
            core.App = app;
            if (m->msg == QuitMessage)
            {
                Native.kui_quit(app, 1);
                return;
            }
            if (core.Failure != null)
                return;
            core.InUpdate = true;
            core.UndoableCalled = false;
            try
            {
                FollowUndo();
                string? text = m->text != null && m->text_len > 0
                    ? Encoding.UTF8.GetString(m->text, checked((int)m->text_len)) : null;
                var message = new Message
                {
                    Name = core.Messages.Name(m->msg) ?? "",
                    What = (int)m->what,
                    Value = m->value,
                    Last = m->last,
                    Element = new ElementId(m->element),
                    Source = (MessageSource)m->source,
                    Agent = m->agent,
                    Text = text,
                    X = m->x,
                    Y = m->y,
                };
                Update(state!, message, control);
                AfterUpdate();
            }
            catch (Exception e)
            {
                core.Failure = $"update failed: {e.GetType().Name}: {e.Message}";
            }
            finally
            {
                core.InUpdate = false;
            }
        }

        // kui changed the generation (undo or redo): that state comes back.
        private void FollowUndo()
        {
            if (gen == null || *gen == curGen)
                return;
            if (!snaps.TryGetValue(*gen, out TState? kept))
                throw new InvalidOperationException($"undo: state {*gen} is no longer kept");
            state = CopyChecked(kept);          // the kept copy stays untouched
            curGen = *gen;
        }

        // After an update: the state as it now is becomes a new generation.
        private void AfterUpdate()
        {
            if (gen == null)
                return;
            if (*gen != curGen)                 // the update was an undo or a redo
            {
                FollowUndo();
                return;
            }
            ulong g = ++nextGen, before = curGen;
            snaps[g] = CopyChecked(state!);
            if (!core.UndoableCalled)           // kui kept no copy of the one before
                snaps.Remove(before);
            curGen = g;
            *gen = g;
            // kui makes the step from the state before this update only after
            // update returns, so kui_undo_states doesn't list it yet: kept here.
            if (snaps.Count > SnapshotsKept)
                Sweep(core.UndoableCalled ? before : g);
        }

        // Forget the copies kui can no longer bring back: all but the present,
        // `also`, and the states kui keeps for undo and redo.
        private void Sweep(ulong also)
        {
            const int Max = K.KUI_UNDO_STATES_MAX;
            void** kept = stackalloc void*[Max];
            uint n = Native.kui_undo_states(core.App, kept, Max);
            if (n > Max)
                n = Max;
            var live = new HashSet<ulong> { curGen, also };
            for (uint i = 0; i < n; i++)
                live.Add(*(ulong*)kept[i]);
            var gone = new List<ulong>();
            foreach (ulong g in snaps.Keys)
                if (!live.Contains(g))
                    gone.Add(g);
            foreach (ulong g in gone)
                snaps.Remove(g);
        }

        private static void FailurePage(void* kuiUi, string failure)
        {
            if (Native.kui_restart(kuiUi) != 0)
                return;
            Element(kuiUi, "column", 0, ("key", "cs-failure"), ("width", "*"), ("height", "*"),
                    ("pad", "24"), ("gap", "12"), ("background", "window"));
            Element(kuiUi, "text", 0, ("key", "title"), ("font", "title"), ("text", "This app stopped working"));
            Element(kuiUi, "text", 0, ("key", "why"), ("wrap", "true"), ("width", "*"), ("text", failure));
            Element(kuiUi, "button", QuitMessage, ("key", "quit"), ("variant", "primary"), ("text", "Quit"));
            Native.kui_element_close(kuiUi);
        }

        // A plain element for the failure page (no exceptions: best effort).
        private static void Element(void* kuiUi, string name, uint msg, params (string, string)[] attrs)
        {
            var strings = new List<byte[]>();
            byte[] Z(string s)
            {
                byte[] b = Encoding.UTF8.GetBytes(s.Replace('\0', ' ') + "\0");
                strings.Add(b);
                return b;
            }
            byte[] n = Z(name);
            var handles = new List<GCHandle>();
            try
            {
                KuiAttr* a = stackalloc KuiAttr[attrs.Length];
                for (int i = 0; i < attrs.Length; i++)
                {
                    GCHandle hn = GCHandle.Alloc(Z(attrs[i].Item1), GCHandleType.Pinned);
                    GCHandle hv = GCHandle.Alloc(Z(attrs[i].Item2), GCHandleType.Pinned);
                    handles.Add(hn);
                    handles.Add(hv);
                    a[i].name = (byte*)hn.AddrOfPinnedObject();
                    a[i].value = (byte*)hv.AddrOfPinnedObject();
                }
                fixed (byte* np = n)
                    Native.kui_element(kuiUi, np, a, (uint)attrs.Length, msg, null, null, 0);
            }
            finally
            {
                foreach (GCHandle h in handles)
                    h.Free();
            }
        }

        private int RunSelfTest()
        {
            var t = new Tester<TState>(this, ProgramName);
            return t.Run(SelfTest);
        }
    }
}
