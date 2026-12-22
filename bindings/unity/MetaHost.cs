// MetaHost.cs
//
// The host-side half of the architecture: it owns the engine lifecycle,
// forwards raw InputSystem events in batches, steps the headless
// simulation, polls the ONE per-frame snapshot, and drains the lifecycle
// command queue (REGISTER_ASSET / INSTANTIATE / DESTROY).
//
// Data flow (strictly one-way, plan pillar 1):
//   Unity input -> meta_engine_push_input -> engine step
//   -> meta_engine_swap_and_poll -> renderer reads the flat transform array.
// The host NEVER queries entity state back from the engine per-entity.

using System;
using System.Collections.Generic;
using UnityEngine;
using UnityEngine.InputSystem;

namespace MetaEngine
{
    /// <summary>Host bookkeeping for one REGISTER_ASSET command.</summary>
    public class MetaAsset
    {
        public uint id;
        public string name;
        public bool resolved; // mesh + material assigned by the demo layer
    }

    /// <summary>
    /// Drives the Meta-Engine through the C-ABI, once per frame.
    /// Attach once; the demo layer (MetaUnityDemo) feeds it visual content
    /// and reads the snapshot for rendering.
    /// </summary>
    public sealed class MetaHost : IDisposable
    {
        private IntPtr _engine = IntPtr.Zero;
        private readonly MetaInputEvent[] _inputScratch = new MetaInputEvent[16];

        // Read-side state of the last poll. Valid until the next
        // SwapAndPoll - the renderer consumes it in the same frame.
        public MetaFrameSnapshot Snapshot;
        public bool HasSnapshot { get; private set; }

        // Command-queue bookkeeping (host side of the contract).
        public readonly Dictionary<uint, MetaAsset> Assets = new Dictionary<uint, MetaAsset>();
        public uint InstancesAlive { get; private set; }
        public uint CommandsProcessed { get; private set; }
        public uint InputsForwarded { get; private set; }

        public uint TransformCount => HasSnapshot ? Snapshot.transform_count : 0;

        /// <summary>Debug/inspection helper: copies one transform out of the
        /// snapshot (valid during the frame it is read).</summary>
        public bool TryGetTransform(uint index, out MetaRenderTransform t)
        {
            unsafe
            {
                if (!HasSnapshot || index >= Snapshot.transform_count)
                {
                    t = default;
                    return false;
                }
                t = Snapshot.transforms[index];
                return true;
            }
        }

        public MetaHost(string projectRoot, bool compiledMode)
        {
            _engine = MetaNative.meta_engine_create(projectRoot, compiledMode ? 1u : 0u);
            if (_engine == IntPtr.Zero)
            {
                throw new InvalidOperationException(
                    "meta_engine_create failed (native library missing or failed to load - " +
                    "check Assets/Plugins/x86_64/meta_engine.so import settings).");
            }
        }

        public void Dispose()
        {
            if (_engine != IntPtr.Zero)
            {
                MetaNative.meta_engine_destroy(_engine);
                _engine = IntPtr.Zero;
                HasSnapshot = false;
            }
        }

        /// <summary>One full frame: forward input, step, poll, drain commands.</summary>
        public void Frame(float deltaTime)
        {
            ForwardKeyboard(deltaTime);
            MetaNative.meta_engine_step(_engine, deltaTime);
            MetaNative.meta_engine_swap_and_poll(_engine, ref Snapshot);
            HasSnapshot = true;
            ProcessCommands();
        }

        /// <summary>
        /// Batches held keys into raw MetaInputEvents and pushes them in one
        /// call - the host's entire input work per frame, no per-event engine
        /// callbacks. Key codes come from the shared MetaKey namespace.
        /// </summary>
        private void ForwardKeyboard(float deltaTime)
        {
            // delta is unused; per-key hold state is already current.
            _ = deltaTime;

            var kb = Keyboard.current;
            if (kb == null)
            {
                return;
            }

            uint count = 0;
            void Push(uint code, bool pressed)
            {
                if (pressed && count < _inputScratch.Length)
                {
                    _inputScratch[count].device_type = MetaInputDevice.Keyboard;
                    _inputScratch[count].code = code;
                    _inputScratch[count].analog_x = 0f;
                    _inputScratch[count].analog_y = 0f;
                    _inputScratch[count].action = MetaInputAction.Press;
                    _inputScratch[count].modifiers = 0;
                    _inputScratch[count].padding0 = 0;
                    _inputScratch[count].padding1 = 0;
                    count++;
                }
            }

            // Wave controls (host-defined codes, engine-side demo system).
            Push(MetaKey.W, kb.wKey.isPressed);
            Push(MetaKey.S, kb.sKey.isPressed);
            Push(MetaKey.A, kb.aKey.isPressed);
            Push(MetaKey.D, kb.dKey.isPressed);
            Push(MetaKey.Up, kb.upArrowKey.isPressed);
            Push(MetaKey.Down, kb.downArrowKey.isPressed);
            Push(MetaKey.Left, kb.leftArrowKey.isPressed);
            Push(MetaKey.Right, kb.rightArrowKey.isPressed);

            if (count > 0)
            {
                MetaNative.meta_engine_push_input(_engine, _inputScratch, count);
                InputsForwarded += count;
            }
        }

        /// <summary>
        /// Honors the engine's lifecycle commands: registers assets from the
        /// string arena, tracks instance lifetimes. A production host starts
        /// async asset loads here; the demo resolves primitives by name.
        /// </summary>
        private unsafe void ProcessCommands()
        {
            if (!HasSnapshot)
            {
                return;
            }

            var cmds = Snapshot.commands;
            for (uint i = 0; i < Snapshot.command_count; ++i)
            {
                var cmd = cmds[i];
                switch (cmd.type)
                {
                    case MetaCommandType.RegisterAsset:
                    {
                        // Name/URI is NUL-terminated inside the string arena.
                        string name = new string((sbyte*)Snapshot.string_arena + cmd.path_offset);
                        var asset = new MetaAsset { id = cmd.handle_id, name = name };
                        Assets[cmd.handle_id] = asset;
                        OnAssetRegistered?.Invoke(asset);
                        break;
                    }
                    case MetaCommandType.UnregisterAsset:
                        Assets.Remove(cmd.handle_id);
                        break;
                    case MetaCommandType.Instantiate:
                        InstancesAlive++;
                        break;
                    case MetaCommandType.Destroy:
                        InstancesAlive--;
                        break;
                    default:
                        Debug.LogWarning($"MetaHost: unknown command type {cmd.type}");
                        break;
                }
                CommandsProcessed++;
            }
        }

        /// <summary>Raised for every REGISTER_ASSET so the visual layer can
        /// resolve the asset (async load in a production host).</summary>
        public event Action<MetaAsset> OnAssetRegistered;
    }
}
