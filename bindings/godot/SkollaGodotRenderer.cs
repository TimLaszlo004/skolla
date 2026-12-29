// SkollaGodotRenderer.cs (Godot 4.x C# binding)
//
// GPU instanced 3D renderer consuming pre-grouped SkollaRenderBatch slices
// straight from SkollaFrameSnapshot into reusable MultiMeshInstance3D slots.
// Godot shares the Skolla's canonical Right-Handed Y-up coordinate space,
// so transforms are uploaded with zero handedness conversion. Instances with a
// tint_rgba draw with a tinted copy of the mesh (albedo and emission, as the
// Unity renderer does).

using System;
using System.Collections.Generic;
using System.Diagnostics;
using Godot;

namespace SkollaEngine
{
    public sealed class SkollaGodotRenderer : IDisposable
    {
        private readonly Node3D _parent;
        private readonly Dictionary<uint, Mesh[]> _visuals = new();
        private readonly List<MultiMeshInstance3D> _pool = new();

        private const int kMaxTintedMeshes = 256;
        private readonly Dictionary<(Mesh mesh, uint tint), Mesh> _tinted = new();
        private readonly Dictionary<uint, List<int>> _tintGroups = new();
        private readonly List<uint> _tintOrder = new();

        public int VisualCount => _visuals.Count;
        public int DrawnInstances { get; private set; }
        public int DrawCalls { get; private set; }
        public float PackMs { get; private set; }

        public SkollaGodotRenderer(Node3D parent)
        {
            _parent = parent;
        }

        public void SetVisual(uint assetId, Mesh[] meshes)
        {
            _tinted.Clear();
            if (meshes == null || meshes.Length == 0)
            {
                _visuals.Remove(assetId);
                return;
            }
            _visuals[assetId] = meshes;
        }

        public void RemoveVisual(uint assetId)
        {
            _visuals.Remove(assetId);
            _tinted.Clear();
        }

        private MultiMeshInstance3D AcquireSlot(int index, Mesh mesh, int count, bool castShadows)
        {
            while (_pool.Count <= index)
            {
                var mm = new MultiMesh
                {
                    TransformFormat = MultiMesh.TransformFormatEnum.Transform3D,
                };
                var mmi = new MultiMeshInstance3D
                {
                    Name = $"SkollaBatch_{_pool.Count}",
                    Multimesh = mm,
                    Visible = false,
                };
                _parent.AddChild(mmi);
                _pool.Add(mmi);
            }

            MultiMeshInstance3D slot = _pool[index];
            MultiMesh multi = slot.Multimesh;
            if (!ReferenceEquals(multi.Mesh, mesh))
            {
                multi.Mesh = mesh;
            }
            if (multi.InstanceCount < count)
            {
                int cap = Math.Max(count, Math.Max(16, multi.InstanceCount * 2));
                multi.InstanceCount = cap;
            }
            multi.VisibleInstanceCount = count;
            slot.CastShadow = castShadows
                ? GeometryInstance3D.ShadowCastingSetting.On
                : GeometryInstance3D.ShadowCastingSetting.Off;
            slot.Visible = true;
            return slot;
        }

        private Mesh Tinted(Mesh mesh, uint tint)
        {
            if (tint == 0u) return mesh;
            if (_tinted.TryGetValue((mesh, tint), out Mesh copy)) return copy;
            if (_tinted.Count >= kMaxTintedMeshes) _tinted.Clear(); // an animated tint

            var color = new Color(
                (tint & 0xFFu) / 255f,
                ((tint >> 8) & 0xFFu) / 255f,
                ((tint >> 16) & 0xFFu) / 255f,
                ((tint >> 24) & 0xFFu) / 255f);
            copy = (Mesh)mesh.Duplicate();
            for (int s = 0; s < copy.GetSurfaceCount(); ++s)
            {
                if (copy.SurfaceGetMaterial(s)?.Duplicate() is BaseMaterial3D material)
                {
                    material.AlbedoColor *= color;
                    if (material.EmissionEnabled) material.Emission *= color;
                    copy.SurfaceSetMaterial(s, material);
                }
            }
            _tinted[(mesh, tint)] = copy;
            return copy;
        }

        public unsafe void Render(ref SkollaFrameSnapshot snapshot)
        {
            DrawnInstances = 0;
            DrawCalls = 0;
            PackMs = 0f;

            int usedSlots = 0;
            if (snapshot.batches != null && snapshot.transforms != null && snapshot.batch_count > 0)
            {
                long t0 = Stopwatch.GetTimestamp();

                for (uint b = 0; b < snapshot.batch_count; ++b)
                {
                    SkollaRenderBatch batch = snapshot.batches[b];
                    if (batch.transform_count == 0 || !_visuals.TryGetValue(batch.asset_id, out Mesh[] meshes))
                    {
                        continue;
                    }

                    int count = (int)batch.transform_count;
                    bool castShadows = (batch.flags & (uint)SkollaRenderFlags.CastShadows) != 0;
                    SkollaRenderTransform* trsPtr = snapshot.transforms + batch.transform_offset;

                    // Partition by tint (typically 1-3 distinct values per batch).
                    _tintOrder.Clear();
                    foreach (List<int> list in _tintGroups.Values) list.Clear();
                    for (int i = 0; i < count; ++i)
                    {
                        uint tint = trsPtr[i].tint_rgba;
                        if (!_tintGroups.TryGetValue(tint, out List<int> list))
                        {
                            _tintGroups[tint] = list = new List<int>(16);
                        }
                        if (list.Count == 0) _tintOrder.Add(tint);
                        list.Add(i);
                    }

                    foreach (uint tint in _tintOrder)
                    {
                        List<int> group = _tintGroups[tint];
                        for (int m = 0; m < meshes.Length; ++m)
                        {
                            MultiMeshInstance3D slot = AcquireSlot(
                                usedSlots++, Tinted(meshes[m], tint), group.Count, castShadows);
                            MultiMesh mm = slot.Multimesh;
                            for (int i = 0; i < group.Count; ++i)
                            {
                                SkollaRenderTransform t = trsPtr[group[i]];
                                var q = new Quaternion(t.qx, t.qy, t.qz, t.qw);
                                var basis = new Basis(q) * Basis.FromScale(new Vector3(t.sx, t.sy, t.sz));
                                mm.SetInstanceTransform(i, new Transform3D(basis, new Vector3(t.px, t.py, t.pz)));
                            }
                            DrawCalls++;
                        }
                    }
                    DrawnInstances += count;
                }

                long t1 = Stopwatch.GetTimestamp();
                PackMs = (float)((t1 - t0) * 1000.0 / Stopwatch.Frequency);
            }

            // Hide any unused pool slots from previous frames.
            for (int i = usedSlots; i < _pool.Count; ++i)
            {
                _pool[i].Visible = false;
            }
        }

        public void Dispose()
        {
            for (int i = 0; i < _pool.Count; ++i)
            {
                if (GodotObject.IsInstanceValid(_pool[i]))
                {
                    _pool[i].QueueFree();
                }
            }
            _pool.Clear();
            _visuals.Clear();
            _tinted.Clear();
        }
    }
}
