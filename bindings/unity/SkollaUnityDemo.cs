// SkollaUnityDemo.cs
//
// Pure generic Skolla host runner for Unity (ZERO game-specific code).
// Boots SkollaHost against StreamingAssets/skolla_scene.txt, resolves .glb 3D
// models, .wav audio, and RmlUi overlays strictly from C-ABI commands, applies
// the engine-driven camera, forwards raw input, and provides an optional
// toggleable (F3) performance stats overlay.

using System;
using System.Collections.Generic;
using System.IO;
using UnityEngine;
using UnityEngine.InputSystem;

namespace SkollaEngine
{
    [RequireComponent(typeof(Camera))]
    public sealed class SkollaUnityDemo : MonoBehaviour
    {
        [Tooltip("Toggle the generic host performance stats overlay (also F3 at runtime).")]
        public bool ShowPerformanceStats = true;

        private SkollaHost _host;
        private string _projectRoot;
        private SkollaInstancedRenderer _renderer;
        private SkollaUIRenderer _ui;
        private SkollaAudioPlayer _audio;
        private Camera _camera;
        private bool _reloadRequested;

        // Cached loaded .glb visuals by URI so reloads reuse GPU meshes/materials.
        private readonly Dictionary<string, SkollaMeshPart[]> _meshCache =
            new Dictionary<string, SkollaMeshPart[]>();
        private readonly List<UnityEngine.Object> _owned = new List<UnityEngine.Object>();

        // Performance stat accumulators (host-side instrumentation only).
        private float _fpsAccum;
        private int _fpsFrames;
        private float _fps;
        private float _frameMs;
        private float _renderMs;
        private GUIStyle _statBoxStyle;
        private GUIStyle _statTextStyle;

        private void Start()
        {
            _camera = GetComponent<Camera>();
            _renderer = new SkollaInstancedRenderer();
            _renderer.SetWorldBounds(new Bounds(Vector3.zero, new Vector3(400f, 300f, 400f)));
            _projectRoot = Application.streamingAssetsPath;
            CreateHost();
        }

        private void CreateHost()
        {
            _ui?.Dispose();
            _audio?.Dispose();
            _host?.Dispose();

            _host = new SkollaHost(_projectRoot, compiledMode: false);
            _host.OnAssetRegistered += OnAssetRegistered;
            _host.OnAssetUnregistered += id => _renderer.RemoveVisual(id);
            _host.OnHostAction += OnHostAction;

            _ui = new SkollaUIRenderer(_host, _projectRoot);
            _audio = new SkollaAudioPlayer(_host, _projectRoot, transform);

            Debug.Log($"[SkollaHost] engine created (ABI v{SkollaAbi.Version}), root: {_projectRoot}");
        }

        private void OnDestroy()
        {
            _ui?.Dispose();
            _audio?.Dispose();
            _host?.Dispose();
            _renderer?.Dispose();
            foreach (var obj in _owned)
            {
                if (obj != null) Destroy(obj);
            }
            _owned.Clear();
            _meshCache.Clear();
        }

        private void OnAssetRegistered(SkollaAsset asset)
        {
            string ext = Path.GetExtension(asset.name).ToLowerInvariant();
            if (ext != ".glb")
            {
                return; // .png/.jpg handled by SkollaUIRenderer; .wav handled by SkollaAudioPlayer
            }

            if (!_meshCache.TryGetValue(asset.name, out SkollaMeshPart[] parts))
            {
                string fullPath = Path.IsPathRooted(asset.name)
                    ? asset.name
                    : Path.Combine(_projectRoot, asset.name);
                if (!SkollaGlbLoader.TryLoad(fullPath, _owned, out parts))
                {
                    Debug.LogWarning($"[SkollaHost] failed to load 3D asset '{fullPath}' (id {asset.id})");
                    return;
                }
                _meshCache[asset.name] = parts;
            }
            _renderer.SetVisual(asset.id, parts);
        }

        private void OnHostAction(uint action)
        {
            if (action == SkollaHostAction.Quit)
            {
#if UNITY_EDITOR
                UnityEditor.EditorApplication.isPlaying = false;
#else
                Application.Quit();
#endif
            }
            else if (action == SkollaHostAction.Reload)
            {
                _reloadRequested = true;
            }
        }

        private void Update()
        {
            if (_host == null) return;

            var kb = Keyboard.current;
            if (kb != null && kb.f3Key.wasPressedThisFrame)
            {
                ShowPerformanceStats = !ShowPerformanceStats;
            }

            if (_reloadRequested)
            {
                _reloadRequested = false;
                CreateHost();
                return;
            }

            float dt = Time.unscaledDeltaTime;
            _host.Frame(dt);

            if (_host.HasSnapshot)
            {
                ApplyEngineCamera(ref _host.Snapshot.camera);
                long r0 = System.Diagnostics.Stopwatch.GetTimestamp();
                _renderer.Render(ref _host.Snapshot);
                _ui.Upload(ref _host.Snapshot);
                long r1 = System.Diagnostics.Stopwatch.GetTimestamp();
                _renderMs = (float)((r1 - r0) * 1000.0 / System.Diagnostics.Stopwatch.Frequency);
            }

            _fpsAccum += dt;
            _fpsFrames++;
            if (_fpsAccum >= 0.4f)
            {
                _fps = _fpsFrames / _fpsAccum;
                _frameMs = (_fpsAccum / _fpsFrames) * 1000f;
                _fpsAccum = 0f;
                _fpsFrames = 0;
            }
        }

        private void ApplyEngineCamera(ref SkollaCameraState cam)
        {
            if ((cam.flags & SkollaCameraFlags.Active) == 0u || _camera == null)
            {
                return;
            }
            // Canonical RH Y-up (-Z forward) -> Unity LH Y-up (+Z forward):
            // mirror Z on position and (-x, -y, z, w) on quaternion.
            _camera.transform.SetPositionAndRotation(
                new Vector3(cam.px, cam.py, -cam.pz),
                new Quaternion(-cam.qx, -cam.qy, cam.qz, cam.qw));

            bool ortho = (cam.flags & SkollaCameraFlags.Orthographic) != 0u;
            _camera.orthographic = ortho;
            if (ortho)
            {
                _camera.orthographicSize = cam.ortho_size;
            }
            else
            {
                _camera.fieldOfView = cam.fov_y_deg;
            }
            _camera.nearClipPlane = cam.near_plane;
            _camera.farClipPlane = cam.far_plane;
        }

        private void OnGUI()
        {
            if (_host == null) return;

            if (Event.current.type == EventType.Repaint)
            {
                _ui.Draw(Screen.width, Screen.height);
            }

            if (ShowPerformanceStats)
            {
                DrawPerfStats();
            }
        }

        private void DrawPerfStats()
        {
            if (_statBoxStyle == null)
            {
                _statBoxStyle = new GUIStyle(GUI.skin.box);
                _statTextStyle = new GUIStyle(GUI.skin.label)
                {
                    fontSize = 12,
                    normal = { textColor = new Color(0.86f, 0.94f, 1f) }
                };
            }

            const float w = 315f, h = 112f;
            float x = 12f, y = Screen.height - h - 72f; // clear of a bottom HUD strip
            GUI.Box(new Rect(x, y, w, h), GUIContent.none, _statBoxStyle);
            GUI.Label(new Rect(x + 8, y + 6, w - 16, 18),
                $"SKOLLA v{SkollaAbi.Version} (Unity)  [F3 Stats]", _statTextStyle);
            GUI.Label(new Rect(x + 8, y + 24, w - 16, 18),
                $"FPS: {_fps:0.0} ({_frameMs:0.00} ms) | Frame: {_host.FrameIndex}", _statTextStyle);
            GUI.Label(new Rect(x + 8, y + 42, w - 16, 18),
                $"Sim: {_host.LastStepMs:0.00} ms | Poll: {_host.LastPollMs:0.00} ms | Pack: {_renderer.PackJobMs:0.00} ms", _statTextStyle);
            GUI.Label(new Rect(x + 8, y + 60, w - 16, 18),
                $"Transforms: {_host.TransformCount} | Batches: {_host.BatchCount} | Draws: {_renderer.DrawCalls}", _statTextStyle);
            GUI.Label(new Rect(x + 8, y + 78, w - 16, 18),
                $"UI Draws: {_ui.DrawCount} | Audio Voices: {_audio.ActiveVoices}/{_audio.LoadedClips}", _statTextStyle);
            GUI.Label(new Rect(x + 8, y + 94, w - 16, 18),
                $"Render Submit: {_renderMs:0.00} ms | Scale: {_host.Snapshot.sim_time_scale:0.0}x", _statTextStyle);
        }
    }
}
