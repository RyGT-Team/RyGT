// RyGT loader: the Controls page (like GT4Recomp's). CONTROLLER, KEYBOARD and WHEEL tabs, each
// a drawing of the controller or the wheel and pedals: click a part to see what it is on your
// controller, keyboard or wheel, click it again (or Rebind) to change it. Changes save at once:
// the bindings to user\input_config\default.ini (Bindings), the HD rumble, trigger and keyboard
// settings to user\input_config\controller.json (SharedControls), both shared by the two games
// (FEAT-RT-062), and the wheel to ryty-input.ini and the game's own <serial>.ryty-wheel.ini (Wheel).
// SPDX-License-Identifier: GPL-2.0-only

using System;
using System.Collections.Generic;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Text;
using System.Linq;
using System.Runtime.InteropServices;
using System.Windows.Forms;

namespace RyGT
{
    /// Names for controller inputs and keys, as the page shows them.
    static class InputNames
    {
        /// A controller input ("cross", "axis_left_x") the way an Xbox or a PlayStation controller calls it.
        public static string Pad(string input, bool xbox)
        {
            switch (input)
            {
                case null: return "None";
                case "cross": return xbox ? "A" : "Cross";
                case "circle": return xbox ? "B" : "Circle";
                case "square": return xbox ? "X" : "Square";
                case "triangle": return xbox ? "Y" : "Triangle";
                case "l1": return xbox ? "LB" : "L1";
                case "r1": return xbox ? "RB" : "R1";
                case "l2": return xbox ? "LT" : "L2";
                case "r2": return xbox ? "RT" : "R2";
                case "l3": return xbox ? "LS click" : "L3";
                case "r3": return xbox ? "RS click" : "R3";
                case "options": return xbox ? "Menu" : "Options";
                case "back": return xbox ? "View" : "Share";
                case "pad_up": return "D-pad up";
                case "pad_down": return "D-pad down";
                case "pad_left": return "D-pad left";
                case "pad_right": return "D-pad right";
                case "lpaddle_high": return "Paddle 1";
                case "rpaddle_high": return "Paddle 2";
                case "lpaddle_low": return "Paddle 3";
                case "rpaddle_low": return "Paddle 4";
                case "qam": return xbox ? "Guide" : "PS button";
                case "axis_left_x": return "Left stick " + Dark.Or("\u2194", "X");
                case "axis_left_y": return "Left stick " + Dark.Or("\u2195", "Y");
                case "axis_right_x": return "Right stick " + Dark.Or("\u2194", "X");
                case "axis_right_y": return "Right stick " + Dark.Or("\u2195", "Y");
            }
            return input;
        }

        /// The short form for the drawing's labels ("A", "LT", "↑", "LS ↔").
        public static string PadShort(string input, bool xbox)
        {
            switch (input)
            {
                case null: return "-";
                case "l3": return xbox ? "LS" : "L3";
                case "r3": return xbox ? "RS" : "R3";
                case "pad_up": return Dark.Or("\u2191", "Up");
                case "pad_down": return Dark.Or("\u2193", "Down");
                case "pad_left": return Dark.Or("\u2190", "Left");
                case "pad_right": return Dark.Or("\u2192", "Right");
                case "lpaddle_high": return "P1";
                case "rpaddle_high": return "P2";
                case "lpaddle_low": return "P3";
                case "rpaddle_low": return "P4";
                case "qam": return xbox ? "Guide" : "PS";
                case "axis_left_x": return "LS " + Dark.Or("\u2194", "X");
                case "axis_left_y": return "LS " + Dark.Or("\u2195", "Y");
                case "axis_right_x": return "RS " + Dark.Or("\u2194", "X");
                case "axis_right_y": return "RS " + Dark.Or("\u2195", "Y");
            }
            return Pad(input, xbox);
        }

        /// A key ("kp2", "lshift") as it is printed on the keyboard ("Num 2", "Left Shift").
        public static string Key(string key)
        {
            if (key == null) return "None";
            if (key.Length == 1) return key.ToUpperInvariant();
            if (key.StartsWith("kp") && key.Length == 3) return "Num " + key[2];
            if (key.Length >= 2 && key[0] == 'f' && char.IsDigit(key[1])) return key.ToUpperInvariant();
            switch (key)
            {
                case "kpperiod": return "Num .";
                case "kpslash": return "Num /";
                case "space": return "Space";
                case "enter": return "Enter";
                case "escape": return "Esc";
                case "backspace": return "Backspace";
                case "tab": return "Tab";
                case "capslock": return "Caps Lock";
                case "lshift": return "Left Shift";
                case "rshift": return "Right Shift";
                case "lctrl": return "Left Ctrl";
                case "rctrl": return "Right Ctrl";
                case "lalt": return "Left Alt";
                case "ralt": return "Right Alt";
                case "up": return Dark.Or("\u2191", "Up");
                case "down": return Dark.Or("\u2193", "Down");
                case "left": return Dark.Or("\u2190", "Left");
                case "right": return Dark.Or("\u2192", "Right");
                case "pgup": return "Page Up";
                case "pgdown": return "Page Down";
                case "grave": return "`";
                case "minus": return "-";
                case "equals": return "=";
                case "lbracket": return "[";
                case "rbracket": return "]";
                case "backslash": return "\\";
                case "semicolon": return ";";
                case "apostrophe": return "'";
                case "comma": return ",";
                case "period": return ".";
                case "slash": return "/";
            }
            return char.ToUpperInvariant(key[0]) + key.Substring(1);
        }

        /// The short form for the drawing's labels.
        public static string KeyShort(string key)
        {
            if (key == null) return "-";
            switch (key)
            {
                case "lshift": return "L Shift";
                case "rshift": return "R Shift";
                case "lctrl": return "L Ctrl";
                case "rctrl": return "R Ctrl";
                case "lalt": return "L Alt";
                case "ralt": return "R Alt";
                case "capslock": return "Caps";
                case "backspace": return "Bksp";
                case "pgup": return "PgUp";
                case "pgdown": return "PgDn";
                case "insert": return "Ins";
                case "delete": return "Del";
            }
            return Key(key);
        }

        /// The bindings file's name for a key pressed in the window, or null for one it cannot bind.
        /// lParam is the key message's lParam: its scan code (bits 16-23) and extended-key flag (bit 24)
        /// tell left from right Shift/Ctrl/Alt without querying global key state.
        public static string FromKeys(Keys keys, IntPtr lParam)
        {
            long lp = lParam.ToInt64();
            bool extended = (lp & (1L << 24)) != 0;
            bool rightShift = ((lp >> 16) & 0xFF) == 0x36;
            var code = keys & System.Windows.Forms.Keys.KeyCode;
            if (code >= System.Windows.Forms.Keys.A && code <= System.Windows.Forms.Keys.Z) return ((char)('a' + (code - System.Windows.Forms.Keys.A))).ToString();
            if (code >= System.Windows.Forms.Keys.D0 && code <= System.Windows.Forms.Keys.D9) return ((char)('0' + (code - System.Windows.Forms.Keys.D0))).ToString();
            if (code >= System.Windows.Forms.Keys.NumPad0 && code <= System.Windows.Forms.Keys.NumPad9) return "kp" + (char)('0' + (code - System.Windows.Forms.Keys.NumPad0));
            if (code >= System.Windows.Forms.Keys.F1 && code <= System.Windows.Forms.Keys.F7) return "f" + (1 + (code - System.Windows.Forms.Keys.F1));
            switch (code)
            {
                case System.Windows.Forms.Keys.Decimal: return "kpperiod";
                case System.Windows.Forms.Keys.Divide: return "kpslash";
                case System.Windows.Forms.Keys.Space: return "space";
                case System.Windows.Forms.Keys.Return: return "enter";
                case System.Windows.Forms.Keys.Back: return "backspace";
                case System.Windows.Forms.Keys.Tab: return "tab";
                case System.Windows.Forms.Keys.CapsLock: return "capslock";
                case System.Windows.Forms.Keys.ShiftKey: return rightShift ? "rshift" : "lshift";
                case System.Windows.Forms.Keys.ControlKey: return extended ? "rctrl" : "lctrl";
                case System.Windows.Forms.Keys.Menu: return extended ? "ralt" : "lalt";
                case System.Windows.Forms.Keys.Up: return "up";
                case System.Windows.Forms.Keys.Down: return "down";
                case System.Windows.Forms.Keys.Left: return "left";
                case System.Windows.Forms.Keys.Right: return "right";
                case System.Windows.Forms.Keys.Insert: return "insert";
                case System.Windows.Forms.Keys.Delete: return "delete";
                case System.Windows.Forms.Keys.Home: return "home";
                case System.Windows.Forms.Keys.End: return "end";
                case System.Windows.Forms.Keys.PageUp: return "pgup";
                case System.Windows.Forms.Keys.PageDown: return "pgdown";
                case System.Windows.Forms.Keys.Oemtilde: return "grave";
                case System.Windows.Forms.Keys.OemMinus: return "minus";
                case System.Windows.Forms.Keys.Oemplus: return "equals";
                case System.Windows.Forms.Keys.OemOpenBrackets: return "lbracket";
                case System.Windows.Forms.Keys.OemCloseBrackets: return "rbracket";
                case System.Windows.Forms.Keys.OemPipe: return "backslash";
                case System.Windows.Forms.Keys.OemSemicolon: return "semicolon";
                case System.Windows.Forms.Keys.OemQuotes: return "apostrophe";
                case System.Windows.Forms.Keys.Oemcomma: return "comma";
                case System.Windows.Forms.Keys.OemPeriod: return "period";
                case System.Windows.Forms.Keys.OemQuestion: return "slash";
            }
            return null;
        }
    }

    /// A plain surface its owner paints (through Paint), without flicker.
    class Canvas : Control
    {
        public Canvas()
        {
            SetStyle(ControlStyles.UserPaint | ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.ResizeRedraw, true);
        }
    }

    /// A drop-down entry: the value it stands for and how it reads.
    class Choice
    {
        public string Value, Text;
        public override string ToString() { return Text; }
    }

    /// The CONTROLLER / KEYBOARD / WHEEL switch: a white pill slides to the open tab.
    class Segmented : Control
    {
        readonly string[] items;
        int selected, hover = -1, version;
        float at; // where the pill is, in tabs (slides between them)
        public event EventHandler SelectedIndexChanged;

        public Segmented(params string[] items)
        {
            this.items = items;
            SetStyle(ControlStyles.UserPaint | ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer |
                     ControlStyles.ResizeRedraw | ControlStyles.SupportsTransparentBackColor, true);
            BackColor = Color.Transparent;
            Cursor = Cursors.Hand;
            Size = new Size(110 * items.Length + 8, 46);
        }

        public int SelectedIndex
        {
            get { return selected; }
            set
            {
                if (value == selected) return;
                float from = at;
                selected = value;
                int mine = ++version, start = Environment.TickCount;
                if (!IsHandleCreated || !Visible) at = value;
                else
                    Anim.Run(() =>
                    {
                        if (mine != version || IsDisposed) return false;
                        float t = Math.Min(1, (Environment.TickCount - start) / 180f);
                        at = from + (selected - from) * Anim.Ease(t);
                        Invalidate();
                        return t < 1;
                    });
                Invalidate();
                if (SelectedIndexChanged != null) SelectedIndexChanged(this, EventArgs.Empty);
            }
        }

        float Slot { get { return (Width - 8) / (float)items.Length; } }

        int IndexAt(int x) { return Math.Max(0, Math.Min(items.Length - 1, (int)((x - 4) / Slot))); }

        protected override void OnMouseMove(MouseEventArgs e) { base.OnMouseMove(e); int h = IndexAt(e.X); if (h != hover) { hover = h; Invalidate(); } }
        protected override void OnMouseLeave(EventArgs e) { base.OnMouseLeave(e); hover = -1; Invalidate(); }
        protected override void OnMouseDown(MouseEventArgs e) { base.OnMouseDown(e); if (e.Button == MouseButtons.Left) SelectedIndex = IndexAt(e.X); }
        protected override void OnGotFocus(EventArgs e) { base.OnGotFocus(e); Invalidate(); }
        protected override void OnLostFocus(EventArgs e) { base.OnLostFocus(e); Invalidate(); }
        protected override bool IsInputKey(Keys key) { return key == Keys.Left || key == Keys.Right || base.IsInputKey(key); }
        protected override void OnKeyDown(KeyEventArgs e)
        {
            base.OnKeyDown(e);
            if (e.KeyCode != Keys.Left && e.KeyCode != Keys.Right) return;
            SelectedIndex = Math.Max(0, Math.Min(items.Length - 1, selected + (e.KeyCode == Keys.Left ? -1 : 1)));
            e.Handled = true;
        }

        protected override void OnPaint(PaintEventArgs e)
        {
            var g = e.Graphics;
            Dark.PaintUnder(this, g);
            g.SmoothingMode = SmoothingMode.AntiAlias;
            var r = new RectangleF(0.5f, 0.5f, Width - 1f, Height - 1f);
            Dark.FillRounded(g, Color.FromArgb(14, 15, 19), r, r.Height / 2);
            using (var path = Dark.RoundedRect(r, r.Height / 2))
            using (var pen = new Pen(Focused ? Dark.Accent : Dark.Border))
                g.DrawPath(pen, path);
            var pill = new RectangleF(4 + at * Slot, 4, Slot, Height - 8);
            Dark.FillRounded(g, Color.White, pill, pill.Height / 2);
            for (int i = 0; i < items.Length; ++i)
            {
                var cell = new Rectangle((int)(4 + i * Slot), 0, (int)Slot, Height);
                // The text turns dark as the pill slides under it.
                float under = Math.Max(0, 1 - Math.Abs(at - i));
                Color text = Anim.Mix(i == hover ? Color.FromArgb(214, 218, 226) : Dark.DimText, Dark.Back, under);
                TextRenderer.DrawText(g, Dark.Spaced(items[i]), Dark.Caps(9f), cell, text,
                                      TextFormatFlags.HorizontalCenter | TextFormatFlags.VerticalCenter | TextFormatFlags.NoPrefix);
            }
        }
    }

    /// The device the open tab uses: a green dot when connected, its name and a line under it.
    class DevicePill : Control
    {
        public bool On;
        public string Title = "", Detail = "";

        public DevicePill()
        {
            SetStyle(ControlStyles.UserPaint | ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer |
                     ControlStyles.ResizeRedraw | ControlStyles.SupportsTransparentBackColor, true);
            BackColor = Color.Transparent;
            Size = new Size(220, 46);
        }

        public void Show(bool on, string title, string detail)
        {
            if (on == On && title == Title && detail == Detail) return;
            On = on; Title = title; Detail = detail;
            Invalidate();
        }

        protected override void OnPaint(PaintEventArgs e)
        {
            var g = e.Graphics;
            Dark.PaintUnder(this, g);
            g.SmoothingMode = SmoothingMode.AntiAlias;
            var r = new RectangleF(0.5f, 0.5f, Width - 1f, Height - 1f);
            Dark.FillRounded(g, Color.FromArgb(14, 15, 19), r, r.Height / 2);
            using (var path = Dark.RoundedRect(r, r.Height / 2))
            using (var pen = new Pen(Dark.Border))
                g.DrawPath(pen, path);
            var dot = On ? Color.FromArgb(52, 199, 89) : Color.FromArgb(96, 101, 112);
            if (On) using (var glow = new SolidBrush(Color.FromArgb(50, dot))) g.FillEllipse(glow, 13, Height / 2f - 8, 16, 16);
            using (var fill = new SolidBrush(dot)) g.FillEllipse(fill, 17, Height / 2f - 4, 8, 8);
            using (var bold = Dark.Semibold(9.5f))
                TextRenderer.DrawText(g, Title, bold, new Rectangle(36, 5, Width - 46, 20), Dark.Text,
                                      TextFormatFlags.Left | TextFormatFlags.NoPrefix | TextFormatFlags.EndEllipsis);
            TextRenderer.DrawText(g, Detail, Font, new Rectangle(36, 23, Width - 46, 18), Dark.DimText,
                                  TextFormatFlags.Left | TextFormatFlags.NoPrefix | TextFormatFlags.EndEllipsis);
        }
    }

    /// A small spaced-capitals heading with a line under it, and optionally a note on its right.
    class Heading : Control
    {
        readonly string right;

        public Heading(string text, string right = null)
        {
            this.right = right;
            Text = text;
            SetStyle(ControlStyles.UserPaint | ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer |
                     ControlStyles.ResizeRedraw | ControlStyles.SupportsTransparentBackColor, true);
            BackColor = Color.Transparent;
            Dock = DockStyle.Fill;
            Height = 44;
            Margin = new Padding(0);
            Tag = "heading";
        }

        protected override void OnPaint(PaintEventArgs e)
        {
            var g = e.Graphics;
            Dark.PaintUnder(this, g);
            var r = new Rectangle(0, Height - 24, Width, 18);
            TextRenderer.DrawText(g, Dark.Spaced(Text.ToUpperInvariant()), Dark.Caps(8.5f), r, Dark.Heading, TextFormatFlags.Left | TextFormatFlags.NoPrefix);
            if (right != null)
                TextRenderer.DrawText(g, Dark.Spaced(right.ToUpperInvariant()), Dark.Caps(7.5f), r, Color.FromArgb(96, 101, 112), TextFormatFlags.Right | TextFormatFlags.NoPrefix);
            using (var line = new Pen(Dark.Line)) g.DrawLine(line, 0, Height - 1, Width, Height - 1);
        }
    }

    /// A trigger as the game reads it (after its deadzone): its name, a bar and the percentage.
    class TriggerMeter : Control
    {
        float value;

        public TriggerMeter(string text)
        {
            Text = text;
            SetStyle(ControlStyles.UserPaint | ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer |
                     ControlStyles.ResizeRedraw | ControlStyles.SupportsTransparentBackColor, true);
            BackColor = Color.Transparent;
            Dock = DockStyle.Fill;
            Height = 34;
            Margin = new Padding(0);
        }

        public float Value { get { return value; } set { if (Math.Abs(value - this.value) > 0.001f) { this.value = value; Invalidate(); } } }

        protected override void OnPaint(PaintEventArgs e)
        {
            var g = e.Graphics;
            Dark.PaintUnder(this, g);
            g.SmoothingMode = SmoothingMode.AntiAlias;
            TextRenderer.DrawText(g, Text, Dark.Caps(10f), new Rectangle(0, 0, 40, Height), Dark.Text, TextFormatFlags.Left | TextFormatFlags.VerticalCenter);
            var track = new RectangleF(48, Height / 2f - 3, Math.Max(10, Width - 48 - 52), 6);
            Dark.FillRounded(g, Dark.Field, track, 3);
            if (value <= 0)
            {
                // Hatched while the game reads nothing.
                using (var hatch = new HatchBrush(HatchStyle.WideUpwardDiagonal, Color.FromArgb(70, 74, 84), Dark.Field))
                    g.FillRectangle(hatch, track.X, track.Y, 24, track.Height);
            }
            else Dark.FillRounded(g, Color.White, new RectangleF(track.X, track.Y, Math.Max(6, track.Width * value), track.Height), 3);
            TextRenderer.DrawText(g, (int)Math.Round(value * 100) + "%", Dark.Caps(9f), new Rectangle(Width - 50, 0, 50, Height), Dark.Text,
                                  TextFormatFlags.Right | TextFormatFlags.VerticalCenter);
        }
    }

    /// A row of the binding card: its name, and one or two drop-downs, or a value and a level bar.
    class SlotRow : Control
    {
        public readonly Label Name_;
        public readonly DarkComboBox First, Second;
        public readonly Label Value;
        public readonly DarkBar Bar;
        public bool Two, Meter, Plain; // Plain: only a text

        public SlotRow()
        {
            SetStyle(ControlStyles.UserPaint | ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.ResizeRedraw, true);
            BackColor = Dark.Card;
            Dock = DockStyle.Fill;
            Height = 44;
            Margin = new Padding(0);
            Name_ = new Label { AutoSize = false, TextAlign = ContentAlignment.MiddleLeft, Tag = "heading", ForeColor = Dark.DimText, BackColor = Color.Transparent };
            First = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, FlatStyle = FlatStyle.Flat, MaxDropDownItems = 14 };
            Second = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, FlatStyle = FlatStyle.Flat, MaxDropDownItems = 14 };
            Value = new Label { AutoSize = false, TextAlign = ContentAlignment.MiddleRight, BackColor = Color.Transparent, AutoEllipsis = true };
            Bar = new DarkBar { Minimum = 0, Maximum = 1000, Height = 8 };
            Controls.AddRange(new Control[] { Name_, First, Second, Value, Bar });
        }

        protected override void OnLayout(LayoutEventArgs e)
        {
            base.OnLayout(e);
            if (Bar == null) return; // (while the constructor makes the controls)
            const int label = 86;
            Name_.SetBounds(0, 0, label, Height - 1);
            int x = label, w = Width - label;
            First.Visible = !Meter && !Plain;
            Second.Visible = !Meter && !Plain && Two;
            Value.Visible = Meter || Plain;
            Bar.Visible = Meter;
            if (Meter)
            {
                Value.SetBounds(x, 4, w, 20);
                Bar.SetBounds(x + 30, 28, w - 30, 8);
                return;
            }
            if (Plain) { Value.SetBounds(x, 0, w, Height - 1); return; }
            int top = (Height - 1 - First.Height) / 2;
            if (Two)
            {
                int a = (w - 6) * 55 / 100;
                First.SetBounds(x, top, a, First.Height);
                Second.SetBounds(x + a + 6, top, w - a - 6, Second.Height);
            }
            else First.SetBounds(x, top, w, First.Height);
        }

        protected override void OnPaint(PaintEventArgs e)
        {
            using (var back = new SolidBrush(BackColor)) e.Graphics.FillRectangle(back, ClientRectangle);
            using (var line = new Pen(Dark.Line)) e.Graphics.DrawLine(line, 0, Height - 1, Width, Height - 1);
        }
    }

    /// A drawing of a controller or a wheel whose parts can be clicked. It is drawn in a fixed
    /// design size (700 x 470) and scaled to fit. Parts in the rotating group (the wheel) turn
    /// with Angle around Pivot.
    abstract class Diagram : Control
    {
        protected const float DW = 700, DH = 470;
        /// The part of the design that is shown.
        protected RectangleF Frame = new RectangleF(0, 0, DW, DH);

        protected class Part
        {
            public string Target;
            public GraphicsPath Shape;
            public bool Group;            // turns with the wheel
            public PointF Chip, Anchor;   // the label's centre and where its line points; no label: Chip empty
            public bool ChipPicking = true;   // whether the label is clickable; a group label is not
            public List<string> ChipFor;   // the targets the label lights up for; empty: the part's own target
            public RectangleF ChipRect;   // as last drawn
            public string Label;          // as last drawn
        }

        protected readonly List<Part> parts = new List<Part>();
        protected string hover;
        public string Selected;
        /// The rotating group's angle (degrees) and centre.
        protected float Angle;
        protected PointF Pivot;
        public event Action<string> Picked;

        protected static readonly Color SelectColor = Color.FromArgb(58, 120, 255);
        protected static readonly Font ChipFont = new Font(Dark.Caps(9f).FontFamily, 11f, FontStyle.Regular, GraphicsUnit.Pixel);
        protected static readonly Font SmallFont = new Font(Dark.Caps(9f).FontFamily, 9f, FontStyle.Regular, GraphicsUnit.Pixel);

        protected Diagram()
        {
            SetStyle(ControlStyles.UserPaint | ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer |
                     ControlStyles.ResizeRedraw | ControlStyles.Selectable, true);
            TabStop = true;
        }

        protected Part Add(string target, GraphicsPath shape, bool group = false)
        {
            var part = new Part { Target = target, Shape = shape, Group = group };
            parts.Add(part);
            return part;
        }

        protected static GraphicsPath Rect(float x, float y, float w, float h, float radius)
        {
            return Dark.RoundedRect(new RectangleF(x, y, w, h), radius);
        }

        protected static GraphicsPath Circle(float cx, float cy, float r)
        {
            var path = new GraphicsPath();
            path.AddEllipse(cx - r, cy - r, r * 2, r * 2);
            return path;
        }

        float scale, ox, oy;

        Matrix View()
        {
            scale = Math.Min(Width / Frame.Width, Height / Frame.Height);
            ox = (Width - Frame.Width * scale) / 2 - Frame.X * scale;
            oy = (Height - Frame.Height * scale) / 2 - Frame.Y * scale;
            var m = new Matrix();
            m.Translate(ox, oy);
            m.Scale(scale, scale);
            return m;
        }

        PointF ToDesign(Point p)
        {
            View().Dispose();
            return new PointF((p.X - ox) / scale, (p.Y - oy) / scale);
        }

        static PointF Turn(PointF p, PointF centre, float degrees)
        {
            double a = degrees * Math.PI / 180, c = Math.Cos(a), s = Math.Sin(a);
            float dx = p.X - centre.X, dy = p.Y - centre.Y;
            return new PointF(centre.X + (float)(dx * c - dy * s), centre.Y + (float)(dx * s + dy * c));
        }

        string TargetAt(Point point)
        {
            var p = ToDesign(point);
            foreach (var part in parts.Where(Shown))
                if (part.ChipPicking && !part.ChipRect.IsEmpty && part.ChipRect.Contains(p)) return part.Target;
            for (int i = parts.Count - 1; i >= 0; --i)
            {
                var part = parts[i];
                if (!Shown(part)) continue;
                var q = part.Group ? Turn(p, Pivot, -Angle) : p;
                if (part.Shape.IsVisible(q)) return part.Target;
            }
            return null;
        }

        protected override void OnMouseMove(MouseEventArgs e)
        {
            base.OnMouseMove(e);
            var at = TargetAt(e.Location);
            Cursor = at != null ? Cursors.Hand : Cursors.Default;
            if (at != hover) { hover = at; Invalidate(); }
        }

        protected override void OnMouseLeave(EventArgs e) { base.OnMouseLeave(e); hover = null; Invalidate(); }

        protected override void OnMouseDown(MouseEventArgs e)
        {
            base.OnMouseDown(e);
            Focus();
            var at = TargetAt(e.Location);
            if (at != null && e.Button == MouseButtons.Left && Picked != null) Picked(at);
        }

        /// What the part does in the game, or null for none.
        protected virtual string TipOf(string target) { return null; }

        /// FEAT-RT-190: a tip above the part under the mouse and above every pressed one, for as long as that lasts.
        void PaintTips(Graphics g)
        {
            var taken = new List<RectangleF>();
            foreach (var part in parts.Where(p => Shown(p) && (p.Target == hover || LiveOf(p.Target) >= 0.5f)))
            {
                var text = TipOf(part.Target);
                if (text == null) continue;
                var b = part.Shape.GetBounds();
                var at = new PointF(b.X + b.Width / 2, b.Y + b.Height / 2);
                if (part.Group) at = Turn(at, Pivot, Angle);
                float w = g.MeasureString(text, ChipFont).Width + 16, h = 24;
                float x = Math.Max(Frame.Left + 2, Math.Min(Frame.Right - w - 2, at.X - w / 2));
                var r = new RectangleF(x, at.Y - Math.Min(b.Width, b.Height) / 2 - h - 5, w, h);
                while (taken.Any(t => t.IntersectsWith(r)) && r.Y > Frame.Top + h) r.Y -= h + 3;
                taken.Add(r);
                Dark.FillRounded(g, Color.FromArgb(238, 241, 246), r, 6);
                using (var brush = new SolidBrush(Color.FromArgb(22, 24, 30)))
                using (var format = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Center, FormatFlags = StringFormatFlags.NoWrap })
                    g.DrawString(text, ChipFont, brush, new RectangleF(r.X, r.Y + 1, r.Width, r.Height), format);
            }
        }

        /// The label next to a part, or null for none.
        protected abstract string LabelOf(string target);
        /// How far a part is pressed right now, 0 to 1.
        protected abstract float LiveOf(string target);
        protected abstract void PaintBody(Graphics g);
        protected virtual void PaintOver(Graphics g) { }
        protected virtual void PaintGroupUnder(Graphics g) { }
        protected virtual void PaintGroupOver(Graphics g) { }
        /// Whether a part belongs to what is shown now.
        protected virtual bool Shown(Part part) { return true; }
        /// Dim a part (a wheel control nothing is mapped to).
        protected virtual bool Dim(string target) { return false; }

        protected override void OnPaint(PaintEventArgs e)
        {
            var g = e.Graphics;
            Dark.PaintUnder(this, g);
            g.SmoothingMode = SmoothingMode.AntiAlias;
            g.TextRenderingHint = TextRenderingHint.AntiAlias;
            using (var view = View()) g.Transform = view;
            // A soft blue light behind the drawing.
            using (var glow = new GraphicsPath())
            {
                glow.AddEllipse(Frame.X + Frame.Width * 0.03f, Frame.Y + Frame.Height * 0.05f, Frame.Width * 0.94f, Frame.Height * 0.85f);
                using (var brush = new PathGradientBrush(glow) { CenterColor = Color.FromArgb(46, 40, 70, 160), SurroundColors = new[] { Color.FromArgb(0, 40, 70, 160) } })
                    g.FillPath(brush, glow);
            }
            PaintBody(g);
            var plain = g.Transform;
            var turned = plain.Clone();
            turned.RotateAt(Angle, Pivot);
            g.Transform = turned;
            PaintGroupUnder(g);
            foreach (var part in parts.Where(p => p.Group && Shown(p))) PaintPart(g, part);
            PaintGroupOver(g);
            g.Transform = plain;
            foreach (var part in parts.Where(p => !p.Group && Shown(p))) PaintPart(g, part);
            PaintOver(g);
            foreach (var part in parts.Where(Shown)) PaintChip(g, part);
            PaintTips(g);
            turned.Dispose();
            plain.Dispose();
        }

        /// The colours of a pressed part.
        protected virtual Color LitTop { get { return Color.FromArgb(170, 176, 190); } }
        protected virtual Color LitBottom { get { return Color.FromArgb(130, 136, 150); } }

        protected virtual void PaintPart(Graphics g, Part part)
        {
            var bounds = part.Shape.GetBounds();
            float live = LiveOf(part.Target);
            bool dim = Dim(part.Target);
            Color top = Color.FromArgb(62, 65, 74), bottom = Color.FromArgb(40, 42, 49);
            if (part.Target == hover) { top = Color.FromArgb(76, 80, 90); bottom = Color.FromArgb(52, 55, 63); }
            if (live > 0) { top = Anim.Mix(top, LitTop, live); bottom = Anim.Mix(bottom, LitBottom, live); }
            if (dim) { top = Color.FromArgb(40, 42, 48); bottom = Color.FromArgb(32, 34, 39); }
            using (var fill = new LinearGradientBrush(new RectangleF(bounds.X, bounds.Y - 1, bounds.Width, bounds.Height + 2), top, bottom, 90f))
                g.FillPath(fill, part.Shape);
            using (var edge = new Pen(dim ? Color.FromArgb(54, 57, 64) : Color.FromArgb(84, 88, 100), 1f))
                g.DrawPath(edge, part.Shape);
            PaintSymbol(g, part, dim);
            if (part.Target == Selected)
            {
                using (var glow = new Pen(Color.FromArgb(70, SelectColor), 7f) { LineJoin = LineJoin.Round }) g.DrawPath(glow, part.Shape);
                using (var line = new Pen(SelectColor, 2.2f) { LineJoin = LineJoin.Round }) g.DrawPath(line, part.Shape);
            }
        }

        /// What is printed on a part (the face buttons' symbols, the arrows, the shoulder names).
        protected virtual void PaintSymbol(Graphics g, Part part, bool dim) { }

        void PaintChip(Graphics g, Part part)
        {
            part.ChipRect = RectangleF.Empty;
            if (part.Chip.IsEmpty) return;
            var text = LabelOf(part.Target);
            if (text == null) return;
            part.Label = text;
            var size = g.MeasureString(text, ChipFont);
            float w = Math.Max(26, size.Width + 14), h = 22;
            // FEAT-RT-190: the label of a part that turns goes round with it, its text upright; it stays inside the picture.
            var chip = part.Group ? Turn(part.Chip, Pivot, Angle) : part.Chip;
            var anchor = part.Group ? Turn(part.Anchor, Pivot, Angle) : part.Anchor;
            if (part.Group && Angle != 0)
                chip = new PointF(Math.Max(Frame.Left + w / 2 + 2, Math.Min(Frame.Right - w / 2 - 2, chip.X)), Math.Max(Frame.Top + h / 2 + 2, Math.Min(Frame.Bottom - h / 2 - 2, chip.Y)));
            var r = new RectangleF(chip.X - w / 2, chip.Y - h / 2, w, h);
            bool on = part.ChipFor == null ? part.Target == Selected : part.ChipFor.Contains(Selected);
            bool over = part.ChipFor == null ? part.Target == hover : part.ChipFor.Contains(hover);
            // The line from the label to the part, starting at the label's nearest edge.
            var from = new PointF(Math.Max(r.Left, Math.Min(r.Right, anchor.X)), Math.Max(r.Top, Math.Min(r.Bottom, anchor.Y)));
            using (var line = new Pen(on ? SelectColor : Color.FromArgb(78, 84, 96), 1f)) g.DrawLine(line, from, anchor);
            Color fill = on ? Color.FromArgb(34, 84, 214) : over ? Color.FromArgb(34, 37, 44) : Color.FromArgb(20, 22, 27);
            Color edge = on ? Color.FromArgb(120, 168, 255) : Color.FromArgb(104, 110, 124);
            Dark.FillRounded(g, fill, r, 6);
            using (var path = Dark.RoundedRect(r, 6))
            using (var pen = new Pen(edge, 1.2f))
                g.DrawPath(pen, path);
            using (var brush = new SolidBrush(text == "-" ? Dark.DimText : Color.White))
            using (var format = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Center })
                g.DrawString(text, ChipFont, brush, new RectangleF(r.X, r.Y + 1, r.Width, r.Height), format);
            part.ChipRect = r;
        }

        /// The selected part drawn alone in `r` (the binding card's icon).
        public void PaintIcon(Graphics g, RectangleF r, string target)
        {
            var part = parts.FirstOrDefault(p => p.Target == target);
            if (part == null) return;
            var bounds = part.Shape.GetBounds();
            float s = Math.Min(r.Width * 0.72f / Math.Max(1, bounds.Width), r.Height * 0.72f / Math.Max(1, bounds.Height));
            var old = g.Transform;
            using (var m = new Matrix())
            {
                m.Translate(r.X + r.Width / 2, r.Y + r.Height / 2);
                m.Scale(s, s);
                m.Translate(-(bounds.X + bounds.Width / 2), -(bounds.Y + bounds.Height / 2));
                g.Transform = m;
                using (var fill = new SolidBrush(SelectColor)) g.FillPath(fill, part.Shape);
                using (var line = new Pen(Color.FromArgb(150, 190, 255), 1.5f / s)) g.DrawPath(line, part.Shape);
            }
            g.Transform = old;
        }
    }

    /// The controller: PS4 controls, each labelled with what it is on your controller or keyboard.
    class PadDiagram : Diagram
    {
        public Func<string, string> Label = t => null;
        public Func<string, float> Live = t => 0;
        /// The sticks' positions (-1..1), drawn moved.
        public PointF LeftStick, RightStick;
        readonly GraphicsPath body;

        public PadDiagram()
        {
            Add("l2", Rect(150, 30, 112, 28, 9)).Chip = new PointF(80, 44);
            Add("l1", Rect(144, 62, 124, 24, 8)).Chip = new PointF(80, 74);
            Add("r2", Rect(438, 30, 112, 28, 9)).Chip = new PointF(620, 44);
            Add("r1", Rect(432, 62, 124, 24, 8)).Chip = new PointF(620, 74);
            foreach (var p in parts) p.Anchor = new PointF(p.Chip.X < 350 ? p.Shape.GetBounds().Left : p.Shape.GetBounds().Right, p.Chip.Y);

            body = new GraphicsPath();
            body.AddPath(Rect(112, 92, 476, 276, 86), false);
            foreach (bool right in new[] { false, true })
            {
                Func<float, float> x = v => right ? DW - v : v;
                var grip = new GraphicsPath();
                grip.AddBezier(x(130), 200, x(104), 300, x(112), 420, x(170), 446);
                grip.AddBezier(x(170), 446, x(220), 462, x(258), 400, x(282), 340);
                grip.AddLine(x(282), 340, x(250), 200);
                grip.CloseFigure();
                body.AddPath(grip, false);
            }

            Part part;
            part = Add("pad_up", Rect(216, 161, 28, 36, 5)); part.Chip = new PointF(230, 116); part.Anchor = new PointF(230, 161);
            part = Add("pad_down", Rect(216, 213, 28, 36, 5)); part.Chip = new PointF(230, 294); part.Anchor = new PointF(230, 249);
            part = Add("pad_left", Rect(186, 191, 36, 28, 5)); part.Chip = new PointF(128, 205); part.Anchor = new PointF(186, 205);
            part = Add("pad_right", Rect(238, 191, 36, 28, 5)); part.Chip = new PointF(322, 205); part.Anchor = new PointF(274, 205);
            part = Add("triangle", Circle(470, 160, 19)); part.Chip = new PointF(526, 146); part.Anchor = new PointF(487, 152);
            part = Add("circle", Circle(515, 205, 19)); part.Chip = new PointF(574, 205); part.Anchor = new PointF(534, 205);
            part = Add("cross", Circle(470, 250, 19)); part.Chip = new PointF(470, 294); part.Anchor = new PointF(470, 269);
            part = Add("square", Circle(425, 205, 19)); part.Chip = new PointF(378, 205); part.Anchor = new PointF(406, 205);
            part = Add("touchpad_center", Rect(300, 110, 100, 64, 12)); part.Chip = new PointF(350, 142); part.Anchor = new PointF(350, 142);
            part = Add("options", Rect(414, 116, 12, 28, 6)); part.Chip = new PointF(452, 104); part.Anchor = new PointF(426, 116);
            part = Add("stick_left", Circle(300, 315, 30)); part.Chip = new PointF(300, 398); part.Anchor = new PointF(300, 357);
            part = Add("stick_right", Circle(400, 315, 30)); part.Chip = new PointF(400, 398); part.Anchor = new PointF(400, 357);
        }

        protected override string LabelOf(string target) { return Label(target); }
        protected override float LiveOf(string target) { return Live(target); }

        protected override void PaintBody(Graphics g)
        {
            using (var fill = new LinearGradientBrush(new RectangleF(100, 90, 500, 380), Color.FromArgb(58, 61, 69), Color.FromArgb(30, 32, 38), 90f))
                g.FillPath(fill, body);
            using (var top = new Pen(Color.FromArgb(40, 255, 255, 255), 1.2f)) g.DrawPath(top, body);
            // The wells under the d-pad, the face buttons and the sticks.
            foreach (var well in new[] { new PointF(230, 205), new PointF(470, 205) }) Well(g, well, 70);
            foreach (var well in new[] { new PointF(300, 315), new PointF(400, 315) }) Well(g, well, 42);
            // The middle of the d-pad, Share and the PS button (not bindable).
            Dark.FillRounded(g, Color.FromArgb(44, 46, 54), new RectangleF(216, 191, 28, 28), 3);
            Dark.FillRounded(g, Color.FromArgb(40, 42, 49), new RectangleF(274, 116, 12, 28), 6);
            using (var ps = new SolidBrush(Color.FromArgb(36, 38, 44))) g.FillEllipse(ps, 341, 252, 18, 18);
        }

        static void Well(Graphics g, PointF c, float r)
        {
            using (var path = Circle(c.X, c.Y, r))
            using (var fill = new PathGradientBrush(path) { CenterColor = Color.FromArgb(34, 36, 42), SurroundColors = new[] { Color.FromArgb(22, 23, 28) } })
                g.FillPath(fill, path);
            using (var edge = new Pen(Color.FromArgb(18, 19, 23), 2f)) g.DrawEllipse(edge, c.X - r, c.Y - r, r * 2, r * 2);
        }

        protected override void PaintPart(Graphics g, Part part)
        {
            if (part.Target == "stick_left" || part.Target == "stick_right")
            {
                // The stick's cap, moved by the stick.
                var stick = part.Target == "stick_left" ? LeftStick : RightStick;
                var state = g.Save();
                g.TranslateTransform(stick.X * 10, stick.Y * 10);
                base.PaintPart(g, part);
                var b = part.Shape.GetBounds();
                using (var ring = new Pen(Color.FromArgb(30, 32, 37), 1.5f))
                    for (float r = 10; r <= 22; r += 6) g.DrawEllipse(ring, b.X + b.Width / 2 - r, b.Y + b.Height / 2 - r, r * 2, r * 2);
                g.Restore(state);
                return;
            }
            base.PaintPart(g, part);
        }

        protected override void PaintSymbol(Graphics g, Part part, bool dim)
        {
            var b = part.Shape.GetBounds();
            float cx = b.X + b.Width / 2, cy = b.Y + b.Height / 2;
            Color symbol;
            switch (part.Target)
            {
                case "triangle": symbol = Color.FromArgb(64, 200, 170); break;
                case "circle": symbol = Color.FromArgb(236, 96, 116); break;
                case "cross": symbol = Color.FromArgb(120, 160, 245); break;
                case "square": symbol = Color.FromArgb(222, 128, 206); break;
                default: symbol = Color.FromArgb(200, 204, 212); break;
            }
            using (var pen = new Pen(symbol, 2.2f) { LineJoin = LineJoin.Round, StartCap = LineCap.Round, EndCap = LineCap.Round })
            using (var brush = new SolidBrush(Color.FromArgb(220, 224, 230)))
            using (var format = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Center })
            {
                switch (part.Target)
                {
                    case "triangle": g.DrawPolygon(pen, new[] { new PointF(cx, cy - 8), new PointF(cx + 8, cy + 6), new PointF(cx - 8, cy + 6) }); break;
                    case "circle": g.DrawEllipse(pen, cx - 8, cy - 8, 16, 16); break;
                    case "cross": g.DrawLine(pen, cx - 7, cy - 7, cx + 7, cy + 7); g.DrawLine(pen, cx + 7, cy - 7, cx - 7, cy + 7); break;
                    case "square": g.DrawRectangle(pen, cx - 7, cy - 7, 14, 14); break;
                    case "pad_up": Arrow(g, cx, cy, 0); break;
                    case "pad_right": Arrow(g, cx, cy, 90); break;
                    case "pad_down": Arrow(g, cx, cy, 180); break;
                    case "pad_left": Arrow(g, cx, cy, 270); break;
                    case "l1": case "l2": case "r1": case "r2":
                        g.DrawString(part.Target.ToUpperInvariant(), ChipFont, brush, new RectangleF(b.X, b.Y + 1, b.Width, b.Height), format);
                        break;
                    case "stick_left": case "stick_right":
                        g.DrawString(part.Target == "stick_left" ? "L3" : "R3", SmallFont, brush, new RectangleF(b.X, b.Y + 1, b.Width, b.Height), format);
                        break;
                }
            }
        }

        static void Arrow(Graphics g, float cx, float cy, float degrees)
        {
            var state = g.Save();
            g.TranslateTransform(cx, cy);
            g.RotateTransform(degrees);
            using (var fill = new SolidBrush(Color.FromArgb(150, 156, 168)))
                g.FillPolygon(fill, new[] { new PointF(0, -6), new PointF(5, 2), new PointF(-5, 2) });
            g.Restore(state);
        }
    }

    /// The racing wheel and pedals: the wheel turns with your wheel, the pedals fill as you press them.
    class WheelDiagram : Diagram
    {
        public Func<string, string> Label = t => null;
        public Func<string, float> Live = t => 0;
        public Func<string, bool> Mapped = t => true;

        /// FEAT-RT-176: one of the three is shown at a time, on the Rig page's tab for it.
        public enum View_ { Wheel, Pedals, Shifter }
        static readonly RectangleF[] Frames = { new RectangleF(-10, 0, 560, 470), new RectangleF(420, 145, 360, 310), new RectangleF(420, -33, 360, 310) };
        View_ kind;
        public View_ Kind { get { return kind; } set { kind = value; Frame = Frames[(int)value]; hover = null; Invalidate(); } }
        protected override bool Shown(Part part)
        {
            return kind == (Pedals.Contains(part.Target) ? View_.Pedals : Wheel.GearActions.Contains(part.Target) ? View_.Shifter : View_.Wheel);
        }

        static readonly PointF C = new PointF(270, 232);
        const float R = 190, Thick = 28; // the rim
        static readonly float[] PedalX = { 545, 600, 655 };
        static readonly string[] Pedals = { "Clutch", "Brake", "Throttle" };
        // FEAT-RT-056: the H-shifter gate above the pedals. Gear1..Gear7,GearR map to a 4x2 grid:
        // top row 1 3 5 7, bottom row 2 4 6 R.
        static readonly string[] GearSymbols = { "1", "2", "3", "4", "5", "6", "7", "R" };
        static readonly float[] GearX = { 541, 541, 580, 580, 620, 620, 659, 659 };
        static readonly float[] GearY = { 100, 140, 100, 140, 100, 140, 100, 140 };

        // FEAT-RT-189: one drawing for each base of "Game sees", with every button at the place and size it has on the game's own button
        // page. What carries the buttons is RyGT's own, without anybody's marks. Places are measured on that page from the wheel's middle,
        // in its own units; Scale is how many of them the rim's radius has.
        enum Rim { Round, Flat, Formula }
        sealed class Layout
        {
            public Rim Rim;
            public float Radius = 241;     // the rim's, in the game's units
            public float Bottom = 1;       // Flat: where the rim is cut off, of its radius
            public float Hub;              // the middle's radius
            public float[][] Plates;       // x, y (its middle), width, height, corner: what carries the buttons
            public float[][] Dials;        // x, y, radius: drawn only, RyGT has no control for it
            public float[][] Rollers = new float[0][]; // x, y, width, height, angle: drawn only
            public float[] RightStick;     // x, y, radius: drawn only; lights with the right stick
            public float[] Arrows;         // x, y, reach
            public string Buttons;         // "L2 x y radius; L3 x y width height [angle]; ..."
            public string Beside = "";     // the same, but on the base: they don't turn
            public string Paddles;         // the same, between the middle and the grips; else one pair behind the rim
            public float[][] Shapes = new float[0][]; // x, y, x, y, ...: a plate with slanted sides, its corners rounded
            public float Touch = float.NaN; // where the touchpad's button is, down from the middle
        }
        static readonly Layout G29 = new Layout
        {
            Hub = 60, Arrows = new float[] { -92, -50, 21 },
            Plates = new[] { new float[] { 0, -12, 430, 76, 30 }, new float[] { 0, -32, 262, 104, 34 }, new float[] { 0, 40, 240, 96, 40 }, new float[] { 0, 130, 62, 170, 16 } },
            Dials = new[] { new float[] { -65, 66, 28 }, new float[] { 66, 64, 30 }, new float[] { 0, 111, 7 }, new float[] { 0, 78, 6 } },
            Buttons = "Triangle 93 -66 9; Circle 111 -48 9; Cross 93 -31 9; Square 76 -48 9; L2 -82 4 17 21; R2 82 4 17 21; L3 -111 38 24 16; R3 111 38 24 16; Options 0 94 22 11"
        };
        static readonly Layout T300 = new Layout
        {
            Hub = 33, Arrows = new float[] { -71, -7, 19 },
            Plates = new[] { new float[] { 0, 0, 430, 60, 18 }, new float[] { 0, -6, 272, 136, 34 }, new float[] { 0, 110, 66, 190, 18 } },
            Dials = new[] { new float[] { -79, 43, 11 }, new float[] { 0, 82, 11 } },
            Buttons = "Triangle 72 -21 10; Circle 88 -5 10; Cross 72 11 10; Square 56 -5 10; L2 -115 -56 11; R2 116 -56 11; Options 79 43 11", Beside = "L3 161 214 11; R3 198 214 11"
        };
        static readonly Layout TGt = new Layout
        {
            Hub = 64, Arrows = new float[] { -113, 0, 19 }, RightStick = new float[] { 72, -47, 13 },
            Plates = new[] { new float[] { 0, 0, 430, 64, 18 }, new float[] { 0, 0, 286, 158, 26 }, new float[] { 0, 0, 212, 226, 48 }, new float[] { 0, 130, 90, 150, 14 } },
            Dials = new[] { new float[] { -82, -88, 21 }, new float[] { 82, -88, 21 }, new float[] { -82, 88, 21 }, new float[] { 82, 88, 21 }, new float[] { -72, -47, 13 },
                            new float[] { 0, 100, 8 }, new float[] { -35, 93, 6 }, new float[] { 34, 93, 6 }, new float[] { -130, 27, 5 }, new float[] { 130, 27, 5 } },
            Rollers = new[] { new float[] { -113, 58, 30, 36, 0 } },
            Buttons = "Triangle 112 -16 8.5; Circle 128 0 8.5; Cross 112 17 8.5; Square 95 0 8.5; L2 -113 -58 30 36; R2 113 -58 30 36; Options 113 58 30 36", Beside = "L3 161 214 11; R3 198 214 11"
        };
        static readonly Layout GtDd = new Layout
        {
            Rim = Rim.Flat, Radius = 261, Bottom = 0.916f, Hub = 56, Arrows = new float[] { -101, 50, 25 },
            Plates = new[] { new float[] { 0, 0, 474, 46, 18 }, new float[] { 0, -6, 306, 172, 44 }, new float[] { 0, 0, 214, 236, 40 }, new float[] { 0, 150, 72, 170, 14 } },
            Dials = new[] { new float[] { -128, -63, 24 }, new float[] { -115, -6, 22 }, new float[] { 128, -63, 24 }, new float[] { 115, -6, 22 }, new float[] { -72, -43, 11 }, new float[] { 0, 93, 12 } },
            Buttons = "Triangle 100 33 8.5; Circle 117 50 8.5; Cross 100 67 8.5; Square 84 50 8.5; L2 -86 -90 25 46 -17; R2 86 -90 25 46 17; Options 72 -43 11; L3 -70 108 24 46 15; R3 70 108 24 46 -15"
        };
        static readonly Layout Csl = new Layout
        {
            Arrows = new float[] { -109, 8, 14.5f },
            Plates = new[] { new float[] { 0, 8, 430, 72, 20 }, new float[] { 0, 6, 300, 90, 30 }, new float[] { 0, 0, 120, 130, 48 }, new float[] { 0, 120, 78, 190, 20 } },
            Dials = new[] { new float[] { -92, -11, 10.5f }, new float[] { 63, -22, 10.5f }, new float[] { 0, 73, 13 } },
            Buttons = "Triangle 112 -10 11; Circle 129 7 11; Cross 111 25 11; Square 94 7 11; L3 -127 -9 10.5; L2 -126 27 10.5; Options -90 25 10.5; R3 63 2 10.5; R2 63 25 10.5"
        };
        static readonly Layout GPro = new Layout
        {
            Rim = Rim.Flat, Bottom = 0.88f, Hub = 37, Arrows = new float[] { -103, -6, 17 },
            Plates = new[] { new float[] { 0, -15, 430, 64, 18 }, new float[] { 0, -30, 284, 120, 24 }, new float[] { 0, 60, 262, 122, 40 }, new float[] { 0, 130, 62, 150, 14 } },
            Dials = new[] { new float[] { 101, 90, 21 }, new float[] { -88, 51, 9 }, new float[] { 0, 78, 12 } },
            Rollers = new[] { new float[] { -107, 96, 30, 40, -40 } },
            Buttons = "Triangle -100 -74 8.5; Square -123 -67 8.5; Cross 101 -74 8.5; Circle 123 -67 8.5; L2 -122 -33 10; R2 122 -33 10; Options 88 51 9; L3 -60 86 9; R3 60 86 9"
        };
        static readonly Layout Podium = new Layout
        {
            Rim = Rim.Formula, Radius = 281, Arrows = new float[] { 142, 10, 21 }, Touch = 136,
            Plates = new[] { new float[] { -142, 10, 72, 72, 36 }, new float[] { 142, 10, 72, 72, 36 } },
            Shapes = new[] { new float[] { -238, -118, -120, -138, 0, -143, 120, -138, 238, -118, 236, -86, 150, -66, 142, 40, 78, 146, -78, 146, -142, 40, -150, -66, -236, -86 } },
            Dials = new[] { new float[] { -58, -35, 12 }, new float[] { 58, -35, 12 }, new float[] { -142, 10, 16 }, new float[] { -62, 28, 19 }, new float[] { 0, 16, 19 }, new float[] { 62, 28, 19 },
                            new float[] { -37, 102, 12 }, new float[] { 0, 78, 11 } },
            Rollers = new[] { new float[] { -143, -62, 20, 34, -32 }, new float[] { 143, -62, 20, 34, 32 } },
            Buttons = "L2 -227 -100 12; L3 -183 -108 12; R2 -142 -112 12; Square 141 -112 12; Triangle 182 -108 12; Circle 226 -100 12; R3 -99 -24 15; Cross 98 -24 15; Options 36 102 12",
            Paddles = "L4 -190 -46 48 34; R4 190 -46 48 34; L1 -202 -4 40 38; R1 202 -4 40 38"
        };
        static readonly Layout Moza = new Layout
        {
            Rim = Rim.Flat, Radius = 261, Bottom = 0.92f, Hub = 48, Arrows = new float[] { -155, 0, 25 }, RightStick = new float[] { 106, -67, 21 },
            Plates = new[] { new float[] { 0, 0, 474, 76, 18 }, new float[] { 0, -8, 268, 176, 50 }, new float[] { 0, 0, 200, 262, 50 }, new float[] { 0, 150, 72, 170, 14 } },
            Dials = new[] { new float[] { -66, -105, 21 }, new float[] { 66, -105, 21 }, new float[] { -106, -67, 21 }, new float[] { 0, 87, 11 } },
            Rollers = new[] { new float[] { -83, 0, 34, 27, 0 }, new float[] { -120, 86, 18, 34, -42 }, new float[] { 120, 86, 18, 34, 42 } },
            Buttons = "Triangle 154 -17 9.5; Circle 172 0 9.5; Cross 154 17 9.5; Square 137 0 9.5; L2 -57 -57 28 18 -40; R2 57 -57 28 18 40; Options 83 0 34 27; L3 -68 101 10.5; R3 68 101 10.5"
        };
        static readonly Layout T598 = new Layout
        {
            Arrows = new float[] { -100, 63, 17 }, RightStick = new float[] { 97, 63, 18 }, Touch = 36,
            Plates = new[] { new float[] { 0, -6, 430, 84, 22 }, new float[] { -118, -36, 56, 58, 10 }, new float[] { 118, -36, 56, 58, 10 },
                             new float[] { -100, 63, 56, 56, 28 }, new float[] { 97, 63, 56, 56, 28 }, new float[] { 0, 76, 88, 28, 6 } },
            Shapes = new[] { new float[] { -58, -58, 58, -58, 100, -26, 100, 44, 62, 62, -62, 62, -100, 44, -100, -26 },
                             new float[] { -58, 60, -40, 60, -26, 206, -34, 222, -40, 206 }, new float[] { 58, 60, 40, 60, 26, 206, 34, 222, 40, 206 } },
            Dials = new[] { new float[] { -27, 76, 8 }, new float[] { 0, 76, 8 } },
            Buttons = "Triangle -106 -28 9; Square -129 -18 9; Circle 106 -28 9; Cross 129 -18 9; L2 -113 -52 36 20 -16; R2 113 -52 36 20 16; Options 27 76 9", Beside = "L3 161 214 11; R3 198 214 11"
        };
        // In the order of Wheel.PresentNames. An RS50 has the G PRO's page in the game.
        static readonly Layout[] Layouts = { Podium, G29, T300, GtDd, GtDd, Csl, GPro, GPro, TGt, T598, T300, Moza };

        Layout layout;
        int model = -1;
        /// The parts that are drawn for the wheel itself (the checks).
        internal string[] WheelTargets { get { return parts.Where(p => p.Target != "Steering" && !Pedals.Contains(p.Target) && !Wheel.GearActions.Contains(p.Target)).Select(p => p.Target).ToArray(); } }

        /// The base in "Game sees" (Wheel.Present).
        public int Model
        {
            get { return model; }
            set
            {
                value = Math.Max(0, Math.Min(Layouts.Length - 1, value));
                if (value == model) return;
                model = value;
                if (layout == Layouts[value]) return;
                layout = Layouts[value];
                Build();
                hover = null;
                Invalidate();
            }
        }

        protected override Color LitTop { get { return Color.FromArgb(74, 144, 255); } }
        protected override Color LitBottom { get { return Color.FromArgb(34, 92, 226); } }

        static PointF At(float x, float y) { return new PointF(C.X + x, C.Y + y); }
        float Scale_ { get { return R / layout.Radius; } }

        /// A rounded box around a place on the game's page, turned by `angle`.
        GraphicsPath Box(float x, float y, float w, float h, float corner, float angle)
        {
            float s = Scale_;
            var path = Rect(C.X + (x - w / 2) * s, C.Y + (y - h / 2) * s, w * s, h * s, corner * s);
            if (angle != 0)
                using (var turn = new Matrix())
                {
                    turn.RotateAt(angle, At(x * s, y * s));
                    path.Transform(turn);
                }
            return path;
        }

        /// "R3 42 16 10; L2 -80 -39 24 16 -17": a radius, or a width and a height and maybe an angle.
        void AddButtons(string buttons, bool turns)
        {
            float s = Scale_;
            foreach (var one in buttons.Split(new[] { ';' }, StringSplitOptions.RemoveEmptyEntries))
            {
                var words = one.Trim().Split(' ');
                var n = words.Skip(1).Select(w => float.Parse(w, System.Globalization.CultureInfo.InvariantCulture)).ToArray();
                Add(words[0], n.Length > 3 ? Box(n[0], n[1], n[2], n[3], Math.Min(7, Math.Min(n[2], n[3]) / 3), n.Length > 4 ? n[4] : 0)
                                           : Circle(C.X + n[0] * s, C.Y + n[1] * s, n[2] * s), turns);
            }
        }

        /// A circle that is cut off at the bottom.
        static void AddFlat(GraphicsPath path, float r, float bottom)
        {
            float half = (float)(Math.Acos(bottom / r) * 180 / Math.PI); // from straight down to where the cut begins
            path.StartFigure();
            path.AddArc(C.X - r, C.Y - r, 2 * r, 2 * r, 90 + half, 360 - 2 * half);
            path.CloseFigure();
        }

        static GraphicsPath RimShape(Layout of)
        {
            var path = new GraphicsPath();
            const float inner = R - Thick;
            if (of.Rim == Rim.Round)
            {
                path.AddEllipse(C.X - R, C.Y - R, 2 * R, 2 * R);
                path.AddEllipse(C.X - inner, C.Y - inner, 2 * inner, 2 * inner);
            }
            else if (of.Rim == Rim.Flat)
            {
                AddFlat(path, R, R * of.Bottom);
                AddFlat(path, inner, R * of.Bottom - Thick);
            }
            else // two grips
                foreach (int side in new[] { -1, 1 })
                    path.AddClosedCurve(new[] { At(side * 168, -76), At(side * 183, -62), At(side * 190, -10), At(side * 184, 56), At(side * 164, 114), At(side * 132, 134),
                                                At(side * 104, 118), At(side * 112, 96), At(side * 136, 68), At(side * 150, 24), At(side * 153, -24), At(side * 158, -58) }, 0.4f);
            return path;
        }

        public WheelDiagram()
        {
            Pivot = C;
            Kind = View_.Wheel;
            Model = 0;
        }

        void Build()
        {
            foreach (var old in parts) old.Shape.Dispose();
            parts.Clear();
            // Behind the rim: the paddles.
            Part part;
            if (layout.Paddles != null)
            {
                AddButtons(layout.Paddles, true);
                foreach (var paddle in parts)
                {
                    // The upper pair's labels above the wheel, the lower pair's at the grips' height.
                    var b = paddle.Shape.GetBounds();
                    int side = b.X < C.X ? -1 : 1;
                    bool upper = paddle.Target[1] == '4';
                    paddle.Chip = new PointF(C.X + side * 232, upper ? 122 : 206);
                    paddle.Anchor = new PointF(b.X + b.Width / 2 + side * (b.Width / 2 - 3), b.Y + b.Height / 2 + 3);
                }
            }
            else
            {
                part = Add("L1", Rect(C.X - R - 28, C.Y - 62, 34, 124, 14), true); part.Chip = new PointF(38, 122); part.Anchor = new PointF(C.X - R - 14, C.Y - 62);
                part = Add("R1", Rect(C.X + R - 6, C.Y - 62, 34, 124, 14), true); part.Chip = new PointF(502, 122); part.Anchor = new PointF(C.X + R + 14, C.Y - 62);
            }
            part = Add("Steering", RimShape(layout), true); part.Chip = new PointF(C.X, 16); part.Anchor = new PointF(C.X, C.Y - (layout.Rim == Rim.Formula ? 95 : R));
            var a = At(layout.Arrows[0] * Scale_, layout.Arrows[1] * Scale_);
            float reach = layout.Arrows[2] * Scale_, gap = reach * 0.3f, wide = reach * 0.56f;
            Add("Up", Rect(a.X - wide / 2, a.Y - reach, wide, reach - gap, 2.5f), true);
            Add("Down", Rect(a.X - wide / 2, a.Y + gap, wide, reach - gap, 2.5f), true);
            Add("Left", Rect(a.X - reach, a.Y - wide / 2, reach - gap, wide, 2.5f), true);
            Add("Right", Rect(a.X + gap, a.Y - wide / 2, reach - gap, wide, 2.5f), true);
            AddButtons(layout.Buttons, true);
            AddButtons(layout.Beside, false);
            Add("TouchLeft", Rect(C.X - 17, C.Y + (float.IsNaN(layout.Touch) ? 112 : layout.Touch * Scale_ - 7), 34, 14, 6), true);
            // The right stick, bottom left of the wheel.
            Add("RightStickUp", Rect(43, 412, 14, 20, 3));
            Add("RightStickRight", Rect(62, 435, 20, 12, 3));
            Add("RightStickDown", Rect(43, 446, 14, 18, 3));
            var stick = Add("RightStickLeft", Rect(18, 435, 20, 12, 3));
            stick.Chip = new PointF(50, 386); stick.Anchor = new PointF(50, 404);   // the group's label
            stick.ChipPicking = false;   // clicking the label does not pick the arm it hangs from
            stick.ChipFor = new List<string> { "RightStickUp", "RightStickRight", "RightStickDown", "RightStickLeft" };
            // FEAT-RT-056: the shifter is part of the wheel drawing, so its dots are picked and
            // detected exactly like the wheel buttons and pedals; no side-panel rows.
            for (int i = 0; i < Wheel.GearActions.Length; ++i)
                Add(Wheel.GearActions[i], Circle(GearX[i], GearY[i], 11));
            for (int i = 0; i < 3; ++i) Add(Pedals[i], Rect(PedalX[i] - 20, 232, 40, 120, 9));
        }

        public float WheelAngle { get { return Angle; } set { if (Math.Abs(value - Angle) > 0.05f) { Angle = value; Invalidate(); } } }

        protected override string LabelOf(string target) { return target == "RightStickLeft" ? "Right stick" : Label(target); }
        public Func<string, string> Job = t => null;
        protected override string TipOf(string target) { return Job(target); }
        protected override float LiveOf(string target) { return Pedals.Contains(target) || target == "Steering" ? 0 : Live(target); }
        protected override bool Dim(string target) { return !Mapped(target); }

        protected override void PaintBody(Graphics g)
        {
            // FEAT-RT-056: the shifter's gate, drawn behind its clickable positions.
            if (kind == View_.Shifter) DrawShifterGate(g);
            // The pedals' base plate.
            if (kind == View_.Pedals)
            using (var fill = new LinearGradientBrush(new RectangleF(510, 210, 180, 190), Color.FromArgb(44, 46, 53), Color.FromArgb(26, 28, 33), 90f))
            using (var path = Rect(512, 214, 176, 182, 14))
                g.FillPath(fill, path);
            if (kind != View_.Wheel) return;
            // The right stick's frame, around its four directions.
            using (var pen = new Pen(Color.FromArgb(84, 88, 100), 1.2f))
                g.DrawPath(pen, Dark.RoundedRect(new RectangleF(10, 404, 80, 64), 10));
            // The right stick's centre, between its four arms.
            using (var dot = new SolidBrush(Color.FromArgb(44, 46, 54))) g.FillEllipse(dot, 45, 436, 10, 10);
        }

        // FEAT-RT-056: 7-speed H-gate (1-2 | 3-4 | 5-6 | 7-R) in the box at (512,52). The gear dots
        // are the clickable parts added in the constructor, so the channels use their coordinates.
        static void DrawShifterGate(Graphics g)
        {
            using (var fill = new LinearGradientBrush(new RectangleF(512, 52, 176, 140), Color.FromArgb(46, 48, 56), Color.FromArgb(28, 30, 36), 90f))
            using (var path = Rect(512, 52, 176, 140, 14))
                g.FillPath(fill, path);
            using (var edge = new Pen(Color.FromArgb(66, 70, 80), 1f))
            using (var path = Rect(512, 52, 176, 140, 14))
                g.DrawPath(edge, path);

            float[] cols = { GearX[0], GearX[2], GearX[4], GearX[6] };
            float top = GearY[0], mid = (GearY[0] + GearY[1]) / 2, bottom = GearY[1];

            using (var gate = new Pen(Color.FromArgb(22, 24, 29), 7f))
            {
                gate.StartCap = LineCap.Round;
                gate.EndCap = LineCap.Round;
                g.DrawLine(gate, cols[0], mid, cols[3], mid);          // neutral channel
                foreach (var x in cols)
                    g.DrawLine(gate, x, top, x, bottom);               // gear slots
            }
            using (var dot = new SolidBrush(Color.FromArgb(78, 82, 94)))
            {
                foreach (var x in cols)
                {
                    g.FillEllipse(dot, x - 3, top - 3, 6, 6);
                    g.FillEllipse(dot, x - 3, bottom - 3, 6, 6);
                }
            }
            using (var heading = new SolidBrush(Dark.Heading))
            using (var format = new StringFormat { Alignment = StringAlignment.Center })
                g.DrawString("SHIFTER", SmallFont, heading, new RectangleF(512, 56, 176, 16), format);
        }

        protected override void PaintGroupUnder(Graphics g)
        {
            if (kind != View_.Wheel) return;
            using (var spoke = new LinearGradientBrush(new RectangleF(C.X - R, C.Y - 120, 2 * R, 300), Color.FromArgb(54, 57, 65), Color.FromArgb(30, 32, 38), 90f))
            using (var edge = new Pen(Color.FromArgb(70, 74, 85), 2f))
            {
                // All outlines first, so that the plates look like one piece.
                foreach (var s in layout.Shapes) DrawShape(g, edge.Brush, s, 12);
                foreach (var p in layout.Plates) using (var path = Box(p[0], p[1], p[2], p[3], p[4], 0)) g.DrawPath(edge, path);
                foreach (var s in layout.Shapes) DrawShape(g, spoke, s, 10);
                foreach (var p in layout.Plates) using (var path = Box(p[0], p[1], p[2], p[3], p[4], 0)) g.FillPath(spoke, path);
            }
        }

        /// A slanted plate; the thick line around it rounds its corners.
        void DrawShape(Graphics g, Brush brush, float[] at, float line)
        {
            var points = Enumerable.Range(0, at.Length / 2).Select(i => At(at[2 * i] * Scale_, at[2 * i + 1] * Scale_)).ToArray();
            g.FillPolygon(brush, points);
            using (var pen = new Pen(brush, line) { LineJoin = LineJoin.Round }) g.DrawPolygon(pen, points);
        }

        /// What is on the plates but is no button of ours.
        void DrawFittings(Graphics g)
        {
            using (var dark = new SolidBrush(Color.FromArgb(28, 30, 36)))
            using (var ring = new Pen(Color.FromArgb(62, 66, 76), 1.2f))
            {
                if (layout.Hub > 0)
                {
                    float hub = layout.Hub * Scale_;
                    g.FillEllipse(dark, C.X - hub, C.Y - hub, hub * 2, hub * 2);
                    g.DrawEllipse(ring, C.X - hub, C.Y - hub, hub * 2, hub * 2);
                }
                foreach (var d in layout.Dials) DrawDial(g, dark, ring, d[0] * Scale_, d[1] * Scale_, d[2] * Scale_);
                foreach (var r in layout.Rollers)
                    using (var path = Box(r[0], r[1], r[2], r[3], 6, r[4])) { g.FillPath(dark, path); g.DrawPath(ring, path); }
                if (layout.RightStick == null) return;
                float live = new[] { "RightStickUp", "RightStickRight", "RightStickDown", "RightStickLeft" }.Max(t => Live(t));
                using (var lit = new SolidBrush(Anim.Mix(Color.FromArgb(28, 30, 36), LitTop, Math.Min(1, live))))
                    DrawDial(g, lit, ring, layout.RightStick[0] * Scale_, layout.RightStick[1] * Scale_, layout.RightStick[2] * Scale_);
            }
        }

        static void DrawDial(Graphics g, Brush fill, Pen ring, float x, float y, float r)
        {
            g.FillEllipse(fill, C.X + x - r, C.Y + y - r, r * 2, r * 2);
            g.DrawEllipse(ring, C.X + x - r, C.Y + y - r, r * 2, r * 2);
            if (r > 8) g.DrawEllipse(ring, C.X + x - r / 2, C.Y + y - r / 2, r, r);
        }

        protected override void PaintPart(Graphics g, Part part)
        {
            if (part.Target == "Steering")
            {
                // The rim, with light edges and the centre marker on top; then what lies on the plates.
                using (var rim = new SolidBrush(Color.FromArgb(40, 42, 48))) g.FillPath(rim, part.Shape);
                using (var shine = new Pen(Color.FromArgb(62, 66, 76), 1.6f)) g.DrawPath(shine, part.Shape);
                if (part.Target == hover) using (var lit = new SolidBrush(Color.FromArgb(24, 255, 255, 255))) g.FillPath(lit, part.Shape);
                if (layout.Rim != Rim.Formula) Dark.FillRounded(g, Color.FromArgb(236, 238, 242), new RectangleF(C.X - 5, C.Y - R, 10, Thick), 3);
                DrawFittings(g);
                if (part.Target == Selected)
                {
                    using (var glow = new Pen(Color.FromArgb(70, SelectColor), 7f)) g.DrawPath(glow, part.Shape);
                    using (var line = new Pen(SelectColor, 2.2f)) g.DrawPath(line, part.Shape);
                }
                return;
            }
            int pedal = Array.IndexOf(Pedals, part.Target);
            if (pedal >= 0)
            {
                base.PaintPart(g, part);
                var b = part.Shape.GetBounds();
                float amount = Live(part.Target);
                if (amount > 0)
                {
                    var state = g.Save();
                    g.SetClip(part.Shape, CombineMode.Intersect);
                    using (var fill = new SolidBrush(Color.FromArgb(200, SelectColor))) g.FillRectangle(fill, b.X, b.Bottom - b.Height * amount, b.Width, b.Height * amount);
                    g.Restore(state);
                }
                // The pedal's ridges, its name and what it is mapped to.
                using (var ridge = new Pen(Color.FromArgb(30, 32, 37), 2f))
                    for (float y = b.Y + 16; y < b.Bottom - 10; y += 12) g.DrawLine(ridge, b.X + 9, y, b.Right - 9, y);
                using (var name = new SolidBrush(Dark.Heading))
                using (var value = new SolidBrush(Mapped(part.Target) ? Color.White : Dark.DimText))
                using (var format = new StringFormat { Alignment = StringAlignment.Center })
                {
                    g.DrawString(part.Target.ToUpperInvariant(), SmallFont, name, b.X + b.Width / 2, b.Bottom + 8, format);
                    g.DrawString(Label(part.Target) ?? "-", ChipFont, value, b.X + b.Width / 2, b.Bottom + 22, format);
                }
                return;
            }
            base.PaintPart(g, part);
        }

        protected override void PaintSymbol(Graphics g, Part part, bool dim)
        {
            var b = part.Shape.GetBounds();
            float cx = b.X + b.Width / 2, cy = b.Y + b.Height / 2;
            int gear = Array.IndexOf(Wheel.GearActions, part.Target);
            Color symbol;
            if (gear >= 0) symbol = gear == 7 ? Color.FromArgb(236, 96, 116) : Color.FromArgb(150, 200, 255);
            else switch (part.Target)
            {
                case "Triangle": symbol = Color.FromArgb(64, 200, 170); break;
                case "Circle": symbol = Color.FromArgb(236, 96, 116); break;
                case "Cross": symbol = Color.FromArgb(120, 160, 245); break;
                case "Square": symbol = Color.FromArgb(222, 128, 206); break;
                default: symbol = Color.FromArgb(200, 204, 212); break;
            }
            if (dim) symbol = Color.FromArgb(90, symbol);
            using (var pen = new Pen(symbol, 1.6f) { LineJoin = LineJoin.Round })
            using (var brush = new SolidBrush(dim ? Color.FromArgb(110, 114, 124) : Color.FromArgb(220, 224, 230)))
            using (var format = new StringFormat { Alignment = StringAlignment.Center, LineAlignment = StringAlignment.Center })
            {
                if (gear >= 0)
                {
                    g.DrawString(GearSymbols[gear], ChipFont, brush, new RectangleF(b.X, b.Y - 1, b.Width, b.Height + 2), format);
                    return;
                }
                switch (part.Target)
                {
                    case "Triangle": g.DrawPolygon(pen, new[] { new PointF(cx, cy - 4.5f), new PointF(cx + 4.5f, cy + 3.5f), new PointF(cx - 4.5f, cy + 3.5f) }); break;
                    case "Circle": g.DrawEllipse(pen, cx - 4.5f, cy - 4.5f, 9, 9); break;
                    case "Cross": g.DrawLine(pen, cx - 4, cy - 4, cx + 4, cy + 4); g.DrawLine(pen, cx + 4, cy - 4, cx - 4, cy + 4); break;
                    case "Square": g.DrawRectangle(pen, cx - 4, cy - 4, 8, 8); break;
                    case "L1": case "R1": case "L4": case "R4": g.DrawString(part.Target, SmallFont, brush, new RectangleF(b.X, b.Y, b.Width, b.Height), format); break;
                    case "L2": case "R2": case "L3": case "R3": g.DrawString(part.Target, SmallFont, brush, new RectangleF(b.X - 4, b.Y, b.Width + 8, b.Height), format); break;
                    case "Options": for (int line = -1; line <= 1; ++line) g.DrawLine(pen, cx - 4, cy + line * 3, cx + 4, cy + line * 3); break;
                    case "TouchLeft": g.DrawString("TOUCH", SmallFont, brush, new RectangleF(b.X - 6, b.Y, b.Width + 12, b.Height), format); break;
                }
            }
        }
    }

    /// The Controls page.
    class ControlsPage : Control
    {
        readonly Bindings bindings;
        readonly Wheel wheel;
        readonly Func<string, string, int, int> readInt;
        readonly Action<string, string, object> write;
        readonly Action openPorts;

        readonly Label title, subtitle, hint;
        readonly Segmented tabs;
        readonly DevicePill pill;
        readonly PadDiagram pad;
        readonly WheelDiagram wheelView;
        readonly Panel side;
        readonly Control header;
        readonly SlotRow[] slots = new SlotRow[5];
        readonly Button rebind, reset;
        readonly Label cardHint;
        readonly Font askFont = Dark.Ui(12f, FontStyle.Bold);
        readonly ToggleRow invert;
        readonly TableLayoutPanel padExtras, keyExtras, wheelExtras, pedalExtras, shifterExtras;
        readonly Gt7Buttons jobs;   // the Rig page of GT7
        readonly bool rig;          // the Rig page; else Controls (controller and keyboard)
        readonly Control programs;  // the Rig page's last tab, GT7 only
        readonly TriggerMeter l2Meter, r2Meter;
        readonly Label rawInput;
        readonly ComboBox keyboardPlayer;
        readonly Timer timer;

        // FEAT-RT-062: the feel sliders (key -> slider), the effect to test, and the test's status.
        readonly Dictionary<string, Slider> feel = new Dictionary<string, Slider>();
        readonly FeelTest feelTest;
        readonly Label feelStatus;

        string padTarget = "cross";
        /// The Rig page's name on screen ("Rig" in the code): not everyone knows what a rig is.
        public const string RigTitle = "Wheel & Pedals";

        readonly string[] rigTargets = { "Steering", "Throttle", "Gear1", null };
        bool filling;
        string error;

        // The controller: the connected ones, the one shown, its state and what it was when listening started.
        List<Joysticks.Device> controllers = new List<Joysticks.Device>();
        Joysticks.Device active;
        readonly ControllerPreview state = new ControllerPreview();
        Dictionary<string, float> inputs = new Dictionary<string, float>();
        Dictionary<int, Dictionary<string, float>> listenBase;
        int rescan;

        // Rebinding: on the controller (until listenUntil) or the keyboard (the keys still to press).
        enum Listen { None, Pad, Keys }
        Listen listening;
        DateTime listenUntil;
        readonly List<string> keyQueue = new List<string>();

        static readonly string[] StickKeys = { "_x_minus", "_x_plus", "_y_minus", "_y_plus" };
        static readonly string[] StickKeyNames = { "Left", "Right", "Up", "Down" };

        public ControlsPage(string root, GameInfo game, Func<string, string, int, int> readInt, Action<string, string, object> write, Action openPorts, bool rig = false, Control programs = null)
        {
            this.rig = rig;
            this.programs = programs;
            this.readInt = readInt;
            this.write = write;
            this.openPorts = openPorts;
            bindings = new Bindings(root);
            wheel = new Wheel(root, game);
            if (rig && game.TitleId == GameInfo.GT7.TitleId) jobs = new Gt7Buttons(root);
            SetStyle(ControlStyles.UserPaint | ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.ResizeRedraw, true);
            BackColor = Dark.Panel;

            title = new Label { Text = rig ? RigTitle : "Controls", UseMnemonic = false, AutoSize = true, Font = Dark.Light(22f), BackColor = Color.Transparent };
            subtitle = new Label { Text = "Changes save at once.", AutoSize = true, ForeColor = Dark.DimText, Tag = "heading", BackColor = Color.Transparent };
            tabs = !rig ? new Segmented("CONTROLLER", "KEYBOARD")
                 : programs == null ? new Segmented("WHEEL", "PEDALS", "SHIFTER")
                 : new Segmented("WHEEL", "PEDALS", "SHIFTER", "GT7 EXTRAS");
            pill = new DevicePill();
            pad = new PadDiagram { BackColor = Dark.Panel };
            wheelView = new WheelDiagram { BackColor = Dark.Panel, Visible = false };
            hint = new Label { AutoSize = false, TextAlign = ContentAlignment.MiddleCenter, ForeColor = Dark.DimText, Tag = "heading", BackColor = Color.Transparent };
            Controls.AddRange(new Control[] { title, subtitle, tabs, pill, pad, wheelView, hint });
            if (programs != null) { programs.Dock = DockStyle.None; programs.Padding = new Padding(0, 0, 10, 0); Controls.Add(programs); }

            // ---- the side: the card of the picked control, then the tab's settings
            side = new Panel { AutoScroll = true, BackColor = Dark.Panel };
            var column = new TableLayoutPanel { Dock = DockStyle.Top, AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink, ColumnCount = 1, Margin = new Padding(0), Padding = new Padding(0, 0, 10, 0) };
            column.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
            side.Controls.Add(column);
            Controls.Add(side);

            var card = new Card(Dark.Card) { Dock = DockStyle.Fill, AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink, Padding = new Padding(16, 12, 16, 14), Margin = new Padding(0), Radius = 8 };
            header = new Canvas { Dock = DockStyle.Fill, Height = 74, Margin = new Padding(0), BackColor = Dark.Card };
            header.Paint += (sender, e) => PaintHeader(e.Graphics);
            card.Controls.Add(header);
            for (int i = 0; i < slots.Length; ++i)
            {
                var slot = slots[i] = new SlotRow();
                int index = i;
                slot.First.SelectedIndexChanged += delegate { OnSlotChanged(index, 0); };
                slot.Second.SelectedIndexChanged += delegate { OnSlotChanged(index, 1); };
                card.Controls.Add(slot);
            }
            invert = new ToggleRow { Text = "Invert", BackColor = Color.Transparent };
            invert.CheckedChanged += delegate
            {
                if (filling) return;
                var row = wheel.RowOf(RigTarget);
                if (row == null || row.Source == null) return;
                row.Invert = invert.Checked;
                SaveWheel();
            };
            card.Controls.Add(invert);
            // Rebind and Reset side by side, half the card each.
            var buttons = new Panel { Dock = DockStyle.Fill, Height = 58, Margin = new Padding(0), BackColor = Dark.Card };
            rebind = new Button { Text = "Rebind", Tag = "accent" };
            reset = new Button { Text = "Reset" };
            rebind.Click += delegate { StartRebind(); };
            reset.Click += delegate { ResetTarget(); };
            buttons.Controls.Add(rebind);
            buttons.Controls.Add(reset);
            buttons.Layout += delegate
            {
                int half = (buttons.Width - 12) / 2;
                rebind.SetBounds(0, 14, half, 44);
                reset.SetBounds(half + 12, 14, buttons.Width - half - 12, 44);
            };
            card.Controls.Add(buttons);
            cardHint = new Label { AutoSize = true, MaximumSize = new Size(250, 0), ForeColor = Dark.DimText, Tag = "heading", Margin = new Padding(0, 10, 0, 0), BackColor = Color.Transparent };
            card.Controls.Add(cardHint);
            column.Controls.Add(card);

            if (!rig)
            {
                // Controller: the sticks' and triggers' deadzones, what the game reads, trigger feedback, ports.
                padExtras = Column(column);
                padExtras.Controls.Add(new Heading("Sticks"));
                padExtras.Controls.Add(new SettingRow("Left deadzone", DeadzoneSlider(() => bindings.LeftDeadzone, v => bindings.LeftDeadzone = v)));
                padExtras.Controls.Add(new SettingRow("Right deadzone", DeadzoneSlider(() => bindings.RightDeadzone, v => bindings.RightDeadzone = v)));
                padExtras.Controls.Add(new Heading("Triggers", "Game reads"));
                padExtras.Controls.Add(l2Meter = new TriggerMeter("L2"));
                padExtras.Controls.Add(new SettingRow("L2 deadzone", DeadzoneSlider(() => bindings.L2Deadzone, v => bindings.L2Deadzone = v)));
                padExtras.Controls.Add(r2Meter = new TriggerMeter("R2"));
                padExtras.Controls.Add(new SettingRow("R2 deadzone", DeadzoneSlider(() => bindings.R2Deadzone, v => bindings.R2Deadzone = v)));
                // FEAT-RT-062: the adaptive triggers and GT Sport's HD rumble (FEAT-GTS-280's window), for
                // both games, saved to the shared user\input_config\controller.json (SharedControls).
                feelTest = new FeelTest(root);
                padExtras.Controls.Add(new Heading("Adaptive triggers"));
                AddFeel(SharedControls.Triggers);
                padExtras.Controls.Add(Note("Pedal feel on L2 and R2. With ABS or wheelspin at 0%, the pedal keeps its resistance instead of vibrating."));
                padExtras.Controls.Add(new Heading("HD rumble"));
                AddFeel(SharedControls.Rumble);
                padExtras.Controls.Add(Note("On the controller's body, from the car's telemetry, on top of the normal rumble. Needs a DualSense on a USB cable: if it was on Bluetooth, turn it off first (hold PS for 10 s), then plug it in."));
                feelStatus = Note(feelTest.Available ? "100% standard, 200% boosted, 0% off. Shared with " + Other(game) + "; updates while playing."
                                                     : "tools\\ryty-feel-test.exe is missing, so Test cannot play anything. The settings still apply in game.");
                padExtras.Controls.Add(feelStatus);
                padExtras.Controls.Add(new Heading("Players"));
                padExtras.Controls.Add(ActionRow("Controller ports", "Open", openPorts));
                padExtras.Controls.Add(Note("Ports are " + game.Short + "'s own. In game, F3 or holding Share + Options changes controllers."));
                padExtras.Controls.Add(ActionRow("Every button", "Reset all", ResetAll));

                // Keyboard: which player it is.
                keyExtras = Column(column);
                keyExtras.Controls.Add(new Heading("Keyboard"));
                keyboardPlayer = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, FlatStyle = FlatStyle.Flat, Width = 120 };
                keyboardPlayer.Items.AddRange(new object[] { "Player 1", "Player 2" });
                keyboardPlayer.SelectedIndex = Math.Max(0, Math.Min(PortsForm.Players - 1, readInt("Input", "keyboard_player", 1) - 1));
                keyboardPlayer.SelectedIndexChanged += delegate { Try(() => write("Input", "keyboard_player", keyboardPlayer.SelectedIndex + 1)); SaveBindings(); };
                keyExtras.Controls.Add(new SettingRow("Plays as", keyboardPlayer));
                keyExtras.Controls.Add(Note("Player 2 on the keyboard: no second controller needed. Every key can have a second one: pick it next to the first."));
                keyExtras.Controls.Add(new Heading("Reset"));
                keyExtras.Controls.Add(ActionRow("Every key", "Reset all", ResetAll));
            }

            if (rig)
            {
                BuildWheel(wheelExtras = Column(column), game);
                BuildPedals(pedalExtras = Column(column));
                BuildShifter(shifterExtras = Column(column));
                // What the probe reads, on each of the three.
                var live = Column(column);
                live.Controls.Add(new Heading("Live input"));
                rawInput = new Label { AutoSize = true, MaximumSize = new Size(260, 0), ForeColor = Dark.DimText, Tag = "heading", Font = Dark.Mono(8f), Margin = new Padding(0, 8, 0, 0) };
                live.Controls.Add(rawInput);
            }

            tabs.SelectedIndexChanged += delegate { OnTab(); };
            pad.Label = PadLabel;
            pad.Live = PadLive;
            pad.Picked += target => Pick(target);
            wheelView.Label = target => { var row = EffectiveRow(target); return row == null ? null : Wheel.Short(row); };
            wheelView.Mapped = target => { var row = EffectiveRow(target); return row != null && row.Source != null; };
            wheelView.Live = WheelLive;
            if (jobs != null) wheelView.Job = target => jobs.JobOf(wheel.Present, target);
            wheelView.Picked += target => Pick(target);

            timer = new Timer { Interval = 33 };
            timer.Tick += delegate { Tick(); };
            VisibleChanged += delegate { OnShown(); };
            OnTab();
        }

        static TableLayoutPanel Column(TableLayoutPanel parent)
        {
            var panel = new TableLayoutPanel { Dock = DockStyle.Fill, AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink, ColumnCount = 1, Margin = new Padding(0, 8, 0, 0) };
            panel.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
            parent.Controls.Add(panel);
            return panel;
        }

        static Label Note(string text)
        {
            return new Label { Text = text, AutoSize = true, MaximumSize = new Size(260, 0), ForeColor = Dark.DimText, Tag = "heading", Margin = new Padding(0, 6, 0, 4) };
        }

        static SettingRow ActionRow(string text, string button, Action action)
        {
            var open = new Button { Text = button, AutoSize = true };
            open.Click += delegate { action(); };
            return new SettingRow(text, open);
        }

        static string Other(GameInfo game)
        {
            return GameInfo.Of(GameInfo.Other(game.Kind)).Short;
        }

        /// FEAT-RT-062: a 0-200% slider per feel setting, saved as it moves (Input.<key>).
        void AddFeel(SharedControls.Item[] items)
        {
            foreach (var entry in items)
            {
                var item = entry;
                var slider = new Slider { Minimum = 0, Maximum = 200, SmallChange = 5, LargeChange = 25, Size = new Size(112, 28), Suffix = "%", AccessibleName = item.Label };
                slider.Value = Math.Max(0, Math.Min(200, readInt("Input", item.Key, 100)));
                slider.ValueChanged += delegate { Try(() => write("Input", item.Key, slider.Value)); };
                feel[item.Key] = slider;
                // Its Test button beside it; an Overall row has none, so a gap keeps the sliders in line.
                var controls = new FlowLayoutPanel { AutoSize = true, WrapContents = false, Margin = new Padding(0), BackColor = Color.Transparent };
                controls.Controls.Add(slider);
                var test = new Button { Text = "Test", Size = new Size(50, 26), Margin = new Padding(6, 1, 0, 1), Visible = item.Test != null, AccessibleName = "Test " + item.Label };
                test.Click += delegate { StartFeelTest(item.Test, item.Label); };
                controls.Controls.Add(test);
                if (item.Test == null) controls.Controls.Add(new Panel { Size = new Size(50, 26), Margin = new Padding(6, 1, 0, 1), BackColor = Color.Transparent });
                padExtras.Controls.Add(new SettingRow(item.Label, controls));
            }
        }

        void StartFeelTest(string effect, string label)
        {
            if (effect == null) return;
            if (!feelTest.Available)
            {
                feelStatus.ForeColor = Dark.AccentText;
                feelStatus.Text = "tools\\ryty-feel-test.exe is missing, so Test cannot play anything.";
                return;
            }
            feelStatus.ForeColor = Dark.DimText;
            feelStatus.Text = "Testing " + label + "...";
            try
            {
                feelTest.Start(effect, feel.Select(pair => new KeyValuePair<string, int>(pair.Key, pair.Value.Value)), FeelLine);
            }
            catch (Exception e)
            {
                feelStatus.ForeColor = Dark.AccentText;
                feelStatus.Text = "Could not start the test: " + e.Message;
            }
        }

        /// A line from ryty-feel-test ("phase: ...", "error: ..."), or null when it has exited; on its thread.
        void FeelLine(string line)
        {
            if (line == null || IsDisposed || !IsHandleCreated) return;
            try
            {
                BeginInvoke((Action)delegate
                {
                    if (line.StartsWith("error: ", StringComparison.Ordinal)) { feelStatus.ForeColor = Dark.AccentText; feelStatus.Text = line.Substring(7); }
                    else if (line == "phase: done") { feelStatus.ForeColor = Dark.DimText; feelStatus.Text = "Test finished."; }
                    else if (line.StartsWith("phase: ", StringComparison.Ordinal)) { feelStatus.ForeColor = Dark.Text; feelStatus.Text = "Playing " + line.Substring(7); }
                });
            }
            catch (InvalidOperationException) { }
        }

        /// A deadzone (1-127) as a 0-100% slider.
        Slider DeadzoneSlider(Func<int> get, Action<int> set)
        {
            var slider = new Slider { Minimum = 0, Maximum = 100, SmallChange = 1, LargeChange = 10, Size = new Size(150, 28), Suffix = "%" };
            slider.Value = (int)Math.Round(get() * 100 / 127.0);
            slider.ValueChanged += delegate { set(Math.Max(1, (int)Math.Round(slider.Value * 127 / 100.0))); SaveBindings(); };
            return slider;
        }

        Slider WheelSlider(int min, int max, int step, string suffix, Func<int> get, Action<int> set)
        {
            var slider = new Slider { Minimum = min, Maximum = max, SmallChange = step, LargeChange = step * 5, Size = new Size(150, 28), Suffix = suffix };
            slider.Value = get();
            slider.ValueChanged += delegate
            {
                int v = (int)Math.Round(slider.Value / (double)step) * step;
                if (v != slider.Value) { slider.Value = v; return; }
                set(v);
                SaveWheel();
            };
            return slider;
        }

        void Try(Action action)
        {
            try { action(); error = null; }
            catch (Exception e) { error = "Could not save: " + e.Message; }
            ShowHint();
        }

        void SaveBindings() { Try(() => bindings.Save(keyboardPlayer.SelectedIndex + 1)); pad.Invalidate(); header.Invalidate(); }
        void SaveWheel() { Try(() => wheel.Save()); wheelView.Invalidate(); header.Invalidate(); }

        // ---------------------------------------------------------------- tabs and layout

        // The Controls page: 0 controller, 1 keyboard. The Rig page: 2 wheel, 3 pedals, 4 shifter, 5 the programs for GT7.
        const int Programs = 5;
        int Tab { get { return tabs.SelectedIndex + (rig ? 2 : 0); } }

        string RigTarget { get { return rigTargets[tabs.SelectedIndex]; } set { rigTargets[tabs.SelectedIndex] = value; } }

        Wheel.Row EffectiveRow(string target)
        {
            lock (wheel.Gate) return wheel.Effective(wheel.RowOf(target));
        }
        bool Xbox { get { return active != null && active.Xbox; } }

        /// For --snapshot: the tab, from the left.
        public void ShowTab(int index) { tabs.SelectedIndex = index; }

        void OnTab()
        {
            StopListening();
            pad.Visible = !rig;
            wheelView.Visible = rig && Tab != Programs;
            side.Visible = hint.Visible = pill.Visible = Tab != Programs;
            subtitle.Visible = !rig; // there the settings themselves say when they count
            if (programs != null) programs.Visible = Tab == Programs;
            if (rig)
            {
                wheelExtras.Visible = Tab == 2;
                pedalExtras.Visible = Tab == 3;
                shifterExtras.Visible = Tab == 4;
                wheelView.Kind = Tab == 3 ? WheelDiagram.View_.Pedals : Tab == 4 ? WheelDiagram.View_.Shifter : WheelDiagram.View_.Wheel;
                side.AutoScrollPosition = Point.Empty;
            }
            else
            {
                padExtras.Visible = Tab == 0;
                keyExtras.Visible = Tab == 1;
            }
            hint.Text = Tab == 2 ? "Click a part of the wheel, then Detect and use it on your wheel."
                : Tab == 3 ? "Click a pedal, then Detect and press it."
                : Tab == 4 ? "Click a gear, then Detect and put your shifter in it."
                : "Click a control to see it on your " + (Tab == 0 ? "controller" : "keyboard") + ". Click it again to rebind it.";
            OnShown();
            Fill();
            PerformLayout();
        }

        void OnShown()
        {
            bool shown = Visible && IsHandleCreated;
            if (shown) timer.Start(); else timer.Stop();
            if (shown && rig && Tab != Programs) wheel.StartProbe(); else if (wheel.Probing) wheel.StopProbe();
            if (!shown && feelTest != null) feelTest.Stop();
        }

        protected override void OnHandleCreated(EventArgs e) { base.OnHandleCreated(e); OnShown(); }

        protected override void Dispose(bool disposing)
        {
            if (disposing) { timer.Dispose(); tips.Dispose(); wheel.StopProbe(); if (feelTest != null) feelTest.Stop(); }
            base.Dispose(disposing);
        }

        protected override void OnLayout(LayoutEventArgs e)
        {
            base.OnLayout(e);
            if (side == null) return; // (while the constructor adds the controls)
            const int sideWidth = 312, top = 92;
            title.Location = new Point(-4, -6);
            subtitle.Location = new Point(0, title.Bottom);
            pill.SetBounds(Width - pill.Width, 4, pill.Width, pill.Height);
            tabs.SetBounds(pill.Left - 14 - tabs.Width, 4, tabs.Width, tabs.Height);
            side.SetBounds(Width - sideWidth, top, sideWidth, Math.Max(100, Height - top));
            var area = new Rectangle(0, top, Math.Max(100, Width - sideWidth - 20), Math.Max(100, Height - top - 30));
            pad.Bounds = area;
            wheelView.Bounds = area;
            hint.SetBounds(0, area.Bottom, area.Width, 30);
            if (programs != null) programs.SetBounds(0, top - 14, Width, Math.Max(100, Height - top + 14));
        }

        protected override void OnPaint(PaintEventArgs e)
        {
            using (var back = new SolidBrush(BackColor)) e.Graphics.FillRectangle(back, ClientRectangle);
        }

        // ---------------------------------------------------------------- the picked control and its card

        void Pick(string target)
        {
            if (rig)
            {
                if (target == RigTarget && wheel.Detecting == null) { StartRebind(); return; }
                RigTarget = target;
            }
            else
            {
                if (target == padTarget && listening == Listen.None) { StartRebind(); return; }
                padTarget = target;
            }
            StopListening();
            Fill();
        }

        string Target { get { return rig ? RigTarget : padTarget; } }

        static string StickSide(string target) { return target == "stick_left" ? "left" : target == "stick_right" ? "right" : null; }

        /// The bindings file's controls a picked part stands for.
        IEnumerable<string> Outputs(string target)
        {
            var stick = StickSide(target);
            if (stick == null) return new[] { target };
            var click = stick == "left" ? "l3" : "r3";
            if (Tab == 0) return new[] { "axis_" + stick + "_x", "axis_" + stick + "_y", click };
            return StickKeys.Select(k => "axis_" + stick + k).Concat(new[] { click });
        }

        string TargetName(string target)
        {
            if (rig) { var row = wheel.RowOf(target); return row != null ? row.Label : target; }
            switch (target)
            {
                case "stick_left": return "Left stick";
                case "stick_right": return "Right stick";
                case "touchpad_center": return "Touchpad";
                case "l2": return "L2 (brake)";
                case "r2": return "R2 (accelerate)";
            }
            var r = Bindings.RowOf(target);
            return r != null ? r.Label : target;
        }

        void PaintHeader(Graphics g)
        {
            g.SmoothingMode = SmoothingMode.AntiAlias;
            using (var back = new SolidBrush(Dark.Card)) g.FillRectangle(back, header.ClientRectangle);
            var tile = new RectangleF(0, 6, 56, 56);
            Dark.FillRounded(g, Color.FromArgb(20, 22, 27), tile, 8);
            using (var edge = new Pen(Dark.Border)) using (var path = Dark.RoundedRect(tile, 8)) g.DrawPath(edge, path);
            if (rig) wheelView.PaintIcon(g, tile, RigTarget); else pad.PaintIcon(g, tile, padTarget);
            using (var big = Dark.Ui(15f))
                TextRenderer.DrawText(g, TargetName(Target), big, new Rectangle(70, 8, header.Width - 70, 30), Dark.Text,
                                      TextFormatFlags.Left | TextFormatFlags.NoPrefix | TextFormatFlags.EndEllipsis);
            string tag;
            if (rig) { var row = EffectiveRow(RigTarget); tag = row == null || row.Source == null ? "Not mapped" : row.Automatic ? "Automatic" : "Mapped"; }
            else tag = Outputs(padTarget).All(o => bindings.IsDefault(o)) ? "Default" : "Custom";
            TextRenderer.DrawText(g, Dark.Spaced(tag.ToUpperInvariant()), Dark.Caps(8f), new Rectangle(71, 40, header.Width - 70, 18), Dark.Heading, TextFormatFlags.Left | TextFormatFlags.NoPrefix);
            using (var line = new Pen(Dark.Line)) g.DrawLine(line, 0, header.Height - 1, header.Width, header.Height - 1);
        }

        static List<Choice> PadChoices(bool axes, bool xbox)
        {
            var list = new List<Choice> { new Choice { Value = null, Text = "None" } };
            list.AddRange((axes ? Bindings.PadAxes : Bindings.PadButtons).Select(v => new Choice { Value = v, Text = InputNames.Pad(v, xbox) }));
            return list;
        }

        static List<Choice> KeyChoices()
        {
            var list = new List<Choice> { new Choice { Value = null, Text = "None" } };
            list.AddRange(Bindings.Keys.Select(v => new Choice { Value = v, Text = InputNames.Key(v) }));
            return list;
        }

        static void Set(ComboBox box, List<Choice> choices, string value)
        {
            box.BeginUpdate();
            box.Items.Clear();
            box.Items.AddRange(choices.Cast<object>().ToArray());
            int index = choices.FindIndex(c => c.Value == value);
            box.SelectedIndex = index >= 0 ? index : 0;
            box.EndUpdate();
        }

        // What each slot edits: the bindings file control, and pad or keys.
        readonly string[] slotOutput = new string[5];
        readonly bool[] slotPad = new bool[5];

        /// Fills the card from the picked control.
        void Fill()
        {
            filling = true;
            foreach (var slot in slots) slot.Visible = false;
            invert.Visible = false;
            if (rig)
            {
                var row = EffectiveRow(RigTarget);
                var slot = slots[0];
                slot.Name_.Text = "Mapped to";
                slot.Meter = true;
                slot.Value.Text = row != null ? Wheel.Describe(row) : "";
                slot.Visible = true;
                slot.PerformLayout();
                shownJob = null;
                ShowJob();
                // The invert is offered in any row that carries an axis (analog, d-pad or stick).
                invert.Visible = row != null && row.Source != null && !row.Automatic && row.Source.StartsWith("JOYAXIS");
                invert.Checked = row != null && row.Invert;
                rebind.Text = "Detect";
                reset.Text = "Clear";
            }
            else
            {
                rebind.Text = "Rebind";
                reset.Text = "Reset";
                int n = 0;
                var stick = StickSide(padTarget);
                if (stick == null)
                {
                    var row = Bindings.RowOf(padTarget);
                    if (row != null && !row.KeyboardOnly) PadSlot(n++, "Controller", padTarget, row.Axis);
                    if (row != null && !row.ControllerOnly) KeySlot(n++, "Keyboard", padTarget);
                }
                else if (Tab == 0)
                {
                    PadSlot(n++, "Left/right", "axis_" + stick + "_x", true);
                    PadSlot(n++, "Up/down", "axis_" + stick + "_y", true);
                    PadSlot(n++, "Press", stick == "left" ? "l3" : "r3", false);
                }
                else
                {
                    for (int i = 0; i < 4; ++i) KeySlot(n++, StickKeyNames[i], "axis_" + stick + StickKeys[i]);
                    KeySlot(n++, "Press", stick == "left" ? "l3" : "r3");
                }
            }
            filling = false;
            header.Invalidate();
            pad.Selected = padTarget;
            wheelView.Selected = rig ? RigTarget : null;
            pad.Invalidate();
            wheelView.Invalidate();
            ShowHint();
        }

        string shownJob;
        /// FEAT-RT-190: under the mapping, what the button does in GT7 for the wheel in "Game sees".
        void ShowJob()
        {
            if (jobs == null) return;
            var job = Tab == 2 ? jobs.JobOf(wheel.Present, RigTarget) : null;
            var text = job ?? "";
            if (text == shownJob) return;
            shownJob = text;
            var slot = slots[1];
            slot.Name_.Text = "In GT7";
            slot.Plain = true;
            slot.Value.Text = text;
            slot.Visible = job != null;
            slot.PerformLayout();
        }

        void PadSlot(int n, string name, string output, bool axis)
        {
            var slot = slots[n];
            slot.Name_.Text = name;
            slot.Meter = false;
            slot.Two = false;
            Set(slot.First, PadChoices(axis, Xbox), bindings.PadOf(output));
            slotOutput[n] = output;
            slotPad[n] = true;
            slot.Visible = true;
            slot.PerformLayout();
        }

        void KeySlot(int n, string name, string output)
        {
            var slot = slots[n];
            slot.Name_.Text = name;
            slot.Meter = false;
            slot.Two = true;
            var keys = KeyChoices();
            Set(slot.First, keys, bindings.KeyOf(output, 0));
            Set(slot.Second, keys, bindings.KeyOf(output, 1));
            slotOutput[n] = output;
            slotPad[n] = false;
            slot.Visible = true;
            slot.PerformLayout();
        }

        void OnSlotChanged(int n, int which)
        {
            if (filling || rig) return;
            var box = which == 0 ? slots[n].First : slots[n].Second;
            var choice = box.SelectedItem as Choice;
            var value = choice != null ? choice.Value : null;
            if (slotPad[n]) bindings.SetPad(slotOutput[n], value);
            else bindings.SetKey(slotOutput[n], which, value);
            StopListening();
            SaveBindings();
            if (!slotPad[n]) Fill(); // the second key moves up when the first is cleared
        }

        /// The line on the card; what the player has to do now stands out.
        void Say(string text, bool asks)
        {
            var color = asks ? Color.FromArgb(255, 210, 64) : Dark.DimText;
            if (cardHint.ForeColor != color)
            {
                cardHint.ForeColor = color;
                cardHint.Font = asks ? askFont : null;
            }
            if (cardHint.Text != text) cardHint.Text = text;
        }

        void ShowHint()
        {
            string text;
            if (error != null) text = error;
            else if (rig)
            {
                text = wheel.Detecting != null ? wheel.Status + " (" + wheel.SecondsLeft + ")" : wheel.Status.Length > 0 && wheel.Status != "Looking for wheels..." ? wheel.Status : "Click or tap the part again to detect it." + (Tab == 2 ? " " + Restart : "");
            }
            else if (listening == Listen.Pad)
            {
                text = (StickSide(padTarget) != null ? "Move the stick or press a button on your controller" : "Press a button on your controller") +
                       " (" + Math.Max(0, (int)Math.Ceiling((listenUntil - DateTime.Now).TotalSeconds)) + "). Esc cancels.";
            }
            else if (listening == Listen.Keys)
            {
                text = "Press the key for " + (StickSide(padTarget) != null ? StickKeyNames[4 - keyQueue.Count].ToLowerInvariant() : TargetName(padTarget)) + ". Esc cancels.";
            }
            else text = "Click or tap the button again to rebind it.";
            Say(text, error == null && (rig ? wheel.Detecting != null : listening != Listen.None));
            rebind.Text = rig ? (wheel.Detecting != null ? "Waiting" : "Detect") : listening != Listen.None ? "Waiting" : "Rebind";
        }

        // ---------------------------------------------------------------- rebinding

        void StartRebind()
        {
            error = null;
            if (rig)
            {
                var row = wheel.RowOf(RigTarget);
                if (row != null) wheel.StartDetect(row);
            }
            else if (Tab == 0)
            {
                listening = Listen.Pad;
                listenUntil = DateTime.Now.AddSeconds(6);
                listenBase = new Dictionary<int, Dictionary<string, float>>();
                foreach (var device in controllers) listenBase[device.Id] = Read(device);
            }
            else
            {
                listening = Listen.Keys;
                keyQueue.Clear();
                var stick = StickSide(padTarget);
                if (stick != null) keyQueue.AddRange(StickKeys.Select(k => "axis_" + stick + k));
                else keyQueue.Add(padTarget);
                Focus();
            }
            ShowHint();
        }

        void StopListening()
        {
            listening = Listen.None;
            keyQueue.Clear();
            wheel.CancelDetect();
        }

        void ResetTarget()
        {
            StopListening();
            if (rig)
            {
                var row = wheel.RowOf(RigTarget);
                // OwnedLine stays: the save removes the row's line (or rewrites it in place if the row
                // is re-mapped before saving).
                if (row != null) { row.Source = null; row.DeviceName = null; row.Invert = false; }
                SaveWheel();
            }
            else
            {
                foreach (var output in Outputs(padTarget)) bindings.Reset(output);
                SaveBindings();
            }
            Fill();
        }

        void ResetAll()
        {
            if (MessageBox.Show(FindForm(), "Put every button and key back to the defaults?", "ryGT7", MessageBoxButtons.OKCancel) != DialogResult.OK) return;
            StopListening();
            bindings.RestoreDefaults();
            SaveBindings();
            Fill();
        }

        protected override bool ProcessCmdKey(ref Message msg, Keys keyData)
        {
            if (listening == Listen.None && (!rig || wheel.Detecting == null)) return base.ProcessCmdKey(ref msg, keyData);
            if ((keyData & Keys.KeyCode) == Keys.Escape) { StopListening(); ShowHint(); return true; }
            if (listening != Listen.Keys) return base.ProcessCmdKey(ref msg, keyData);
            var key = InputNames.FromKeys(keyData, msg.LParam);
            if (key == null) return true;
            var output = keyQueue[0];
            keyQueue.RemoveAt(0);
            // The new key replaces the first one; the second stays (unless it is the same key).
            var second = bindings.KeyOf(output, 1);
            bindings.SetKey(output, 0, key);
            if (second == key) bindings.SetKey(output, 1, null);
            if (keyQueue.Count == 0) listening = Listen.None;
            SaveBindings();
            Fill();
            return true;
        }

        // ---------------------------------------------------------------- live input

        Dictionary<string, float> Read(Joysticks.Device device)
        {
            Joysticks.JoyInfoEx info;
            var result = new Dictionary<string, float>();
            if (!Joysticks.Read(device.Id, out info) || !PortsForm.Apply(state, device, info)) return result;
            var p = state;
            Action<string, bool> b = (name, on) => result[name] = on ? 1 : 0;
            b("cross", p.Cross); b("circle", p.Circle); b("square", p.Square); b("triangle", p.Triangle);
            b("l1", p.L1); b("r1", p.R1); b("l3", p.L3); b("r3", p.R3); b("back", p.Share || p.Touchpad); b("options", p.Options);
            b("pad_up", p.PadUp); b("pad_down", p.PadDown); b("pad_left", p.PadLeft); b("pad_right", p.PadRight);
            result["l2"] = p.L2; result["r2"] = p.R2;
            // Other controllers' triggers: their buttons (their axes there are often something else, resting halfway).
            if (!device.PlayStation && !device.Xbox)
            {
                result["l2"] = (info.Buttons & (1u << 6)) != 0 ? 1 : 0;
                result["r2"] = (info.Buttons & (1u << 7)) != 0 ? 1 : 0;
            }
            result["axis_left_x"] = p.LX; result["axis_left_y"] = p.LY; result["axis_right_x"] = p.RX; result["axis_right_y"] = p.RY;
            return result;
        }

        float Input(string name)
        {
            float v;
            return name != null && inputs.TryGetValue(name, out v) ? v : 0;
        }

        string PadLabel(string target)
        {
            var stick = StickSide(target);
            if (Tab == 0) return InputNames.PadShort(bindings.PadOf(stick != null ? (stick == "left" ? "l3" : "r3") : target), Xbox);
            if (stick == null) return InputNames.KeyShort(bindings.KeyOf(target, 0));
            // The four keys of a stick, as "W A S D" when they are letters.
            var keys = new[] { "_y_minus", "_x_minus", "_y_plus", "_x_plus" }.Select(k => bindings.KeyOf("axis_" + stick + k, 0)).ToArray();
            if (keys.All(k => k != null && k.Length == 1)) return string.Join(" ", keys.Select(k => k.ToUpperInvariant()).ToArray());
            return string.Join(" ", keys.Select(k => InputNames.KeyShort(k)).ToArray());
        }

        float PadLive(string target)
        {
            if (Tab != 0) return 0;
            var stick = StickSide(target);
            var input = bindings.PadOf(stick != null ? (stick == "left" ? "l3" : "r3") : target);
            return Math.Min(1, Input(input));
        }

        float WheelLive(string target)
        {
            var row = wheel.RowOf(target);
            if (row == null) return 0;
            lock (wheel.Gate) return wheel.Live(row) / 1000f;
        }

        /// What the game reads from a trigger: its input past the deadzone, 0 to 1.
        static float AfterDeadzone(float raw, int deadzone)
        {
            float v = raw * 127;
            return v <= deadzone ? 0 : Math.Min(1, (v - deadzone) / (127 - deadzone));
        }

        void Tick()
        {
            if (rig) { TickWheel(); return; }
            if (--rescan <= 0)
            {
                rescan = 60;
                controllers = Joysticks.Connected();
                if (active == null || !controllers.Any(d => d.Key == active.Key))
                {
                    bool wasXbox = Xbox;
                    active = controllers.FirstOrDefault();
                    if (Xbox != wasXbox) Fill();
                }
            }
            // The controller last used is the one shown.
            var now = new Dictionary<int, Dictionary<string, float>>();
            foreach (var device in controllers)
            {
                now[device.Id] = Read(device);
                if (device != active && now[device.Id].Any(p => !p.Key.StartsWith("axis") && p.Value > 0.5f))
                {
                    bool wasXbox = Xbox;
                    active = device;
                    if (Xbox != wasXbox) Fill();
                }
            }
            inputs = active != null && now.ContainsKey(active.Id) ? now[active.Id] : new Dictionary<string, float>();

            if (Tab == 0)
                pill.Show(active != null, active != null ? active.Name : "No controller", active != null ? "Connected" : "Plug one in");
            else
                pill.Show(true, "Keyboard", "Plays as player " + (keyboardPlayer.SelectedIndex + 1));

            pad.LeftStick = new PointF(Input(bindings.PadOf("axis_left_x")), Input(bindings.PadOf("axis_left_y")));
            pad.RightStick = new PointF(Input(bindings.PadOf("axis_right_x")), Input(bindings.PadOf("axis_right_y")));
            if (Tab == 1) pad.LeftStick = pad.RightStick = PointF.Empty;
            pad.Invalidate();
            l2Meter.Value = AfterDeadzone(Input(bindings.PadOf("l2")), bindings.L2Deadzone);
            r2Meter.Value = AfterDeadzone(Input(bindings.PadOf("r2")), bindings.R2Deadzone);

            if (listening == Listen.Pad) StepListen(now);
        }

        void StepListen(Dictionary<int, Dictionary<string, float>> now)
        {
            if (DateTime.Now > listenUntil) { listening = Listen.None; error = null; Say("Nothing pressed.", false); rebind.Text = "Rebind"; return; }
            var stick = StickSide(padTarget);
            foreach (var pair in now)
            {
                Dictionary<string, float> before;
                if (!listenBase.TryGetValue(pair.Key, out before)) continue;
                foreach (var input in pair.Value)
                {
                    float was;
                    before.TryGetValue(input.Key, out was);
                    bool axis = input.Key.StartsWith("axis_");
                    bool pressed = axis ? Math.Abs(input.Value) > 0.7f && Math.Abs(was) < 0.4f : input.Value > 0.6f && was < 0.3f;
                    if (!pressed || (axis && stick == null)) continue;
                    if (stick == null) bindings.SetPad(padTarget, input.Key);
                    else if (axis) bindings.SetPad("axis_" + stick + (input.Key.EndsWith("_x") ? "_x" : "_y"), input.Key);
                    else bindings.SetPad(stick == "left" ? "l3" : "r3", input.Key);
                    listening = Listen.None;
                    active = controllers.FirstOrDefault(d => d.Id == pair.Key) ?? active;
                    SaveBindings();
                    Fill();
                    return;
                }
            }
            ShowHint();
        }

        // FEAT-RT-176: the Rig page's Wheel, Pedals and Shifter tabs. Each has a list of what is connected: any device can be
        // picked, so a new one does not have to be on RyGT's list first.

        /// Force feedback, and how the game sees the wheel.
        void BuildWheel(TableLayoutPanel to, GameInfo game)
        {
            to.Controls.Add(new Heading("Wheel"));
            AddPicker(to, Wheel.Role.Device, "My wheel is");
            // FEAT-RT-192: optional analog handbrake, detected like the pedal axes.
            to.Controls.Add(Tip(ActionRow("Handbrake", "Detect", delegate
            {
                Pick("Handbrake");
                if (wheel.Detecting == null) StartRebind();
            }), "Optional analog handbrake lever or pedal axis. Click Detect and pull it all the way; the binding is saved as Handbrake = JOYAXIS:<n> in ryty-input.ini. The game only receives the handbrake when \"Game sees\" is set to a Fanatec or a MOZA."));
            to.Controls.Add(Tip(new SettingRow("Rotation", WheelSlider(90, 2880, 10, (char)0xB0 + "", () => wheel.Rotation, v => wheel.Rotation = v)),
                "Degrees, as set in your wheel's software."));
            to.Controls.Add(Note(Restart));
            to.Controls.Add(new Heading("Force feedback"));
            to.Controls.Add(Tip(new SettingRow("Strength", WheelSlider(0, 200, 1, "%", () => wheel.Gain, v => wheel.Gain = v)),
                "How strong the force is." + (jobs != null ? " Too weak? Look at GT7's own force settings first: Controller Settings, Steering Force Feedback." : "")));
            to.Controls.Add(Tip(new SettingRow("Damping", WheelSlider(0, 100, 1, "%", () => wheel.Damping, v => wheel.Damping = v)),
                "Slows the wheel's own movement. Raise it if the wheel swings to and fro on a straight or while you stand still."));
            to.Controls.Add(Tip(new SettingRow("Road detail", WheelSlider(0, 200, 1, "%", () => wheel.Detail, v => wheel.Detail = v)),
                "Extra force for quick changes, such as kerbs and bumps. The steady force stays the same."));
            if (game.TitleId == GameInfo.GT7.TitleId) // FEAT-GT7-450: the renderer plays GT7's force
            {
                to.Controls.Add(Tip(new SettingRow("Smoothing", WheelSlider(0, 100, 1, "%", () => wheel.Smoothing, v => wheel.Smoothing = v)),
                    "Joins the steps in the game's force. Higher is smoother but a little later: 50% adds about a hundredth of a second. Needs \"Game sees\" on a Fanatec or a MOZA."));
                // FEAT-RT-177: the MOZA bridge's vibration stream gain; 200% is the tuned default.
                vibration = WheelSlider(0, Wheel.VibrationMaximum(wheel.Present), 1, "%", () => wheel.Vibration, v => wheel.Vibration = v);
                to.Controls.Add(Tip(new SettingRow("Vibration", vibration),
                    "The game's own vibration: the road, the kerbs, the grass. The game sends it with \"Game sees\" on a Fanatec GT DD Pro, a GT DD Extreme or a MOZA (GT7 1.73) only. 0 turns it off. Set for you with the wheel: 200% for a MOZA, 20% for a GT DD Pro, 0% for any other. It works right away, also in a race."));
                // FEAT-GT7-1102: worked out from the car's motion (ryty_wheel_feel.h)
                to.Controls.Add(Tip(new SettingRow("Grip feel", WheelSlider(0, 100, 5, "%", () => wheel.Feel, v => wheel.Feel = v)),
                    "Lets you feel the limit coming. Rear about to slide: the wheel pulls into the slide. Front out of grip: it goes light. 0% is the game's force alone. Needs \"Game sees\" on a Fanatec or a MOZA."));
                // FIX-GT7-1107
                to.Controls.Add(Tip(WheelSwitch("Menu spring", () => wheel.MenuSpring, on => wheel.MenuSpring = on),
                    "GT7 pulls the wheel to the middle in menus and pauses. Off by default, as a strong direct drive wheel can swing to and fro on it. Needs \"Game sees\" on a Fanatec; with any other, the game decides."));
            }
            to.Controls.Add(Tip(WheelSwitch("Reverse the force direction", () => wheel.InvertForces, on => wheel.InvertForces = on),
                "Only if the wheel pushes the wrong way: into the corner instead of back to the middle."));
            to.Controls.Add(Tip(WheelSwitch("Fix a force that drops out", () => wheel.RestartForce, on => wheel.RestartForce = on),
                "Only for a wheel whose force stops now and then, such as the Simagic Alpha Mini: starts it again 20 times a second. On other wheels the force can feel rougher with it. " + Restart));
            to.Controls.Add(forceNote = Note(""));
            to.Controls.Add(new Heading("Compatibility"));
            present = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, FlatStyle = FlatStyle.Flat, Width = 150, DropDownWidth = 260 };
            bool moza = wheel.MozaOffered;
            if (!moza && wheel.Present == Wheel.PresentMoza) { wheel.Present = 0; Try(() => wheel.Save()); } // from 1.73 back to 1.71: no wheel at all otherwise
            present.Items.AddRange(Wheel.PresentNamesFor(game.TitleId == GameInfo.GT7.TitleId, moza));
            present.SelectedIndex = Math.Max(0, Math.Min(present.Items.Count - 1, wheel.Present));
            presentNote = Note("");
            present.SelectedIndexChanged += delegate { if (wheel.Present == present.SelectedIndex) return;
                wheel.Present = present.SelectedIndex;
                wheel.Vibration = Wheel.VibrationForModel(wheel.Present);
                ShowVibration();
                SaveWheel();
            };
            to.Controls.Add(presentRow = new SettingRow("Game sees", present));
            to.Controls.Add(presentNote);
            if (game.TitleId == GameInfo.GT7.TitleId)
            {
                var buttons = Note(ButtonsNote);
                buttons.ForeColor = Dark.AccentText;
                to.Controls.Add(buttons);
            }
            if (wheel.PadIsWheel) // a test switch that takes the game's forces away: only shown to turn it off
            {
                to.Controls.Add(WheelSwitch("Gamepad stands in for the wheel", () => wheel.PadIsWheel, on => wheel.PadIsWheel = on));
                to.Controls.Add(Note("This is on, and it stops your wheel: the game takes the gamepad of player 1 for the steering wheel, so your real wheel gets no force feedback and does not steer in a race. It was made for testing. Turn it off to drive with your wheel; it is then no longer shown here."));
            }
        }

        ComboBox present;
        Slider vibration; // GT7 only
        Label presentNote;
        SettingRow presentRow;
        Label forceNote;
        string shownTip;
        internal const string Restart = "Restart the game after a change.";
        internal const string ButtonsNote = "Check your buttons in GT7 after a change.";
        const string ButtonsTip = "GT7 keeps a separate button page for each wheel, so the same button can do something else, even reverse. Look at it before you race.";
        internal const string FeelNote = "Experimental: this is our closest match for your wheel, not a rule. Force feedback is personal, so try a few and keep the one that feels best in your hands.";

        /// FEAT-RT-187: the slider's end depends on the model.
        void ShowVibration()
        {
            if (vibration == null) return;
            int strength = wheel.Vibration; // a lower end moves the slider, and that sets the wheel's
            vibration.Maximum = Wheel.VibrationMaximum(wheel.Present);
            vibration.Value = strength;
        }

        /// The model follows the picked wheel; the note says what the chosen one means.
        void ShowPresent()
        {
            wheelView.Model = wheel.Present;
            // The second paddles are on some of the drawings only.
            if (rig && tabs.SelectedIndex == 0 && (RigTarget == "L4" || RigTarget == "R4") && !wheelView.WheelTargets.Contains(RigTarget)) Pick("Steering");
            if (!present.DroppedDown && present.SelectedIndex != wheel.Present) present.SelectedIndex = wheel.Present;
            ShowJob();
            string note;
            switch (wheel.Present)
            {
                case Wheel.PresentPodium: note = "The game's finest force. Every other wheel base brand, such as Simagic, Simucube or Asetek, gets this one."; break;
                case Wheel.PresentGtDdPro: case Wheel.PresentGtDdExtreme:
                    note = "The same fine force as a Fanatec Podium, with the game's own vibration on top (the Vibration slider)."; break;
                case Wheel.PresentCslElite: note = "The same force as a Fanatec Podium, with the button page of a CSL Elite."; break;
                case Wheel.PresentMoza: note = "The game drives your wheel as a MOZA base: a smoother force, with the game's own vibration on top."; break;
                case Wheel.PresentG29: case Wheel.PresentGPro: case Wheel.PresentRs50: note = "The game's Logitech force, which is coarser than a Fanatec Podium's."; break;
                default: note = "The game's Thrustmaster force, which is coarser than a Fanatec Podium's. " + Wheel.T300ModeHint; break;
            }
            bool gt7 = jobs != null;
            var tip = FeelNote + "\n\n" + note + (gt7 ? "\n\n" + ButtonsTip : "");
            if (tip != shownTip) { shownTip = tip; Tip(presentRow, tip); }
            note = "Chosen automatically to match your wheel. " + (wheel.Present == Wheel.PresentPodium ?
                   "Also used for brands " + (gt7 ? "GT7" : "the game") + " doesn't know, such as Simagic, Simucube, Asetek and others. " : "") + Restart;
            if (presentNote.Text != note) presentNote.Text = note;
            note = Wheel.ForceFollows(wheel.Present, gt7) ? "Restart the game after changing \"Fix a force that drops out\"." : Restart;
            if (forceNote.Text != note) forceNote.Text = note;
        }

        void BuildPedals(TableLayoutPanel to)
        {
            to.Controls.Add(new Heading("Pedals"));
            AddPicker(to, Wheel.Role.Pedals, "My pedals are");
            to.Controls.Add(ActionRow("All pedals", "Detect all", delegate { DetectAll(Wheel.Role.Pedals); }));
            to.Controls.Add(Note("Asks for the throttle, the brake and the clutch in turn. Leave out a pedal you don't have: it is passed over after 10 seconds."));
            to.Controls.Add(new SettingRow("Deadzone", WheelSlider(0, 20, 1, "%", () => wheel.PedalDeadzone, v => wheel.PedalDeadzone = v)));
            to.Controls.Add(Note("Raise it if a pedal is not at zero while your foot is off it."));
            to.Controls.Add(Note(Restart));
        }

        void BuildShifter(TableLayoutPanel to)
        {
            to.Controls.Add(new Heading("Shifter"));
            AddPicker(to, Wheel.Role.Shifter, "My shifter is");
            to.Controls.Add(ActionRow("All gears", "Detect all", delegate { DetectAll(Wheel.Role.Shifter); }));
            to.Controls.Add(Note("Asks for each gear in turn. A gear you don't have is passed over after 10 seconds."));
            to.Controls.Add(Note("A sequential shifter: on the Wheel tab, click a paddle, then Detect, and move the lever. The lever then takes that paddle's place."));
            to.Controls.Add(Note(Restart));
        }

        readonly ToolTip tips = new ToolTip { AutoPopDelay = 32000, InitialDelay = 400, ReshowDelay = 100 };
        static string Wrapped(string text, int width)
        {
            var lines = new System.Text.StringBuilder();
            int column = 0;
            foreach (var word in text.Split(' '))
            {
                if (column > 0) { bool next = column + 1 + word.Length > width; lines.Append(next ? '\n' : ' '); column = next ? 0 : column + 1; }
                lines.Append(word);
                column += word.Length;
            }
            return lines.ToString();
        }

        /// A setting's explanation, shown while the mouse is on it.
        T Tip<T>(T row, string text) where T : Control
        {
            text = string.Join("\n\n", text.Split(new[] { "\n\n" }, StringSplitOptions.None).Select(p => Wrapped(p, 64)));
            tips.SetToolTip(row, text);
            foreach (Control part in row.Controls) tips.SetToolTip(part, text);
            return row;
        }

        ToggleRow WheelSwitch(string text, Func<bool> get, Action<bool> set)
        {
            var row = new ToggleRow { Text = text, Checked = get() };
            row.CheckedChanged += delegate { set(row.Checked); SaveWheel(); };
            return row;
        }

        void DetectAll(Wheel.Role role)
        {
            error = null;
            wheel.DetectAll(role);
            FollowDetect();
        }

        /// Shows the pedal or gear that is asked for now.
        void FollowDetect()
        {
            if (wheel.Detecting != null) RigTarget = wheel.Detecting.Action;
            Fill();
        }

        class Picker
        {
            public Wheel.Role Role;
            public DarkComboBox Box;
            public Label Note;
            public List<string> Ids = new List<string>();
        }
        readonly List<Picker> pickers = new List<Picker>();
        bool fillingPicker;

        void AddPicker(TableLayoutPanel to, Wheel.Role role, string text)
        {
            var picker = new Picker { Role = role, Note = Note(""), Box = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, FlatStyle = FlatStyle.Flat, Width = 160, DropDownWidth = 340, Name = "Pick" + role } };
            picker.Box.SelectedIndexChanged += delegate
            {
                if (fillingPicker || picker.Box.SelectedIndex < 0) return;
                if (picker.Ids[picker.Box.SelectedIndex].Length == 0) return; // "Pick your ..." is no device
                StopListening();
                wheel.Choose(role, picker.Ids[picker.Box.SelectedIndex]);
                ShowVibration();
                SaveWheel();
                Fill();
            };
            to.Controls.Add(new SettingRow(text, picker.Box));
            to.Controls.Add(picker.Note);
            pickers.Add(picker);
            FillPicker(picker, new List<Wheel.Device>());
        }

        /// The connected devices to pick from; a picked one stays in the list while it is unplugged.
        void FillPicker(Picker picker, List<Wheel.Device> found)
        {
            if (picker.Box.DroppedDown) return;
            var choice = wheel.ChoiceOf(picker.Role);
            // Until something is picked the list says so; after that there are only devices in it.
            var ids = new List<string>();
            var names = new List<string>();
            if (choice.Length == 0)
            {
                ids.Add("");
                names.Add(picker.Role == Wheel.Role.Device ? "Pick your wheel" : picker.Role == Wheel.Role.Pedals ? "Pick your pedals" : "Pick your shifter");
            }
            foreach (var device in found)
            {
                if (device.Id.Length == 0 || ids.Contains(device.Id)) continue;
                ids.Add(device.Id);
                names.Add(device.Name + " (" + device.Id + ")" + (picker.Role == Wheel.Role.Device && device.Haptic ? ", force feedback" : ""));
            }
            if (!ids.Contains(choice))
            {
                ids.Add(choice);
                names.Add("Not connected (" + choice + ")");
            }
            fillingPicker = true;
            if (!names.SequenceEqual(picker.Box.Items.Cast<string>()))
            {
                picker.Ids = ids;
                picker.Box.Items.Clear();
                picker.Box.Items.AddRange(names.ToArray());
            }
            int index = picker.Ids.IndexOf(choice);
            if (picker.Box.SelectedIndex != index) picker.Box.SelectedIndex = index;
            fillingPicker = false;
            var note = NoteOf(picker.Role, choice, found.FirstOrDefault(d => choice.Length > 0 && d.Id == choice));
            if (picker.Note.Text != note) picker.Note.Text = note;
        }

        static string NoteOf(Wheel.Role role, string choice, Wheel.Device picked)
        {
            const string Saved = "Your own choice, saved on this PC.";
            switch (role)
            {
                case Wheel.Role.Device:
                    if (choice.Length == 0) return "Pick your wheel base here: it sets the force feedback up for it. If it is not in the list, switch it to PC mode: in Xbox mode Windows takes it for a gamepad, without force feedback.";
                    return picked != null && !picked.Haptic
                        ? "Windows reports no force feedback for this device, so it can only steer. Install its driver, or pick another one."
                        : Saved;
                case Wheel.Role.Pedals:
                    return choice.Length == 0 ? "Pick your pedals, then use Detect all once. Pedals plugged into the wheel base: pick the base."
                        : Saved + " Press each pedal: if the wrong one fills, use Detect all.";
                default:
                    return choice.Length == 0 ? "Pick your shifter, then use Detect all once." : Saved + " Use Detect all once to set its gears.";
            }
        }

        string shownMapping = "";

        void TickWheel()
        {
            if (Tab == Programs) return;
            wheel.WatchGame(); // FIX-GT7-790
            List<Wheel.Device> found;
            Wheel.Device primary;
            bool detected;
            string raw;
            float steering = 0;
            lock (wheel.Gate)
            {
                found = wheel.Devices;
                primary = wheel.DeviceOf((Wheel.Role)(Tab - 2));
                detected = wheel.StepDetect();
                raw = wheel.RawInput();
                var row = wheel.RowOf("Steering");
                if (wheel.Effective(row).Source != null) steering = wheel.Live(row) / 1000f - 0.5f;
            }
            pill.Show(primary != null, primary != null ? primary.Name : Tab == 3 ? "No pedals found" : Tab == 4 ? "No shifter picked" : "No wheel found",
                      primary != null ? (Tab != 2 ? "Connected" : primary.IsWheel ? "Wheel connected" : "Joystick connected") : wheel.Paused ? "Paused while the game runs" : wheel.Probing ? "Plug it in and start its software" : "Probe not running");
            foreach (var picker in pickers) FillPicker(picker, found);
            if (Tab == 2) ShowPresent();
            if (rawInput.Text != raw) rawInput.Text = raw.Length > 0 ? raw : "Nothing yet.";
            // The drawn wheel turns as far as yours (half the rotation each way).
            wheelView.WheelAngle = steering * wheel.Rotation;
            wheelView.Invalidate();
            if (slots[0].Visible && slots[0].Meter)
            {
                slots[0].Bar.Value = (int)(WheelLive(RigTarget) * 1000);
            }
            // What the game finds by itself changes as devices come and report where they rest.
            var mapping = Wheel.Describe(EffectiveRow(RigTarget));
            if (detected) { SaveWheel(); FollowDetect(); }
            else if (mapping != shownMapping) Fill();
            else ShowHint();
            shownMapping = mapping;
        }
    }
}
