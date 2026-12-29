// SkollaGodotAssetLoader.cs (Godot 4.x C# binding)
//
// Generic runtime loader for .glb 3D assets (via Godot's built-in GltfDocument)
// and .wav audio streams (direct PCM parser -> AudioStreamWav). Works cleanly
// on any filesystem path without requiring Godot editor .import metadata.

using System;
using System.Collections.Generic;
using System.IO;
using Godot;

namespace SkollaEngine
{
    public static class SkollaGodotAssetLoader
    {
        public static bool TryLoadGlbMeshes(string fullPath, out Mesh[] meshes)
        {
            meshes = null;
            if (!File.Exists(fullPath)) return false;

            var doc = new GltfDocument();
            var state = new GltfState();
            Error err = doc.AppendFromFile(fullPath, state);
            if (err != Error.Ok)
            {
                GD.PushWarning($"SkollaGodotAssetLoader: GltfDocument failed on '{fullPath}': {err}");
                return false;
            }

            Node sceneRoot = doc.GenerateScene(state);
            if (sceneRoot == null) return false;

            var found = new List<Mesh>();
            CollectMeshes(sceneRoot, found);
            sceneRoot.Free();

            if (found.Count == 0) return false;
            meshes = found.ToArray();
            return true;
        }

        private static void CollectMeshes(Node node, List<Mesh> outMeshes)
        {
            if (node is MeshInstance3D mi && mi.Mesh != null)
            {
                // Bake the node's active materials into the mesh copy.
                if (mi.Mesh.Duplicate() is Mesh copy)
                {
                    int surfCount = copy.GetSurfaceCount();
                    for (int s = 0; s < surfCount; ++s)
                    {
                        Material mat = mi.GetActiveMaterial(s);
                        if (mat != null) copy.SurfaceSetMaterial(s, mat);
                    }
                    outMeshes.Add(copy);
                }
            }

            int childCount = node.GetChildCount();
            for (int i = 0; i < childCount; ++i)
            {
                CollectMeshes(node.GetChild(i), outMeshes);
            }
        }

        public static bool TryLoadWav(string fullPath, out AudioStreamWav stream)
        {
            stream = null;
            if (!File.Exists(fullPath)) return false;
            byte[] data = File.ReadAllBytes(fullPath);
            if (data.Length < 44) return false;
            if (data[0] != 'R' || data[1] != 'I' || data[2] != 'F' || data[3] != 'F' ||
                data[8] != 'W' || data[9] != 'A' || data[10] != 'V' || data[11] != 'E')
            {
                return false;
            }

            int channels = 0, sampleRate = 0, bitsPerSample = 0;
            int dataOffset = -1, dataSize = 0;
            int pos = 12;
            while (pos + 8 <= data.Length)
            {
                uint chunkId = BitConverter.ToUInt32(data, pos);
                int chunkSize = BitConverter.ToInt32(data, pos + 4);
                pos += 8;
                if (chunkSize < 0 || pos + chunkSize > data.Length) break;
                if (chunkId == 0x20746D66u && chunkSize >= 16)
                {
                    int audioFmt = BitConverter.ToUInt16(data, pos);
                    if (audioFmt != 1) return false;
                    channels = BitConverter.ToUInt16(data, pos + 2);
                    sampleRate = BitConverter.ToInt32(data, pos + 4);
                    bitsPerSample = BitConverter.ToUInt16(data, pos + 14);
                }
                else if (chunkId == 0x61746164u)
                {
                    dataOffset = pos;
                    dataSize = chunkSize;
                }
                pos += chunkSize + (chunkSize & 1);
            }

            if (dataOffset < 0 || channels <= 0 || sampleRate <= 0 ||
                (bitsPerSample != 8 && bitsPerSample != 16))
            {
                return false;
            }

            byte[] pcm = new byte[dataSize];
            Buffer.BlockCopy(data, dataOffset, pcm, 0, dataSize);
            if (bitsPerSample == 8)
            {
                // Godot AudioStreamWav 8-bit expects signed bytes (-128..127), WAV PCM is unsigned.
                for (int i = 0; i < pcm.Length; ++i)
                {
                    pcm[i] = unchecked((byte)(pcm[i] - 128));
                }
            }

            int bytesPerFrame = channels * (bitsPerSample / 8);
            int totalFrames = bytesPerFrame > 0 ? dataSize / bytesPerFrame : 0;

            stream = new AudioStreamWav
            {
                Format = bitsPerSample == 16 ? AudioStreamWav.FormatEnum.Format16Bits
                                             : AudioStreamWav.FormatEnum.Format8Bits,
                MixRate = sampleRate,
                Stereo = channels >= 2,
                Data = pcm,
                LoopBegin = 0,
                LoopEnd = totalFrames,
            };
            return true;
        }
    }
}
