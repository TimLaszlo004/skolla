// SkollaGodotAudioPlayer.cs (Godot 4.x C# binding)
//
// Generic audio host binding driving Godot's AudioServer buses (Master, Music,
// SFX, UI) and a pooled bank of AudioStreamPlayer nodes from Skolla audio
// commands (AUDIO_PLAY, AUDIO_CONTROL, AUDIO_BUS_VOLUME).

using System;
using System.Collections.Generic;
using System.IO;
using Godot;

namespace SkollaEngine
{
    public sealed class SkollaGodotAudioPlayer : IDisposable
    {
        private const int kVoicePoolSize = 32;
        private static readonly string[] s_busNames = { "Master", "Music", "SFX", "UI" };

        private sealed class VoiceSlot
        {
            public AudioStreamPlayer Player;
            public uint VoiceId;
            public uint Bus;
            public float BaseVolume = 1f;
        }

        private readonly SkollaHost _host;
        private readonly string _projectRoot;
        private readonly Node _root;
        private readonly VoiceSlot[] _pool = new VoiceSlot[kVoicePoolSize];
        private readonly Dictionary<uint, AudioStreamWav> _streams = new();
        private int _oneShotCursor;

        public int LoadedClips => _streams.Count;
        public int ActiveVoices
        {
            get
            {
                int n = 0;
                for (int i = 0; i < _pool.Length; ++i)
                {
                    if (_pool[i].Player != null && _pool[i].Player.Playing) n++;
                }
                return n;
            }
        }

        public SkollaGodotAudioPlayer(SkollaHost host, string projectRoot, Node parent)
        {
            _host = host;
            _projectRoot = projectRoot;
            EnsureAudioBuses();

            _root = new Node { Name = "SkollaAudioPool" };
            parent.AddChild(_root);

            for (int i = 0; i < kVoicePoolSize; ++i)
            {
                var p = new AudioStreamPlayer { Name = $"Voice_{i}" };
                _root.AddChild(p);
                _pool[i] = new VoiceSlot { Player = p };
            }

            _host.OnAssetRegistered += OnAssetRegistered;
            _host.OnAssetUnregistered += OnAssetUnregistered;
            _host.OnAudioPlay += OnAudioPlay;
            _host.OnAudioControl += OnAudioControl;
            _host.OnAudioBusVolume += OnAudioBusVolume;
        }

        public void Dispose()
        {
            _host.OnAssetRegistered -= OnAssetRegistered;
            _host.OnAssetUnregistered -= OnAssetUnregistered;
            _host.OnAudioPlay -= OnAudioPlay;
            _host.OnAudioControl -= OnAudioControl;
            _host.OnAudioBusVolume -= OnAudioBusVolume;

            for (int i = 0; i < _pool.Length; ++i)
            {
                if (_pool[i]?.Player != null && GodotObject.IsInstanceValid(_pool[i].Player))
                {
                    _pool[i].Player.Stop();
                    _pool[i].Player.Stream = null;
                }
            }
            _streams.Clear();
            if (GodotObject.IsInstanceValid(_root))
            {
                _root.QueueFree();
            }
        }

        private static void EnsureAudioBuses()
        {
            for (int i = 1; i < s_busNames.Length; ++i)
            {
                if (AudioServer.GetBusIndex(s_busNames[i]) < 0)
                {
                    int idx = AudioServer.BusCount;
                    AudioServer.AddBus(idx);
                    AudioServer.SetBusName(idx, s_busNames[i]);
                    AudioServer.SetBusSend(idx, "Master");
                }
            }
        }

        private static string BusName(uint bus) =>
            bus < s_busNames.Length ? s_busNames[bus] : "Master";

        private static float LinearToDbSafe(float linear) =>
            linear <= 0.0001f ? -80f : Mathf.LinearToDb(linear);

        private void OnAssetRegistered(SkollaAsset asset)
        {
            string ext = Path.GetExtension(asset.Name).ToLowerInvariant();
            if (ext != ".wav") return;
            string path = Path.IsPathRooted(asset.Name)
                ? asset.Name
                : Path.Combine(_projectRoot, asset.Name);
            if (!SkollaGodotAssetLoader.TryLoadWav(path, out AudioStreamWav wav))
            {
                GD.PushWarning($"SkollaGodotAudioPlayer: failed to load WAV '{path}'");
                return;
            }
            _streams[asset.Id] = wav;
        }

        private void OnAssetUnregistered(uint assetId)
        {
            _streams.Remove(assetId);
        }

        private VoiceSlot AcquireSlot(uint voiceId)
        {
            if (voiceId != 0u)
            {
                for (int i = 0; i < _pool.Length; ++i)
                {
                    if (_pool[i].VoiceId == voiceId) return _pool[i];
                }
            }
            for (int attempt = 0; attempt < _pool.Length; ++attempt)
            {
                int idx = (_oneShotCursor + attempt) % _pool.Length;
                if (!_pool[idx].Player.Playing && _pool[idx].VoiceId == 0u)
                {
                    _oneShotCursor = (idx + 1) % _pool.Length;
                    return _pool[idx];
                }
            }
            for (int attempt = 0; attempt < _pool.Length; ++attempt)
            {
                int idx = (_oneShotCursor + attempt) % _pool.Length;
                if (_pool[idx].VoiceId == 0u)
                {
                    _oneShotCursor = (idx + 1) % _pool.Length;
                    return _pool[idx];
                }
            }
            return _pool[0];
        }

        private void OnAudioPlay(SkollaAudioPlayRequest req)
        {
            if (!_streams.TryGetValue(req.AssetId, out AudioStreamWav baseWav)) return;

            bool loop = (req.Flags & SkollaAudioPlayFlags.Loop) != 0u;
            AudioStreamWav stream = baseWav;
            if (baseWav.LoopMode != (loop ? AudioStreamWav.LoopModeEnum.Forward : AudioStreamWav.LoopModeEnum.Disabled))
            {
                stream = (AudioStreamWav)baseWav.Duplicate();
                stream.LoopMode = loop ? AudioStreamWav.LoopModeEnum.Forward : AudioStreamWav.LoopModeEnum.Disabled;
            }

            VoiceSlot slot = AcquireSlot(req.VoiceId);
            slot.VoiceId = req.VoiceId;
            slot.Bus = req.Bus;
            slot.BaseVolume = req.Volume;

            var p = slot.Player;
            p.Stop();
            p.Stream = stream;
            p.Bus = BusName(req.Bus);
            p.VolumeDb = LinearToDbSafe(req.Volume);
            p.PitchScale = Mathf.Clamp(req.Pitch, 0.1f, 3f);
            p.StreamPaused = false;
            p.Play();
        }

        private void OnAudioControl(SkollaAudioControlRequest req)
        {
            bool busAction = req.Action >= SkollaAudioControlAction.StopBus;
            for (int i = 0; i < _pool.Length; ++i)
            {
                var slot = _pool[i];
                bool match = busAction
                    ? (slot.Bus == req.TargetId || req.TargetId == SkollaAudioBus.Master)
                    : (req.TargetId != 0u && slot.VoiceId == req.TargetId);
                if (!match) continue;

                switch (req.Action)
                {
                    case SkollaAudioControlAction.Stop:
                    case SkollaAudioControlAction.StopBus:
                        slot.Player.Stop();
                        slot.VoiceId = 0u;
                        break;
                    case SkollaAudioControlAction.Pause:
                    case SkollaAudioControlAction.PauseBus:
                        slot.Player.StreamPaused = true;
                        break;
                    case SkollaAudioControlAction.Resume:
                    case SkollaAudioControlAction.ResumeBus:
                        slot.Player.StreamPaused = false;
                        break;
                    case SkollaAudioControlAction.SetVolume:
                        slot.BaseVolume = req.Value;
                        slot.Player.VolumeDb = LinearToDbSafe(req.Value);
                        break;
                    case SkollaAudioControlAction.SetPitch:
                        slot.Player.PitchScale = Mathf.Clamp(req.Value, 0.1f, 3f);
                        break;
                }
            }
        }

        private void OnAudioBusVolume(SkollaAudioBusVolumeRequest req)
        {
            int idx = AudioServer.GetBusIndex(BusName(req.Bus));
            if (idx < 0) return;
            AudioServer.SetBusVolumeDb(idx, LinearToDbSafe(Mathf.Clamp(req.Volume, 0f, 2f)));
            AudioServer.SetBusMute(idx, req.Muted);
        }
    }
}
