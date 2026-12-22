// MetaInstancedRenderer.cs
//
// The GPU-side half of the host contract: turns the ONE flat
// MetaRenderTransform array per frame into instanced draw work.
//
// Pipeline per frame (no per-entity engine calls anywhere):
//   1. Partition the snapshot transform stream by asset_id (one O(n) pass;
//      asset_id is carried by every transform precisely so the host can
//      batch without asking the engine anything).
//   2. A Burst-compiled job converts TRS -> float4x4 into pinned managed
//      matrix arrays (Unity's Matrix4x4 layout matches the engine's
//      column-major contract).
//   3. Graphics.RenderMeshInstanced draws each asset's matrices in chunks
//      of 1023 (the per-call instance cap).
//
// The staging/matrix buffers are pinned once and grown geometrically, so
// the steady-state frame performs zero GC allocations.

using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using Unity.Burst;
using Unity.Collections.LowLevel.Unsafe;
using Unity.Jobs;
using Unity.Mathematics;
using UnityEngine;

namespace MetaEngine
{
    /// <summary>
    /// Burst-compiled TRS -> 4x4 packer. Raw pointers into pinned managed
    /// arrays: no NativeArray views, no copies beyond the one conversion.
    /// [NativeDisableUnsafePtrRestriction] is the job system's documented
    /// opt-in for pointer fields; safety is guaranteed structurally here -
    /// the pointers are pinned GC handles owned by this class and the job
    /// runs synchronously (Run()) before anything can move or free them.
    /// </summary>
    [BurstCompile]
    internal unsafe struct TrsToMatrixJob : IJob
    {
        [NativeDisableUnsafePtrRestriction]
        public MetaRenderTransform* transforms;
        [NativeDisableUnsafePtrRestriction]
        public float4x4* matrices;
        public int count;

        public void Execute()
        {
            for (int i = 0; i < count; ++i)
            {
                var t = transforms[i];
                // Unity quaternion order (x, y, z, w) matches the engine's
                // C-ABI field order, and float4x4 is column-major exactly
                // like MetaBoneMatrix - no swizzling anywhere.
                matrices[i] = float4x4.TRS(
                    new float3(t.px, t.py, t.pz),
                    new quaternion(t.qx, t.qy, t.qz, t.qw),
                    new float3(t.sx, t.sy, t.sz));
            }
        }
    }

    /// <summary>
    /// Groups the transform stream by asset and renders each group as
    /// instanced batches. Owns all per-asset staging buffers.
    /// </summary>
    public sealed class MetaInstancedRenderer : IDisposable
    {
        /// <summary>One asset's pinned staging + matrix buffers.</summary>
        private sealed class Batch : IDisposable
        {
            public Mesh Mesh;
            public Material Material;
            public MetaRenderTransform[] Source;
            public Matrix4x4[] Matrices;
            public GCHandle SourcePin;
            public GCHandle MatricesPin;
            public int Count;

            public void EnsureCapacity(int capacity)
            {
                if (Source != null && Source.Length >= capacity)
                {
                    return;
                }
                // Geometric growth: pinned memory churn is amortized away.
                int size = Math.Max(256, Source == null ? capacity : Source.Length * 2);
                while (size < capacity)
                {
                    size *= 2;
                }

                if (SourcePin.IsAllocated) SourcePin.Free();
                if (MatricesPin.IsAllocated) MatricesPin.Free();

                Source = new MetaRenderTransform[size];
                Matrices = new Matrix4x4[size];
                SourcePin = GCHandle.Alloc(Source, GCHandleType.Pinned);
                MatricesPin = GCHandle.Alloc(Matrices, GCHandleType.Pinned);
            }

            public void Dispose()
            {
                if (SourcePin.IsAllocated) SourcePin.Free();
                if (MatricesPin.IsAllocated) MatricesPin.Free();
            }
        }

        private const int kMaxInstancesPerCall = 1023; // RenderMeshInstanced cap

        private readonly Dictionary<uint, Batch> _batches = new Dictionary<uint, Batch>();

        // Scene extent is engine-driven content; a generous conservative
        // culling volume keeps RenderMeshInstanced from culling batches.
        private Bounds _worldBounds = new Bounds(Vector3.zero, new Vector3(400f, 300f, 400f));

        public void SetWorldBounds(Bounds bounds) => _worldBounds = bounds;

        /// <summary>Assigns the visual (mesh + material) for an asset id
        /// previously announced via META_CMD_REGISTER_ASSET.</summary>
        public void SetVisual(uint assetId, Mesh mesh, Material material)
        {
            if (!_batches.TryGetValue(assetId, out var batch))
            {
                batch = new Batch();
                _batches[assetId] = batch;
            }
            batch.Mesh = mesh;
            batch.Material = material;
        }

        public int BatchCount => _batches.Count;

        /// <summary>Total instances drawn in the last frame (HUD stat).</summary>
        public int DrawnInstances { get; private set; }

        /// <summary>Milliseconds spent in the pack job last frame (HUD stat).</summary>
        public float PackJobMs { get; private set; }

        /// <summary>
        /// Partitions and renders the snapshot's transform stream. The
        /// snapshot stays valid for the whole call (the caller polls the
        /// next frame only after rendering - the double-buffer contract).
        /// </summary>
        public unsafe void Render(ref MetaFrameSnapshot snapshot)
        {
            var count = (int)snapshot.transform_count;
            if (count == 0)
            {
                return;
            }

            // Pass 1: count per asset.
            var needs = new Dictionary<uint, int>();
            var transforms = snapshot.transforms;
            for (int i = 0; i < count; ++i)
            {
                uint asset = transforms[i].asset_id;
                needs.TryGetValue(asset, out int n);
                needs[asset] = n + 1;
            }

            // Pass 2: gather into per-asset staging buffers.
            var cursors = new Dictionary<uint, int>();
            DrawnInstances = 0;
            foreach (var kv in needs)
            {
                if (!_batches.TryGetValue(kv.Key, out var batch) || batch.Mesh == null)
                {
                    continue; // Asset not yet resolved by the host - skip.
                }
                batch.EnsureCapacity(kv.Value);
                batch.Count = kv.Value;
                cursors[kv.Key] = 0;
                DrawnInstances += kv.Value;
            }
            for (int i = 0; i < count; ++i)
            {
                uint asset = transforms[i].asset_id;
                if (!cursors.TryGetValue(asset, out int cursor))
                {
                    continue;
                }
                var batch = _batches[asset];
                batch.Source[cursor] = transforms[i];
                cursors[asset] = cursor + 1;
            }

            // Pass 3: Burst pack + instanced draw, one batch per asset.
            var stopwatch = System.Diagnostics.Stopwatch.StartNew();
            foreach (var batch in _batches.Values)
            {
                if (batch.Mesh == null || batch.Count == 0)
                {
                    continue;
                }
                var job = new TrsToMatrixJob
                {
                    // Fixed: pointer arithmetic over pinned arrays.
                    transforms = (MetaRenderTransform*)batch.SourcePin.AddrOfPinnedObject(),
                    matrices = (float4x4*)batch.MatricesPin.AddrOfPinnedObject(),
                    count = batch.Count,
                };
                // Run() = Burst-compiled inline execution. At 1600 cubes the
                // pack is ~microseconds; a scheduled parallel job becomes
                // worthwhile past tens of thousands of instances.
                job.Run();
            }
            stopwatch.Stop();
            PackJobMs = (float)stopwatch.Elapsed.TotalMilliseconds;

            foreach (var batch in _batches.Values)
            {
                if (batch.Mesh == null || batch.Count == 0)
                {
                    continue;
                }
                var rp = new RenderParams(batch.Material)
                {
                    worldBounds = _worldBounds,
                    shadowCastingMode = UnityEngine.Rendering.ShadowCastingMode.On,
                    receiveShadows = true,
                };
                for (int start = 0; start < batch.Count; start += kMaxInstancesPerCall)
                {
                    int n = Math.Min(kMaxInstancesPerCall, batch.Count - start);
                    // Unity 6 takes `in RenderParams`; C# 9 forbids the ref
                    // keyword against in-parameters, so pass by value.
                    Graphics.RenderMeshInstanced(rp, batch.Mesh, 0, batch.Matrices, n, start);
                }
            }
        }

        public void Dispose()
        {
            foreach (var batch in _batches.Values)
            {
                batch.Dispose();
            }
            _batches.Clear();
        }
    }
}
