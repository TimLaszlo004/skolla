// SkollaGodotUIRenderer.cs (Godot 4.x C# binding)
//
// Renders RmlUi's screen-space geometry (ui_vertices, ui_indices, ui_commands)
// inside a top-level CanvasLayer using RenderingServer child CanvasItems so
// every draw command gets exact pixel scissor clipping, premultiplied alpha
// blending, and crisp nearest-filtered bitmap font atlas sampling.

using System;
using System.Collections.Generic;
using System.IO;
using Godot;

namespace SkollaEngine
{
    public sealed class SkollaGodotUIRenderer : IDisposable
    {
        private readonly SkollaHost _host;
        private readonly string _projectRoot;
        private readonly CanvasLayer _layer;
        private readonly Control _root;
        private readonly CanvasItemMaterial _premulMat;
        private readonly Dictionary<uint, ImageTexture> _textures = new();
        private readonly HashSet<uint> _pointFiltered = new();
        private readonly List<Rid> _drawItems = new();

        public int DrawCount { get; private set; }

        public SkollaGodotUIRenderer(SkollaHost host, string projectRoot, Node parent)
        {
            _host = host;
            _projectRoot = projectRoot;

            _layer = new CanvasLayer { Name = "SkollaUILayer", Layer = 100 };
            parent.AddChild(_layer);

            _root = new Control
            {
                Name = "SkollaUIRoot",
                MouseFilter = Control.MouseFilterEnum.Ignore,
            };
            _root.SetAnchorsPreset(Control.LayoutPreset.FullRect);
            _layer.AddChild(_root);

            // Built-in premultiplied blending; Godot already multiplies the
            // vertex colour by the texture once.
            _premulMat = new CanvasItemMaterial
            {
                BlendMode = CanvasItemMaterial.BlendModeEnum.PremultAlpha,
                LightMode = CanvasItemMaterial.LightModeEnum.Unshaded,
            };

            _host.OnUITextureCreated += OnUITextureCreated;
            _host.OnUITextureReleased += OnUITextureReleased;
            _host.OnAssetRegistered += OnAssetRegistered;
            _host.OnAssetUnregistered += OnUITextureReleased;
        }

        public void Dispose()
        {
            _host.OnUITextureCreated -= OnUITextureCreated;
            _host.OnUITextureReleased -= OnUITextureReleased;
            _host.OnAssetRegistered -= OnAssetRegistered;
            _host.OnAssetUnregistered -= OnUITextureReleased;

            foreach (Rid item in _drawItems)
            {
                RenderingServer.FreeRid(item);
            }
            _drawItems.Clear();
            _textures.Clear();
            _pointFiltered.Clear();

            if (GodotObject.IsInstanceValid(_layer))
            {
                _layer.QueueFree();
            }
        }

        private Rid AcquireDrawItem(int index)
        {
            while (_drawItems.Count <= index)
            {
                Rid rid = RenderingServer.CanvasItemCreate();
                RenderingServer.CanvasItemSetParent(rid, _root.GetCanvasItem());
                RenderingServer.CanvasItemSetMaterial(rid, _premulMat.GetRid());
                _drawItems.Add(rid);
            }
            return _drawItems[index];
        }

        public unsafe void Render(ref SkollaFrameSnapshot snapshot)
        {
            int cmdCount = (snapshot.ui_vertices != null && snapshot.ui_indices != null &&
                            snapshot.ui_commands != null)
                ? (int)snapshot.ui_command_count
                : 0;
            DrawCount = cmdCount;

            if (cmdCount == 0 || snapshot.ui_vertex_count == 0 || snapshot.ui_index_count == 0)
            {
                for (int i = 0; i < _drawItems.Count; ++i)
                {
                    RenderingServer.CanvasItemClear(_drawItems[i]);
                }
                return;
            }

            int vCount = (int)snapshot.ui_vertex_count;
            var points = new Vector2[vCount];
            var colors = new Color[vCount];
            var uvs = new Vector2[vCount];
            for (int i = 0; i < vCount; ++i)
            {
                SkollaUIVertex v = snapshot.ui_vertices[i];
                points[i] = new Vector2(v.x, v.y);
                colors[i] = new Color(
                    (v.rgba & 0xFFu) / 255f,
                    ((v.rgba >> 8) & 0xFFu) / 255f,
                    ((v.rgba >> 16) & 0xFFu) / 255f,
                    ((v.rgba >> 24) & 0xFFu) / 255f);
                uvs[i] = new Vector2(v.u, v.v);
            }

            for (int c = 0; c < cmdCount; ++c)
            {
                SkollaUIDrawCommand cmd = snapshot.ui_commands[c];
                Rid item = AcquireDrawItem(c);
                RenderingServer.CanvasItemClear(item);
                RenderingServer.CanvasItemSetDrawIndex(item, c);

                bool scissor = cmd.scissor_w >= 0 && cmd.scissor_h >= 0;
                RenderingServer.CanvasItemSetClip(item, scissor);
                if (scissor)
                {
                    RenderingServer.CanvasItemSetCustomRect(
                        item, true, new Rect2(cmd.scissor_x, cmd.scissor_y, cmd.scissor_w, cmd.scissor_h));
                }
                else
                {
                    RenderingServer.CanvasItemSetCustomRect(item, false);
                }

                int idxCount = (int)cmd.index_count;
                if (idxCount <= 0) continue;

                // Slice and compact indices for this draw command.
                var idxArr = new int[idxCount];
                uint baseOff = cmd.index_offset;
                for (int k = 0; k < idxCount; ++k)
                {
                    idxArr[k] = (int)snapshot.ui_indices[baseOff + (uint)k];
                }

                Rid texRid = default;
                bool point = false;
                if (cmd.texture_id != 0u && _textures.TryGetValue(cmd.texture_id, out ImageTexture tex))
                {
                    texRid = tex.GetRid();
                    point = _pointFiltered.Contains(cmd.texture_id);
                }
                RenderingServer.CanvasItemSetDefaultTextureFilter(
                    item,
                    point ? RenderingServer.CanvasItemTextureFilter.Nearest
                          : RenderingServer.CanvasItemTextureFilter.Linear);

                RenderingServer.CanvasItemAddTriangleArray(
                    item, idxArr, points, colors, uvs, null, null, texRid);
            }

            for (int i = cmdCount; i < _drawItems.Count; ++i)
            {
                RenderingServer.CanvasItemClear(_drawItems[i]);
            }
        }

        private void OnUITextureCreated(SkollaUITexture src)
        {
            var img = Image.CreateFromData(src.Width, src.Height, false, Image.Format.Rgba8, src.Rgba);
            var tex = ImageTexture.CreateFromImage(img);
            _textures[src.Id] = tex;
            _pointFiltered.Add(src.Id); // crisp bitmap font atlas
        }

        private void OnAssetRegistered(SkollaAsset asset)
        {
            string ext = Path.GetExtension(asset.Name).ToLowerInvariant();
            if (ext != ".png" && ext != ".jpg" && ext != ".bmp") return;

            string path = Path.IsPathRooted(asset.Name)
                ? asset.Name
                : Path.Combine(_projectRoot, asset.Name);
            if (!File.Exists(path)) return;

            var img = new Image();
            if (img.Load(path) != Error.Ok) return;
            img.Convert(Image.Format.Rgba8);
            img.PremultiplyAlpha();
            _textures[asset.Id] = ImageTexture.CreateFromImage(img);
            _pointFiltered.Remove(asset.Id);
        }

        private void OnUITextureReleased(uint id)
        {
            _textures.Remove(id);
            _pointFiltered.Remove(id);
        }
    }
}
