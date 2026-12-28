// MetaHost.cs
//
// Host-side half of the architecture: owns the native engine lifecycle,
// validates ABI struct sizes at startup, routes native logs to Unity's
// console, forwards batched input & 6DOF poses, steps the simulation, polls
// the single per-frame snapshot, and drains durable lifecycle/haptic commands.
//
// One MetaHost is one engine instance. To add a project at runtime, create
// another (LoadAsync keeps the running ones rendering meanwhile) and call
// Frame() on each. Asset ids and render handles are per instance, so give each
// host its own MetaInstancedRenderer.

using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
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

    /// <summary>An engine-generated UI texture (RGBA8, premultiplied, top row first).</summary>
    public sealed class MetaUITexture
    {
        public uint id;
        public int width;
        public int height;
        public byte[] rgba;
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

        // log_user_data is an id into this table: it tells instances apart.
        private static readonly ConcurrentDictionary<int, MetaHost> s_hosts =
            new ConcurrentDictionary<int, MetaHost>();
        private static int s_lastId;
        private readonly int _id;
        private int _errorCount;

        /// <summary>Project folder name; prefixes this instance's log messages.</summary>
        public string Name { get; }

        /// <summary>True if the project could not be loaded; the engine is then empty.</summary>
        public bool LoadFailed { get; private set; }

        /// <summary>Error-level messages from this instance so far.</summary>
        public int ErrorCount => Volatile.Read(ref _errorCount);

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
        public event Action<MetaUITexture> OnUITextureCreated;
        public event Action<uint> OnUITextureReleased;

        public readonly Dictionary<uint, MetaUITexture> UITextures = new Dictionary<uint, MetaUITexture>();
        public Vector2Int UIViewport { get; private set; }
        public float UIScale { get; private set; } = 1f;
        private uint _uiState;

        // For camera controls etc.: the engine itself never withholds input.
        public bool IsPointerOverUI => (_uiState & MetaUIStateFlags.PointerOver) != 0;
        public bool IsTextFieldFocused => (_uiState & MetaUIStateFlags.TextFocus) != 0;

        private Vector2Int _sentViewport;

        [AOT.MonoPInvokeCallback(typeof(MetaLogCallback))]
        private static void OnNativeLog(uint level, IntPtr messageUtf8, IntPtr userData)
        {
            // Runs on whichever thread is in the engine, including a loader thread.
            string msg = messageUtf8 != IntPtr.Zero
                ? Marshal.PtrToStringUTF8(messageUtf8)
                : "(null native log message)";
            if (s_hosts.TryGetValue(userData.ToInt32(), out MetaHost host))
            {
                msg = $"[{host.Name}] {msg}";
                if ((MetaLogLevel)level == MetaLogLevel.Error)
                {
                    Interlocked.Increment(ref host._errorCount);
                }
            }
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

            bool hasRoot = !string.IsNullOrEmpty(projectRoot);
            Name = hasRoot ? Path.GetFileName(projectRoot.TrimEnd('/', '\\')) : "api";
            _id = Interlocked.Increment(ref s_lastId);
            s_hosts[_id] = this;

            IntPtr rootPtr = IntPtr.Zero;
            try
            {
                if (hasRoot)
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
                    log_user_data = (IntPtr)_id,
                };

                _engine = MetaNative.meta_engine_create(ref cfg);
                if (_engine == IntPtr.Zero)
                {
                    throw new InvalidOperationException(
                        "meta_engine_create failed (ABI mismatch or missing native plugin).");
                }
                // A missing scene is only a native warning, but for a host
                // asking for a project it is a failure too.
                LoadFailed = ErrorCount > 0 ||
                    (hasRoot && !File.Exists(Path.Combine(projectRoot, "meta_scene.txt")));
            }
            finally
            {
                if (rootPtr != IntPtr.Zero)
                {
                    Marshal.FreeHGlobal(rootPtr);
                }
                if (_engine == IntPtr.Zero)
                {
                    s_hosts.TryRemove(_id, out _);
                }
            }
        }

        /// <summary>
        /// Creates a host on a worker thread. Await it on the main thread, check
        /// LoadFailed, then call Frame() on it like on any other host.
        /// </summary>
        public static Task<MetaHost> LoadAsync(string projectRoot, bool compiledMode,
                                               bool asyncSimThread = false)
        {
#if UNITY_WEBGL && !UNITY_EDITOR
            return Task.FromResult(new MetaHost(projectRoot, compiledMode, asyncSimThread));
#else
            return Task.Run(() => new MetaHost(projectRoot, compiledMode, asyncSimThread));
#endif
        }

        public void Dispose()
        {
            if (_engine != IntPtr.Zero)
            {
                MetaNative.meta_engine_destroy(_engine);
                _engine = IntPtr.Zero;
                HasSnapshot = false;
                s_hosts.TryRemove(_id, out _); // no more callbacks after destroy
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
            ForwardViewport();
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

        private unsafe void ForwardViewport()
        {
            var size = new Vector2Int(Screen.width, Screen.height);
            if (size == _sentViewport || size.x <= 0 || size.y <= 0)
            {
                return;
            }
            var ev = new MetaInputEvent
            {
                device_type = MetaInputDevice.Viewport,
                analog_x = size.x,
                analog_y = size.y,
            };
            if (MetaNative.meta_engine_push_input(_engine, &ev, 1, (uint)sizeof(MetaInputEvent)) == MetaResult.Ok)
            {
                _sentViewport = size; // otherwise retried next frame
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
                        case MetaCommandType.CreateTexture:
                        {
                            int width = (int)(cmd.secondary_id >> 16);
                            int height = (int)(cmd.secondary_id & 0xFFFFu);
                            long bytes = 4L * width * height;
                            if (cmd.payload + bytes > Snapshot.string_arena_size)
                            {
                                Debug.LogError($"MetaHost: texture {cmd.handle_id} exceeds the arena");
                                break;
                            }
                            var pixels = new byte[bytes];
                            Marshal.Copy((IntPtr)(Snapshot.string_arena + cmd.payload), pixels, 0, (int)bytes);
                            var texture = new MetaUITexture
                            {
                                id = cmd.handle_id, width = width, height = height, rgba = pixels,
                            };
                            UITextures[texture.id] = texture;
                            OnUITextureCreated?.Invoke(texture);
                            break;
                        }
                        case MetaCommandType.ReleaseTexture:
                            UITextures.Remove(cmd.handle_id);
                            OnUITextureReleased?.Invoke(cmd.handle_id);
                            break;
                        case MetaCommandType.UiViewport:
                            UIViewport = new Vector2Int((int)cmd.handle_id, (int)cmd.secondary_id);
                            UIScale = cmd.payload / 1000f;
                            break;
                        case MetaCommandType.UiState:
                            _uiState = cmd.handle_id;
                            break;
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
