// MetaUnityDemo.cs
//
// The demo composition root: boots the Meta-Engine against
// StreamingAssets/meta_scene.txt (Interpreted Mode), resolves the engine's
// REGISTER_ASSET names into visuals, runs the per-frame host loop, and
// draws the HUD. The camera is a HOST concern (the engine is headless and
// only ships transforms).
//
// Scene: a 40x40 wave-grid of instanced cubes (1600 transforms in ONE
// snapshot per frame), plus a star->planet->moon hierarchy chain composed
// inside the engine. WASD / arrow keys flow through
// meta_engine_push_input into the engine's lock-free queue and change the
// wave parameters engine-side.

using UnityEngine;

namespace MetaEngine
{
    [RequireComponent(typeof(Camera))]
    public sealed class MetaUnityDemo : MonoBehaviour
    {
        private MetaHost _host;
        private MetaInstancedRenderer _renderer;

        // Host-side camera framing (auto-orbit around the engine content).
        private float _cameraAngle;
        private const float kCameraRadius = 34f;
        private const float kCameraHeight = 20f;

        // HUD stats.
        private float _fpsAccum;
        private int _fpsFrames;
        private float _fps;

        private void Start()
        {
            // The engine's project root: contains meta_scene.txt (loaded at
            // meta_engine_create; entities + assets + REGISTER commands all
            // originate from that file - this host stays fully generic).
            string projectRoot = Application.streamingAssetsPath;

            _host = new MetaHost(projectRoot, compiledMode: false);
            _host.OnAssetRegistered += ResolveAsset;

            _renderer = new MetaInstancedRenderer();
            _renderer.SetWorldBounds(new Bounds(Vector3.zero, new Vector3(140f, 120f, 140f)));

            Debug.Log($"[MetaDemo] engine created, project root: {projectRoot}");
        }

        private void OnDestroy()
        {
            _host?.Dispose();
            _renderer?.Dispose();
        }

        /// <summary>
        /// Resolves a REGISTER_ASSET name to a visual. A production host
        /// would kick an async .glb load (glTFast) here and never block the
        /// engine (plan rule 4.5); the demo resolves runtime primitives.
        /// </summary>
        private void ResolveAsset(MetaAsset asset)
        {
            switch (asset.name)
            {
                case "cube":
                {
                    var mesh = GameObject.CreatePrimitive(PrimitiveType.Cube);
                    var mf = mesh.GetComponent<MeshFilter>();
                    var mat = MakeMaterial(new Color(0.12f, 0.78f, 0.72f), smoothness: 0.35f);
                    Destroy(mesh); // only the mesh asset is kept
                    _renderer.SetVisual(asset.id, mf.sharedMesh, mat);
                    break;
                }
                case "star":
                {
                    var mesh = GameObject.CreatePrimitive(PrimitiveType.Sphere);
                    var mf = mesh.GetComponent<MeshFilter>();
                    var mat = MakeMaterial(new Color(1.0f, 0.85f, 0.25f), smoothness: 0.6f);
                    mat.EnableKeyword("_EMISSION");
                    mat.SetColor("_EmissionColor", new Color(1.0f, 0.6f, 0.1f) * 1.6f);
                    Destroy(mesh);
                    _renderer.SetVisual(asset.id, mf.sharedMesh, mat);
                    break;
                }
                case "planet":
                {
                    var mesh = GameObject.CreatePrimitive(PrimitiveType.Sphere);
                    var mf = mesh.GetComponent<MeshFilter>();
                    var mat = MakeMaterial(new Color(0.35f, 0.45f, 0.95f), smoothness: 0.55f);
                    Destroy(mesh);
                    _renderer.SetVisual(asset.id, mf.sharedMesh, mat);
                    break;
                }
                default:
                    Debug.LogWarning($"[MetaDemo] unknown asset name '{asset.name}' (id {asset.id})");
                    break;
            }
        }

        private static Material MakeMaterial(Color color, float smoothness)
        {
            var shader = Shader.Find("Universal Render Pipeline/Lit");
            var mat = new Material(shader)
            {
                name = "MetaDemoAsset",
                // Required by Graphics.RenderMeshInstanced.
                enableInstancing = true,
            };
            mat.SetColor("_BaseColor", color);
            mat.SetFloat("_Smoothness", smoothness);
            return mat;
        }

        private void Update()
        {
            float dt = Time.deltaTime;

            // The one-way loop: input in, simulation step, snapshot out,
            // command queue drained. One batch each way, per frame.
            _host.Frame(dt);

            // Rasterize the flat transform array with the Burst pack job.
            _renderer.Render(ref _host.Snapshot);

            UpdateCamera(dt);

            // FPS accumulator for the HUD.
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
            // The engine never sees the camera: rendering viewpoint is a
            // host-only concern (this is the whole point of the split).
            _cameraAngle += dt * 0.15f;
            var cam = GetComponent<Camera>();
            var pos = new Vector3(
                Mathf.Cos(_cameraAngle) * kCameraRadius,
                kCameraHeight,
                Mathf.Sin(_cameraAngle) * kCameraRadius);
            cam.transform.position = pos;
            cam.transform.LookAt(new Vector3(0f, 2.5f, 0f));
        }

        private void OnGUI()
        {
            if (_host == null)
            {
                return;
            }

            GUI.Label(new Rect(12f, 12f, 900f, 22f),
                $"META-ENGINE -> Unity host | fps {_fps:0.0} | dt {Time.deltaTime * 1000f:0.0} ms");
            GUI.Label(new Rect(12f, 34f, 900f, 22f),
                $"snapshot: {_host.TransformCount} transforms / frame (one flat array, no per-entity FFI)");
            GUI.Label(new Rect(12f, 56f, 900f, 22f),
                $"instances alive {_host.InstancesAlive} | assets {_host.Assets.Count} | " +
                $"commands processed {_host.CommandsProcessed} | inputs forwarded {_host.InputsForwarded}");
            GUI.Label(new Rect(12f, 78f, 900f, 22f),
                $"Burst TRS->mat4 pack: {_renderer.PackJobMs:0.00} ms | drawn {_renderer.DrawnInstances}");
            GUI.Label(new Rect(12f, 100f, 900f, 22f),
                "W/S or Up/Down: wave amplitude   A/D or Left/Right: wave speed (input -> engine lock-free queue)");
        }
    }
}
