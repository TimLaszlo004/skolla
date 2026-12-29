// SkollaUIRenderer.cs
//
// Draws the engine's UI overlay (RmlUi geometry in the frame snapshot) with one
// mesh: a submesh and a scissor rectangle per draw command. SkollaUIVertex maps
// onto Unity vertex attributes as is, so vertices and indices are uploaded
// straight from engine memory.

using System;
using System.Collections.Generic;
using System.IO;
using Unity.Collections;
using Unity.Collections.LowLevel.Unsafe;
using UnityEngine;
using UnityEngine.Rendering;

namespace SkollaEngine
{
    public sealed class SkollaUIRenderer : IDisposable
    {
        private static readonly int s_mainTex = Shader.PropertyToID("_MainTex");
        private static readonly int s_toLinear = Shader.PropertyToID("_ToLinear");

        private static readonly VertexAttributeDescriptor[] s_layout =
        {
            new VertexAttributeDescriptor(VertexAttribute.Position, VertexAttributeFormat.Float32, 2),
            new VertexAttributeDescriptor(VertexAttribute.Color, VertexAttributeFormat.UNorm8, 4),
            new VertexAttributeDescriptor(VertexAttribute.TexCoord0, VertexAttributeFormat.Float32, 2),
        };

        private const MeshUpdateFlags kNoChecks = MeshUpdateFlags.DontValidateIndices |
            MeshUpdateFlags.DontRecalculateBounds | MeshUpdateFlags.DontNotifyMeshUsers;

        private readonly SkollaHost _host;
        private readonly string _projectRoot;
        private readonly Material _material;
        private readonly Mesh _mesh;
        private readonly CommandBuffer _commands = new CommandBuffer { name = "SkollaUI" };
        private readonly MaterialPropertyBlock _properties = new MaterialPropertyBlock();
        private readonly Dictionary<uint, Texture2D> _textures = new Dictionary<uint, Texture2D>();
        private readonly List<SkollaUIDrawCommand> _draws = new List<SkollaUIDrawCommand>();
        private readonly List<SubMeshDescriptor> _subMeshes = new List<SubMeshDescriptor>();

        public int DrawCount => _draws.Count;

        /// <summary>
        /// Overrides the guess whether the Draw() target wants linear colours,
        /// for targets that encode to sRGB without Unity reporting it.
        /// </summary>
        public bool? TargetIsLinear { get; set; }

        /// <summary>Create before the host's first Frame() so no texture is missed.</summary>
        public SkollaUIRenderer(SkollaHost host, string projectRoot)
        {
            _host = host;
            _projectRoot = projectRoot;
            var shader = Resources.Load<Shader>("SkollaUI");
            if (shader == null)
            {
                Debug.LogError("SkollaUIRenderer: Resources/SkollaUI.shader is missing");
            }
            _material = new Material(shader != null ? shader : Shader.Find("Sprites/Default"));
            _mesh = new Mesh { name = "SkollaUI" };
            _mesh.MarkDynamic();
            _mesh.bounds = new Bounds(Vector3.zero, Vector3.one * 1e6f);

            host.OnUITextureCreated += CreateTexture;
            host.OnUITextureReleased += ReleaseTexture;
            host.OnAssetRegistered += LoadImage;
            host.OnAssetUnregistered += ReleaseTexture;
        }

        public void Dispose()
        {
            _host.OnUITextureCreated -= CreateTexture;
            _host.OnUITextureReleased -= ReleaseTexture;
            _host.OnAssetRegistered -= LoadImage;
            _host.OnAssetUnregistered -= ReleaseTexture;
            foreach (var texture in _textures.Values)
            {
                UnityEngine.Object.Destroy(texture);
            }
            _textures.Clear();
            UnityEngine.Object.Destroy(_mesh);
            UnityEngine.Object.Destroy(_material);
            _commands.Release();
        }

        /// <summary>Copies the snapshot's UI geometry. Call after the host's Frame().</summary>
        public unsafe void Upload(ref SkollaFrameSnapshot snapshot)
        {
            _draws.Clear();
            int vertexCount = (int)snapshot.ui_vertex_count;
            int indexCount = (int)snapshot.ui_index_count;
            if (vertexCount == 0 || indexCount == 0)
            {
                return;
            }
            var vertices = NativeArrayUnsafeUtility.ConvertExistingDataToNativeArray<SkollaUIVertex>(
                snapshot.ui_vertices, vertexCount, Allocator.None);
            var indices = NativeArrayUnsafeUtility.ConvertExistingDataToNativeArray<uint>(
                snapshot.ui_indices, indexCount, Allocator.None);
#if ENABLE_UNITY_COLLECTIONS_CHECKS
            var safety = AtomicSafetyHandle.Create();
            NativeArrayUnsafeUtility.SetAtomicSafetyHandle(ref vertices, safety);
            NativeArrayUnsafeUtility.SetAtomicSafetyHandle(ref indices, safety);
#endif
            _mesh.SetVertexBufferParams(vertexCount, s_layout);
            _mesh.SetVertexBufferData(vertices, 0, 0, vertexCount, 0, kNoChecks);
            _mesh.SetIndexBufferParams(indexCount, IndexFormat.UInt32);
            _mesh.SetIndexBufferData(indices, 0, 0, indexCount, kNoChecks);
#if ENABLE_UNITY_COLLECTIONS_CHECKS
            AtomicSafetyHandle.Release(safety);
#endif
            _subMeshes.Clear();
            int count = (int)snapshot.ui_command_count;
            for (int i = 0; i < count; ++i)
            {
                SkollaUIDrawCommand draw = snapshot.ui_commands[i];
                _subMeshes.Add(new SubMeshDescriptor((int)draw.index_offset, (int)draw.index_count));
                _draws.Add(draw);
            }
            // Not subMeshCount/SetSubMesh: those recalculate bounds, which needs
            // 3D positions.
            _mesh.SetSubMeshes(_subMeshes, 0, count, kNoChecks);
        }

        /// <summary>
        /// Draws over the current render target (call from OnGUI's Repaint), or
        /// into `target` of the given size.
        /// </summary>
        public void Draw(int width, int height, RenderTexture target = null)
        {
            if (_draws.Count == 0)
            {
                return;
            }
            // UI colours are sRGB. Convert only when what is written gets encoded
            // again. Desktop OnGUI writes sRGB as is; the WebGL player renders
            // linear and encodes on present, which no API reports.
            bool encodes = TargetIsLinear ?? (target != null
                ? target.sRGB
                : GL.sRGBWrite || Display.main.requiresSrgbBlitToBackbuffer ||
                  Application.platform == RuntimePlatform.WebGLPlayer);
            _material.SetFloat(s_toLinear,
                QualitySettings.activeColorSpace == ColorSpace.Linear && encodes ? 1f : 0f);
            _commands.Clear();
            if (target != null)
            {
                _commands.SetRenderTarget(target);
            }
            // Snapshot coordinates are pixels with a top-left origin.
            _commands.SetViewProjectionMatrices(Matrix4x4.identity,
                Matrix4x4.Ortho(0f, width, height, 0f, -1f, 1f));
            for (int i = 0; i < _draws.Count; ++i)
            {
                SkollaUIDrawCommand draw = _draws[i];
                Texture texture = Texture2D.whiteTexture;
                if (draw.texture_id != 0 && _textures.TryGetValue(draw.texture_id, out Texture2D found))
                {
                    texture = found;
                }
                _properties.SetTexture(s_mainTex, texture);
                if (draw.scissor_w >= 0)
                {
                    // Unity's scissor origin is bottom-left.
                    _commands.EnableScissorRect(new Rect(draw.scissor_x,
                        height - (draw.scissor_y + draw.scissor_h), draw.scissor_w, draw.scissor_h));
                }
                else
                {
                    _commands.DisableScissorRect();
                }
                _commands.DrawMesh(_mesh, Matrix4x4.identity, _material, i, 0, _properties);
            }
            _commands.DisableScissorRect();
            Graphics.ExecuteCommandBuffer(_commands);
        }

        private void CreateTexture(SkollaUITexture source)
        {
            // Engine rows are top to bottom and UV v=0 is the top row, which is
            // exactly Unity's raw layout. Sampled raw (linear: true): the shader
            // does any colour conversion. Point sampling keeps the bitmap font crisp.
            var texture = new Texture2D(source.width, source.height, TextureFormat.RGBA32, false, true)
            {
                filterMode = FilterMode.Point,
                wrapMode = TextureWrapMode.Clamp,
            };
            texture.LoadRawTextureData(source.rgba);
            texture.Apply(false, true);
            SetTexture(source.id, texture);
        }

        private void LoadImage(SkollaAsset asset)
        {
            string extension = Path.GetExtension(asset.name).ToLowerInvariant();
            if (extension != ".png" && extension != ".bmp" && extension != ".jpg")
            {
                return; // a mesh or other asset
            }
            string path = Path.IsPathRooted(asset.name) ? asset.name : Path.Combine(_projectRoot, asset.name);
            var decoded = new Texture2D(2, 2, TextureFormat.RGBA32, false, false);
            if (!File.Exists(path) || !ImageConversion.LoadImage(decoded, File.ReadAllBytes(path)))
            {
                Debug.LogWarning($"SkollaUIRenderer: cannot load UI image '{path}'");
                UnityEngine.Object.Destroy(decoded);
                return;
            }
            // Unity decodes bottom row first with straight alpha; the engine
            // expects top row first and premultiplied.
            Color32[] pixels = decoded.GetPixels32();
            var flipped = new Color32[pixels.Length];
            int width = decoded.width, height = decoded.height;
            for (int y = 0; y < height; ++y)
            {
                for (int x = 0; x < width; ++x)
                {
                    Color32 p = pixels[(height - 1 - y) * width + x];
                    flipped[y * width + x] = new Color32((byte)(p.r * p.a / 255),
                        (byte)(p.g * p.a / 255), (byte)(p.b * p.a / 255), p.a);
                }
            }
            UnityEngine.Object.Destroy(decoded);
            var texture = new Texture2D(width, height, TextureFormat.RGBA32, false, true)
            {
                wrapMode = TextureWrapMode.Clamp,
            };
            texture.SetPixels32(flipped);
            texture.Apply(false, true);
            SetTexture(asset.id, texture);
        }

        private void SetTexture(uint id, Texture2D texture)
        {
            ReleaseTexture(id);
            _textures[id] = texture;
        }

        private void ReleaseTexture(uint id)
        {
            if (_textures.TryGetValue(id, out Texture2D texture))
            {
                UnityEngine.Object.Destroy(texture);
                _textures.Remove(id);
            }
        }
    }
}
