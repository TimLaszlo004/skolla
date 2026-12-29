// SkollaAudioPlayer.cs
//
// Generic audio host binding for Skolla audio commands (AUDIO_PLAY,
// AUDIO_CONTROL, AUDIO_BUS_VOLUME). Decodes .wav assets registered via
// SKOLLA_CMD_REGISTER_ASSET directly into AudioClips and mixes Master / Music /
// SFX / UI buses across a pooled AudioSource bank.

using System;
using System.Collections.Generic;
using System.IO;
using UnityEngine;

namespace SkollaEngine
{
    public sealed class SkollaAudioPlayer : IDisposable
    {
        private const int kVoicePoolSize = 32;
        private const int kBusCount = 4;

        private sealed class VoiceSlot
        {
            public AudioSource Source;
            public uint VoiceId;
            public uint Bus;
            public float BaseVolume = 1f;
        }

        private readonly SkollaHost _host;
        private readonly string _projectRoot;
        private readonly GameObject _root;
        private readonly VoiceSlot[] _pool = new VoiceSlot[kVoicePoolSize];
        private readonly Dictionary<uint, AudioClip> _clips = new Dictionary<uint, AudioClip>();
        private readonly float[] _busVolumes = { 1f, 1f, 1f, 1f };
        private readonly bool[] _busMuted = new bool[kBusCount];
        private int _oneShotCursor;

        public int LoadedClips => _clips.Count;
        public int ActiveVoices
        {
            get
            {
                int n = 0;
                for (int i = 0; i < _pool.Length; ++i)
                {
                    if (_pool[i].Source != null && _pool[i].Source.isPlaying) n++;
                }
                return n;
            }
        }

        public SkollaAudioPlayer(SkollaHost host, string projectRoot, Transform parent = null)
        {
            _host = host;
            _projectRoot = projectRoot;
            _root = new GameObject("SkollaAudioPool");
            if (parent != null) _root.transform.SetParent(parent, false);

            for (int i = 0; i < kVoicePoolSize; ++i)
            {
                var src = _root.AddComponent<AudioSource>();
                src.playOnAwake = false;
                src.spatialBlend = 0f;
                _pool[i] = new VoiceSlot { Source = src };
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

            foreach (var clip in _clips.Values)
            {
                UnityEngine.Object.Destroy(clip);
            }
            _clips.Clear();
            if (_root != null)
            {
                UnityEngine.Object.Destroy(_root);
            }
        }

        private void OnAssetRegistered(SkollaAsset asset)
        {
            string ext = Path.GetExtension(asset.name).ToLowerInvariant();
            if (ext != ".wav")
            {
                return;
            }
            string path = Path.IsPathRooted(asset.name)
                ? asset.name
                : Path.Combine(_projectRoot, asset.name);
            if (!TryLoadWav(path, asset.name, out AudioClip clip))
            {
                Debug.LogWarning($"SkollaAudioPlayer: cannot load WAV '{path}'");
                return;
            }
            if (_clips.TryGetValue(asset.id, out AudioClip prev))
            {
                UnityEngine.Object.Destroy(prev);
            }
            _clips[asset.id] = clip;
        }

        private void OnAssetUnregistered(uint assetId)
        {
            if (_clips.TryGetValue(assetId, out AudioClip clip))
            {
                UnityEngine.Object.Destroy(clip);
                _clips.Remove(assetId);
            }
        }

        private float EffectiveBusGain(uint bus)
        {
            if (_busMuted[SkollaAudioBus.Master]) return 0f;
            int b = (int)Math.Min(bus, (uint)(kBusCount - 1));
            if (_busMuted[b]) return 0f;
            float master = _busVolumes[SkollaAudioBus.Master];
            return b == (int)SkollaAudioBus.Master ? master : master * _busVolumes[b];
        }

        private void RefreshAllVolumes()
        {
            for (int i = 0; i < _pool.Length; ++i)
            {
                var slot = _pool[i];
                if (slot.Source != null && slot.Source.clip != null)
                {
                    slot.Source.volume = Mathf.Clamp01(slot.BaseVolume * EffectiveBusGain(slot.Bus));
                }
            }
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
            // Prefer an idle slot (never steal an addressable looping voice for a one-shot)
            for (int attempt = 0; attempt < _pool.Length; ++attempt)
            {
                int idx = (_oneShotCursor + attempt) % _pool.Length;
                if (!_pool[idx].Source.isPlaying && _pool[idx].VoiceId == 0u)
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
            if (!_clips.TryGetValue(req.AssetId, out AudioClip clip))
            {
                return;
            }
            VoiceSlot slot = AcquireSlot(req.VoiceId);
            slot.VoiceId = req.VoiceId;
            slot.Bus = req.Bus;
            slot.BaseVolume = req.Volume;

            var src = slot.Source;
            src.Stop();
            src.clip = clip;
            src.loop = (req.Flags & SkollaAudioPlayFlags.Loop) != 0u;
            src.pitch = Mathf.Clamp(req.Pitch, 0.1f, 3f);
            src.volume = Mathf.Clamp01(req.Volume * EffectiveBusGain(req.Bus));
            src.Play();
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
                        slot.Source.Stop();
                        slot.VoiceId = 0u;
                        break;
                    case SkollaAudioControlAction.Pause:
                    case SkollaAudioControlAction.PauseBus:
                        slot.Source.Pause();
                        break;
                    case SkollaAudioControlAction.Resume:
                    case SkollaAudioControlAction.ResumeBus:
                        slot.Source.UnPause();
                        break;
                    case SkollaAudioControlAction.SetVolume:
                        slot.BaseVolume = req.Value;
                        slot.Source.volume = Mathf.Clamp01(slot.BaseVolume * EffectiveBusGain(slot.Bus));
                        break;
                    case SkollaAudioControlAction.SetPitch:
                        slot.Source.pitch = Mathf.Clamp(req.Value, 0.1f, 3f);
                        break;
                }
            }
        }

        private void OnAudioBusVolume(SkollaAudioBusVolumeRequest req)
        {
            if (req.Bus >= kBusCount) return;
            _busVolumes[req.Bus] = Mathf.Clamp(req.Volume, 0f, 2f);
            _busMuted[req.Bus] = req.Muted;
            RefreshAllVolumes();
        }

        private static bool TryLoadWav(string path, string clipName, out AudioClip clip)
        {
            clip = null;
            if (!File.Exists(path)) return false;
            byte[] data = File.ReadAllBytes(path);
            if (data.Length < 44) return false;
            if (data[0] != 'R' || data[1] != 'I' || data[2] != 'F' || data[3] != 'F' ||
                data[8] != 'W' || data[9] != 'A' || data[10] != 'V' || data[11] != 'E')
            {
                return false;
            }

            int channels = 0, sampleRate = 0, bitsPerSample = 0;
            int dataOffset = -1, dataSize = 0;
            int pos = 12;
            while (pos + 8 <= data.Length)
            {
                uint chunkId = BitConverter.ToUInt32(data, pos);
                int chunkSize = BitConverter.ToInt32(data, pos + 4);
                pos += 8;
                if (chunkSize < 0 || pos + chunkSize > data.Length) break;
                if (chunkId == 0x20746D66u && chunkSize >= 16) // "fmt "
                {
                    int audioFmt = BitConverter.ToUInt16(data, pos);
                    if (audioFmt != 1) return false; // PCM only
                    channels = BitConverter.ToUInt16(data, pos + 2);
                    sampleRate = BitConverter.ToInt32(data, pos + 4);
                    bitsPerSample = BitConverter.ToUInt16(data, pos + 14);
                }
                else if (chunkId == 0x61746164u) // "data"
                {
                    dataOffset = pos;
                    dataSize = chunkSize;
                }
                pos += chunkSize + (chunkSize & 1);
            }

            if (dataOffset < 0 || channels <= 0 || sampleRate <= 0 ||
                (bitsPerSample != 8 && bitsPerSample != 16))
            {
                return false;
            }

            int bytesPerSample = bitsPerSample / 8;
            int sampleCount = dataSize / bytesPerSample;
            int frames = sampleCount / channels;
            if (frames <= 0) return false;

            float[] samples = new float[sampleCount];
            if (bitsPerSample == 16)
            {
                for (int i = 0; i < sampleCount; ++i)
                {
                    short s = BitConverter.ToInt16(data, dataOffset + i * 2);
                    samples[i] = s / 32768f;
                }
            }
            else
            {
                for (int i = 0; i < sampleCount; ++i)
                {
                    samples[i] = (data[dataOffset + i] - 128) / 128f;
                }
            }

            clip = AudioClip.Create(clipName, frames, channels, sampleRate, stream: false);
            clip.SetData(samples, 0);
            return true;
        }
    }
}
