// SkollaInputForwarder.cs
//
// Translates Unity's Input System into canonical SkollaInputEvent records:
// keyboard (USB HID codes), committed text, mouse (top-left pixels, or raw
// deltas while the cursor is locked), scroll, touch and gamepads. The engine
// decides what the UI consumes; this never filters anything.

using System;
using System.Collections.Generic;
using UnityEngine;
using UnityEngine.InputSystem;
using UnityEngine.InputSystem.Controls;
using UnityEngine.InputSystem.LowLevel;

namespace SkollaEngine
{
    public sealed class SkollaInputForwarder : IDisposable
    {
        // Unity Key -> USB HID usage (SkollaKeyCode).
        private static readonly (Key key, uint code)[] s_keys = BuildKeyTable();

        private const float kStickChange = 0.001f;

        private sealed class PadState
        {
            public Vector2 left, right;
            public float leftTrigger, rightTrigger;
        }

        private readonly List<SkollaInputEvent> _events = new List<SkollaInputEvent>(64);
        private readonly List<uint> _text = new List<uint>();
        private readonly HashSet<uint> _heldKeys = new HashSet<uint>();
        private readonly HashSet<uint> _heldButtons = new HashSet<uint>();
        private readonly Dictionary<uint, Vector2> _touches = new Dictionary<uint, Vector2>();
        private readonly Dictionary<int, PadState> _pads = new Dictionary<int, PadState>();
        private readonly HashSet<(int pad, uint button)> _heldPadButtons = new HashSet<(int, uint)>();

        private Keyboard _textSource;
        private char _highSurrogate;
        private Vector2 _mouse = new Vector2(float.NaN, float.NaN);
        private bool _lostFocus;

        public SkollaInputForwarder()
        {
            Application.focusChanged += OnFocusChanged;
        }

        public void Dispose()
        {
            Application.focusChanged -= OnFocusChanged;
            SubscribeText(null);
        }

        /// <summary>This frame's events, in the order they should be pushed.</summary>
        public List<SkollaInputEvent> Collect()
        {
            _events.Clear();
            SubscribeText(Keyboard.current);
            if (_lostFocus)
            {
                // Releases that happen while unfocused are never reported.
                _lostFocus = false;
                ReleaseAll();
            }
            // Whether an unfocused app receives input is the Input System's setting.
            CollectMouse();
            CollectKeyboard();
            CollectTouch();
            CollectGamepads();
            _text.Clear();
            return _events;
        }

        private void OnFocusChanged(bool focused)
        {
            _lostFocus |= !focused && InputSystem.settings.backgroundBehavior !=
                InputSettings.BackgroundBehavior.IgnoreFocus;
        }

        private void Add(uint device, uint code, uint action, float x = 0f, float y = 0f,
                         uint instance = 0)
        {
            var keyboard = Keyboard.current;
            uint modifiers = 0;
            if (keyboard != null)
            {
                if (keyboard.shiftKey.isPressed) modifiers |= SkollaInputModifier.Shift;
                if (keyboard.ctrlKey.isPressed) modifiers |= SkollaInputModifier.Ctrl;
                if (keyboard.altKey.isPressed) modifiers |= SkollaInputModifier.Alt;
                if (keyboard.leftMetaKey.isPressed || keyboard.rightMetaKey.isPressed)
                {
                    modifiers |= SkollaInputModifier.Skolla;
                }
            }
            _events.Add(new SkollaInputEvent
            {
                device_type = device,
                code = code,
                action = action,
                analog_x = x,
                analog_y = y,
                modifiers = modifiers,
                device_instance_id = instance,
            });
        }

        private void CollectKeyboard()
        {
            var keyboard = Keyboard.current;
            if (keyboard == null)
            {
                return;
            }
            foreach (var (key, code) in s_keys)
            {
                KeyControl control = keyboard[key];
                bool released = control.wasReleasedThisFrame;
                if (released && control.isPressed && _heldKeys.Remove(code))
                {
                    Add(SkollaInputDevice.Keyboard, code, SkollaInputAction.Release);
                    released = false;
                }
                if (control.wasPressedThisFrame)
                {
                    _heldKeys.Add(code);
                    Add(SkollaInputDevice.Keyboard, code, SkollaInputAction.Press);
                }
                if (released && _heldKeys.Remove(code))
                {
                    Add(SkollaInputDevice.Keyboard, code, SkollaInputAction.Release);
                }
            }
            foreach (uint codepoint in _text)
            {
                Add(SkollaInputDevice.Text, codepoint, SkollaInputAction.Press);
            }
        }

        private void SubscribeText(Keyboard keyboard)
        {
            if (ReferenceEquals(keyboard, _textSource))
            {
                return;
            }
            if (_textSource != null)
            {
                _textSource.onTextInput -= OnText;
            }
            _textSource = keyboard;
            if (_textSource != null)
            {
                _textSource.onTextInput += OnText;
            }
        }

        private void OnText(char c)
        {
            if (char.IsHighSurrogate(c))
            {
                _highSurrogate = c;
            }
            else if (char.IsLowSurrogate(c))
            {
                if (_highSurrogate != 0)
                {
                    _text.Add((uint)char.ConvertToUtf32(_highSurrogate, c));
                }
                _highSurrogate = '\0';
            }
            else if (!char.IsControl(c)) // editing keys arrive as key events
            {
                _text.Add(c);
            }
        }

        private void CollectMouse()
        {
            var mouse = Mouse.current;
            if (mouse == null)
            {
                return;
            }
            Vector2 position = mouse.position.ReadValue();
            var cursor = new Vector2(position.x, Screen.height - position.y); // top-left origin
            if (Cursor.lockState == CursorLockMode.Locked)
            {
                Vector2 delta = mouse.delta.ReadValue();
                if (delta != Vector2.zero)
                {
                    Add(SkollaInputDevice.Mouse, SkollaMouseMotion.Relative, SkollaInputAction.Move,
                        delta.x, -delta.y);
                }
            }
            else if (cursor != _mouse)
            {
                _mouse = cursor;
                Add(SkollaInputDevice.Mouse, SkollaMouseMotion.Absolute, SkollaInputAction.Move,
                    cursor.x, cursor.y);
            }

            CollectButton(mouse.leftButton, 0);
            CollectButton(mouse.rightButton, 1);
            CollectButton(mouse.middleButton, 2);
            CollectButton(mouse.backButton, 3);
            CollectButton(mouse.forwardButton, 4);

            Vector2 scroll = mouse.scroll.ReadValue();
            if (scroll != Vector2.zero)
            {
                // One unit per wheel notch (platform-native settings report 120).
                if (Mathf.Abs(scroll.y) >= 20f || Mathf.Abs(scroll.x) >= 20f)
                {
                    scroll /= 120f;
                }
                Add(SkollaInputDevice.Mouse, 0, SkollaInputAction.Scroll, scroll.x, -scroll.y);
            }
        }

        private void CollectButton(ButtonControl button, uint code)
        {
            bool released = button.wasReleasedThisFrame;
            // Released and pressed again within one frame: the release of the
            // old press must go first, or the new one would end as released.
            if (released && button.isPressed && _heldButtons.Remove(code))
            {
                Add(SkollaInputDevice.Mouse, code, SkollaInputAction.Release);
                released = false;
            }
            if (button.wasPressedThisFrame)
            {
                _heldButtons.Add(code);
                Add(SkollaInputDevice.Mouse, code, SkollaInputAction.Press);
            }
            if (released && _heldButtons.Remove(code))
            {
                Add(SkollaInputDevice.Mouse, code, SkollaInputAction.Release);
            }
        }

        private void CollectTouch()
        {
            var screen = Touchscreen.current;
            if (screen == null)
            {
                return;
            }
            foreach (TouchControl touch in screen.touches)
            {
                uint finger = (uint)touch.touchId.ReadValue();
                Vector2 raw = touch.position.ReadValue();
                var position = new Vector2(raw.x, Screen.height - raw.y);
                if (touch.press.wasPressedThisFrame)
                {
                    _touches[finger] = position;
                    Add(SkollaInputDevice.Touch, 0, SkollaInputAction.Press,
                        position.x, position.y, finger);
                }
                else if (_touches.TryGetValue(finger, out Vector2 last) && last != position)
                {
                    _touches[finger] = position;
                    Add(SkollaInputDevice.Touch, 0, SkollaInputAction.Move,
                        position.x, position.y, finger);
                }
                if (touch.press.wasReleasedThisFrame && _touches.Remove(finger))
                {
                    Add(SkollaInputDevice.Touch, 0, SkollaInputAction.Release,
                        position.x, position.y, finger);
                }
            }
        }

        private void CollectGamepads()
        {
            foreach (Gamepad pad in Gamepad.all)
            {
                int id = pad.deviceId;
                if (!_pads.TryGetValue(id, out PadState state))
                {
                    _pads[id] = state = new PadState();
                }
                CollectPadButton(pad.buttonSouth, id, 0);
                CollectPadButton(pad.buttonEast, id, 1);
                CollectPadButton(pad.buttonWest, id, 2);
                CollectPadButton(pad.buttonNorth, id, 3);
                CollectPadButton(pad.leftShoulder, id, 4);
                CollectPadButton(pad.rightShoulder, id, 5);
                CollectPadButton(pad.leftTrigger, id, 6);
                CollectPadButton(pad.rightTrigger, id, 7);
                CollectPadButton(pad.selectButton, id, 8);
                CollectPadButton(pad.startButton, id, 9);
                CollectPadButton(pad.leftStickButton, id, 10);
                CollectPadButton(pad.rightStickButton, id, 11);
                CollectPadButton(pad.dpad.up, id, 12);
                CollectPadButton(pad.dpad.down, id, 13);
                CollectPadButton(pad.dpad.left, id, 14);
                CollectPadButton(pad.dpad.right, id, 15);

                // Raw values: the engine applies deadzones itself.
                CollectAxis(id, SkollaGamepadAxis.LeftStick,
                    pad.leftStick.ReadUnprocessedValue(), ref state.left);
                CollectAxis(id, SkollaGamepadAxis.RightStick,
                    pad.rightStick.ReadUnprocessedValue(), ref state.right);
                CollectTrigger(id, SkollaGamepadAxis.LeftTrigger,
                    pad.leftTrigger.ReadUnprocessedValue(), ref state.leftTrigger);
                CollectTrigger(id, SkollaGamepadAxis.RightTrigger,
                    pad.rightTrigger.ReadUnprocessedValue(), ref state.rightTrigger);
            }
        }

        private void CollectPadButton(ButtonControl button, int pad, uint code)
        {
            if (button.wasPressedThisFrame)
            {
                _heldPadButtons.Add((pad, code));
                Add(SkollaInputDevice.Gamepad, code, SkollaInputAction.Press, instance: (uint)pad);
            }
            if (button.wasReleasedThisFrame && _heldPadButtons.Remove((pad, code)))
            {
                Add(SkollaInputDevice.Gamepad, code, SkollaInputAction.Release, instance: (uint)pad);
            }
        }

        private void CollectAxis(int pad, uint axis, Vector2 value, ref Vector2 last)
        {
            // Always report the exact return to centre.
            if ((value - last).sqrMagnitude < kStickChange * kStickChange &&
                !(value == Vector2.zero && last != Vector2.zero))
            {
                return;
            }
            last = value;
            Add(SkollaInputDevice.Gamepad, axis, SkollaInputAction.Move, value.x, value.y, (uint)pad);
        }

        private void CollectTrigger(int pad, uint axis, float value, ref float last)
        {
            if (Mathf.Abs(value - last) < kStickChange && !(value == 0f && last != 0f))
            {
                return;
            }
            last = value;
            Add(SkollaInputDevice.Gamepad, axis, SkollaInputAction.Move, value, 0f, (uint)pad);
        }

        private void ReleaseAll()
        {
            foreach (uint code in _heldKeys)
            {
                Add(SkollaInputDevice.Keyboard, code, SkollaInputAction.Release);
            }
            _heldKeys.Clear();
            foreach (uint code in _heldButtons)
            {
                Add(SkollaInputDevice.Mouse, code, SkollaInputAction.Release);
            }
            _heldButtons.Clear();
            foreach (var touch in _touches)
            {
                Add(SkollaInputDevice.Touch, 0, SkollaInputAction.Release,
                    touch.Value.x, touch.Value.y, touch.Key);
            }
            _touches.Clear();
            foreach (var (pad, button) in _heldPadButtons)
            {
                Add(SkollaInputDevice.Gamepad, button, SkollaInputAction.Release, instance: (uint)pad);
            }
            _heldPadButtons.Clear();
            foreach (var entry in _pads)
            {
                Vector2 left = entry.Value.left, right = entry.Value.right;
                if (left != Vector2.zero)
                {
                    CollectAxis(entry.Key, SkollaGamepadAxis.LeftStick, Vector2.zero, ref entry.Value.left);
                }
                if (right != Vector2.zero)
                {
                    CollectAxis(entry.Key, SkollaGamepadAxis.RightStick, Vector2.zero, ref entry.Value.right);
                }
            }
        }

        private static (Key, uint)[] BuildKeyTable()
        {
            var table = new List<(Key, uint)>();
            for (int i = 0; i < 26; ++i) table.Add((Key.A + i, (uint)(4 + i)));
            for (int i = 0; i < 9; ++i) table.Add((Key.Digit1 + i, (uint)(30 + i)));
            table.Add((Key.Digit0, 39));
            table.AddRange(new (Key, uint)[]
            {
                (Key.Enter, 40), (Key.Escape, 41), (Key.Backspace, 42), (Key.Tab, 43), (Key.Space, 44),
                (Key.Minus, 45), (Key.Equals, 46), (Key.LeftBracket, 47), (Key.RightBracket, 48),
                (Key.Backslash, 49), (Key.Semicolon, 51), (Key.Quote, 52), (Key.Backquote, 53),
                (Key.Comma, 54), (Key.Period, 55), (Key.Slash, 56), (Key.CapsLock, 57),
                (Key.PrintScreen, 70), (Key.ScrollLock, 71), (Key.Pause, 72), (Key.Insert, 73),
                (Key.Home, 74), (Key.PageUp, 75), (Key.Delete, 76), (Key.End, 77), (Key.PageDown, 78),
                (Key.RightArrow, 79), (Key.LeftArrow, 80), (Key.DownArrow, 81), (Key.UpArrow, 82),
                (Key.NumLock, 83), (Key.NumpadDivide, 84), (Key.NumpadMultiply, 85),
                (Key.NumpadMinus, 86), (Key.NumpadPlus, 87), (Key.NumpadEnter, 88),
                (Key.Numpad0, 98), (Key.NumpadPeriod, 99),
                (Key.LeftCtrl, 224), (Key.LeftShift, 225), (Key.LeftAlt, 226), (Key.LeftMeta, 227),
                (Key.RightCtrl, 228), (Key.RightShift, 229), (Key.RightAlt, 230), (Key.RightMeta, 231),
            });
            for (int i = 0; i < 12; ++i) table.Add((Key.F1 + i, (uint)(58 + i)));
            for (int i = 0; i < 9; ++i) table.Add((Key.Numpad1 + i, (uint)(89 + i)));
            return table.ToArray();
        }
    }
}
