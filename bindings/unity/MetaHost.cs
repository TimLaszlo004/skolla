// MetaHost.cs
//
// Host-side half of the architecture: owns the native engine lifecycle,
// validates ABI struct sizes at startup, routes native logs to Unity's
// console, forwards batched input & 6DOF poses, steps the simulation, polls
// the single per-frame snapshot, and drains durable lifecycle/haptic commands.

using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
using UnityEngine;
using UnityEngine.InputSystem;

namespace MetaEngine
{
    /// <summary>Host bookkeeping for one REGISTER_ASSET command.</summary>
    public sealed class MetaAsset
    {
        public uint id;
        public string name;
        public bool resolved;
    }

    /// <summary>Decoded haptic request emitted by META_CMD_HAPTIC.</summary>
    public readonly struct MetaHapticRequest
    {
        public readonly uint DeviceInstanceId;
        public readonly uint Slot;
        public readonly float Amplitude;
        public readonly uint DurationMs;

        public MetaHapticRequest(uint deviceInstanceId, uint slot, float amplitude, uint durationMs)
        {
            DeviceInstanceId = deviceInstanceId;
            Slot = slot;
            Amplitude = amplitude;
            DurationMs = durationMs;
        }
    }

    public sealed class MetaHost : IDisposable
    {
        private IntPtr _engine = IntPtr.Zero;
        private readonly bool _asyncSimThread;
        private readonly MetaInputEvent[] _inputScratch = new MetaInputEvent[32];

        // Keep delegate alive in a static field so the GC never collects the
        // native function pointer passed into MetaEngineConfig.
        private static readonly MetaLogCallback s_logDelegate = OnNativeLog;

        public MetaFrameSnapshot Snapshot;
        public bool HasSnapshot { get; private set; }

        public readonly Dictionary<uint, MetaAsset> Assets = new Dictionary<uint, MetaAsset>();
        public uint InstancesAlive { get; private set; }
        public uint CommandsProcessed { get; private set; }
        public uint InputsForwarded { get; private set; }
        public uint PosesForwarded { get; private set; }

        public uint TransformCount => HasSnapshot ? Snapshot.transform_count : 0;
        public uint BatchCount => HasSnapshot ? Snapshot.batch_count : 0;
        public ulong FrameIndex => HasSnapshot ? Snapshot.frame_index : 0;

        public event Action<MetaAsset> OnAssetRegistered;
        public event Action<uint> OnAssetUnregistered;
        public event Action<MetaHapticRequest> OnHaptic;

        [AOT.MonoPInvokeCallback(typeof(MetaLogCallback))]
        private static void OnNativeLog(uint level, IntPtr messageUtf8, IntPtr userData)
        {
            _ = userData;
            string msg = messageUtf8 != IntPtr.Zero
                ? Marshal.PtrToStringUTF8(messageUtf8)
                : "(null native log message)";
            switch ((MetaLogLevel)level)
            {
                case MetaLogLevel.Error:
                    Debug.LogError(msg);
                    break;
                case MetaLogLevel.Warn:
                    Debug.LogWarning(msg);
                    break;
                default:
                    Debug.Log(msg);
                    break;
            }
        }

        private static unsafe void ValidateAbiSizes()
        {
            if (sizeof(MetaRenderTransform) != 64 ||
                sizeof(MetaRenderBatch) != 16 ||
                sizeof(MetaBoneMatrix) != 64 ||
                sizeof(MetaUIVertex) != 20 ||
                sizeof(MetaUIDrawCommand) != 28 ||
                sizeof(MetaCommand) != 16 ||
                sizeof(MetaInputEvent) != 32 ||
                sizeof(MetaPoseEvent) != 48 ||
                sizeof(MetaFrameSnapshot) != 8 * sizeof(void*) + 40)
            {
                throw new InvalidOperationException(
                    "MetaEngine C# struct layout does not match native C-ABI v2.");
            }
        }

        public MetaHost(string projectRoot, bool compiledMode, bool asyncSimThread = false)
        {
            ValidateAbiSizes();
#if UNITY_WEBGL && !UNITY_EDITOR
            asyncSimThread = false; // the WebGL plugin has no threads: step in Frame()
#endif
            _asyncSimThread = asyncSimThread;

            IntPtr rootPtr = IntPtr.Zero;
            try
            {
                if (!string.IsNullOrEmpty(projectRoot))
                {
                    byte[] utf8 = Encoding.UTF8.GetBytes(projectRoot + "\0");
                    rootPtr = Marshal.AllocHGlobal(utf8.Length);
                    Marshal.Copy(utf8, 0, rootPtr, utf8.Length);
                }

                var cfg = new MetaEngineConfig
                {
                    abi_version = MetaAbi.Version,
                    struct_size = (uint)Marshal.SizeOf<MetaEngineConfig>(),
                    project_root_path = rootPtr,
                    is_compiled_mode = compiledMode ? 1u : 0u,
                    flags = asyncSimThread ? (uint)MetaEngineConfigFlags.AsyncSimThread : 0u,
                    log_callback = Marshal.GetFunctionPointerForDelegate(s_logDelegate),
                    log_user_data = IntPtr.Zero,
                };

                _engine = MetaNative.meta_engine_create(ref cfg);
                if (_engine == IntPtr.Zero)
                {
                    throw new InvalidOperationException(
                        "meta_engine_create failed (ABI mismatch or missing native plugin).");
                }
            }
            finally
            {
                if (rootPtr != IntPtr.Zero)
                {
                    Marshal.FreeHGlobal(rootPtr);
                }
            }
        }

        public void Dispose()
        {
            if (_engine != IntPtr.Zero)
            {
                MetaNative.meta_engine_destroy(_engine);
                _engine = IntPtr.Zero;
                HasSnapshot = false;
            }
        }

        /// <summary>Debug helper: copies one transform out of the active snapshot.</summary>
        public bool TryGetTransform(uint index, out MetaRenderTransform t)
        {
            unsafe
            {
                if (!HasSnapshot || Snapshot.transforms == null || index >= Snapshot.transform_count)
                {
                    t = default;
                    return false;
                }
                t = Snapshot.transforms[index];
                return true;
            }
        }

        /// <summary>Pushes a batch of 6DOF XR poses (already converted to canonical RH Y-up).</summary>
        public unsafe MetaResult PushPoses(ReadOnlySpan<MetaPoseEvent> poses)
        {
            if (_engine == IntPtr.Zero || poses.Length == 0)
            {
                return MetaResult.Ok;
            }
            fixed (MetaPoseEvent* ptr = poses)
            {
                var res = MetaNative.meta_engine_push_poses(
                    _engine, ptr, (uint)poses.Length, (uint)sizeof(MetaPoseEvent));
                if (res == MetaResult.Ok)
                {
                    PosesForwarded += (uint)poses.Length;
                }
                return res;
            }
        }

        /// <summary>One full frame: forward input, step, poll snapshot, drain commands.</summary>
        public void Frame(float deltaTime)
        {
            if (_engine == IntPtr.Zero)
            {
                return;
            }
            ForwardKeyboard();
            if (!_asyncSimThread)
            {
                MetaNative.meta_engine_step(_engine, deltaTime);
            }
            var pollRes = MetaNative.meta_engine_swap_and_poll(_engine, ref Snapshot);
            if (pollRes == MetaResult.Ok)
            {
                HasSnapshot = true;
                ProcessCommands();
            }
        }

        private unsafe void ForwardKeyboard()
        {
            var kb = Keyboard.current;
            if (kb == null)
            {
                return;
            }

            uint count = 0;
            void PushEdge(uint code, UnityEngine.InputSystem.Controls.KeyControl key)
            {
                if (key.wasPressedThisFrame && count < _inputScratch.Length)
                {
                    _inputScratch[count++] = new MetaInputEvent
                    {
                        device_type = MetaInputDevice.Keyboard,
                        code = code,
                        action = MetaInputAction.Press,
                        device_instance_id = 0,
                    };
                }
                if (key.wasReleasedThisFrame && count < _inputScratch.Length)
                {
                    _inputScratch[count++] = new MetaInputEvent
                    {
                        device_type = MetaInputDevice.Keyboard,
                        code = code,
                        action = MetaInputAction.Release,
                        device_instance_id = 0,
                    };
                }
            }

            PushEdge(MetaKeyCode.W, kb.wKey);
            PushEdge(MetaKeyCode.S, kb.sKey);
            PushEdge(MetaKeyCode.A, kb.aKey);
            PushEdge(MetaKeyCode.D, kb.dKey);
            PushEdge(MetaKeyCode.Up, kb.upArrowKey);
            PushEdge(MetaKeyCode.Down, kb.downArrowKey);
            PushEdge(MetaKeyCode.Left, kb.leftArrowKey);
            PushEdge(MetaKeyCode.Right, kb.rightArrowKey);

            if (count > 0)
            {
                fixed (MetaInputEvent* ptr = _inputScratch)
                {
                    MetaNative.meta_engine_push_input(_engine, ptr, count, (uint)sizeof(MetaInputEvent));
                }
                InputsForwarded += count;
            }
        }

        /// <summary>Bounds-checked UTF-8 string read from snapshot.string_arena.</summary>
        private static unsafe string ReadArenaString(byte* arena, uint arenaSize, uint offset)
        {
            if (arena == null || offset >= arenaSize)
            {
                Debug.LogError($"MetaHost: invalid string_arena offset {offset} (size {arenaSize})");
                return string.Empty;
            }
            uint len = 0;
            while (offset + len < arenaSize && arena[offset + len] != 0)
            {
                len++;
            }
            return Encoding.UTF8.GetString(arena + offset, (int)len);
        }

        private unsafe void ProcessCommands()
        {
            if (!HasSnapshot || Snapshot.commands == null || Snapshot.command_count == 0)
            {
                return;
            }

            var cmds = Snapshot.commands;
            for (uint i = 0; i < Snapshot.command_count; ++i)
            {
                var cmd = cmds[i];
                try
                {
                    switch (cmd.type)
                    {
                        case MetaCommandType.RegisterAsset:
                        {
                            string name = ReadArenaString(Snapshot.string_arena,
                                                          Snapshot.string_arena_size,
                                                          cmd.payload);
                            var asset = new MetaAsset { id = cmd.handle_id, name = name };
                            Assets[cmd.handle_id] = asset;
                            OnAssetRegistered?.Invoke(asset);
                            break;
                        }
                        case MetaCommandType.UnregisterAsset:
                            Assets.Remove(cmd.handle_id);
                            OnAssetUnregistered?.Invoke(cmd.handle_id);
                            break;
                        case MetaCommandType.Instantiate:
                            InstancesAlive++;
                            break;
                        case MetaCommandType.Destroy:
                            if (InstancesAlive > 0)
                            {
                                InstancesAlive--;
                            }
                            break;
                        case MetaCommandType.Haptic:
                        {
                            uint slot = cmd.secondary_id >> 16;
                            float amplitude = (cmd.secondary_id & 0xFFFFu) / 65535.0f;
                            OnHaptic?.Invoke(new MetaHapticRequest(cmd.handle_id, slot, amplitude, cmd.payload));
                            break;
                        }
                        default:
                            Debug.LogWarning($"MetaHost: unknown command type {cmd.type}");
                            break;
                    }
                }
                catch (Exception ex)
                {
                    // Durable commands are never replayed: isolate per-command handler
                    // failures so remaining lifecycle commands in this batch still execute.
                    Debug.LogException(ex);
                }
                CommandsProcessed++;
            }
        }
    }
}
