// Program.cs - the counter in C# (TK10 stage 2; docs/CSHARP.md section 7):
// the toolkit's first example (user/programs/kui_examples.h, kuicounter;
// apps/lua-counter in Lua) written against the generated Kovalen.Kui
// binding. The same window: a count, "Add one" and "Reset", Undo and Redo,
// and a switch that counts by itself once a second. Every control has a key,
// so an agent or a test names it by path ("counter/buttons/add"), and the
// meaning tree says honestly what is there (docs/AI.md 3.1); Reset is
// disabled while there is nothing to reset.
//
//   cscounter               the window
//   cscounter --selftest    the self-test (a kernel test runs it on Kovalen)
//
// The self-test does what the Lua counter's does and then checks, on
// Kovalen, that this window is the C counter's pixel for pixel with the same
// meaning tree: reference.c draws the C one (counter_view itself) for the
// same state into the same theme, and the two are compared byte for byte at
// several states, then hashed against the golden the Lua and C counters
// share.
using System;
using System.Runtime.InteropServices;
using Kovalen.Kui;

namespace CsCounter
{
    /// <summary>The counter's state: plain data, copied for undo.</summary>
    internal sealed class CounterState
    {
        public int Count;
        public int Timer;                       // counting by itself: the timer's id
        public CounterState Clone() => new() { Count = Count, Timer = Timer };
    }

    internal sealed unsafe class Counter : App<CounterState>
    {
        // The golden hash of the window after the self-test's steps, 400 x 300:
        // the same as apps/lua-counter's (whose host test proves it the C one's).
        public const string Golden = "0e2f3cd5865185c9";

        protected override string Title => "Counter";
        protected override string ProgramName => "cscounter";
        protected override int Width => 360;
        protected override int Height => 300;
        protected override bool Undo => true;

        protected override CounterState Init() => new();
        protected override CounterState Copy(CounterState s) => s.Clone();

        protected override void View(Ui ui, CounterState s)
        {
            ui.Column(new ColumnProps
            {
                Key = "counter", Width = Length.Grow, Height = Length.Grow, Pad = 24, Gap = 16,
                AlignX = AlignX.Center, AlignY = AlignY.Center,
            }, () =>
            {
                ui.Text(s.Count.ToString(System.Globalization.CultureInfo.InvariantCulture),
                        new TextProps { Key = "count", Font = Font.Display });
                ui.Row(new RowProps { Key = "buttons", Gap = 8 }, () =>
                {
                    ui.Button("Add one", new ButtonProps { Key = "add", Variant = ButtonVariant.Primary, Msg = "add" });
                    ui.Button("Reset", new ButtonProps { Key = "reset", Msg = "reset", Disabled = s.Count == 0 });
                });
                ui.Row(new RowProps { Key = "history", Gap = 8 }, () =>
                {
                    ui.Button("Undo", new ButtonProps { Key = "undo", Variant = ButtonVariant.Flat, Msg = "undo" });
                    ui.Button("Redo", new ButtonProps { Key = "redo", Variant = ButtonVariant.Flat, Msg = "redo" });
                });
                ui.Switch("Count by itself", new SwitchProps { Key = "auto", Checked = s.Timer != 0, Msg = "auto" });
            });
        }

        protected override void Update(CounterState s, Message m, Control ctl)
        {
            switch (m.Name)
            {
                case "add":
                    s.Count++;
                    ctl.Undoable();
                    break;
                case "reset":
                    s.Count = 0;
                    ctl.Undoable();
                    break;
                case "undo":
                    ctl.Undo();
                    break;
                case "redo":
                    ctl.Redo();
                    break;
                case "auto" when s.Timer != 0:
                    ctl.StopTimer(s.Timer);
                    s.Timer = 0;
                    break;
                case "auto":
                    s.Timer = ctl.Timer(1000, "tick", true);
                    break;
                case "tick" when m.Value == s.Timer:
                    s.Count++;
                    break;
            }
        }

        [DllImport("kui")]
        private static extern int cscounter_reference(void* likeUi, int count, int timer, int width, int height,
                                                      uint* pixels, byte* meaning, nuint meaningSize,
                                                      nuint* meaningLength);

        // This window against the C counter's, drawn for the same state.
        private static void SameAsC(Tester<CounterState> t, string when)
        {
            const int W = 400, H = 300;
            uint[] mine = t.Paint(W, H);
            string myMeaning = t.Meaning();
            uint[] theirs = new uint[W * H];
            byte[] meaning = new byte[16384];
            nuint length;
            int r;
            fixed (uint* p = theirs)
            fixed (byte* m = meaning)
                r = cscounter_reference(t.KuiUiForReference, t.State.Count, t.State.Timer, W, H, p, m,
                                        (nuint)meaning.Length, &length);
            if (!t.Check(r == 0, $"{when}: the C counter drew (error {r})"))
                return;
            if (!t.Check(length < (nuint)meaning.Length, $"{when}: the C counter's meaning tree fits"))
                return;
            int first = -1;
            for (int i = 0; i < mine.Length && first < 0; i++)
                if (mine[i] != theirs[i])
                    first = i;
            t.Check(first < 0, first < 0 ? "" :
                    $"{when}: other pixels than the C counter's, first at ({first % W}, {first / W}): " +
                    $"{mine[first]:x8}, C {theirs[first]:x8}");
            string theirMeaning = System.Text.Encoding.UTF8.GetString(meaning, 0, (int)length);
            t.Check(myMeaning == theirMeaning,
                    $"{when}: the meaning tree differs from the C counter's:\n{myMeaning}\n---\n{theirMeaning}");
        }

        protected override void SelfTest(Tester<CounterState> t)
        {
            SameAsC(t, "at the start");
            for (int i = 0; i < 3; i++)
                t.Check(t.Press("counter/buttons/add").Done, "Add one takes a press");
            t.Check(t.State.Count == 3, "three presses count three");
            SameAsC(t, "at three");
            t.Press("counter/history/undo");
            t.Check(t.State.Count == 2, "undo takes one back");
            t.Press("counter/history/redo");
            t.Check(t.State.Count == 3, "redo does it again");
            t.Check(t.Undo() && t.State.Count == 2 && t.Redo() && t.State.Count == 3,
                    "kui's undo from outside update follows too");
            t.Press("counter/auto");
            t.Check(t.State.Timer > 0, "the switch starts a timer");
            SameAsC(t, "counting by itself");
            t.Tick(1000);
            t.Tick(1000);
            t.Check(t.State.Count == 5, "it counts by itself, one a second");
            t.Press("counter/auto");
            t.Check(t.State.Timer == 0, "the switch stops it");
            SameAsC(t, "at five");
            string px = t.Pixels(400, 300);
            t.Check(px == Golden, $"the window, pixel for pixel: {px} (golden {Golden})");
            Console.WriteLine($"cscounter selftest: pixels {px}");

            // A disabled control refuses, and says which rule decided.
            for (int i = 0; i < 6 && t.State.Count != 0; i++)
                t.Press("counter/buttons/reset");
            t.Check(t.State.Count == 0, "Reset resets");
            var (done, why) = t.Press("counter/buttons/reset");
            t.Check(!done && !string.IsNullOrEmpty(why), $"a disabled Reset refuses with a reason ({why})");
            // An agent may press it like the person (no person-only control here).
            t.AsAgent(true);
            t.Check(t.Press("counter/buttons/add").Done && t.State.Count == 1, "an agent's press counts");
            t.AsAgent(false);
            var (gone, whyGone) = t.Press("counter/no-such-button");
            t.Check(!gone && whyGone != null, $"pressing what isn't there is refused ({whyGone})");

            // A long history: kui keeps 100 steps; the binding's copies follow
            // it (more than its 256 kept copies: swept by kui_undo_states).
            int before = t.State.Count;
            for (int i = 0; i < 300; i++)
                t.Press("counter/buttons/add");
            t.Check(t.State.Count == before + 300, "300 more presses count");
            int undone = 0;
            while (undone < 150 && t.Undo())
                undone++;
            t.Check(undone == 100 && t.State.Count == before + 200,
                    $"kui's 100 undo steps come back, no more ({undone}, count {t.State.Count})");
            int redone = 0;
            while (redone < 150 && t.Redo())
                redone++;
            t.Check(redone == 100 && t.State.Count == before + 300, $"and are done again ({redone})");

            // Every element the binding offers, described once: kui takes each.
            t.Check(t.DescribeEveryElement() == KuiCatalog.Offered.Length,
                    "every generated element method is one kui accepts");
            // A wrong value is kui's refusal with its words, not a crash.
            string? refusal = t.TryView(ui => ui.Button("x", new ButtonProps { Width = new Length("wide") }));
            t.Check(refusal != null && refusal.Contains("width", StringComparison.Ordinal),
                    $"a wrong width is refused with kui's words ({refusal})");
        }
    }

    internal static class Program
    {
        private static int Main(string[] args) => new Counter().Run(args);
    }
}
