// MetaNative.cs
//
// C# mirror of the public C-ABI (meta_engine/meta_engine_c_api.h +
// meta_engine/meta_input_event.h) and the five P/Invoke entry points.
//
// ABI discipline mirrored here:
//  - Struct layouts are Sequential and byte-identical to the C header (the
//    engine pins them with static_asserts; sizes are checked in MetaHost).
//  - No per-entity calls exist: the host exchanges ONE snapshot per frame
//    through meta_engine_swap_and_poll.
//
// Thread-safety: all calls are issued from the main thread by MetaHost.
// Memory ownership: every pointer inside MetaFrameSnapshot is owned by the
// engine and only valid until the next meta_engine_swap_and_poll call.

using System;
using System.Runtime.InteropServices;

namespace MetaEngine
{
    /// <summary>Hot path: world-space transform, 48 bytes, engine-owned.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct MetaRenderTransform
    {
        public float px, py, pz;       // world position
        public float qx, qy, qz, qw;   // world rotation (unit quaternion)
        public float sx, sy, sz;       // world scale
        public uint asset_id;          // index into the host asset cache
        public uint flags;             // bitmask: visible / dirty / shadows
    }

    /// <summary>Animation path: column-major mat4, 64 bytes.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public unsafe struct MetaBoneMatrix
    {
        public fixed float m[16];
    }

    /// <summary>UI path: RmlUi-generated overlay vertex, 20 bytes.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct MetaUIVertex
    {
        public float x, y;
        public uint rgba;
        public float u, v;
    }

    /// <summary>UI path: one draw batch, 28 bytes.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct MetaUIDrawCommand
    {
        public uint index_offset;
        public uint index_count;
        public uint texture_id;
        public int scissor_x, scissor_y, scissor_w, scissor_h;
    }

    /// <summary>Lifecycle command types (cold path).</summary>
    public static class MetaCommandType
    {
        public const uint RegisterAsset = 1;
        public const uint UnregisterAsset = 2;
        public const uint Instantiate = 3;
        public const uint Destroy = 4;
    }

    /// <summary>Lifecycle command, 16 bytes.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct MetaCommand
    {
        public uint type;          // MetaCommandType
        public uint handle_id;    // render handle or asset id
        public uint secondary_id; // asset id for INSTANTIATE
        public uint path_offset;  // byte offset into the string arena
    }

    /// <summary>Raw input event, 32 bytes (meta_input_event.h).</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct MetaInputEvent
    {
        public uint device_type;   // 1 keyboard, 2 mouse, 3 gamepad
        public uint code;          // host-defined key/button/axis code
        public float analog_x;
        public float analog_y;
        public uint action;       // 0 release, 1 press, 2 repeat, 3 move
        public uint modifiers;
        public uint padding0;
        public uint padding1;
    }

    public static class MetaInputDevice
    {
        public const uint Keyboard = 1;
        public const uint Mouse = 2;
        public const uint Gamepad = 3;
    }

    public static class MetaInputAction
    {
        public const uint Release = 0;
        public const uint Press = 1;
        public const uint Repeat = 2;
        public const uint Move = 3;
    }

    /// <summary>
    /// Host-defined key code namespace shared with the engine's placeholder
    /// demo systems (see src/core/demo_systems.h). Unity maps
    /// Keyboard.current keys onto these before pushing.
    /// </summary>
    public static class MetaKey
    {
        public const uint W = 1;      // raise wave amplitude
        public const uint S = 2;      // lower wave amplitude
        public const uint A = 3;      // slow wave travel
        public const uint D = 4;      // speed up wave travel
        public const uint Up = 5;     // alias of W
        public const uint Down = 6;   // alias of S
        public const uint Left = 7;   // alias of A
        public const uint Right = 8;  // alias of D
    }

    /// <summary>Per-frame snapshot, 112 bytes; all pointers engine-owned.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public unsafe struct MetaFrameSnapshot
    {
        public MetaRenderTransform* transforms;
        public uint transform_count;

        public MetaBoneMatrix* bone_matrices;
        public uint bone_matrix_count;

        public MetaUIVertex* ui_vertices;
        public uint ui_vertex_count;
        public uint* ui_indices;
        public uint ui_index_count;
        public MetaUIDrawCommand* ui_commands;
        public uint ui_command_count;

        public MetaCommand* commands;
        public uint command_count;
        public byte* string_arena;
        public uint string_arena_size;
    }

    /// <summary>The five C-ABI entry points (cdecl, never throwing).</summary>
    internal static class MetaNative
    {
        private const string Lib = "meta_engine";

        [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)]
        internal static extern IntPtr meta_engine_create(string project_root_path, uint is_compiled_mode);

        [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)]
        internal static extern void meta_engine_destroy(IntPtr engine);

        [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)]
        internal static extern void meta_engine_push_input(IntPtr engine, MetaInputEvent[] input_events, uint count);

        [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)]
        internal static extern void meta_engine_step(IntPtr engine, float delta_time);

        [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)]
        internal static extern void meta_engine_swap_and_poll(IntPtr engine, ref MetaFrameSnapshot out_snapshot);
    }
}
