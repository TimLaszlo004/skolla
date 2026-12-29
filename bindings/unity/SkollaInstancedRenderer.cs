// SkollaInstancedRenderer.cs
//
// Zero-GC GPU-side renderer consuming pre-grouped SkollaRenderBatch slices
// straight from SkollaFrameSnapshot. Supports multi-primitive .glb visuals and
// per-instance tint_rgba color/flash overrides.

using System;
using System.Collections.Generic;
using Unity.Burst;
using Unity.Collections;
using Unity.Collections.LowLevel.Unsafe;
using Unity.Jobs;
using Unity.Mathematics;
using UnityEngine;
using UnityEngine.Rendering;

namespace SkollaEngine
{
    /// <summary>
    /// Burst-compiled parallel TRS -> float4x4 packer with RH->LH conversion.
    /// Reads directly from engine snapshot memory (immutable until next poll)
    /// into a persistent 16-byte-aligned NativeArray.
    /// </summary>
    [BurstCompile(FloatPrecision.Standard, FloatMode.Fast)]
    internal unsafe struct TrsToMatrixParallelJob : IJobParallelFor
    {
        [NativeDisableUnsafePtrRestriction]
        [ReadOnly]
        public SkollaRenderTransform* Transforms;

        [NativeDisableUnsafePtrRestriction]
        [WriteOnly]
        public float4x4* Matrices;

        public void Execute(int i)
        {
            SkollaRenderTransform t = Transforms[i];
            // Engine canonical space is Right-Handed Y-Up; Unity is Left-Handed Y-Up.
            // Mirror across Z: pos(x, y, -z), quat(-x, -y, z, w), scale(x, y, z).
            float3 pos = new float3(t.px, t.py, -t.pz);
            quaternion rot = new quaternion(-t.qx, -t.qy, t.qz, t.qw);
            float3 scale = new float3(t.sx, t.sy, t.sz);
            Matrices[i] = float4x4.TRS(pos, rot, scale);
        }
    }

    public sealed class SkollaInstancedRenderer : IDisposable
    {
        private static readonly int s_baseColorId = Shader.PropertyToID("_BaseColor");
        private static readonly int s_emissionColorId = Shader.PropertyToID("_EmissionColor");

        private const int kMaxInstancesPerCall = 1023;
        private const int kParallelBatchSize = 64;

        private readonly Dictionary<uint, SkollaMeshPart[]> _visuals = new Dictionary<uint, SkollaMeshPart[]>();
        private readonly List<NativeArray<Matrix4x4>> _matrixPools = new List<NativeArray<Matrix4x4>>();
        private readonly List<JobHandle> _jobHandles = new List<JobHandle>();

        // Reusable scratch buffers for tinted sub-slices (zero steady-state GC).
        private readonly Dictionary<uint, List<Matrix4x4>> _tintGroups = new Dictionary<uint, List<Matrix4x4>>();
        private readonly List<uint> _tintOrder = new List<uint>();
        private readonly List<Matrix4x4[]> _tintMatrixScratch = new List<Matrix4x4[]>();
        private readonly MaterialPropertyBlock _mpb = new MaterialPropertyBlock();

        private Bounds _worldBounds = new Bounds(Vector3.zero, new Vector3(400f, 300f, 400f));

        public void SetWorldBounds(Bounds bounds) => _worldBounds = bounds;

        public void SetVisual(uint assetId, Mesh mesh, Material material)
        {
            Color baseCol = material != null && material.HasProperty(s_baseColorId)
                ? material.GetColor(s_baseColorId)
                : Color.white;
            _visuals[assetId] = new[] { new SkollaMeshPart(mesh, material, baseCol, Color.black, false) };
        }

        public void SetVisual(uint assetId, SkollaMeshPart[] parts)
        {
            if (parts == null || parts.Length == 0)
            {
                _visuals.Remove(assetId);
                return;
            }
            _visuals[assetId] = parts;
        }

        public void RemoveVisual(uint assetId)
        {
            _visuals.Remove(assetId);
        }

        public int VisualCount => _visuals.Count;
        public int DrawnInstances { get; private set; }
        public int DrawCalls { get; private set; }
        public float PackJobMs { get; private set; }

        private NativeArray<Matrix4x4> AcquireMatrixBuffer(int slotIndex, int requiredCount)
        {
            while (_matrixPools.Count <= slotIndex)
            {
                _matrixPools.Add(default);
            }

            NativeArray<Matrix4x4> buf = _matrixPools[slotIndex];
            if (buf.IsCreated && buf.Length >= requiredCount)
            {
                return buf;
            }

            int nextCap = Math.Max(256, buf.IsCreated ? buf.Length * 2 : requiredCount);
            while (nextCap < requiredCount)
            {
                nextCap *= 2;
            }

            if (buf.IsCreated)
            {
                buf.Dispose();
            }

            buf = new NativeArray<Matrix4x4>(nextCap, Allocator.Persistent,
                                             NativeArrayOptions.UninitializedMemory);
            _matrixPools[slotIndex] = buf;
            return buf;
        }

        private Matrix4x4[] AcquireTintArray(int groupIndex, int required)
        {
            while (_tintMatrixScratch.Count <= groupIndex)
            {
                _tintMatrixScratch.Add(new Matrix4x4[kMaxInstancesPerCall]);
            }
            if (_tintMatrixScratch[groupIndex].Length < required)
            {
                _tintMatrixScratch[groupIndex] = new Matrix4x4[Math.Max(required, kMaxInstancesPerCall)];
            }
            return _tintMatrixScratch[groupIndex];
        }

        private static Color UnpackRgba(uint rgba)
        {
            float r = (rgba & 0xFFu) / 255f;
            float g = ((rgba >> 8) & 0xFFu) / 255f;
            float b = ((rgba >> 16) & 0xFFu) / 255f;
            float a = ((rgba >> 24) & 0xFFu) / 255f;
            return new Color(r, g, b, a);
        }

        /// <summary>
        /// Packs and renders every active batch in the snapshot (zero steady-state GC).
        /// </summary>
        public unsafe void Render(ref SkollaFrameSnapshot snapshot)
        {
            DrawnInstances = 0;
            DrawCalls = 0;
            PackJobMs = 0f;

            if (snapshot.batches == null || snapshot.transforms == null || snapshot.batch_count == 0)
            {
                return;
            }

            long t0 = System.Diagnostics.Stopwatch.GetTimestamp();
            _jobHandles.Clear();

            // Pass 1: Schedule Burst parallel TRS->Matrix4x4 jobs across all batches.
            int activeSlot = 0;
            for (uint b = 0; b < snapshot.batch_count; ++b)
            {
                SkollaRenderBatch batch = snapshot.batches[b];
                if (batch.transform_count == 0 || !_visuals.ContainsKey(batch.asset_id))
                {
                    continue;
                }

                int count = (int)batch.transform_count;
                NativeArray<Matrix4x4> matrices = AcquireMatrixBuffer(activeSlot, count);

                var job = new TrsToMatrixParallelJob
                {
                    Transforms = snapshot.transforms + batch.transform_offset,
                    Matrices = (float4x4*)NativeArrayUnsafeUtility.GetUnsafeBufferPointerWithoutChecks(matrices),
                };

                _jobHandles.Add(job.Schedule(count, kParallelBatchSize));
                activeSlot++;
            }

            for (int j = 0; j < _jobHandles.Count; ++j)
            {
                _jobHandles[j].Complete();
            }

            long t1 = System.Diagnostics.Stopwatch.GetTimestamp();
            PackJobMs = (float)((t1 - t0) * 1000.0 / System.Diagnostics.Stopwatch.Frequency);

            // Pass 2: Submit instanced draw calls (splitting only if any instance has tint_rgba != 0).
            activeSlot = 0;
            for (uint b = 0; b < snapshot.batch_count; ++b)
            {
                SkollaRenderBatch batch = snapshot.batches[b];
                if (batch.transform_count == 0 || !_visuals.TryGetValue(batch.asset_id, out var parts))
                {
                    continue;
                }

                int count = (int)batch.transform_count;
                NativeArray<Matrix4x4> matrices = _matrixPools[activeSlot];
                activeSlot++;

                bool castShadows = (batch.flags & (uint)SkollaRenderFlags.CastShadows) != 0;
                SkollaRenderTransform* trsPtr = snapshot.transforms + batch.transform_offset;

                bool hasAnyTint = false;
                for (int i = 0; i < count; ++i)
                {
                    if (trsPtr[i].tint_rgba != 0u)
                    {
                        hasAnyTint = true;
                        break;
                    }
                }

                if (!hasAnyTint)
                {
                    for (int p = 0; p < parts.Length; ++p)
                    {
                        var part = parts[p];
                        if (part.Mesh == null || part.Material == null) continue;
                        var rp = new RenderParams(part.Material)
                        {
                            worldBounds = _worldBounds,
                            shadowCastingMode = castShadows ? ShadowCastingMode.On : ShadowCastingMode.Off,
                            receiveShadows = true,
                        };
                        for (int start = 0; start < count; start += kMaxInstancesPerCall)
                        {
                            int n = Math.Min(kMaxInstancesPerCall, count - start);
                            Graphics.RenderMeshInstanced(rp, part.Mesh, 0, matrices, n, start);
                            DrawCalls++;
                        }
                    }
                }
                else
                {
                    // Partition by tint_rgba (typically 1-3 distinct values per batch).
                    _tintOrder.Clear();
                    foreach (var list in _tintGroups.Values) list.Clear();
                    for (int i = 0; i < count; ++i)
                    {
                        uint tint = trsPtr[i].tint_rgba;
                        if (!_tintGroups.TryGetValue(tint, out var list))
                        {
                            list = new List<Matrix4x4>(16);
                            _tintGroups[tint] = list;
                        }
                        if (list.Count == 0) _tintOrder.Add(tint);
                        list.Add(matrices[i]);
                    }

                    for (int g = 0; g < _tintOrder.Count; ++g)
                    {
                        uint tint = _tintOrder[g];
                        List<Matrix4x4> list = _tintGroups[tint];
                        int gc = list.Count;
                        Matrix4x4[] arr = AcquireTintArray(g, Math.Min(gc, kMaxInstancesPerCall));
                        Color tintCol = tint == 0u ? Color.white : UnpackRgba(tint);

                        for (int p = 0; p < parts.Length; ++p)
                        {
                            var part = parts[p];
                            if (part.Mesh == null || part.Material == null) continue;
                            _mpb.Clear();
                            if (tint != 0u)
                            {
                                _mpb.SetColor(s_baseColorId, part.BaseColor * tintCol);
                                if (part.HasEmission)
                                {
                                    _mpb.SetColor(s_emissionColorId, part.EmissiveColor * tintCol * 1.4f);
                                }
                            }
                            var rp = new RenderParams(part.Material)
                            {
                                worldBounds = _worldBounds,
                                shadowCastingMode = castShadows ? ShadowCastingMode.On : ShadowCastingMode.Off,
                                receiveShadows = true,
                                matProps = tint != 0u ? _mpb : null,
                            };
                            for (int start = 0; start < gc; start += kMaxInstancesPerCall)
                            {
                                int n = Math.Min(kMaxInstancesPerCall, gc - start);
                                list.CopyTo(start, arr, 0, n);
                                Graphics.RenderMeshInstanced(rp, part.Mesh, 0, arr, n);
                                DrawCalls++;
                            }
                        }
                    }
                }

                DrawnInstances += count;
            }
        }

        public void Dispose()
        {
            for (int i = 0; i < _matrixPools.Count; ++i)
            {
                if (_matrixPools[i].IsCreated)
                {
                    _matrixPools[i].Dispose();
                }
            }
            _matrixPools.Clear();
            _visuals.Clear();
        }
    }
}
