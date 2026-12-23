// MetaUnityDemo.cs
//
// Demo composition root: boots the Meta-Engine against
// StreamingAssets/meta_scene.txt (Interpreted Mode), resolves REGISTER_ASSET
// names into visuals, forwards input, and renders pre-batched snapshots.

using UnityEngine;

namespace MetaEngine
{
    [RequireComponent(typeof(Camera))]
    public sealed class MetaUnityDemo : MonoBehaviour
    {
        private MetaHost _host;
        private MetaInstancedRenderer _renderer;
        private Camera _camera;

        private float _cameraAngle;
        private const float kCameraRadius = 34f;
        private const float kCameraHeight = 20f;

        private float _fpsAccum;
        private int _fpsFrames;
        private float _fps;

        private void Start()
        {
            _camera = GetComponent<Camera>();
            string projectRoot = Application.streamingAssetsPath;

            _renderer = new MetaInstancedRenderer();
            _renderer.SetWorldBounds(new Bounds(Vector3.zero, new Vector3(140f, 120f, 140f)));

            _host = new MetaHost(projectRoot, compiledMode: false);
            _host.OnAssetRegistered += ResolveAsset;
            _host.OnAssetUnregistered += id => _renderer.RemoveVisual(id);

            Debug.Log($"[MetaDemo] engine created (ABI v{MetaAbi.Version}), project root: {projectRoot}");
        }

        private void OnDestroy()
        {
            _host?.Dispose();
            _renderer?.Dispose();
        }

        private void ResolveAsset(MetaAsset asset)
        {
            switch (asset.name)
            {
                case "cube":
                {
                    var mesh = GameObject.CreatePrimitive(PrimitiveType.Cube);
                    var mf = mesh.GetComponent<MeshFilter>();
                    var mat = MakeMaterial(new Color(0.12f, 0.78f, 0.72f), smoothness: 0.35f);
                    Destroy(mesh);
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
                enableInstancing = true,
            };
            mat.SetColor("_BaseColor", color);
            mat.SetFloat("_Smoothness", smoothness);
            return mat;
        }

        private void Update()
        {
            float dt = Time.deltaTime;
            _host.Frame(dt);
            _renderer.Render(ref _host.Snapshot);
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
            _camera.transform.LookAt(new Vector3(0f, 2.5f, 0f));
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
                "W/S or Up/Down: wave amplitude   A/D or Left/Right: wave speed");
        }
    }
}
