// Ui.cs - the hand-written half of the C# binding's describing side
// (docs/CSHARP.md section 7): the Ui a view describes its window to, and
// the property value types (Length, Edges, Color, ElementId).
//
// Each element method (generated in Kui.g.cs from kui's catalogue) writes
// its properties as kui_attr text - exactly what a layout file holds - and
// calls kui_element, kui's one by-name entry for bindings (the Lua binding
// uses the same). kui checks every name and value against its catalogue
// and refuses a wrong one with a reason, which becomes a KuiException; so
// the C# side holds no second copy of kui's rules to drift from them.
//
// Speed: one unmanaged scratch buffer per Ui holds the property text of the
// element being described (kui copies what it keeps), so describing an
// element allocates nothing on the managed heap but the UTF-8 of strings
// already there; message names are numbered once per app and looked up in a
// dictionary.
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

namespace Kovalen.Kui
{
    /// <summary>kui refused something the program asked for; Message holds kui's own words.</summary>
    public sealed class KuiException : Exception
    {
        /// <summary>kui's error number (negative, as errno: -EINVAL, -EBUSY, -E2BIG ...).</summary>
        public int Error { get; }
        public KuiException(int error, string message) : base(message) { Error = error; }
    }

    /// <summary>An element's id in the last frame, as messages and the meaning tree name it.</summary>
    public readonly record struct ElementId(ulong Value)
    {
        /// <summary>The root of every window's tree (kui's "kui-root").</summary>
        public static ElementId Root => new(Native.kui_child_id(0, Ui.Key("kui-root")));
        /// <summary>The child with key `key` under this one.</summary>
        public ElementId Child(string key) => new(Native.kui_child_id(Value, Ui.Key(key)));
        /// <summary>An element by its path of keys under the root, "counter/buttons/add".</summary>
        public static ElementId Path(string path)
        {
            ArgumentNullException.ThrowIfNull(path);
            ElementId id = Root;
            foreach (string part in path.Split('/'))
            {
                if (part.Length == 0)
                    throw new ArgumentException($"\"{path}\": a path is keys with / between", nameof(path));
                id = id.Child(part);
            }
            return id;
        }
        public override string ToString() => $"#{Value:x16}";
    }

    /// <summary>A width or height: Auto, Grow (*), a share of what is left (N*), points, or a size token.</summary>
    public readonly record struct Length(string Text)
    {
        public static Length Auto => new("auto");
        /// <summary>Takes what is left ("*").</summary>
        public static Length Grow => new("*");
        /// <summary>Takes `n` shares of what is left ("N*").</summary>
        public static Length Share(int n) =>
            n is >= 1 and <= 65535 ? new($"{n}*") : throw new ArgumentOutOfRangeException(nameof(n), "1 to 65535 shares");
        public static Length Points(int n) =>
            n is >= 0 and <= 65535 ? new(n.ToString(System.Globalization.CultureInfo.InvariantCulture))
                                   : throw new ArgumentOutOfRangeException(nameof(n), "0 to 65535 points");
        public static implicit operator Length(int points) => Points(points);
    }

    /// <summary>Padding: all sides, X and Y, or left, top, right, bottom (points, 0-65535).</summary>
    public readonly record struct Edges(string Text)
    {
        private static string N(int v) =>
            v is >= 0 and <= 65535 ? v.ToString(System.Globalization.CultureInfo.InvariantCulture)
                                   : throw new ArgumentOutOfRangeException(nameof(v), "0 to 65535 points");
        public static Edges All(int n) => new(N(n));
        public static Edges XY(int x, int y) => new($"{N(x)},{N(y)}");
        public static Edges Each(int left, int top, int right, int bottom) =>
            new($"{N(left)},{N(top)},{N(right)},{N(bottom)}");
        public static implicit operator Edges(int n) => All(n);
    }

    /// <summary>A colour: a theme token by name ("accent"), #RRGGBB, #AARRGGBB, or None.</summary>
    public readonly record struct Color(string Text)
    {
        public static Color None => new("none");
        public static Color Token(string name) => new(name ?? throw new ArgumentNullException(nameof(name)));
        public static Color Rgb(uint rgb) => rgb <= 0xffffff ? new($"#{rgb:X6}")
            : throw new ArgumentOutOfRangeException(nameof(rgb), "0xRRGGBB");
        public static Color Argb(uint argb) => new($"#{argb:X8}");
    }

    /// <summary>Writes one element's properties as kui_attr text (generated code calls it).</summary>
    internal ref struct AttrWriter
    {
        private readonly Ui ui;
        internal AttrWriter(Ui ui) { this.ui = ui; }
        public void Text(ReadOnlySpan<byte> name, string value) => ui.Attr(name, value);
        public void Number(ReadOnlySpan<byte> name, long value)
        {
            Span<byte> digits = stackalloc byte[24];
            if (!System.Buffers.Text.Utf8Formatter.TryFormat(value, digits, out int n))
                throw new InvalidOperationException("a number did not format");
            ui.Attr(name, digits[..n]);
        }
    }

    /// <summary>What a view describes its window to (one per window).</summary>
    public sealed unsafe partial class Ui : IDisposable
    {
        private void* ui;                       // kui_ui*, valid while a view runs
        private byte* scratch;                  // this element's property text
        private int scratchSize, scratchUsed;
        private readonly int[] nameAt = new int[K.KUI_ELEMENT_ATTRS];
        private readonly int[] valueAt = new int[K.KUI_ELEMENT_ATTRS];
        private int attrCount;
        private readonly Messages messages;
        private bool disposed;

        internal Ui(Messages messages)
        {
            this.messages = messages;
            scratchSize = 1024;
            scratch = (byte*)NativeMemory.Alloc((nuint)scratchSize);
        }

        internal void Attach(void* kuiUi) => ui = kuiUi;
        internal void Detach() => ui = null;
        internal void* Handle => ui;

        /// <summary>kui's key of a name (FNV-1a of its UTF-8, as kui_key).</summary>
        public static ulong Key(string name)
        {
            ArgumentNullException.ThrowIfNull(name);
            int n = Encoding.UTF8.GetByteCount(name);
            Span<byte> b = n < 256 ? stackalloc byte[n + 1] : new byte[n + 1];
            Encoding.UTF8.GetBytes(name, b);
            b[n] = 0;
            if (b[..n].IndexOf((byte)0) >= 0)
                throw new ArgumentException("a key can't hold a NUL", nameof(name));
            fixed (byte* p = b)
                return Native.kui_key(p);
        }

        internal AttrWriter Begin()
        {
            if (ui == null)
                throw new InvalidOperationException("elements are described in the view, while it runs");
            scratchUsed = 0;
            attrCount = 0;
            return new AttrWriter(this);
        }

        private int Put(ReadOnlySpan<byte> bytes)
        {
            if (bytes.IndexOf((byte)0) >= 0)
                throw new ArgumentException("kui's text can't hold a NUL");
            int need = scratchUsed + bytes.Length + 1;
            if (need > scratchSize)
            {
                int size = scratchSize;
                while (size < need)
                    size = checked(size * 2);
                scratch = (byte*)NativeMemory.Realloc(scratch, (nuint)size);
                scratchSize = size;
            }
            int at = scratchUsed;
            bytes.CopyTo(new Span<byte>(scratch + at, bytes.Length));
            scratch[at + bytes.Length] = 0;
            scratchUsed = need;
            return at;
        }

        internal void Attr(ReadOnlySpan<byte> name, ReadOnlySpan<byte> value)
        {
            if (attrCount >= K.KUI_ELEMENT_ATTRS)
                throw new KuiException(-K.EINVAL, $"at most {K.KUI_ELEMENT_ATTRS} properties on one element");
            nameAt[attrCount] = Put(name);
            valueAt[attrCount] = Put(value);
            attrCount++;
        }

        internal void Attr(ReadOnlySpan<byte> name, string value)
        {
            ArgumentNullException.ThrowIfNull(value);
            int n = Encoding.UTF8.GetByteCount(value);
            if (n <= 512)
            {
                Span<byte> b = stackalloc byte[n];
                Encoding.UTF8.GetBytes(value, b);
                Attr(name, b);
            }
            else
            {
                Attr(name, Encoding.UTF8.GetBytes(value));
            }
        }

        /// <summary>Adds the element; its children (content) or a list's items in sight follow.</summary>
        internal ElementId Describe(ReadOnlySpan<byte> element, ref AttrWriter w, string? msg,
                                    Action? content, Action<int>? items)
        {
            int nameOffset = Put(element);
            uint number = msg != null ? messages.Number(msg) : 0;
            KuiAttr* attrs = stackalloc KuiAttr[K.KUI_ELEMENT_ATTRS];
            for (int i = 0; i < attrCount; i++)
            {
                attrs[i].name = scratch + nameAt[i];
                attrs[i].value = scratch + valueAt[i];
            }
            KuiElementOut output;
            byte* why = stackalloc byte[256];
            why[0] = 0;
            int r = Native.kui_element(ui, scratch + nameOffset, attrs, (uint)attrCount, number, &output,
                                       why, 256);
            if (r < 0)
                throw new KuiException(r, Marshal.PtrToStringUTF8((IntPtr)why) is { Length: > 0 } s
                                           ? s : $"kui refused the element (error {r})");
            if (r == K.KUI_ELEMENT_OPEN)
            {
                try
                {
                    if (items != null)
                        for (uint i = 0; i < output.range.count; i++)
                            items(checked((int)(output.range.first + i)));
                    else
                        content?.Invoke();
                }
                finally
                {
                    // Closed even when the content threw: kui's tree stays whole
                    // for the failure page the app runner then draws.
                    int c = Native.kui_element_close(ui);
                    if (c < 0)
                        throw new KuiException(c, "an element closed that was not open");
                }
            }
            return new ElementId(output.id);
        }

        public void Dispose()
        {
            if (disposed)
                return;
            disposed = true;
            NativeMemory.Free(scratch);
            scratch = null;
            GC.SuppressFinalize(this);
        }

        ~Ui() { NativeMemory.Free(scratch); }
    }

    /// <summary>Message names and their numbers in one app (numbered from 1, as kui needs).</summary>
    internal sealed class Messages
    {
        private readonly Dictionary<string, uint> numbers = new(StringComparer.Ordinal);
        private readonly List<string> names = new() { "" };
        private const int Most = 4096;

        public uint Number(string name)
        {
            if (numbers.TryGetValue(name, out uint n))
                return n;
            if (name.Length == 0)
                throw new ArgumentException("a message's name is not empty", nameof(name));
            if (names.Count > Most)
                throw new KuiException(-K.ENOSPC, $"more than {Most} message names");
            n = (uint)names.Count;
            names.Add(name);
            numbers.Add(name, n);
            return n;
        }

        public string? Name(uint number) => number < names.Count && number > 0 ? names[(int)number] : null;
    }
}
