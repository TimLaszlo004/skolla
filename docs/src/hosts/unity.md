# Unity Host Binding

The reference Unity 6 C# binding lives in `bindings/unity/`. It is **100% generic** (zero game-specific code) and supports Desktop (Linux/Windows/macOS), Android, iOS (`__Internal`), and WebGL (`__Internal`).

---

## Binding Files (`bindings/unity/`)

| File | Responsibility |
|---|---|
| `SkollaNative.cs` | P/Invoke declarations for the 6 C-ABI v3 symbols + exact `[StructLayout]` POD mirrors |
| `SkollaHost.cs` | Engine lifetime, startup ABI validation, thread-safe log routing to `Debug.Log*`, `Frame()`, durable command dispatching, and `LoadAsync()` for multi-engine runtime loading |
| `SkollaInputForwarder.cs` | Translates Unity Input System (keyboard, text, mouse, touch, gamepads) + viewport size into batched `SkollaInputEvent[]` |
| `SkollaInstancedRenderer.cs` | Zero-GC GPU instanced renderer using **Burst-compiled** `TrsToMatrixParallelJob` (`IJobParallelFor`) for parallel RH -> LH matrix packing + `Graphics.RenderMeshInstanced` (1,023 instances/call) with per-instance `tint_rgba` support |
| `SkollaGlbLoader.cs` | Self-contained runtime glTF 2.0 `.glb` parser producing multi-primitive Unity `Mesh` + URP/Standard `Material` parts |
| `SkollaUIRenderer.cs` + `Resources/SkollaUI.shader` | Draws the RmlUi overlay from `OnGUI` with premultiplied alpha blending, one submesh + scissor per `SkollaUIDrawCommand`, and automatic linear-space color handling for WebGL |
| `SkollaAudioPlayer.cs` | Runtime `.wav` loader, Master/Music/SFX/UI bus mixer, addressable voice tracking, and one-shot SFX pool |
| `SkollaUnityDemo.cs` | Drop-in generic `MonoBehaviour` runner (attach to Main Camera; boots from `Application.streamingAssetsPath`; F3 toggles perf overlay) |

---

## Burst RH -> LH Matrix Packing

Because Skolla uses Right-Handed Y-Up space and Unity uses Left-Handed Y-Up space, `SkollaInstancedRenderer` converts every transform in parallel directly out of the engine's immutable snapshot memory into persistent 16-byte-aligned `NativeArray<Matrix4x4>` buffers:

```csharp
[BurstCompile(FloatPrecision.Standard, FloatMode.Fast)]
internal unsafe struct TrsToMatrixParallelJob : IJobParallelFor
{
    [NativeDisableUnsafePtrRestriction] [ReadOnly]  public SkollaRenderTransform* Transforms;
    [NativeDisableUnsafePtrRestriction] [WriteOnly] public float4x4* Matrices;

    public void Execute(int i)
    {
        SkollaRenderTransform t = Transforms[i];
        float3 pos = new float3(t.px, t.py, -t.pz);
        quaternion rot = new quaternion(-t.qx, -t.qy, t.qz, t.qw);
        float3 scale = new float3(t.sx, t.sy, t.sz);
        Matrices[i] = float4x4.TRS(pos, rot, scale);
    }
}
```

---

## Deploying to a Unity Project

### Linux Desktop

```bash
just sync-unity
```

Copies:
- `bindings/unity/*.cs` -> `Assets/SkollaEngine/Scripts/`
- `bindings/unity/Resources/*` -> `Assets/SkollaEngine/Resources/`
- `build-release/libskolla_engine.so` -> `Assets/Plugins/x86_64/skolla_engine.so`
- `demos/vampire_survivors/*` -> `Assets/StreamingAssets/`

### WebGL & iOS Static Plugins

```bash
# WebGL (builds with Unity's bundled Emscripten -> Assets/Plugins/WebGL/libskolla_engine.a)
just sync-unity-webgl

# iOS (on macOS with Xcode -> Assets/Plugins/iOS/libskolla_engine.a)
just sync-unity-ios
```

### Runtime Multi-Engine Loading

To load an additional Skolla package while another is already running:
1. Call `await SkollaHost.LoadAsync(projectRoot, compiledMode)`.
2. Check `host.LoadFailed` (and `host.ErrorCount`).
3. Give each `SkollaHost` its own `SkollaInstancedRenderer` (asset IDs and render handles are per engine) and call `host.Frame()` each Update.
