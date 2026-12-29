// SkollaHost.cs
//
// Host-side half of the architecture: owns the native engine lifecycle,
// validates ABI struct sizes at startup, routes native logs to Unity's
// console, forwards batched input & 6DOF poses, steps the simulation, polls
// the single per-frame snapshot, and drains durable lifecycle/haptic commands.
//
// One SkollaHost is one engine instance. To add a project at runtime, create
// another (LoadAsync keeps the running ones rendering meanwhile) and call
// Frame() on each. Asset ids and render handles are per instance, so give each
// host its own SkollaInstancedRenderer.

using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using UnityEngine;

namespace SkollaEngine
{
    /// <summary>Host bookkeeping for one REGISTER_ASSET command.</summary>
    public sealed class SkollaAsset
    {
        public uint id;
        public string name;
        public bool resolved;
    }

    /// <summary>An engine-generated UI texture (RGBA8, premultiplied, top row first).</summary>
    public sealed class SkollaUITexture
    {
        public uint id;
        public int width;
        public int height;
        public byte[] rgba;
    }

    /// <summary>Decoded haptic request emitted by SKOLLA_CMD_HAPTIC.</summary>
    public readonly struct SkollaHapticRequest
    {
        public readonly uint DeviceInstanceId;
        public readonly uint Slot;
        public readonly float Amplitude;
        public readonly uint DurationMs;

        public SkollaHapticRequest(uint deviceInstanceId, uint slot, float amplitude, uint durationMs)
        {
            DeviceInstanceId = deviceInstanceId;
            Slot = slot;
            Amplitude = amplitude;
            DurationMs = durationMs;
        }
    }

    /// <summary>Decoded audio play request emitted by SKOLLA_CMD_AUDIO_PLAY.</summary>
    public readonly struct SkollaAudioPlayRequest
    {
        public readonly uint VoiceId;
        public readonly uint AssetId;
        public readonly uint Bus;
        public readonly uint Flags;
        public readonly float Volume;
        public readonly float Pitch;

        public SkollaAudioPlayRequest(uint voiceId, uint assetId, uint bus, uint flags,
                                    float volume, float pitch)
        {
            VoiceId = voiceId;
            AssetId = assetId;
            Bus = bus;
            Flags = flags;
            Volume = volume;
            Pitch = pitch;
        }
    }

    /// <summary>Decoded audio control request emitted by SKOLLA_CMD_AUDIO_CONTROL.</summary>
    public readonly struct SkollaAudioControlRequest
    {
        public readonly uint TargetId;
        public readonly uint Action;
        public readonly float Value;

        public SkollaAudioControlRequest(uint targetId, uint action, float value)
        {
            TargetId = targetId;
            Action = action;
            Value = value;
        }
    }

    /// <summary>Decoded audio bus volume request emitted by SKOLLA_CMD_AUDIO_BUS_VOLUME.</summary>
    public readonly struct SkollaAudioBusVolumeRequest
    {
        public readonly uint Bus;
        public readonly float Volume;
        public readonly bool Muted;

        public SkollaAudioBusVolumeRequest(uint bus, float volume, bool muted)
        {
            Bus = bus;
            Volume = volume;
            Muted = muted;
        }
    }

    public sealed class SkollaHost : IDisposable
    {
        private IntPtr _engine = IntPtr.Zero;
        private readonly bool _asyncSimThread;
        private readonly SkollaInputEvent[] _inputScratch = new SkollaInputEvent[256];
        private SkollaInputForwarder _input; // created by the first Frame(), on the main thread

        /// <summary>Forward Unity input in Frame() (off for hosts that push their own).</summary>
        public bool ForwardInput { get; set; } = true;

        // Keep delegate alive in a static field so the GC never collects the
        // native function pointer passed into SkollaEngineConfig.
        private static readonly SkollaLogCallback s_logDelegate = OnNativeLog;

        // log_user_data is an id into this table: it tells instances apart.
        private static readonly ConcurrentDictionary<int, SkollaHost> s_hosts =
            new ConcurrentDictionary<int, SkollaHost>();
        private static int s_lastId;
        private readonly int _id;
        private int _errorCount;

        /// <summary>Project folder name; prefixes this instance's log messages.</summary>
        public string Name { get; }

        /// <summary>True if the project could not be loaded; the engine is then empty.</summary>
        public bool LoadFailed { get; private set; }

        /// <summary>Error-level messages from this instance so far.</summary>
        public int ErrorCount => Volatile.Read(ref _errorCount);

        public SkollaFrameSnapshot Snapshot;
        public bool HasSnapshot { get; private set; }

        public readonly Dictionary<uint, SkollaAsset> Assets = new Dictionary<uint, SkollaAsset>();
        public uint InstancesAlive { get; private set; }
        public uint CommandsProcessed { get; private set; }
        public uint InputsForwarded { get; private set; }
        public uint PosesForwarded { get; private set; }

        public uint TransformCount => HasSnapshot ? Snapshot.transform_count : 0;
        public uint BatchCount => HasSnapshot ? Snapshot.batch_count : 0;
        public ulong FrameIndex => HasSnapshot ? Snapshot.frame_index : 0;
        public float LastStepMs { get; private set; }
        public float LastPollMs { get; private set; }

        public event Action<SkollaAsset> OnAssetRegistered;
        public event Action<uint> OnAssetUnregistered;
        public event Action<SkollaHapticRequest> OnHaptic;
        public event Action<SkollaUITexture> OnUITextureCreated;
        public event Action<uint> OnUITextureReleased;
        public event Action<SkollaAudioPlayRequest> OnAudioPlay;
        public event Action<SkollaAudioControlRequest> OnAudioControl;
        public event Action<SkollaAudioBusVolumeRequest> OnAudioBusVolume;
        public event Action<uint> OnHostAction;

        public readonly Dictionary<uint, SkollaUITexture> UITextures = new Dictionary<uint, SkollaUITexture>();
        public Vector2Int UIViewport { get; private set; }
        public float UIScale { get; private set; } = 1f;
        private uint _uiState;

        // For camera controls etc.: the engine itself never withholds input.
        public bool IsPointerOverUI => (_uiState & SkollaUIStateFlags.PointerOver) != 0;
        public bool IsTextFieldFocused => (_uiState & SkollaUIStateFlags.TextFocus) != 0;
        public bool IsMenuFocused => (_uiState & SkollaUIStateFlags.NavFocus) != 0;

        private Vector2Int _sentViewport;

        [AOT.MonoPInvokeCallback(typeof(SkollaLogCallback))]
        private static void OnNativeLog(uint level, IntPtr messageUtf8, IntPtr userData)
        {
            // Runs on whichever thread is in the engine, including a loader thread.
            string msg = messageUtf8 != IntPtr.Zero
                ? Marshal.PtrToStringUTF8(messageUtf8)
                : "(null native log message)";
            if (s_hosts.TryGetValue(userData.ToInt32(), out SkollaHost host))
            {
                msg = $"[{host.Name}] {msg}";
                if ((SkollaLogLevel)level == SkollaLogLevel.Error)
                {
                    Interlocked.Increment(ref host._errorCount);
                }
            }
            switch ((SkollaLogLevel)level)
            {
                case SkollaLogLevel.Error:
                    Debug.LogError(msg);
                    break;
                case SkollaLogLevel.Warn:
                    Debug.LogWarning(msg);
                    break;
                default:
                    Debug.Log(msg);
                    break;
            }
        }

        private static unsafe void ValidateAbiSizes()
        {
            if (sizeof(SkollaRenderTransform) != 64 ||
                sizeof(SkollaCameraState) != 48 ||
                sizeof(SkollaRenderBatch) != 16 ||
                sizeof(SkollaBoneMatrix) != 64 ||
                sizeof(SkollaUIVertex) != 20 ||
                sizeof(SkollaUIDrawCommand) != 28 ||
                sizeof(SkollaCommand) != 16 ||
                sizeof(SkollaInputEvent) != 32 ||
                sizeof(SkollaPoseEvent) != 48 ||
                sizeof(SkollaFrameSnapshot) != 8 * sizeof(void*) + 96)
            {
                throw new InvalidOperationException(
                    "SkollaEngine C# struct layout does not match native C-ABI v3.");
            }
        }

        public SkollaHost(string projectRoot, bool compiledMode, bool asyncSimThread = false)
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

                var cfg = new SkollaEngineConfig
                {
                    abi_version = SkollaAbi.Version,
                    struct_size = (uint)Marshal.SizeOf<SkollaEngineConfig>(),
                    project_root_path = rootPtr,
                    is_compiled_mode = compiledMode ? 1u : 0u,
                    flags = asyncSimThread ? (uint)SkollaEngineConfigFlags.AsyncSimThread : 0u,
                    log_callback = Marshal.GetFunctionPointerForDelegate(s_logDelegate),
                    log_user_data = (IntPtr)_id,
                };

                _engine = SkollaNative.skolla_engine_create(ref cfg);
                if (_engine == IntPtr.Zero)
                {
                    throw new InvalidOperationException(
                        "skolla_engine_create failed (ABI mismatch or missing native plugin).");
                }
                // A missing scene is only a native warning, but for a host
                // asking for a project it is a failure too.
                LoadFailed = ErrorCount > 0 ||
                    (hasRoot && !File.Exists(Path.Combine(projectRoot, "skolla_scene.txt")));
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
        public static Task<SkollaHost> LoadAsync(string projectRoot, bool compiledMode,
                                               bool asyncSimThread = false)
        {
#if UNITY_WEBGL && !UNITY_EDITOR
            return Task.FromResult(new SkollaHost(projectRoot, compiledMode, asyncSimThread));
#else
            return Task.Run(() => new SkollaHost(projectRoot, compiledMode, asyncSimThread));
#endif
        }

        public void Dispose()
        {
            _input?.Dispose();
            _input = null;
            if (_engine != IntPtr.Zero)
            {
                SkollaNative.skolla_engine_destroy(_engine);
                _engine = IntPtr.Zero;
                HasSnapshot = false;
                s_hosts.TryRemove(_id, out _); // no more callbacks after destroy
            }
        }

        /// <summary>Debug helper: copies one transform out of the active snapshot.</summary>
        public bool TryGetTransform(uint index, out SkollaRenderTransform t)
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
        public unsafe SkollaResult PushPoses(ReadOnlySpan<SkollaPoseEvent> poses)
        {
            if (_engine == IntPtr.Zero || poses.Length == 0)
            {
                return SkollaResult.Ok;
            }
            fixed (SkollaPoseEvent* ptr = poses)
            {
                var res = SkollaNative.skolla_engine_push_poses(
                    _engine, ptr, (uint)poses.Length, (uint)sizeof(SkollaPoseEvent));
                if (res == SkollaResult.Ok)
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
            if (ForwardInput)
            {
                ForwardUnityInput();
            }
            if (!_asyncSimThread)
            {
                long t0 = System.Diagnostics.Stopwatch.GetTimestamp();
                SkollaNative.skolla_engine_step(_engine, deltaTime);
                long t1 = System.Diagnostics.Stopwatch.GetTimestamp();
                LastStepMs = (float)((t1 - t0) * 1000.0 / System.Diagnostics.Stopwatch.Frequency);
            }
            long p0 = System.Diagnostics.Stopwatch.GetTimestamp();
            var pollRes = SkollaNative.skolla_engine_swap_and_poll(_engine, ref Snapshot);
            long p1 = System.Diagnostics.Stopwatch.GetTimestamp();
            LastPollMs = (float)((p1 - p0) * 1000.0 / System.Diagnostics.Stopwatch.Frequency);
            if (pollRes == SkollaResult.Ok)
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
            var ev = new SkollaInputEvent
            {
                device_type = SkollaInputDevice.Viewport,
                analog_x = size.x,
                analog_y = size.y,
            };
            if (SkollaNative.skolla_engine_push_input(_engine, &ev, 1, (uint)sizeof(SkollaInputEvent)) == SkollaResult.Ok)
            {
                _sentViewport = size; // otherwise retried next frame
            }
        }

        private unsafe void ForwardUnityInput()
        {
            _input ??= new SkollaInputForwarder();
            List<SkollaInputEvent> events = _input.Collect();
            for (int start = 0; start < events.Count; start += _inputScratch.Length)
            {
                int count = Math.Min(events.Count - start, _inputScratch.Length);
                events.CopyTo(start, _inputScratch, 0, count);
                fixed (SkollaInputEvent* ptr = _inputScratch)
                {
                    SkollaNative.skolla_engine_push_input(_engine, ptr, (uint)count, (uint)sizeof(SkollaInputEvent));
                }
                InputsForwarded += (uint)count;
            }
        }

        /// <summary>Bounds-checked UTF-8 string read from snapshot.string_arena.</summary>
        private static unsafe string ReadArenaString(byte* arena, uint arenaSize, uint offset)
        {
            if (arena == null || offset >= arenaSize)
            {
                Debug.LogError($"SkollaHost: invalid string_arena offset {offset} (size {arenaSize})");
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
                        case SkollaCommandType.RegisterAsset:
                        {
                            string name = ReadArenaString(Snapshot.string_arena,
                                                          Snapshot.string_arena_size,
                                                          cmd.payload);
                            var asset = new SkollaAsset { id = cmd.handle_id, name = name };
                            Assets[cmd.handle_id] = asset;
                            OnAssetRegistered?.Invoke(asset);
                            break;
                        }
                        case SkollaCommandType.UnregisterAsset:
                            Assets.Remove(cmd.handle_id);
                            OnAssetUnregistered?.Invoke(cmd.handle_id);
                            break;
                        case SkollaCommandType.Instantiate:
                            InstancesAlive++;
                            break;
                        case SkollaCommandType.Destroy:
                            if (InstancesAlive > 0)
                            {
                                InstancesAlive--;
                            }
                            break;
                        case SkollaCommandType.Haptic:
                        {
                            uint slot = cmd.secondary_id >> 16;
                            float amplitude = (cmd.secondary_id & 0xFFFFu) / 65535.0f;
                            OnHaptic?.Invoke(new SkollaHapticRequest(cmd.handle_id, slot, amplitude, cmd.payload));
                            break;
                        }
                        case SkollaCommandType.CreateTexture:
                        {
                            int width = (int)(cmd.secondary_id >> 16);
                            int height = (int)(cmd.secondary_id & 0xFFFFu);
                            long bytes = 4L * width * height;
                            if (cmd.payload + bytes > Snapshot.string_arena_size)
                            {
                                Debug.LogError($"SkollaHost: texture {cmd.handle_id} exceeds the arena");
                                break;
                            }
                            var pixels = new byte[bytes];
                            Marshal.Copy((IntPtr)(Snapshot.string_arena + cmd.payload), pixels, 0, (int)bytes);
                            var texture = new SkollaUITexture
                            {
                                id = cmd.handle_id, width = width, height = height, rgba = pixels,
                            };
                            UITextures[texture.id] = texture;
                            OnUITextureCreated?.Invoke(texture);
                            break;
                        }
                        case SkollaCommandType.ReleaseTexture:
                            UITextures.Remove(cmd.handle_id);
                            OnUITextureReleased?.Invoke(cmd.handle_id);
                            break;
                        case SkollaCommandType.UiViewport:
                            UIViewport = new Vector2Int((int)cmd.handle_id, (int)cmd.secondary_id);
                            UIScale = cmd.payload / 1000f;
                            break;
                        case SkollaCommandType.UiState:
                            _uiState = cmd.handle_id;
                            break;
                        case SkollaCommandType.AudioPlay:
                        {
                            uint bus = cmd.payload >> 28;
                            uint pflags = (cmd.payload >> 24) & 0xFu;
                            float pitch = ((cmd.payload >> 16) & 0xFFu) / 100.0f;
                            float volume = (cmd.payload & 0xFFFFu) / 65535.0f;
                            OnAudioPlay?.Invoke(new SkollaAudioPlayRequest(
                                cmd.handle_id, cmd.secondary_id, bus, pflags, volume, pitch));
                            break;
                        }
                        case SkollaCommandType.AudioControl:
                            OnAudioControl?.Invoke(new SkollaAudioControlRequest(
                                cmd.handle_id, cmd.secondary_id, cmd.payload / 1000.0f));
                            break;
                        case SkollaCommandType.AudioBusVolume:
                            OnAudioBusVolume?.Invoke(new SkollaAudioBusVolumeRequest(
                                cmd.handle_id, cmd.payload / 1000.0f, cmd.secondary_id != 0u));
                            break;
                        case SkollaCommandType.HostAction:
                            OnHostAction?.Invoke(cmd.handle_id);
                            break;
                        default:
                            Debug.LogWarning($"SkollaHost: unknown command type {cmd.type}");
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
