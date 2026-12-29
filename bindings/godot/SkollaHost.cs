// SkollaHost.cs (Godot 4.x C# binding)
//
// Owns the native Skolla instance lifecycle, validates C-ABI v3 struct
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

namespace SkollaEngine
{
    public sealed class SkollaAsset
    {
        public uint Id;
        public string Name;
    }

    public sealed class SkollaUITexture
    {
        public uint Id;
        public int Width;
        public int Height;
        public byte[] Rgba;
    }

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

        private static readonly SkollaLogCallback s_logDelegate = OnNativeLog;
        private static readonly ConcurrentDictionary<int, SkollaHost> s_hosts = new();
        private static int s_lastId;
        private readonly int _id;
        private int _errorCount;

        public string Name { get; }
        public bool LoadFailed { get; private set; }
        public int ErrorCount => Volatile.Read(ref _errorCount);

        public SkollaFrameSnapshot Snapshot;
        public bool HasSnapshot { get; private set; }

        public readonly Dictionary<uint, SkollaAsset> Assets = new();
        public readonly Dictionary<uint, SkollaUITexture> UITextures = new();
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
        public bool IsPointerOverUI => (_uiState & SkollaUIStateFlags.PointerOver) != 0;
        public bool IsTextFieldFocused => (_uiState & SkollaUIStateFlags.TextFocus) != 0;
        public bool IsMenuFocused => (_uiState & SkollaUIStateFlags.NavFocus) != 0;

        public event Action<SkollaAsset> OnAssetRegistered;
        public event Action<uint> OnAssetUnregistered;
        public event Action<SkollaHapticRequest> OnHaptic;
        public event Action<SkollaUITexture> OnUITextureCreated;
        public event Action<uint> OnUITextureReleased;
        public event Action<SkollaAudioPlayRequest> OnAudioPlay;
        public event Action<SkollaAudioControlRequest> OnAudioControl;
        public event Action<SkollaAudioBusVolumeRequest> OnAudioBusVolume;
        public event Action<uint> OnHostAction;

        private static void OnNativeLog(uint level, IntPtr messageUtf8, IntPtr userData)
        {
            string msg = messageUtf8 != IntPtr.Zero
                ? Marshal.PtrToStringUTF8(messageUtf8) ?? ""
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
                    GD.PushError(msg);
                    break;
                case SkollaLogLevel.Warn:
                    GD.PushWarning(msg);
                    break;
                default:
                    GD.Print(msg);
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
                    "SkollaEngine Godot C# struct layout does not match native C-ABI v3.");
            }
        }

        public SkollaHost(string projectRoot, bool compiledMode = false, bool asyncSimThread = false)
        {
            SkollaNative.EnsureLibraryResolver();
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
                        "skolla_engine_create failed (ABI mismatch or missing libskolla_engine).");
                }
                LoadFailed = ErrorCount > 0 ||
                    (hasRoot && !File.Exists(Path.Combine(projectRoot, "skolla_scene.txt")));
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
                SkollaNative.skolla_engine_destroy(_engine);
                _engine = IntPtr.Zero;
                HasSnapshot = false;
                s_hosts.TryRemove(_id, out _);
            }
        }

        public unsafe void PushInputs(List<SkollaInputEvent> events)
        {
            if (_engine == IntPtr.Zero || events == null || events.Count == 0) return;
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

        public void Frame(float deltaTime)
        {
            if (_engine == IntPtr.Zero) return;

            if (!_asyncSimThread)
            {
                long t0 = Stopwatch.GetTimestamp();
                SkollaNative.skolla_engine_step(_engine, deltaTime);
                long t1 = Stopwatch.GetTimestamp();
                LastStepMs = (float)((t1 - t0) * 1000.0 / Stopwatch.Frequency);
            }

            long p0 = Stopwatch.GetTimestamp();
            var res = SkollaNative.skolla_engine_swap_and_poll(_engine, ref Snapshot);
            long p1 = Stopwatch.GetTimestamp();
            LastPollMs = (float)((p1 - p0) * 1000.0 / Stopwatch.Frequency);

            if (res == SkollaResult.Ok)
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
                        case SkollaCommandType.RegisterAsset:
                        {
                            string name = ReadArenaString(Snapshot.string_arena, Snapshot.string_arena_size, cmd.payload);
                            var asset = new SkollaAsset { Id = cmd.handle_id, Name = name };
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
                            if (InstancesAlive > 0) InstancesAlive--;
                            break;
                        case SkollaCommandType.Haptic:
                        {
                            uint slot = cmd.secondary_id >> 16;
                            float amp = (cmd.secondary_id & 0xFFFFu) / 65535.0f;
                            OnHaptic?.Invoke(new SkollaHapticRequest(cmd.handle_id, slot, amp, cmd.payload));
                            break;
                        }
                        case SkollaCommandType.CreateTexture:
                        {
                            int w = (int)(cmd.secondary_id >> 16);
                            int h = (int)(cmd.secondary_id & 0xFFFFu);
                            long bytes = 4L * w * h;
                            if (cmd.payload + bytes > Snapshot.string_arena_size) break;
                            var pixels = new byte[bytes];
                            Marshal.Copy((IntPtr)(Snapshot.string_arena + cmd.payload), pixels, 0, (int)bytes);
                            var tex = new SkollaUITexture { Id = cmd.handle_id, Width = w, Height = h, Rgba = pixels };
                            UITextures[tex.Id] = tex;
                            OnUITextureCreated?.Invoke(tex);
                            break;
                        }
                        case SkollaCommandType.ReleaseTexture:
                            UITextures.Remove(cmd.handle_id);
                            OnUITextureReleased?.Invoke(cmd.handle_id);
                            break;
                        case SkollaCommandType.UiViewport:
                            UIViewport = new Vector2I((int)cmd.handle_id, (int)cmd.secondary_id);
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
                            float vol = (cmd.payload & 0xFFFFu) / 65535.0f;
                            OnAudioPlay?.Invoke(new SkollaAudioPlayRequest(
                                cmd.handle_id, cmd.secondary_id, bus, pflags, vol, pitch));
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
                    }
                }
                catch (Exception ex)
                {
                    GD.PushError($"SkollaHost command {cmd.type} error: {ex}");
                }
                CommandsProcessed++;
            }
        }
    }
}
