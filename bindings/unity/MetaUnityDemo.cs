// MetaUnityDemo.cs
//
// Demo composition root: boots the Meta-Engine against
// StreamingAssets/meta_scene.txt (Interpreted Mode), resolves REGISTER_ASSET
// names into visuals, forwards input, and renders pre-batched snapshots.
// All physics (Jolt) runs inside the engine: Unity only draws the transforms.

using System;
using System.Collections;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using UnityEngine;
using UnityEngine.InputSystem;
using UnityEngine.Networking;

namespace MetaEngine
{
    [RequireComponent(typeof(Camera))]
    public sealed class MetaUnityDemo : MonoBehaviour
    {
        private MetaHost _host;
        private string _projectRoot;
        private MetaInstancedRenderer _renderer;
        private MetaUIRenderer _ui;
        private Camera _camera;

        private float _cameraAngle;
        private const float kCameraRadius = 27f;
        private const float kCameraHeight = 21f;

        private float _fpsAccum;
        private int _fpsFrames;
        private float _fps;

        // Built once per asset name and reused when the simulation restarts.
        private readonly Dictionary<string, (Mesh mesh, Material material)> _visuals =
            new Dictionary<string, (Mesh mesh, Material material)>();
        private readonly List<UnityEngine.Object> _owned = new List<UnityEngine.Object>();

        private IEnumerator Start()
        {
            _camera = GetComponent<Camera>();

            _renderer = new MetaInstancedRenderer();
            _renderer.SetWorldBounds(new Bounds(Vector3.zero, new Vector3(140f, 120f, 140f)));

            _projectRoot = Application.streamingAssetsPath;
            // Android and WebGL serve StreamingAssets from a URL, which the engine
            // cannot open as a file: copy the scene out first.
            if (_projectRoot.Contains("://"))
            {
                string source = _projectRoot;
                _projectRoot = Application.temporaryCachePath;
                foreach (string file in new[] { "meta_scene.txt", "hud.rml" })
                {
                    using var request = UnityWebRequest.Get($"{source}/{file}");
                    yield return request.SendWebRequest();
                    if (request.result == UnityWebRequest.Result.Success)
                    {
                        File.WriteAllBytes(Path.Combine(_projectRoot, file), request.downloadHandler.data);
                    }
                    else
                    {
                        Debug.LogError($"[MetaDemo] cannot load {file}: {request.error}");
                    }
                }
            }

            CreateHost();
        }

        // A new engine reloads meta_scene.txt, so this also restarts the physics.
        private void CreateHost()
        {
            _host = new MetaHost(_projectRoot, compiledMode: false);
            _host.OnAssetRegistered += ResolveAsset;
            _host.OnAssetUnregistered += id => _renderer.RemoveVisual(id);
            _ui?.Dispose();
            _ui = new MetaUIRenderer(_host, _projectRoot);

            Debug.Log($"[MetaDemo] engine created (ABI v{MetaAbi.Version}), project root: {_projectRoot}");
        }

        private void OnDestroy()
        {
            _ui?.Dispose();
            _host?.Dispose();
            _renderer?.Dispose();
            foreach (var obj in _owned)
            {
                Destroy(obj);
            }
        }

        private void ResolveAsset(MetaAsset asset)
        {
            string extension = Path.GetExtension(asset.name).ToLowerInvariant();
            if (extension == ".png" || extension == ".jpg" || extension == ".bmp")
            {
                return; // a UI image, loaded by MetaUIRenderer
            }
            if (!_visuals.TryGetValue(asset.name, out var visual))
            {
                if (!TryCreateVisual(asset.name, out visual))
                {
                    Debug.LogWarning($"[MetaDemo] unknown asset name '{asset.name}' (id {asset.id})");
                    return;
                }
                _visuals.Add(asset.name, visual);
                _owned.Add(visual.material);
            }
            _renderer.SetVisual(asset.id, visual.mesh, visual.material);
        }

        // Asset names are "<kind>" or "<kind> width height depth".
        private bool TryCreateVisual(string name, out (Mesh mesh, Material material) visual)
        {
            string[] parts = name.Split(new[] { ' ', '\t' }, StringSplitOptions.RemoveEmptyEntries);
            switch (parts.Length > 0 ? parts[0] : string.Empty)
            {
                case "cube":
                    visual = (PrimitiveMesh(PrimitiveType.Cube),
                              MakeMaterial(new Color(0.12f, 0.78f, 0.72f), smoothness: 0.35f));
                    return true;
                case "star":
                    visual = (PrimitiveMesh(PrimitiveType.Sphere),
                              MakeMaterial(new Color(1.0f, 0.85f, 0.25f), smoothness: 0.6f,
                                           emission: new Color(1.0f, 0.6f, 0.1f) * 1.6f));
                    return true;
                case "planet":
                    visual = (PrimitiveMesh(PrimitiveType.Sphere),
                              MakeMaterial(new Color(0.35f, 0.45f, 0.95f), smoothness: 0.55f));
                    return true;
                case "floor" when parts.Length == 4:
                    visual = (BoxMesh(parts),
                              MakeMaterial(new Color(0.16f, 0.17f, 0.21f), smoothness: 0.2f));
                    return true;
                case "wall" when parts.Length == 4:
                    visual = (BoxMesh(parts),
                              MakeMaterial(new Color(0.42f, 0.45f, 0.55f), smoothness: 0.3f));
                    return true;
                case "crate":
                    visual = (PrimitiveMesh(PrimitiveType.Cube),
                              MakeMaterial(new Color(0.85f, 0.5f, 0.18f), smoothness: 0.15f));
                    return true;
                case "ball":
                    visual = (PrimitiveMesh(PrimitiveType.Sphere),
                              MakeMaterial(new Color(0.95f, 0.3f, 0.55f), smoothness: 0.7f));
                    return true;
                case "sweeper":
                    visual = (PrimitiveMesh(PrimitiveType.Sphere),
                              MakeMaterial(new Color(0.8f, 0.08f, 0.05f), smoothness: 0.8f,
                                           emission: new Color(0.6f, 0.03f, 0.0f)));
                    return true;
                default:
                    visual = default;
                    return false;
            }
        }

        // Not GameObject.CreatePrimitive: it also adds a collider, and code stripping
        // removes collider classes from players that do not use Unity physics.
        private static Mesh PrimitiveMesh(PrimitiveType type) =>
            Resources.GetBuiltinResource<Mesh>(
                type == PrimitiveType.Sphere ? "New-Sphere.fbx" : "Cube.fbx");

        private Mesh BoxMesh(string[] parts)
        {
            var size = new Vector3(
                float.Parse(parts[1], CultureInfo.InvariantCulture),
                float.Parse(parts[2], CultureInfo.InvariantCulture),
                float.Parse(parts[3], CultureInfo.InvariantCulture));

            Mesh mesh = Instantiate(PrimitiveMesh(PrimitiveType.Cube));
            Vector3[] vertices = mesh.vertices;
            for (int i = 0; i < vertices.Length; ++i)
            {
                vertices[i] = Vector3.Scale(vertices[i], size);
            }
            mesh.vertices = vertices;
            mesh.RecalculateBounds();
            _owned.Add(mesh);
            return mesh;
        }

        private static Material MakeMaterial(Color color, float smoothness, Color? emission = null)
        {
            // A player build only contains the shader variants that some asset uses, so
            // copy a material from Resources. Shader.Find alone works in the editor only.
            var template = Resources.Load<Material>(
                emission.HasValue ? "MetaDemoLitEmissive" : "MetaDemoLit");
            var mat = template != null
                ? new Material(template)
                : new Material(Shader.Find("Universal Render Pipeline/Lit"));
            mat.name = "MetaDemoAsset";
            mat.enableInstancing = true;
            mat.SetColor("_BaseColor", color);
            mat.SetFloat("_Smoothness", smoothness);
            if (emission.HasValue)
            {
                mat.EnableKeyword("_EMISSION");
                mat.SetColor("_EmissionColor", emission.Value);
            }
            return mat;
        }

        private void Update()
        {
            if (_host == null)
            {
                return; // still loading the scene file
            }
            float dt = Time.deltaTime;
            var keyboard = Keyboard.current;
            // Typing an "r" into the UI must not restart.
            if (keyboard != null && keyboard.rKey.wasPressedThisFrame && !_host.IsTextFieldFocused)
            {
                _host.Dispose();
                CreateHost();
            }
            _host.Frame(dt);
            _renderer.Render(ref _host.Snapshot);
            _ui.Upload(ref _host.Snapshot);
            UpdateCamera(dt);

            _fpsAccum += dt;
            _fpsFrames++;
            if (_fpsAccum >= 0.5f)
            {
                _fps = _fpsFrames / _fpsAccum;
                _fpsAccum = 0f;
                _fpsFrames = 0;
            }
        }

        private void UpdateCamera(float dt)
        {
            _cameraAngle += dt * 0.15f;
            var pos = new Vector3(
                Mathf.Cos(_cameraAngle) * kCameraRadius,
                kCameraHeight,
                Mathf.Sin(_cameraAngle) * kCameraRadius);
            _camera.transform.position = pos;
            _camera.transform.LookAt(new Vector3(0f, 4f, 0f));
        }

        private void OnGUI()
        {
            if (_host == null)
            {
                return;
            }

            GUI.Label(new Rect(12f, 12f, 900f, 22f),
                $"META-ENGINE v{MetaAbi.Version} -> Unity host | fps {_fps:0.0} | frame {_host.FrameIndex}");
            GUI.Label(new Rect(12f, 34f, 900f, 22f),
                $"snapshot: {_host.TransformCount} transforms in {_host.BatchCount} pre-grouped batches");
            GUI.Label(new Rect(12f, 56f, 900f, 22f),
                $"instances alive {_host.InstancesAlive} | assets {_host.Assets.Count} | " +
                $"commands {_host.CommandsProcessed} | inputs {_host.InputsForwarded}");
            GUI.Label(new Rect(12f, 78f, 900f, 22f),
                $"Burst parallel RH->LH pack: {_renderer.PackJobMs:0.00} ms | drawn {_renderer.DrawnInstances}");
            GUI.Label(new Rect(12f, 100f, 900f, 22f),
                "W/S or Up/Down: wave amplitude   A/D or Left/Right: wave speed   R: restart physics");
            GUI.Label(new Rect(12f, 122f, 900f, 22f),
                "Jolt physics in the engine: crates & balls are dynamic, the red ball is a kinematic sweeper");

            if (Event.current.type == EventType.Repaint)
            {
                _ui.Draw(Screen.width, Screen.height);
            }
        }
    }
}
