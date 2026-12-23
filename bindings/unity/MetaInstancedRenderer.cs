// MetaInstancedRenderer.cs
//
// Zero-GC GPU-side renderer consuming pre-grouped MetaRenderBatch slices
// straight from MetaFrameSnapshot.
//
// Pipeline per frame (zero GC allocations, zero per-entity hashing/copies):
//   1. Iterate snapshot.batches[0..batch_count) directly (engine already
//      grouped visible transforms contiguously by (asset_id, cast_shadows)).
//   2. Run a Burst-compiled IJobParallelFor reading directly from
//      `snapshot.transforms + batch.transform_offset`, converting Engine
//      Canonical Right-Handed Y-Up -> Unity Left-Handed Y-Up into persistent,
//      16-byte-aligned `NativeArray<Matrix4x4>` buffers.
//   3. Submit each batch in chunks of 1023 via Graphics.RenderMeshInstanced.

using System;
using System.Collections.Generic;
using Unity.Burst;
using Unity.Collections;
using Unity.Collections.LowLevel.Unsafe;
using Unity.Jobs;
using Unity.Mathematics;
using UnityEngine;
using UnityEngine.Rendering;

namespace MetaEngine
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
        public MetaRenderTransform* Transforms;

        [NativeDisableUnsafePtrRestriction]
        [WriteOnly]
        public float4x4* Matrices;

        public void Execute(int i)
        {
            MetaRenderTransform t = Transforms[i];
            // Engine canonical space is Right-Handed Y-Up; Unity is Left-Handed Y-Up.
            // Mirror across Z: pos(x, y, -z), quat(-x, -y, z, w), scale(x, y, z).
            float3 pos = new float3(t.px, t.py, -t.pz);
            quaternion rot = new quaternion(-t.qx, -t.qy, t.qz, t.qw);
            float3 scale = new float3(t.sx, t.sy, t.sz);
            Matrices[i] = float4x4.TRS(pos, rot, scale);
        }
    }

    public sealed class MetaInstancedRenderer : IDisposable
    {
        private sealed class VisualEntry
        {
            public Mesh Mesh;
            public Material Material;
        }

        private const int kMaxInstancesPerCall = 1023;
        private const int kParallelBatchSize = 64;

        private readonly Dictionary<uint, VisualEntry> _visuals = new Dictionary<uint, VisualEntry>();
        private readonly List<NativeArray<Matrix4x4>> _matrixPools = new List<NativeArray<Matrix4x4>>();
        private readonly List<JobHandle> _jobHandles = new List<JobHandle>();

        private Bounds _worldBounds = new Bounds(Vector3.zero, new Vector3(400f, 300f, 400f));

        public void SetWorldBounds(Bounds bounds) => _worldBounds = bounds;

        public void SetVisual(uint assetId, Mesh mesh, Material material)
        {
            if (!_visuals.TryGetValue(assetId, out var entry))
            {
                entry = new VisualEntry();
                _visuals[assetId] = entry;
            }
            entry.Mesh = mesh;
            entry.Material = material;
        }

        public void RemoveVisual(uint assetId)
        {
            _visuals.Remove(assetId);
        }

        public int VisualCount => _visuals.Count;
        public int DrawnInstances { get; private set; }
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

        /// <summary>
        /// Packs and renders every active batch in the snapshot (zero GC allocs).
        /// </summary>
        public unsafe void Render(ref MetaFrameSnapshot snapshot)
        {
            DrawnInstances = 0;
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
                MetaRenderBatch batch = snapshot.batches[b];
                if (batch.transform_count == 0)
                {
                    continue;
                }
                if (!_visuals.TryGetValue(batch.asset_id, out var vis) ||
                    vis.Mesh == null || vis.Material == null)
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

            // Complete all pack jobs before submitting to the GPU.
            for (int j = 0; j < _jobHandles.Count; ++j)
            {
                _jobHandles[j].Complete();
            }

            long t1 = System.Diagnostics.Stopwatch.GetTimestamp();
            PackJobMs = (float)((t1 - t0) * 1000.0 / System.Diagnostics.Stopwatch.Frequency);

            // Pass 2: Submit instanced draw calls directly from NativeArray<Matrix4x4>.
            activeSlot = 0;
            for (uint b = 0; b < snapshot.batch_count; ++b)
            {
                MetaRenderBatch batch = snapshot.batches[b];
                if (batch.transform_count == 0)
                {
                    continue;
                }
                if (!_visuals.TryGetValue(batch.asset_id, out var vis) ||
                    vis.Mesh == null || vis.Material == null)
                {
                    continue;
                }

                int count = (int)batch.transform_count;
                NativeArray<Matrix4x4> matrices = _matrixPools[activeSlot];
                activeSlot++;

                bool castShadows = (batch.flags & (uint)MetaRenderFlags.CastShadows) != 0;
                var rp = new RenderParams(vis.Material)
                {
                    worldBounds = _worldBounds,
                    shadowCastingMode = castShadows ? ShadowCastingMode.On : ShadowCastingMode.Off,
                    receiveShadows = true,
                };

                for (int start = 0; start < count; start += kMaxInstancesPerCall)
                {
                    int n = Math.Min(kMaxInstancesPerCall, count - start);
                    Graphics.RenderMeshInstanced(rp, vis.Mesh, 0, matrices, n, start);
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
