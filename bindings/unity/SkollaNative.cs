// SkollaNative.cs
//
// C# mirror of the public C-ABI v2 (skolla_engine_c_api.h, skolla_input_event.h,
// skolla_pose_event.h) and the six P/Invoke entry points.
//
// Canonical coordinate system of the native library:
//   Right-handed, Y-up, meters, forward -Z.
//   Unity bindings convert RH <-> LH at the render / pose boundary.

using System;
using System.Runtime.InteropServices;

namespace SkollaEngine
{
    public static class SkollaAbi
    {
        public const uint Version = 3u;
    }

    public enum SkollaResult : int
    {
        Ok = 0,
        ErrInvalidArgument = -1,
        ErrAbiMismatch = -2,
        ErrOutOfMemory = -3,
        ErrQueueFull = -4,
        ErrInternal = -5,
    }

    public enum SkollaLogLevel : uint
    {
        Info = 0,
        Warn = 1,
        Error = 2,
    }

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    public delegate void SkollaLogCallback(uint level, IntPtr messageUtf8, IntPtr userData);

    [Flags]
    public enum SkollaEngineConfigFlags : uint
    {
        None = 0,
        AsyncSimThread = 1u << 0,
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct SkollaEngineConfig
    {
        public uint abi_version;
        public uint struct_size;
        public IntPtr project_root_path; // UTF-8 NUL-terminated
        public uint is_compiled_mode;
        public uint flags;
        public IntPtr log_callback;
        public IntPtr log_user_data;
    }

    [Flags]
    public enum SkollaRenderFlags : uint
    {
        None = 0,
        Visible = 1u << 0,
        Dirty = 1u << 1,
        CastShadows = 1u << 2,
        Skinned = 1u << 3,
    }

    /// <summary>Hot path: world-space transform, 64 bytes (1 cache line), engine-owned.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct SkollaRenderTransform
    {
        public float px, py, pz;       // RH Y-up world position
        public float qx, qy, qz, qw;   // RH unit quaternion
        public float sx, sy, sz;       // world scale
        public uint asset_id;          // host asset cache key
        public uint flags;             // SkollaRenderFlags bitmask
        public uint render_handle;     // stable handle announced by INSTANTIATE
        public uint bone_offset;       // start index in bone_matrices
        public uint bone_count;        // bone count in bone_matrices
        public uint tint_rgba;         // optional 0xAABBGGRR per-instance tint (0 = untinted)
    }

    public static class SkollaCameraFlags
    {
        public const uint None = 0u;
        public const uint Active = 1u << 0;
        public const uint Orthographic = 1u << 1;
    }

    /// <summary>Hot path: engine-driven camera state, 48 bytes (RH Y-up, forward -Z).</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct SkollaCameraState
    {
        public float px, py, pz;
        public float fov_y_deg;
        public float qx, qy, qz, qw;
        public float near_plane;
        public float far_plane;
        public float ortho_size;
        public uint flags;
    }

    /// <summary>Hot path: contiguous instancing slice descriptor, 16 bytes.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct SkollaRenderBatch
    {
        public uint asset_id;
        public uint transform_offset;
        public uint transform_count;
        public uint flags;             // batch-level SkollaRenderFlags (e.g. CastShadows)
    }

    /// <summary>Animation path: column-major mat4, 64 bytes.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public unsafe struct SkollaBoneMatrix
    {
        public fixed float m[16];
    }

    /// <summary>UI path: RmlUi-generated overlay vertex, 20 bytes.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct SkollaUIVertex
    {
        public float x, y;
        public uint rgba;
        public float u, v;
    }

    /// <summary>UI path: one draw batch, 28 bytes.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct SkollaUIDrawCommand
    {
        public uint index_offset;
        public uint index_count;
        public uint texture_id;
        public int scissor_x, scissor_y, scissor_w, scissor_h;
    }

    /// <summary>Durable lifecycle, asset, and haptic command types.</summary>
    public static class SkollaCommandType
    {
        public const uint RegisterAsset = 1;
        public const uint UnregisterAsset = 2;
        public const uint Instantiate = 3;
        public const uint Destroy = 4;
        public const uint Haptic = 5;
        public const uint CreateTexture = 6;  // secondary_id = w<<16|h, payload = arena offset of RGBA8
        public const uint ReleaseTexture = 7;
        public const uint UiViewport = 8;     // handle_id = w, secondary_id = h, payload = dp*1000
        public const uint UiState = 9;        // handle_id = SkollaUIStateFlags
        public const uint AudioPlay = 10;     // handle_id = voice_id, secondary_id = asset_id, payload = packed bus/flags/pitch/vol
        public const uint AudioControl = 11;  // handle_id = voice_id/bus, secondary_id = SkollaAudioControlAction, payload = val*1000
        public const uint AudioBusVolume = 12;// handle_id = SkollaAudioBus, secondary_id = muted, payload = vol*1000
        public const uint HostAction = 13;    // handle_id = SkollaHostAction
    }

    public static class SkollaAudioBus
    {
        public const uint Master = 0;
        public const uint Music = 1;
        public const uint Sfx = 2;
        public const uint Ui = 3;
    }

    public static class SkollaAudioPlayFlags
    {
        public const uint None = 0u;
        public const uint Loop = 1u << 0;
        public const uint Spatial = 1u << 1;
    }

    public static class SkollaAudioControlAction
    {
        public const uint Stop = 0;
        public const uint Pause = 1;
        public const uint Resume = 2;
        public const uint SetVolume = 3;
        public const uint SetPitch = 4;
        public const uint StopBus = 5;
        public const uint PauseBus = 6;
        public const uint ResumeBus = 7;
    }

    public static class SkollaHostAction
    {
        public const uint Quit = 1;
        public const uint Reload = 2;
    }

    /// <summary>What the UI is doing (SKOLLA_CMD_UI_STATE).</summary>
    public static class SkollaUIStateFlags
    {
        public const uint PointerOver = 1u << 0;
        public const uint TextFocus = 1u << 1;
        public const uint NavFocus = 1u << 2; // a menu has focus: the gamepad drives the UI
    }

    public static class SkollaInputModifier
    {
        public const uint Shift = 1u << 0;
        public const uint Ctrl = 1u << 1;
        public const uint Alt = 1u << 2;
        public const uint Skolla = 1u << 3;
    }

    public static class SkollaMouseMotion
    {
        public const uint Absolute = 0;
        public const uint Relative = 1;
    }

    public static class SkollaGamepadAxis
    {
        public const uint LeftStick = 0;
        public const uint RightStick = 1;
        public const uint LeftTrigger = 2;
        public const uint RightTrigger = 3;
    }

    /// <summary>Set by the engine on events its gameplay systems receive.</summary>
    public static class SkollaInputUIFlags
    {
        public const uint Pointer = 1u << 0;
        public const uint Text = 1u << 1;
        public const uint Handled = 1u << 2;
    }

    public static class SkollaHapticSlot
    {
        public const uint LowFreq = 0;
        public const uint HighFreq = 1;
        public const uint Both = 2;
    }

    /// <summary>Durable command record, 16 bytes.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct SkollaCommand
    {
        public uint type;
        public uint handle_id;
        public uint secondary_id;
        public uint payload;
    }

    /// <summary>Raw input event, 32 bytes (skolla_input_event.h).</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct SkollaInputEvent
    {
        public uint device_type;
        public uint code;
        public float analog_x;
        public float analog_y;
        public uint action;
        public uint modifiers;
        public uint device_instance_id;
        public uint ui_flags;          // hosts send 0
    }

    /// <summary>6DOF spatial pose sample, 48 bytes (skolla_pose_event.h).</summary>
    [StructLayout(LayoutKind.Sequential)]
    public struct SkollaPoseEvent
    {
        public uint device_instance_id;
        public uint pose_slot;
        public float px, py, pz;
        public float qx, qy, qz, qw;
        public uint flags;
        public uint reserved0;
        public uint reserved1;
    }

    public static class SkollaInputDevice
    {
        public const uint Keyboard = 1;
        public const uint Mouse = 2;
        public const uint Gamepad = 3;
        public const uint Touch = 4;
        public const uint VR = 5;
        public const uint Text = 6;
        public const uint Viewport = 7; // analog_x/y = drawable size in pixels
    }

    public static class SkollaInputAction
    {
        public const uint Release = 0;
        public const uint Press = 1;
        public const uint Repeat = 2;
        public const uint Move = 3;
        public const uint Scroll = 4;
    }

    public static class SkollaPoseSlot
    {
        public const uint Head = 0;
        public const uint LeftHand = 1;
        public const uint RightHand = 2;
        public const uint Tracker = 3;
    }

    public static class SkollaPoseFlags
    {
        public const uint Tracked = 1u << 0;
        public const uint Estimated = 1u << 1;
        public const uint Lost = 1u << 2;
    }

    /// <summary>Canonical USB-HID-aligned keyboard key codes (skolla_input_event.h).</summary>
    public static class SkollaKeyCode
    {
        public const uint Unknown = 0;
        public const uint A = 4;
        public const uint D = 7;
        public const uint S = 22;
        public const uint W = 26;
        public const uint Enter = 40;
        public const uint Escape = 41;
        public const uint Backspace = 42;
        public const uint Tab = 43;
        public const uint Space = 44;
        public const uint Home = 74;
        public const uint Delete = 76;
        public const uint End = 77;
        public const uint Right = 79;
        public const uint Left = 80;
        public const uint Down = 81;
        public const uint Up = 82;
    }

    /// <summary>Per-frame snapshot (pointer-grouped, zero implicit padding).</summary>
    [StructLayout(LayoutKind.Sequential)]
    public unsafe struct SkollaFrameSnapshot
    {
        public SkollaRenderTransform* transforms;
        public SkollaRenderBatch* batches;
        public SkollaBoneMatrix* bone_matrices;
        public SkollaUIVertex* ui_vertices;
        public uint* ui_indices;
        public SkollaUIDrawCommand* ui_commands;
        public SkollaCommand* commands;
        public byte* string_arena;

        public SkollaCameraState camera;

        public ulong frame_index;

        public uint transform_count;
        public uint batch_count;
        public uint bone_matrix_count;
        public uint ui_vertex_count;
        public uint ui_index_count;
        public uint ui_command_count;
        public uint command_count;
        public uint string_arena_size;
        public float sim_time_scale;
        public uint reserved0;
    }

    /// <summary>The six exported C-ABI entry points (cdecl, noexcept).</summary>
    internal static unsafe class SkollaNative
    {
        // iOS and WebGL link the static plugin into the player itself.
#if (UNITY_IOS || UNITY_WEBGL) && !UNITY_EDITOR
        private const string Lib = "__Internal";
#else
        private const string Lib = "skolla_engine";
#endif

        [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)]
        internal static extern IntPtr skolla_engine_create(ref SkollaEngineConfig config);

        [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)]
        internal static extern void skolla_engine_destroy(IntPtr engine);

        [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)]
        internal static extern SkollaResult skolla_engine_push_input(
            IntPtr engine, SkollaInputEvent* input_events, uint count, uint event_stride);

        [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)]
        internal static extern SkollaResult skolla_engine_push_poses(
            IntPtr engine, SkollaPoseEvent* pose_events, uint count, uint event_stride);

        [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)]
        internal static extern SkollaResult skolla_engine_step(IntPtr engine, float delta_time);

        [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)]
        internal static extern SkollaResult skolla_engine_swap_and_poll(
            IntPtr engine, ref SkollaFrameSnapshot out_snapshot);
    }
}
