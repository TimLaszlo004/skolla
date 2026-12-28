// MetaNative.cs (Godot 4.x C# binding)
//
// C# mirror of the public C-ABI v3 (meta_engine_c_api.h, meta_input_event.h,
// meta_pose_event.h) and the six P/Invoke entry points.
//
// Godot uses Right-Handed Y-up (-Z forward) natively — matching the Meta-Engine
// canonical coordinate system with zero handedness conversion required.

using System;
using System.IO;
using System.Reflection;
using System.Runtime.InteropServices;
using Godot;

namespace MetaEngine
{
    public static class MetaAbi
    {
        public const uint Version = 3u;
    }

    public enum MetaResult : int
    {
        Ok = 0,
        ErrInvalidArgument = -1,
        ErrAbiMismatch = -2,
        ErrOutOfMemory = -3,
        ErrQueueFull = -4,
        ErrInternal = -5,
    }

    public enum MetaLogLevel : uint
    {
        Info = 0,
        Warn = 1,
        Error = 2,
    }

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    public delegate void MetaLogCallback(uint level, IntPtr messageUtf8, IntPtr userData);

    [Flags]
    public enum MetaEngineConfigFlags : uint
    {
        None = 0,
        AsyncSimThread = 1u << 0,
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct MetaEngineConfig
    {
        public uint abi_version;
        public uint struct_size;
        public IntPtr project_root_path;
        public uint is_compiled_mode;
        public uint flags;
        public IntPtr log_callback;
        public IntPtr log_user_data;
    }

    [Flags]
    public enum MetaRenderFlags : uint
    {
        None = 0,
        Visible = 1u << 0,
        Dirty = 1u << 1,
        CastShadows = 1u << 2,
        Skinned = 1u << 3,
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct MetaRenderTransform
    {
        public float px, py, pz;
        public float qx, qy, qz, qw;
        public float sx, sy, sz;
        public uint asset_id;
        public uint flags;
        public uint render_handle;
        public uint bone_offset;
        public uint bone_count;
        public uint tint_rgba;
    }

    public static class MetaCameraFlags
    {
        public const uint None = 0u;
        public const uint Active = 1u << 0;
        public const uint Orthographic = 1u << 1;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct MetaCameraState
    {
        public float px, py, pz;
        public float fov_y_deg;
        public float qx, qy, qz, qw;
        public float near_plane;
        public float far_plane;
        public float ortho_size;
        public uint flags;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct MetaRenderBatch
    {
        public uint asset_id;
        public uint transform_offset;
        public uint transform_count;
        public uint flags;
    }

    [StructLayout(LayoutKind.Sequential)]
    public unsafe struct MetaBoneMatrix
    {
        public fixed float m[16];
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct MetaUIVertex
    {
        public float x, y;
        public uint rgba;
        public float u, v;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct MetaUIDrawCommand
    {
        public uint index_offset;
        public uint index_count;
        public uint texture_id;
        public int scissor_x, scissor_y, scissor_w, scissor_h;
    }

    public static class MetaCommandType
    {
        public const uint RegisterAsset = 1;
        public const uint UnregisterAsset = 2;
        public const uint Instantiate = 3;
        public const uint Destroy = 4;
        public const uint Haptic = 5;
        public const uint CreateTexture = 6;
        public const uint ReleaseTexture = 7;
        public const uint UiViewport = 8;
        public const uint UiState = 9;
        public const uint AudioPlay = 10;
        public const uint AudioControl = 11;
        public const uint AudioBusVolume = 12;
        public const uint HostAction = 13;
    }

    public static class MetaAudioBus
    {
        public const uint Master = 0;
        public const uint Music = 1;
        public const uint Sfx = 2;
        public const uint Ui = 3;
    }

    public static class MetaAudioPlayFlags
    {
        public const uint None = 0u;
        public const uint Loop = 1u << 0;
        public const uint Spatial = 1u << 1;
    }

    public static class MetaAudioControlAction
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

    public static class MetaHostAction
    {
        public const uint Quit = 1;
        public const uint Reload = 2;
    }

    public static class MetaUIStateFlags
    {
        public const uint PointerOver = 1u << 0;
        public const uint TextFocus = 1u << 1;
        public const uint NavFocus = 1u << 2;
    }

    public static class MetaInputModifier
    {
        public const uint Shift = 1u << 0;
        public const uint Ctrl = 1u << 1;
        public const uint Alt = 1u << 2;
        public const uint Meta = 1u << 3;
    }

    public static class MetaMouseMotion
    {
        public const uint Absolute = 0;
        public const uint Relative = 1;
    }

    public static class MetaGamepadAxis
    {
        public const uint LeftStick = 0;
        public const uint RightStick = 1;
        public const uint LeftTrigger = 2;
        public const uint RightTrigger = 3;
    }

    public static class MetaInputDevice
    {
        public const uint Keyboard = 1;
        public const uint Mouse = 2;
        public const uint Gamepad = 3;
        public const uint Touch = 4;
        public const uint VR = 5;
        public const uint Text = 6;
        public const uint Viewport = 7;
    }

    public static class MetaInputAction
    {
        public const uint Release = 0;
        public const uint Press = 1;
        public const uint Repeat = 2;
        public const uint Move = 3;
        public const uint Scroll = 4;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct MetaCommand
    {
        public uint type;
        public uint handle_id;
        public uint secondary_id;
        public uint payload;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct MetaInputEvent
    {
        public uint device_type;
        public uint code;
        public float analog_x;
        public float analog_y;
        public uint action;
        public uint modifiers;
        public uint device_instance_id;
        public uint ui_flags;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct MetaPoseEvent
    {
        public uint device_instance_id;
        public uint pose_slot;
        public float px, py, pz;
        public float qx, qy, qz, qw;
        public uint flags;
        public uint reserved0;
        public uint reserved1;
    }

    [StructLayout(LayoutKind.Sequential)]
    public unsafe struct MetaFrameSnapshot
    {
        public MetaRenderTransform* transforms;
        public MetaRenderBatch* batches;
        public MetaBoneMatrix* bone_matrices;
        public MetaUIVertex* ui_vertices;
        public uint* ui_indices;
        public MetaUIDrawCommand* ui_commands;
        public MetaCommand* commands;
        public byte* string_arena;

        public MetaCameraState camera;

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

    internal static unsafe class MetaNative
    {
        private const string Lib = "meta_engine";
        private static bool s_resolverInstalled;

        internal static void EnsureLibraryResolver()
        {
            if (s_resolverInstalled) return;
            s_resolverInstalled = true;
            NativeLibrary.SetDllImportResolver(typeof(MetaNative).Assembly, ResolveNativeLib);
        }

        private static IntPtr ResolveNativeLib(string libraryName, Assembly assembly, DllImportSearchPath? searchPath)
        {
            if (libraryName != Lib) return IntPtr.Zero;

            string fileName = OperatingSystem.IsWindows() ? "meta_engine.dll"
                            : OperatingSystem.IsMacOS() ? "libmeta_engine.dylib"
                            : "libmeta_engine.so";

            string[] candidates =
            {
                Path.Combine(ProjectSettings.GlobalizePath("res://bin"), fileName),
                Path.Combine(Path.GetDirectoryName(OS.GetExecutablePath()) ?? "", fileName),
                Path.Combine(AppContext.BaseDirectory, fileName),
            };

            foreach (string path in candidates)
            {
                if (!string.IsNullOrEmpty(path) && File.Exists(path) &&
                    NativeLibrary.TryLoad(path, out IntPtr handle))
                {
                    return handle;
                }
            }
            return IntPtr.Zero;
        }

        [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)]
        internal static extern IntPtr meta_engine_create(ref MetaEngineConfig config);

        [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)]
        internal static extern void meta_engine_destroy(IntPtr engine);

        [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)]
        internal static extern MetaResult meta_engine_push_input(
            IntPtr engine, MetaInputEvent* input_events, uint count, uint event_stride);

        [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)]
        internal static extern MetaResult meta_engine_push_poses(
            IntPtr engine, MetaPoseEvent* pose_events, uint count, uint event_stride);

        [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)]
        internal static extern MetaResult meta_engine_step(IntPtr engine, float delta_time);

        [DllImport(Lib, CallingConvention = CallingConvention.Cdecl)]
        internal static extern MetaResult meta_engine_swap_and_poll(
            IntPtr engine, ref MetaFrameSnapshot out_snapshot);
    }
}
