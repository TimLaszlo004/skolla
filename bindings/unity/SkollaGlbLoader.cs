// SkollaGlbLoader.cs
//
// Generic, zero-dependency binary glTF 2.0 (.glb) loader for Unity bindings.
// Converts canonical RH Y-up glTF meshes into Unity LH Y-up Mesh + URP Lit
// Material parts (supporting multi-primitive models, normals, UVs, vertex
// colors, PBR baseColor/metallic/roughness/emissive, and embedded PNG/JPEG
// baseColorTextures).

using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Text;
using UnityEngine;
using UnityEngine.Rendering;

namespace SkollaEngine
{
    public readonly struct SkollaMeshPart
    {
        public readonly Mesh Mesh;
        public readonly Material Material;
        public readonly Color BaseColor;
        public readonly Color EmissiveColor;
        public readonly bool HasEmission;

        public SkollaMeshPart(Mesh mesh, Material material, Color baseColor, Color emissiveColor, bool hasEmission)
        {
            Mesh = mesh;
            Material = material;
            BaseColor = baseColor;
            EmissiveColor = emissiveColor;
            HasEmission = hasEmission;
        }
    }

    public static class SkollaGlbLoader
    {
        private const uint kGlbMagic = 0x46546C67u;  // "glTF"
        private const uint kChunkJson = 0x4E4F534Au; // "JSON"
        private const uint kChunkBin = 0x004E4942u;  // "BIN\0"

        public static bool TryLoad(string path, List<UnityEngine.Object> ownedOut, out SkollaMeshPart[] parts)
        {
            parts = null;
            if (!File.Exists(path))
            {
                return false;
            }
            byte[] fileBytes = File.ReadAllBytes(path);
            if (fileBytes.Length < 20)
            {
                return false;
            }
            uint magic = BitConverter.ToUInt32(fileBytes, 0);
            uint version = BitConverter.ToUInt32(fileBytes, 4);
            if (magic != kGlbMagic || version != 2u)
            {
                return false;
            }

            string jsonText = null;
            byte[] binChunk = null;
            int offset = 12;
            while (offset + 8 <= fileBytes.Length)
            {
                uint chunkLen = BitConverter.ToUInt32(fileBytes, offset);
                uint chunkType = BitConverter.ToUInt32(fileBytes, offset + 4);
                offset += 8;
                if (offset + chunkLen > fileBytes.Length)
                {
                    return false;
                }
                if (chunkType == kChunkJson)
                {
                    jsonText = Encoding.UTF8.GetString(fileBytes, offset, (int)chunkLen);
                }
                else if (chunkType == kChunkBin)
                {
                    binChunk = new byte[chunkLen];
                    Buffer.BlockCopy(fileBytes, offset, binChunk, 0, (int)chunkLen);
                }
                offset += (int)chunkLen;
            }

            if (string.IsNullOrEmpty(jsonText) || binChunk == null)
            {
                return false;
            }

            var root = MiniJson.Parse(jsonText) as Dictionary<string, object>;
            if (root == null)
            {
                return false;
            }

            var bufferViews = GetList(root, "bufferViews");
            var accessors = GetList(root, "accessors");
            var meshes = GetList(root, "meshes");
            var materials = GetList(root, "materials");
            var textures = GetList(root, "textures");
            var images = GetList(root, "images");

            if (bufferViews == null || accessors == null || meshes == null)
            {
                return false;
            }

            // Decode embedded textures
            var decodedTextures = new Texture2D[textures != null ? textures.Count : 0];
            if (textures != null && images != null)
            {
                for (int t = 0; t < textures.Count; ++t)
                {
                    var texDict = textures[t] as Dictionary<string, object>;
                    int srcIdx = GetInt(texDict, "source", -1);
                    if (srcIdx < 0 || srcIdx >= images.Count) continue;
                    var imgDict = images[srcIdx] as Dictionary<string, object>;
                    int bvIdx = GetInt(imgDict, "bufferView", -1);
                    if (bvIdx < 0 || bvIdx >= bufferViews.Count) continue;
                    var bv = bufferViews[bvIdx] as Dictionary<string, object>;
                    int bvOff = GetInt(bv, "byteOffset", 0);
                    int bvLen = GetInt(bv, "byteLength", 0);
                    if (bvOff < 0 || bvLen <= 0 || bvOff + bvLen > binChunk.Length) continue;

                    byte[] imgBytes = new byte[bvLen];
                    Buffer.BlockCopy(binChunk, bvOff, imgBytes, 0, bvLen);
                    var tex2d = new Texture2D(2, 2, TextureFormat.RGBA32, true, false)
                    {
                        wrapMode = TextureWrapMode.Repeat,
                        filterMode = FilterMode.Bilinear,
                    };
                    if (ImageConversion.LoadImage(tex2d, imgBytes, markNonReadable: true))
                    {
                        decodedTextures[t] = tex2d;
                        ownedOut.Add(tex2d);
                    }
                    else
                    {
                        UnityEngine.Object.Destroy(tex2d);
                    }
                }
            }

            // Build materials
            int matCount = materials != null ? materials.Count : 0;
            var builtMats = new (Material mat, Color baseCol, Color emissive, bool hasEmissive)[Math.Max(1, matCount)];
            if (matCount == 0)
            {
                var defMat = MakeUrpMaterial(Color.white, 0.1f, 0.5f, null, null);
                ownedOut.Add(defMat);
                builtMats[0] = (defMat, Color.white, Color.black, false);
            }
            else
            {
                for (int m = 0; m < matCount; ++m)
                {
                    var md = materials[m] as Dictionary<string, object>;
                    Color baseCol = Color.white;
                    float metallic = 0.1f;
                    float roughness = 0.6f;
                    Texture2D baseTex = null;
                    if (md != null && md.TryGetValue("pbrMetallicRoughness", out object pbrObj) &&
                        pbrObj is Dictionary<string, object> pbr)
                    {
                        // glTF factors are linear; Unity material colours are sRGB.
                        baseCol = GetColor(pbr, "baseColorFactor", Color.white).gamma;
                        metallic = GetFloat(pbr, "metallicFactor", 0.1f);
                        roughness = GetFloat(pbr, "roughnessFactor", 0.6f);
                        if (pbr.TryGetValue("baseColorTexture", out object bctObj) &&
                            bctObj is Dictionary<string, object> bct)
                        {
                            int texIdx = GetInt(bct, "index", -1);
                            if (texIdx >= 0 && texIdx < decodedTextures.Length)
                            {
                                baseTex = decodedTextures[texIdx];
                            }
                        }
                    }
                    Color? emissive = null;
                    if (md != null && md.TryGetValue("emissiveFactor", out object emObj) &&
                        emObj is List<object> emList && emList.Count >= 3)
                    {
                        float er = ToFloat(emList[0]);
                        float eg = ToFloat(emList[1]);
                        float eb = ToFloat(emList[2]);
                        if (er > 0.001f || eg > 0.001f || eb > 0.001f)
                        {
                            emissive = new Color(er, eg, eb, 1f);
                        }
                    }
                    var mat = MakeUrpMaterial(baseCol, metallic, 1f - roughness, baseTex, emissive);
                    ownedOut.Add(mat);
                    builtMats[m] = (mat, baseCol, emissive ?? Color.black, emissive.HasValue);
                }
            }

            // Build mesh primitives across all meshes in the glb
            var result = new List<SkollaMeshPart>();
            for (int mi = 0; mi < meshes.Count; ++mi)
            {
                var meshDict = meshes[mi] as Dictionary<string, object>;
                var prims = GetList(meshDict, "primitives");
                if (prims == null) continue;
                for (int pi = 0; pi < prims.Count; ++pi)
                {
                    var prim = prims[pi] as Dictionary<string, object>;
                    if (prim == null || !prim.TryGetValue("attributes", out object attrObj) ||
                        !(attrObj is Dictionary<string, object> attrs))
                    {
                        continue;
                    }
                    int posAcc = GetInt(attrs, "POSITION", -1);
                    if (posAcc < 0) continue;
                    int normAcc = GetInt(attrs, "NORMAL", -1);
                    int uvAcc = GetInt(attrs, "TEXCOORD_0", -1);
                    int idxAcc = GetInt(prim, "indices", -1);
                    int matIdx = Math.Clamp(GetInt(prim, "material", 0), 0, builtMats.Length - 1);

                    Vector3[] positions = ReadVec3FlipZ(accessors, bufferViews, binChunk, posAcc);
                    if (positions == null || positions.Length == 0) continue;

                    Vector3[] normals = normAcc >= 0 ? ReadVec3FlipZ(accessors, bufferViews, binChunk, normAcc) : null;
                    Vector2[] uvs = uvAcc >= 0 ? ReadVec2FlipV(accessors, bufferViews, binChunk, uvAcc) : null;
                    int[] indices = idxAcc >= 0
                        ? ReadIndicesFlipWinding(accessors, bufferViews, binChunk, idxAcc)
                        : SequentialIndicesFlipWinding(positions.Length);

                    var mesh = new Mesh { name = Path.GetFileNameWithoutExtension(path) + $"_{mi}_{pi}" };
                    if (positions.Length > 65535) mesh.indexFormat = IndexFormat.UInt32;
                    mesh.vertices = positions;
                    if (normals != null && normals.Length == positions.Length) mesh.normals = normals;
                    if (uvs != null && uvs.Length == positions.Length) mesh.uv = uvs;
                    mesh.triangles = indices;
                    if (normals == null) mesh.RecalculateNormals();
                    mesh.RecalculateBounds();
                    mesh.UploadMeshData(markNoLongerReadable: true);

                    ownedOut.Add(mesh);
                    var bm = builtMats[matIdx];
                    result.Add(new SkollaMeshPart(mesh, bm.mat, bm.baseCol, bm.emissive, bm.hasEmissive));
                }
            }

            if (result.Count == 0)
            {
                return false;
            }
            parts = result.ToArray();
            return true;
        }

        private static Material MakeUrpMaterial(Color baseColor, float metallic, float smoothness,
                                                Texture2D baseTex, Color? emission)
        {
            var template = Resources.Load<Material>(
                emission.HasValue ? "SkollaDemoLitEmissive" : "SkollaDemoLit");
            var mat = template != null
                ? new Material(template)
                : new Material(Shader.Find("Universal Render Pipeline/Lit"));
            mat.name = "SkollaGlbMaterial";
            mat.enableInstancing = true;
            mat.SetColor("_BaseColor", baseColor);
            mat.SetFloat("_Metallic", metallic);
            mat.SetFloat("_Smoothness", Mathf.Clamp01(smoothness));
            if (baseTex != null)
            {
                mat.SetTexture("_BaseMap", baseTex);
            }
            if (emission.HasValue)
            {
                mat.EnableKeyword("_EMISSION");
                mat.SetColor("_EmissionColor", emission.Value * 1.4f);
            }
            return mat;
        }

        private static bool GetAccessorSpan(List<object> accessors, List<object> bufferViews,
                                            int accIdx, out int offset, out int stride, out int count,
                                            out int compType)
        {
            offset = stride = count = compType = 0;
            if (accIdx < 0 || accIdx >= accessors.Count) return false;
            var acc = accessors[accIdx] as Dictionary<string, object>;
            int bvIdx = GetInt(acc, "bufferView", -1);
            if (bvIdx < 0 || bvIdx >= bufferViews.Count) return false;
            var bv = bufferViews[bvIdx] as Dictionary<string, object>;
            offset = GetInt(bv, "byteOffset", 0) + GetInt(acc, "byteOffset", 0);
            stride = GetInt(bv, "byteStride", 0);
            count = GetInt(acc, "count", 0);
            compType = GetInt(acc, "componentType", 0);
            return count > 0;
        }

        private static Vector3[] ReadVec3FlipZ(List<object> accessors, List<object> bufferViews,
                                               byte[] bin, int accIdx)
        {
            if (!GetAccessorSpan(accessors, bufferViews, accIdx, out int off, out int stride,
                                 out int count, out int compType) || compType != 5126)
            {
                return null;
            }
            int step = stride > 0 ? stride : 12;
            var arr = new Vector3[count];
            for (int i = 0; i < count; ++i)
            {
                int p = off + i * step;
                float x = BitConverter.ToSingle(bin, p);
                float y = BitConverter.ToSingle(bin, p + 4);
                float z = BitConverter.ToSingle(bin, p + 8);
                arr[i] = new Vector3(x, y, -z); // RH -> LH mirror across Z
            }
            return arr;
        }

        private static Vector2[] ReadVec2FlipV(List<object> accessors, List<object> bufferViews,
                                               byte[] bin, int accIdx)
        {
            if (!GetAccessorSpan(accessors, bufferViews, accIdx, out int off, out int stride,
                                 out int count, out int compType) || compType != 5126)
            {
                return null;
            }
            int step = stride > 0 ? stride : 8;
            var arr = new Vector2[count];
            for (int i = 0; i < count; ++i)
            {
                int p = off + i * step;
                float u = BitConverter.ToSingle(bin, p);
                float v = BitConverter.ToSingle(bin, p + 4);
                arr[i] = new Vector2(u, 1f - v);
            }
            return arr;
        }

        private static int[] ReadIndicesFlipWinding(List<object> accessors, List<object> bufferViews,
                                                    byte[] bin, int accIdx)
        {
            if (!GetAccessorSpan(accessors, bufferViews, accIdx, out int off, out int stride,
                                 out int count, out int compType))
            {
                return Array.Empty<int>();
            }
            var arr = new int[count];
            int elemSize = compType == 5125 ? 4 : (compType == 5123 ? 2 : 1);
            int step = stride > 0 ? stride : elemSize;
            for (int i = 0; i < count; ++i)
            {
                int p = off + i * step;
                arr[i] = compType == 5125 ? (int)BitConverter.ToUInt32(bin, p)
                       : compType == 5123 ? BitConverter.ToUInt16(bin, p)
                       : bin[p];
            }
            for (int i = 0; i + 2 < count; i += 3)
            {
                (arr[i + 1], arr[i + 2]) = (arr[i + 2], arr[i + 1]);
            }
            return arr;
        }

        private static int[] SequentialIndicesFlipWinding(int count)
        {
            var arr = new int[count];
            for (int i = 0; i + 2 < count; i += 3)
            {
                arr[i] = i;
                arr[i + 1] = i + 2;
                arr[i + 2] = i + 1;
            }
            return arr;
        }

        private static List<object> GetList(Dictionary<string, object> d, string key) =>
            d != null && d.TryGetValue(key, out object v) ? v as List<object> : null;

        private static int GetInt(Dictionary<string, object> d, string key, int def) =>
            d != null && d.TryGetValue(key, out object v) && v is double num ? (int)num : def;

        private static float GetFloat(Dictionary<string, object> d, string key, float def) =>
            d != null && d.TryGetValue(key, out object v) ? ToFloat(v, def) : def;

        private static float ToFloat(object v, float def = 0f) =>
            v is double num ? (float)num : def;

        private static Color GetColor(Dictionary<string, object> d, string key, Color def)
        {
            if (d == null || !d.TryGetValue(key, out object v) || !(v is List<object> list) || list.Count < 3)
                return def;
            float a = list.Count >= 4 ? ToFloat(list[3], 1f) : 1f;
            return new Color(ToFloat(list[0], 1f), ToFloat(list[1], 1f), ToFloat(list[2], 1f), a);
        }

        // Minimal recursive-descent JSON parser (zero external package dependencies).
        private sealed class MiniJson
        {
            private readonly string _s;
            private int _i;

            private MiniJson(string s) => _s = s;

            public static object Parse(string s)
            {
                var p = new MiniJson(s);
                return p.ParseValue();
            }

            private void SkipWs()
            {
                while (_i < _s.Length && char.IsWhiteSpace(_s[_i])) _i++;
            }

            private object ParseValue()
            {
                SkipWs();
                if (_i >= _s.Length) return null;
                char c = _s[_i];
                if (c == '{') return ParseObject();
                if (c == '[') return ParseArray();
                if (c == '"') return ParseString();
                if (c == 't') { _i += 4; return true; }
                if (c == 'f') { _i += 5; return false; }
                if (c == 'n') { _i += 4; return null; }
                return ParseNumber();
            }

            private Dictionary<string, object> ParseObject()
            {
                var d = new Dictionary<string, object>();
                _i++; // '{'
                SkipWs();
                if (_i < _s.Length && _s[_i] == '}') { _i++; return d; }
                while (_i < _s.Length)
                {
                    SkipWs();
                    string key = ParseString();
                    SkipWs();
                    if (_i < _s.Length && _s[_i] == ':') _i++;
                    d[key] = ParseValue();
                    SkipWs();
                    if (_i < _s.Length && _s[_i] == ',') { _i++; continue; }
                    if (_i < _s.Length && _s[_i] == '}') { _i++; break; }
                    break;
                }
                return d;
            }

            private List<object> ParseArray()
            {
                var list = new List<object>();
                _i++; // '['
                SkipWs();
                if (_i < _s.Length && _s[_i] == ']') { _i++; return list; }
                while (_i < _s.Length)
                {
                    list.Add(ParseValue());
                    SkipWs();
                    if (_i < _s.Length && _s[_i] == ',') { _i++; continue; }
                    if (_i < _s.Length && _s[_i] == ']') { _i++; break; }
                    break;
                }
                return list;
            }

            private string ParseString()
            {
                var sb = new StringBuilder();
                _i++; // '"'
                while (_i < _s.Length)
                {
                    char c = _s[_i++];
                    if (c == '"') break;
                    if (c == '\\' && _i < _s.Length)
                    {
                        char e = _s[_i++];
                        switch (e)
                        {
                            case 'n': sb.Append('\n'); break;
                            case 'r': sb.Append('\r'); break;
                            case 't': sb.Append('\t'); break;
                            case 'u' when _i + 4 <= _s.Length:
                                if (int.TryParse(_s.Substring(_i, 4), NumberStyles.HexNumber,
                                                 CultureInfo.InvariantCulture, out int cp))
                                    sb.Append((char)cp);
                                _i += 4;
                                break;
                            default: sb.Append(e); break;
                        }
                    }
                    else
                    {
                        sb.Append(c);
                    }
                }
                return sb.ToString();
            }

            private double ParseNumber()
            {
                int start = _i;
                while (_i < _s.Length && "0123456789+-.eE".IndexOf(_s[_i]) >= 0) _i++;
                double.TryParse(_s.Substring(start, _i - start), NumberStyles.Float,
                                CultureInfo.InvariantCulture, out double val);
                return val;
            }
        }
    }
}
