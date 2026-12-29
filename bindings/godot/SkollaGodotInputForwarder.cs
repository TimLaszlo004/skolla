// SkollaGodotInputForwarder.cs (Godot 4.x C# binding)
//
// Translates Godot InputEvent records (keyboard USB-HID codes, UTF-32 text,
// mouse move/button/scroll, multi-touch, gamepad buttons & sticks, and
// viewport resize) into canonical SkollaInputEvent batches.

using System.Collections.Generic;
using Godot;

namespace SkollaEngine
{
    public sealed class SkollaGodotInputForwarder
    {
        private readonly List<SkollaInputEvent> _events = new(64);
        private readonly Dictionary<int, Vector2> _leftStick = new();
        private readonly Dictionary<int, Vector2> _rightStick = new();
        private readonly HashSet<uint> _heldKeys = new();
        private readonly HashSet<uint> _heldButtons = new();
        private readonly HashSet<(int pad, uint button)> _heldPadButtons = new();
        private Vector2I _sentViewport;

        public List<SkollaInputEvent> DrainEvents(Viewport viewport)
        {
            if (viewport != null)
            {
                Vector2 sizeF = viewport.GetVisibleRect().Size;
                var size = new Vector2I(Mathf.RoundToInt(sizeF.X), Mathf.RoundToInt(sizeF.Y));
                if (size.X > 0 && size.Y > 0 && size != _sentViewport)
                {
                    _sentViewport = size;
                    _events.Add(new SkollaInputEvent
                    {
                        device_type = SkollaInputDevice.Viewport,
                        analog_x = size.X,
                        analog_y = size.Y,
                    });
                }
            }
            return _events;
        }

        public void Clear() => _events.Clear();

        /// <summary>
        /// Releases everything held. Call on focus loss: the releases that
        /// happen while unfocused are never reported.
        /// </summary>
        public void ReleaseAll()
        {
            foreach (uint hid in _heldKeys)
            {
                Release(SkollaInputDevice.Keyboard, hid);
            }
            _heldKeys.Clear();
            foreach (uint button in _heldButtons)
            {
                Release(SkollaInputDevice.Mouse, button);
            }
            _heldButtons.Clear();
            foreach (var (pad, button) in _heldPadButtons)
            {
                Release(SkollaInputDevice.Gamepad, button, (uint)pad);
            }
            _heldPadButtons.Clear();
            CentreSticks(_leftStick, SkollaGamepadAxis.LeftStick);
            CentreSticks(_rightStick, SkollaGamepadAxis.RightStick);
        }

        private void Release(uint device, uint code, uint instance = 0u) =>
            _events.Add(new SkollaInputEvent
            {
                device_type = device,
                code = code,
                action = SkollaInputAction.Release,
                device_instance_id = instance,
            });

        private void CentreSticks(Dictionary<int, Vector2> sticks, uint axis)
        {
            foreach (var (pad, value) in sticks)
            {
                if (value == Vector2.Zero) continue;
                _events.Add(new SkollaInputEvent
                {
                    device_type = SkollaInputDevice.Gamepad,
                    code = axis,
                    action = SkollaInputAction.Move,
                    device_instance_id = (uint)pad,
                });
            }
            sticks.Clear();
        }

        public void OnInputEvent(InputEvent ev)
        {
            // Godot also turns touches into mouse events; forwarding both would
            // click the UI twice (and toggle a button back).
            if (ev is InputEventMouse && ev.Device == (int)InputEvent.DeviceIdEmulation)
            {
                return;
            }

            uint mods = ExtractModifiers(ev);

            switch (ev)
            {
                case InputEventKey key:
                {
                    Key phys = key.PhysicalKeycode != Key.None ? key.PhysicalKeycode : key.Keycode;
                    uint hid = MapKey(phys);
                    if (hid != 0u)
                    {
                        if (key.Pressed) _heldKeys.Add(hid);
                        else _heldKeys.Remove(hid);
                        uint action = key.Pressed
                            ? (key.Echo ? SkollaInputAction.Repeat : SkollaInputAction.Press)
                            : SkollaInputAction.Release;
                        _events.Add(new SkollaInputEvent
                        {
                            device_type = SkollaInputDevice.Keyboard,
                            code = hid,
                            action = action,
                            modifiers = mods,
                        });
                    }
                    if (key.Pressed && key.Unicode >= 32 && key.Unicode != 127)
                    {
                        _events.Add(new SkollaInputEvent
                        {
                            device_type = SkollaInputDevice.Text,
                            code = (uint)key.Unicode,
                            action = SkollaInputAction.Press,
                            modifiers = mods,
                        });
                    }
                    break;
                }

                case InputEventMouseMotion mm:
                {
                    if (Input.MouseMode == Input.MouseModeEnum.Captured)
                    {
                        _events.Add(new SkollaInputEvent
                        {
                            device_type = SkollaInputDevice.Mouse,
                            code = SkollaMouseMotion.Relative,
                            action = SkollaInputAction.Move,
                            analog_x = mm.Relative.X,
                            analog_y = mm.Relative.Y,
                            modifiers = mods,
                        });
                    }
                    else
                    {
                        _events.Add(new SkollaInputEvent
                        {
                            device_type = SkollaInputDevice.Mouse,
                            code = SkollaMouseMotion.Absolute,
                            action = SkollaInputAction.Move,
                            analog_x = mm.Position.X,
                            analog_y = mm.Position.Y,
                            modifiers = mods,
                        });
                    }
                    break;
                }

                case InputEventMouseButton mb:
                {
                    if (mb.ButtonIndex == MouseButton.WheelUp || mb.ButtonIndex == MouseButton.WheelDown ||
                        mb.ButtonIndex == MouseButton.WheelLeft || mb.ButtonIndex == MouseButton.WheelRight)
                    {
                        if (!mb.Pressed) break;
                        float factor = mb.Factor > 0f ? mb.Factor : 1f;
                        float sx = mb.ButtonIndex == MouseButton.WheelLeft ? -factor
                                 : mb.ButtonIndex == MouseButton.WheelRight ? factor : 0f;
                        float sy = mb.ButtonIndex == MouseButton.WheelUp ? -factor
                                 : mb.ButtonIndex == MouseButton.WheelDown ? factor : 0f;
                        _events.Add(new SkollaInputEvent
                        {
                            device_type = SkollaInputDevice.Mouse,
                            code = 0u,
                            action = SkollaInputAction.Scroll,
                            analog_x = sx,
                            analog_y = sy,
                            modifiers = mods,
                        });
                        break;
                    }

                    uint btn = mb.ButtonIndex switch
                    {
                        MouseButton.Left => 0u,
                        MouseButton.Right => 1u,
                        MouseButton.Middle => 2u,
                        MouseButton.Xbutton1 => 3u,
                        MouseButton.Xbutton2 => 4u,
                        _ => 0xFFFFFFFFu,
                    };
                    if (btn != 0xFFFFFFFFu)
                    {
                        if (mb.Pressed) _heldButtons.Add(btn);
                        else _heldButtons.Remove(btn);
                        // Sync cursor position before button press/release
                        _events.Add(new SkollaInputEvent
                        {
                            device_type = SkollaInputDevice.Mouse,
                            code = SkollaMouseMotion.Absolute,
                            action = SkollaInputAction.Move,
                            analog_x = mb.Position.X,
                            analog_y = mb.Position.Y,
                            modifiers = mods,
                        });
                        _events.Add(new SkollaInputEvent
                        {
                            device_type = SkollaInputDevice.Mouse,
                            code = btn,
                            action = mb.Pressed ? SkollaInputAction.Press : SkollaInputAction.Release,
                            modifiers = mods,
                        });
                    }
                    break;
                }

                case InputEventScreenTouch st:
                    _events.Add(new SkollaInputEvent
                    {
                        device_type = SkollaInputDevice.Touch,
                        code = 0u,
                        action = st.Pressed ? SkollaInputAction.Press : SkollaInputAction.Release,
                        analog_x = st.Position.X,
                        analog_y = st.Position.Y,
                        device_instance_id = (uint)st.Index,
                    });
                    break;

                case InputEventScreenDrag sd:
                    _events.Add(new SkollaInputEvent
                    {
                        device_type = SkollaInputDevice.Touch,
                        code = 0u,
                        action = SkollaInputAction.Move,
                        analog_x = sd.Position.X,
                        analog_y = sd.Position.Y,
                        device_instance_id = (uint)sd.Index,
                    });
                    break;

                case InputEventJoypadButton jb:
                {
                    uint gp = MapJoyButton(jb.ButtonIndex);
                    if (gp != 0xFFFFFFFFu)
                    {
                        if (jb.Pressed) _heldPadButtons.Add((jb.Device, gp));
                        else _heldPadButtons.Remove((jb.Device, gp));
                        _events.Add(new SkollaInputEvent
                        {
                            device_type = SkollaInputDevice.Gamepad,
                            code = gp,
                            action = jb.Pressed ? SkollaInputAction.Press : SkollaInputAction.Release,
                            device_instance_id = (uint)jb.Device,
                        });
                    }
                    break;
                }

                case InputEventJoypadMotion jm:
                {
                    int dev = jm.Device;
                    switch (jm.Axis)
                    {
                        case JoyAxis.LeftX:
                        case JoyAxis.LeftY:
                        {
                            _leftStick.TryGetValue(dev, out Vector2 s);
                            if (jm.Axis == JoyAxis.LeftX) s.X = jm.AxisValue;
                            else s.Y = -jm.AxisValue; // canonical Y is up-positive
                            _leftStick[dev] = s;
                            _events.Add(new SkollaInputEvent
                            {
                                device_type = SkollaInputDevice.Gamepad,
                                code = SkollaGamepadAxis.LeftStick,
                                action = SkollaInputAction.Move,
                                analog_x = s.X,
                                analog_y = s.Y,
                                device_instance_id = (uint)dev,
                            });
                            break;
                        }
                        case JoyAxis.RightX:
                        case JoyAxis.RightY:
                        {
                            _rightStick.TryGetValue(dev, out Vector2 s);
                            if (jm.Axis == JoyAxis.RightX) s.X = jm.AxisValue;
                            else s.Y = -jm.AxisValue;
                            _rightStick[dev] = s;
                            _events.Add(new SkollaInputEvent
                            {
                                device_type = SkollaInputDevice.Gamepad,
                                code = SkollaGamepadAxis.RightStick,
                                action = SkollaInputAction.Move,
                                analog_x = s.X,
                                analog_y = s.Y,
                                device_instance_id = (uint)dev,
                            });
                            break;
                        }
                        case JoyAxis.TriggerLeft:
                            _events.Add(new SkollaInputEvent
                            {
                                device_type = SkollaInputDevice.Gamepad,
                                code = SkollaGamepadAxis.LeftTrigger,
                                action = SkollaInputAction.Move,
                                analog_x = Mathf.Clamp(jm.AxisValue, 0f, 1f),
                                device_instance_id = (uint)dev,
                            });
                            break;
                        case JoyAxis.TriggerRight:
                            _events.Add(new SkollaInputEvent
                            {
                                device_type = SkollaInputDevice.Gamepad,
                                code = SkollaGamepadAxis.RightTrigger,
                                action = SkollaInputAction.Move,
                                analog_x = Mathf.Clamp(jm.AxisValue, 0f, 1f),
                                device_instance_id = (uint)dev,
                            });
                            break;
                    }
                    break;
                }
            }
        }

        private static uint ExtractModifiers(InputEvent ev)
        {
            if (ev is not InputEventWithModifiers m) return 0u;
            uint mods = 0u;
            if (m.ShiftPressed) mods |= SkollaInputModifier.Shift;
            if (m.CtrlPressed) mods |= SkollaInputModifier.Ctrl;
            if (m.AltPressed) mods |= SkollaInputModifier.Alt;
            if (m.SkollaPressed) mods |= SkollaInputModifier.Skolla;
            return mods;
        }

        private static uint MapJoyButton(JoyButton btn) => btn switch
        {
            JoyButton.A => 0u,
            JoyButton.B => 1u,
            JoyButton.X => 2u,
            JoyButton.Y => 3u,
            JoyButton.LeftShoulder => 4u,
            JoyButton.RightShoulder => 5u,
            JoyButton.Back => 8u,
            JoyButton.Start => 9u,
            JoyButton.LeftStick => 10u,
            JoyButton.RightStick => 11u,
            JoyButton.DpadUp => 12u,
            JoyButton.DpadDown => 13u,
            JoyButton.DpadLeft => 14u,
            JoyButton.DpadRight => 15u,
            JoyButton.Guide => 16u,
            _ => 0xFFFFFFFFu,
        };

        private static uint MapKey(Key key)
        {
            if (key >= Key.A && key <= Key.Z) return (uint)(4 + (key - Key.A));
            if (key >= Key.Key1 && key <= Key.Key9) return (uint)(30 + (key - Key.Key1));
            if (key == Key.Key0) return 39u;
            if (key >= Key.F1 && key <= Key.F12) return (uint)(58 + (key - Key.F1));
            if (key >= Key.Kp1 && key <= Key.Kp9) return (uint)(89 + (key - Key.Kp1));
            return key switch
            {
                Key.Enter => 40u,
                Key.Escape => 41u,
                Key.Backspace => 42u,
                Key.Tab => 43u,
                Key.Space => 44u,
                Key.Minus => 45u,
                Key.Equal => 46u,
                Key.Bracketleft => 47u,
                Key.Bracketright => 48u,
                Key.Backslash => 49u,
                Key.Semicolon => 51u,
                Key.Apostrophe => 52u,
                Key.Quoteleft => 53u,
                Key.Comma => 54u,
                Key.Period => 55u,
                Key.Slash => 56u,
                Key.Capslock => 57u,
                Key.Insert => 73u,
                Key.Home => 74u,
                Key.Pageup => 75u,
                Key.Delete => 76u,
                Key.End => 77u,
                Key.Pagedown => 78u,
                Key.Right => 79u,
                Key.Left => 80u,
                Key.Down => 81u,
                Key.Up => 82u,
                Key.KpEnter => 88u,
                Key.Kp0 => 98u,
                Key.KpPeriod => 99u,
                Key.Ctrl => 224u,
                Key.Shift => 225u,
                Key.Alt => 226u,
                Key.Skolla => 227u,
                _ => 0u,
            };
        }
    }
}
