// Native.cs - the C functions of Kovalen UI (user/kui/kui.h) that the C#
// binding calls (docs/CSHARP.md section 7). kui is linked into the program
// statically (libkovalen-musl.a, named in Kovalen.Kui.props): "kui" is a
// DirectPInvoke library, so NativeAOT resolves these calls at link time and
// emits direct calls - there is no dlopen on Kovalen, and nothing is looked
// up while the program runs. Every signature is blittable (pointers and
// fixed-size integers only), so no marshalling code runs per call.
//
// The structs these take are laid out in Kui.g.cs, generated from kui's
// headers with offsetof and sizeof, so they can't drift from the C ones.
using System.Runtime.InteropServices;

namespace Kovalen.Kui
{
    internal static unsafe class Native
    {
        private const string Lib = "kui";

        [DllImport(Lib)] public static extern uint kui_version();
        [DllImport(Lib)] public static extern uint kui_version_minor();
        [DllImport(Lib)] public static extern ulong kui_key(byte* name);
        [DllImport(Lib)] public static extern ulong kui_child_id(ulong parent, ulong key);

        [DllImport(Lib)]
        public static extern int kui_element(void* ui, byte* element, KuiAttr* attrs, uint count,
                                             uint msg, KuiElementOut* output, byte* why,
                                             nuint whySize);
        [DllImport(Lib)] public static extern int kui_element_close(void* ui);
        [DllImport(Lib)] public static extern int kui_restart(void* ui);

        [DllImport(Lib)] public static extern int kui_run_app(KuiAppDef* def);
        [DllImport(Lib)] public static extern int kui_app_create(KuiAppDef* def, void** app);
        [DllImport(Lib)] public static extern void kui_app_destroy(void* app);
        [DllImport(Lib)] public static extern void* kui_app_ui(void* app);
        [DllImport(Lib)] public static extern int kui_app_frame(void* app, int width, int height);
        [DllImport(Lib)] public static extern uint kui_app_event(void* app, KuiEvent* e);
        [DllImport(Lib)] public static extern uint kui_app_tick(void* app, ulong nowMs);

        [DllImport(Lib)] public static extern void kui_quit(void* app, int code);
        [DllImport(Lib)] public static extern int kui_undoable(void* app);
        [DllImport(Lib)] public static extern int kui_undo(void* app);
        [DllImport(Lib)] public static extern int kui_redo(void* app);
        [DllImport(Lib)] public static extern uint kui_undo_states(void* app, void** output, uint max);
        [DllImport(Lib)] public static extern int kui_timer_start(void* app, uint msg, uint ms, byte repeat);
        [DllImport(Lib)] public static extern byte kui_timer_stop(void* app, int id);
        [DllImport(Lib)] public static extern int kui_post(void* app, uint msg, long value);

        [DllImport(Lib)]
        public static extern int kui_act(void* ui, ulong id, int action, int source, uint agent);
        [DllImport(Lib)]
        public static extern int kui_act_value(void* ui, ulong id, long value, int source, uint agent);
        [DllImport(Lib)]
        public static extern int kui_act_text(void* ui, ulong id, byte* text, nuint length, int source,
                                              uint agent);
        [DllImport(Lib)] public static extern byte* kui_refusal(void* ui);
        [DllImport(Lib)] public static extern nuint kui_meaning(void* ui, byte* buffer, nuint size);
        [DllImport(Lib)] public static extern void kui_paint(void* ui, GfxSurface* s, byte all);
        [DllImport(Lib)]
        public static extern byte gfx_surface_init(GfxSurface* s, uint* pixels, int width, int height,
                                                   int stride);
    }
}
