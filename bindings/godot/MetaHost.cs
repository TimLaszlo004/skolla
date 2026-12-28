// MetaHost.cs (Godot 4.x C# binding)
//
// Owns the native Meta-Engine instance lifecycle, validates C-ABI v3 struct
// layouts, routes native logs to Godot's console, pushes batched canonical
// input/poses, steps simulation, polls snapshots, and drains durable commands.

using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using Godot;

namespace MetaEngine
{
    public sealed class MetaAsset
    {
        public uint Id;
        public string Name;
    }

    public sealed class MetaUITexture
    {
        public uint Id;
        public int Width;
        public int Height;
        public byte[] Rgba;
    }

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

    public readonly struct MetaAudioPlayRequest
    {
        public readonly uint VoiceId;
        public readonly uint AssetId;
        public readonly uint Bus;
        public readonly uint Flags;
        public readonly float Volume;
        public readonly float Pitch;

        public MetaAudioPlayRequest(uint voiceId, uint assetId, uint bus, uint flags,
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

    public readonly struct MetaAudioControlRequest
    {
        public readonly uint TargetId;
        public readonly uint Action;
        public readonly float Value;

        public MetaAudioControlRequest(uint targetId, uint action, float value)
        {
            TargetId = targetId;
            Action = action;
            Value = value;
        }
    }

    public readonly struct MetaAudioBusVolumeRequest
    {
        public readonly uint Bus;
        public readonly float Volume;
        public readonly bool Muted;

        public MetaAudioBusVolumeRequest(uint bus, float volume, bool muted)
        {
            Bus = bus;
            Volume = volume;
            Muted = muted;
        }
    }

    public sealed class MetaHost : IDisposable
    {
        private IntPtr _engine = IntPtr.Zero;
        private readonly bool _asyncSimThread;
        private readonly MetaInputEvent[] _inputScratch = new MetaInputEvent[256];

        private static readonly MetaLogCallback s_logDelegate = OnNativeLog;
        private static readonly ConcurrentDictionary<int, MetaHost> s_hosts = new();
        private static int s_lastId;
        private readonly int _id;
        private int _errorCount;

        public string Name { get; }
        public bool LoadFailed { get; private set; }
        public int ErrorCount => Volatile.Read(ref _errorCount);

        public MetaFrameSnapshot Snapshot;
        public bool HasSnapshot { get; private set; }

        public readonly Dictionary<uint, MetaAsset> Assets = new();
        public readonly Dictionary<uint, MetaUITexture> UITextures = new();
        public uint InstancesAlive { get; private set; }
        public uint CommandsProcessed { get; private set; }
        public uint InputsForwarded { get; private set; }
        public float LastStepMs { get; private set; }
        public float LastPollMs { get; private set; }

        public uint TransformCount => HasSnapshot ? Snapshot.transform_count : 0;
        public uint BatchCount => HasSnapshot ? Snapshot.batch_count : 0;
        public ulong FrameIndex => HasSnapshot ? Snapshot.frame_index : 0;

        public Vector2I UIViewport { get; private set; }
        public float UIScale { get; private set; } = 1f;
        private uint _uiState;
        public bool IsPointerOverUI => (_uiState & MetaUIStateFlags.PointerOver) != 0;
        public bool IsTextFieldFocused => (_uiState & MetaUIStateFlags.TextFocus) != 0;
        public bool IsMenuFocused => (_uiState & MetaUIStateFlags.NavFocus) != 0;

        public event Action<MetaAsset> OnAssetRegistered;
        public event Action<uint> OnAssetUnregistered;
        public event Action<MetaHapticRequest> OnHaptic;
        public event Action<MetaUITexture> OnUITextureCreated;
        public event Action<uint> OnUITextureReleased;
        public event Action<MetaAudioPlayRequest> OnAudioPlay;
        public event Action<MetaAudioControlRequest> OnAudioControl;
        public event Action<MetaAudioBusVolumeRequest> OnAudioBusVolume;
        public event Action<uint> OnHostAction;

        private static void OnNativeLog(uint level, IntPtr messageUtf8, IntPtr userData)
        {
            string msg = messageUtf8 != IntPtr.Zero
                ? Marshal.PtrToStringUTF8(messageUtf8) ?? ""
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
                    GD.PushError(msg);
                    break;
                case MetaLogLevel.Warn:
                    GD.PushWarning(msg);
                    break;
                default:
                    GD.Print(msg);
                    break;
            }
        }

        private static unsafe void ValidateAbiSizes()
        {
            if (sizeof(MetaRenderTransform) != 64 ||
                sizeof(MetaCameraState) != 48 ||
                sizeof(MetaRenderBatch) != 16 ||
                sizeof(MetaBoneMatrix) != 64 ||
                sizeof(MetaUIVertex) != 20 ||
                sizeof(MetaUIDrawCommand) != 28 ||
                sizeof(MetaCommand) != 16 ||
                sizeof(MetaInputEvent) != 32 ||
                sizeof(MetaPoseEvent) != 48 ||
                sizeof(MetaFrameSnapshot) != 8 * sizeof(void*) + 96)
            {
                throw new InvalidOperationException(
                    "MetaEngine Godot C# struct layout does not match native C-ABI v3.");
            }
        }

        public MetaHost(string projectRoot, bool compiledMode = false, bool asyncSimThread = false)
        {
            MetaNative.EnsureLibraryResolver();
            ValidateAbiSizes();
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
                        "meta_engine_create failed (ABI mismatch or missing libmeta_engine).");
                }
                LoadFailed = ErrorCount > 0 ||
                    (hasRoot && !File.Exists(Path.Combine(projectRoot, "meta_scene.txt")));
            }
            finally
            {
                if (rootPtr != IntPtr.Zero) Marshal.FreeHGlobal(rootPtr);
                if (_engine == IntPtr.Zero) s_hosts.TryRemove(_id, out _);
            }
        }

        public void Dispose()
        {
            if (_engine != IntPtr.Zero)
            {
                MetaNative.meta_engine_destroy(_engine);
                _engine = IntPtr.Zero;
                HasSnapshot = false;
                s_hosts.TryRemove(_id, out _);
            }
        }

        public unsafe void PushInputs(List<MetaInputEvent> events)
        {
            if (_engine == IntPtr.Zero || events == null || events.Count == 0) return;
            for (int start = 0; start < events.Count; start += _inputScratch.Length)
            {
                int count = Math.Min(events.Count - start, _inputScratch.Length);
                events.CopyTo(start, _inputScratch, 0, count);
                fixed (MetaInputEvent* ptr = _inputScratch)
                {
                    MetaNative.meta_engine_push_input(_engine, ptr, (uint)count, (uint)sizeof(MetaInputEvent));
                }
                InputsForwarded += (uint)count;
            }
        }

        public void Frame(float deltaTime)
        {
            if (_engine == IntPtr.Zero) return;

            if (!_asyncSimThread)
            {
                long t0 = Stopwatch.GetTimestamp();
                MetaNative.meta_engine_step(_engine, deltaTime);
                long t1 = Stopwatch.GetTimestamp();
                LastStepMs = (float)((t1 - t0) * 1000.0 / Stopwatch.Frequency);
            }

            long p0 = Stopwatch.GetTimestamp();
            var res = MetaNative.meta_engine_swap_and_poll(_engine, ref Snapshot);
            long p1 = Stopwatch.GetTimestamp();
            LastPollMs = (float)((p1 - p0) * 1000.0 / Stopwatch.Frequency);

            if (res == MetaResult.Ok)
            {
                HasSnapshot = true;
                ProcessCommands();
            }
        }

        private static unsafe string ReadArenaString(byte* arena, uint arenaSize, uint offset)
        {
            if (arena == null || offset >= arenaSize) return string.Empty;
            uint len = 0;
            while (offset + len < arenaSize && arena[offset + len] != 0) len++;
            return Encoding.UTF8.GetString(arena + offset, (int)len);
        }

        private unsafe void ProcessCommands()
        {
            if (!HasSnapshot || Snapshot.commands == null || Snapshot.command_count == 0) return;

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
                            string name = ReadArenaString(Snapshot.string_arena, Snapshot.string_arena_size, cmd.payload);
                            var asset = new MetaAsset { Id = cmd.handle_id, Name = name };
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
                            if (InstancesAlive > 0) InstancesAlive--;
                            break;
                        case MetaCommandType.Haptic:
                        {
                            uint slot = cmd.secondary_id >> 16;
                            float amp = (cmd.secondary_id & 0xFFFFu) / 65535.0f;
                            OnHaptic?.Invoke(new MetaHapticRequest(cmd.handle_id, slot, amp, cmd.payload));
                            break;
                        }
                        case MetaCommandType.CreateTexture:
                        {
                            int w = (int)(cmd.secondary_id >> 16);
                            int h = (int)(cmd.secondary_id & 0xFFFFu);
                            long bytes = 4L * w * h;
                            if (cmd.payload + bytes > Snapshot.string_arena_size) break;
                            var pixels = new byte[bytes];
                            Marshal.Copy((IntPtr)(Snapshot.string_arena + cmd.payload), pixels, 0, (int)bytes);
                            var tex = new MetaUITexture { Id = cmd.handle_id, Width = w, Height = h, Rgba = pixels };
                            UITextures[tex.Id] = tex;
                            OnUITextureCreated?.Invoke(tex);
                            break;
                        }
                        case MetaCommandType.ReleaseTexture:
                            UITextures.Remove(cmd.handle_id);
                            OnUITextureReleased?.Invoke(cmd.handle_id);
                            break;
                        case MetaCommandType.UiViewport:
                            UIViewport = new Vector2I((int)cmd.handle_id, (int)cmd.secondary_id);
                            UIScale = cmd.payload / 1000f;
                            break;
                        case MetaCommandType.UiState:
                            _uiState = cmd.handle_id;
                            break;
                        case MetaCommandType.AudioPlay:
                        {
                            uint bus = cmd.payload >> 28;
                            uint pflags = (cmd.payload >> 24) & 0xFu;
                            float pitch = ((cmd.payload >> 16) & 0xFFu) / 100.0f;
                            float vol = (cmd.payload & 0xFFFFu) / 65535.0f;
                            OnAudioPlay?.Invoke(new MetaAudioPlayRequest(
                                cmd.handle_id, cmd.secondary_id, bus, pflags, vol, pitch));
                            break;
                        }
                        case MetaCommandType.AudioControl:
                            OnAudioControl?.Invoke(new MetaAudioControlRequest(
                                cmd.handle_id, cmd.secondary_id, cmd.payload / 1000.0f));
                            break;
                        case MetaCommandType.AudioBusVolume:
                            OnAudioBusVolume?.Invoke(new MetaAudioBusVolumeRequest(
                                cmd.handle_id, cmd.payload / 1000.0f, cmd.secondary_id != 0u));
                            break;
                        case MetaCommandType.HostAction:
                            OnHostAction?.Invoke(cmd.handle_id);
                            break;
                    }
                }
                catch (Exception ex)
                {
                    GD.PushError($"MetaHost command {cmd.type} error: {ex}");
                }
                CommandsProcessed++;
            }
        }
    }
}
