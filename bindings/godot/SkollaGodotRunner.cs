// SkollaGodotRunner.cs (Godot 4.x C# binding)
//
// Pure generic Skolla host runner for Godot 4 (ZERO game-specific code).
// Boots SkollaHost against `res://game/skolla_scene.txt`, resolves .glb 3D models,
// .wav audio, and RmlUi overlays strictly from C-ABI commands, applies the
// engine-driven Camera3D (native RH Y-up), forwards raw input, and renders an
// optional toggleable (F3) performance stats overlay.

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using Godot;

namespace SkollaEngine
{
    public partial class SkollaGodotRunner : Node3D
    {
        [Export] public string GameDirectory = "res://game";
        [Export] public bool ShowPerformanceStats = true;

        private SkollaHost _host;
        private string _projectRoot;
        private SkollaGodotRenderer _renderer;
        private SkollaGodotUIRenderer _ui;
        private SkollaGodotAudioPlayer _audio;
        private SkollaGodotInputForwarder _input;
        private Camera3D _camera;
        private bool _reloadRequested;

        private readonly Dictionary<string, Mesh[]> _meshCache = new();

        // Optional host performance stats HUD
        private CanvasLayer _statsLayer;
        private PanelContainer _statsPanel;
        private Label _statsLabel;
        private float _fpsAccum;
        private int _fpsFrames;
        private float _fps;
        private float _frameMs;
        private float _renderMs;

        public override void _Ready()
        {
            _camera = GetNodeOrNull<Camera3D>("Camera3D");
            if (_camera == null)
            {
                _camera = new Camera3D { Name = "Camera3D", Current = true };
                AddChild(_camera);
            }

            EnsureDefaultLighting();
            BuildPerfStatsOverlay();

            _renderer = new SkollaGodotRenderer(this);
            _projectRoot = ResolveGameDirectory();

            CreateHost();
        }

        private string ResolveGameDirectory()
        {
            string global = ProjectSettings.GlobalizePath(GameDirectory);
            if (Directory.Exists(global) && File.Exists(Path.Combine(global, "skolla_scene.txt")))
            {
                return global;
            }
            string besideExe = Path.Combine(Path.GetDirectoryName(OS.GetExecutablePath()) ?? "", "game");
            if (Directory.Exists(besideExe))
            {
                return besideExe;
            }
            return global;
        }

        private void EnsureDefaultLighting()
        {
            if (GetNodeOrNull<DirectionalLight3D>("DirectionalLight3D") == null)
            {
                var sun = new DirectionalLight3D
                {
                    Name = "DirectionalLight3D",
                    LightEnergy = 1.25f,
                    ShadowEnabled = true,
                    RotationDegrees = new Vector3(-52f, 32f, 0f),
                };
                AddChild(sun);
            }

            if (GetNodeOrNull<WorldEnvironment>("WorldEnvironment") == null)
            {
                var env = new Godot.Environment
                {
                    BackgroundMode = Godot.Environment.BGMode.Color,
                    BackgroundColor = new Color(0.06f, 0.07f, 0.11f),
                    AmbientLightSource = Godot.Environment.AmbientSource.Color,
                    AmbientLightColor = new Color(0.28f, 0.32f, 0.44f),
                    AmbientLightEnergy = 0.85f,
                    TonemapMode = Godot.Environment.ToneMapper.Aces,
                };
                AddChild(new WorldEnvironment { Name = "WorldEnvironment", Environment = env });
            }
        }

        private void BuildPerfStatsOverlay()
        {
            _statsLayer = new CanvasLayer { Name = "SkollaPerfStatsLayer", Layer = 110 };
            AddChild(_statsLayer);

            _statsPanel = new PanelContainer
            {
                Name = "PerfStatsPanel",
                MouseFilter = Control.MouseFilterEnum.Ignore,
                Visible = ShowPerformanceStats,
            };
            _statsPanel.SetAnchorsPreset(Control.LayoutPreset.BottomLeft);
            _statsPanel.OffsetLeft = 12f;
            _statsPanel.OffsetBottom = -72f; // clear of a bottom HUD strip
            _statsPanel.OffsetTop = -184f;
            _statsPanel.OffsetRight = 350f;

            var style = new StyleBoxFlat
            {
                BgColor = new Color(0.05f, 0.07f, 0.12f, 0.78f),
                ContentMarginLeft = 8f,
                ContentMarginRight = 8f,
                ContentMarginTop = 6f,
                ContentMarginBottom = 6f,
                CornerRadiusTopLeft = 4,
                CornerRadiusTopRight = 4,
                CornerRadiusBottomLeft = 4,
                CornerRadiusBottomRight = 4,
            };
            _statsPanel.AddThemeStyleboxOverride("panel", style);

            _statsLabel = new Label
            {
                MouseFilter = Control.MouseFilterEnum.Ignore,
            };
            _statsLabel.AddThemeFontSizeOverride("font_size", 12);
            _statsLabel.AddThemeColorOverride("font_color", new Color(0.86f, 0.94f, 1f));
            _statsPanel.AddChild(_statsLabel);
            _statsLayer.AddChild(_statsPanel);
        }

        private void CreateHost()
        {
            _ui?.Dispose();
            _audio?.Dispose();
            _host?.Dispose();

            // A new engine knows nothing yet: the forwarder resends the viewport.
            _input = new SkollaGodotInputForwarder();

            _host = new SkollaHost(_projectRoot, compiledMode: false);
            _host.OnAssetRegistered += OnAssetRegistered;
            _host.OnAssetUnregistered += id => _renderer.RemoveVisual(id);
            _host.OnHostAction += OnHostAction;

            _ui = new SkollaGodotUIRenderer(_host, _projectRoot, this);
            _audio = new SkollaGodotAudioPlayer(_host, _projectRoot, this);

            GD.Print($"[SkollaHost] Godot engine created (ABI v{SkollaAbi.Version}), root: {_projectRoot}");
        }

        public override void _ExitTree()
        {
            _ui?.Dispose();
            _audio?.Dispose();
            _host?.Dispose();
            _renderer?.Dispose();
            _meshCache.Clear();
        }

        public override void _Notification(int what)
        {
            if (what == NotificationWMWindowFocusOut || what == NotificationApplicationFocusOut)
            {
                _input?.ReleaseAll();
            }
        }

        public override void _Input(InputEvent @event)
        {
            if (@event is InputEventKey key && key.Pressed && !key.Echo && key.Keycode == Key.F3)
            {
                ShowPerformanceStats = !ShowPerformanceStats;
                if (_statsPanel != null) _statsPanel.Visible = ShowPerformanceStats;
            }
            _input?.OnInputEvent(@event);
        }

        private void OnAssetRegistered(SkollaAsset asset)
        {
            string ext = Path.GetExtension(asset.Name).ToLowerInvariant();
            if (ext != ".glb") return;

            if (!_meshCache.TryGetValue(asset.Name, out Mesh[] meshes))
            {
                string fullPath = Path.IsPathRooted(asset.Name)
                    ? asset.Name
                    : Path.Combine(_projectRoot, asset.Name);
                if (!SkollaGodotAssetLoader.TryLoadGlbMeshes(fullPath, out meshes))
                {
                    GD.PushWarning($"[SkollaHost] failed to load 3D asset '{fullPath}' (id {asset.Id})");
                    return;
                }
                _meshCache[asset.Name] = meshes;
            }
            _renderer.SetVisual(asset.Id, meshes);
        }

        private void OnHostAction(uint action)
        {
            if (action == SkollaHostAction.Quit)
            {
                GetTree().Quit();
            }
            else if (action == SkollaHostAction.Reload)
            {
                _reloadRequested = true;
            }
        }

        public override void _Process(double delta)
        {
            if (_host == null) return;

            if (_reloadRequested)
            {
                _reloadRequested = false;
                CreateHost();
                return;
            }

            float dt = (float)delta;
            List<SkollaInputEvent> events = _input.DrainEvents(GetViewport());
            _host.PushInputs(events);
            _input.Clear();

            _host.Frame(dt);

            if (_host.HasSnapshot)
            {
                ApplyEngineCamera(ref _host.Snapshot.camera);
                long r0 = Stopwatch.GetTimestamp();
                _renderer.Render(ref _host.Snapshot);
                _ui.Render(ref _host.Snapshot);
                long r1 = Stopwatch.GetTimestamp();
                _renderMs = (float)((r1 - r0) * 1000.0 / Stopwatch.Frequency);
            }

            _fpsAccum += dt;
            _fpsFrames++;
            if (_fpsAccum >= 0.4f)
            {
                _fps = _fpsFrames / _fpsAccum;
                _frameMs = (_fpsAccum / _fpsFrames) * 1000f;
                _fpsAccum = 0f;
                _fpsFrames = 0;

                if (ShowPerformanceStats && _statsLabel != null)
                {
                    _statsLabel.Text =
                        $"SKOLLA v{SkollaAbi.Version} (Godot)  [F3 Stats]\n" +
                        $"FPS: {_fps:0.0} ({_frameMs:0.00} ms) | Frame: {_host.FrameIndex}\n" +
                        $"Sim: {_host.LastStepMs:0.00} ms | Poll: {_host.LastPollMs:0.00} ms | Pack: {_renderer.PackMs:0.00} ms\n" +
                        $"Transforms: {_host.TransformCount} | Batches: {_host.BatchCount} | Draws: {_renderer.DrawCalls}\n" +
                        $"UI Draws: {_ui.DrawCount} | Audio: {_audio.ActiveVoices}/{_audio.LoadedClips} | Scale: {_host.Snapshot.sim_time_scale:0.0}x\n" +
                        $"Render Submit: {_renderMs:0.00} ms";
                }
            }
        }

        private void ApplyEngineCamera(ref SkollaCameraState cam)
        {
            if ((cam.flags & SkollaCameraFlags.Active) == 0u || _camera == null) return;

            // Godot is natively Right-Handed Y-up (-Z forward) — zero conversion!
            _camera.Position = new Vector3(cam.px, cam.py, cam.pz);
            _camera.Quaternion = new Quaternion(cam.qx, cam.qy, cam.qz, cam.qw);

            bool ortho = (cam.flags & SkollaCameraFlags.Orthographic) != 0u;
            if (ortho)
            {
                _camera.Projection = Camera3D.ProjectionType.Orthogonal;
                _camera.Size = cam.ortho_size * 2f;
            }
            else
            {
                _camera.Projection = Camera3D.ProjectionType.Perspective;
                _camera.Fov = cam.fov_y_deg;
            }
            _camera.Near = cam.near_plane;
            _camera.Far = cam.far_plane;
        }
    }
}
