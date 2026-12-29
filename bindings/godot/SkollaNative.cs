// SkollaNative.cs (Godot 4.x C# binding)
//
// C# mirror of the public C-ABI v3 (skolla_engine_c_api.h, skolla_input_event.h,
// skolla_pose_event.h) and the six P/Invoke entry points.
//
// Godot uses Right-Handed Y-up (-Z forward) natively — matching the Skolla
// canonical coordinate system with zero handedness conversion required.

using System;
using System.IO;
using System.Reflection;
using System.Runtime.InteropServices;
using Godot;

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
        public IntPtr project_root_path;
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

    [StructLayout(LayoutKind.Sequential)]
    public struct SkollaRenderTransform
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

    public static class SkollaCameraFlags
    {
        public const uint None = 0u;
        public const uint Active = 1u << 0;
        public const uint Orthographic = 1u << 1;
    }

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

    [StructLayout(LayoutKind.Sequential)]
    public struct SkollaRenderBatch
    {
        public uint asset_id;
        public uint transform_offset;
        public uint transform_count;
        public uint flags;
    }

    [StructLayout(LayoutKind.Sequential)]
    public unsafe struct SkollaBoneMatrix
    {
        public fixed float m[16];
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct SkollaUIVertex
    {
        public float x, y;
        public uint rgba;
        public float u, v;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct SkollaUIDrawCommand
    {
        public uint index_offset;
        public uint index_count;
        public uint texture_id;
        public int scissor_x, scissor_y, scissor_w, scissor_h;
    }

    public static class SkollaCommandType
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

    public static class SkollaUIStateFlags
    {
        public const uint PointerOver = 1u << 0;
        public const uint TextFocus = 1u << 1;
        public const uint NavFocus = 1u << 2;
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

    public static class SkollaInputDevice
    {
        public const uint Keyboard = 1;
        public const uint Mouse = 2;
        public const uint Gamepad = 3;
        public const uint Touch = 4;
        public const uint VR = 5;
        public const uint Text = 6;
        public const uint Viewport = 7;
    }

    public static class SkollaInputAction
    {
        public const uint Release = 0;
        public const uint Press = 1;
        public const uint Repeat = 2;
        public const uint Move = 3;
        public const uint Scroll = 4;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct SkollaCommand
    {
        public uint type;
        public uint handle_id;
        public uint secondary_id;
        public uint payload;
    }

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
        public uint ui_flags;
    }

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

    internal static unsafe class SkollaNative
    {
        private const string Lib = "skolla_engine";
        private static bool s_resolverInstalled;

        internal static void EnsureLibraryResolver()
        {
            if (s_resolverInstalled) return;
            s_resolverInstalled = true;
            NativeLibrary.SetDllImportResolver(typeof(SkollaNative).Assembly, ResolveNativeLib);
        }

        private static IntPtr ResolveNativeLib(string libraryName, Assembly assembly, DllImportSearchPath? searchPath)
        {
            if (libraryName != Lib) return IntPtr.Zero;

            string fileName = OperatingSystem.IsWindows() ? "skolla_engine.dll"
                            : OperatingSystem.IsMacOS() ? "libskolla_engine.dylib"
                            : "libskolla_engine.so";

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
