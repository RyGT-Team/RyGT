// FEAT-GT7-899: how far away cars and scenery keep their finer models in the headset, on the Graphics page. Kept as two of
// GT7's variables, which the renderer reads and the Advanced page shows too.
// SPDX-License-Identifier: GPL-2.0-only

using System;
using System.Collections.Generic;
using System.Drawing;
using System.Globalization;
using System.IO;
using System.Windows.Forms;

namespace RyGT
{
    static class VrDetail
    {
        /// FEAT-GT7-1282: 1 plays in the headset, anything else on the monitor (Common::VrAsked).
        public const string Headset = "SHADGT_VR";
        public static bool ReadVr(IEnumerable<EnvVar> env)
        {
            bool vr = false;
            foreach (EnvVar entry in env)
                if (entry.Enabled && entry.Name == Headset) vr = (entry.Value ?? "").StartsWith("1", StringComparison.Ordinal);
            return vr;
        }
        /// Whether the renderer has the OpenXR loader in it (RYGT_OPENXR_SDK); null: it can't be read. Without the loader
        /// SHADGT_VR=1 shows nothing in the headset, and the paths that ask Common::VrAsked still leave the monitor's.
        public static bool? RendererHasVr(string root)
        {
            string file = Path.Combine(root, SwitchWalker.RendererFile);
            try { using (File.OpenRead(file)) { } }
            catch (IOException) { return null; }
            catch (UnauthorizedAccessException) { return null; }
            return App0Layout.FileContains(file, "XR_RUNTIME_JSON\0");
        }
        public const string Cars = "SHADGT_VR_CAR_LOD", Scenery = "SHADGT_VR_EVEN_DETAIL";
        /// FEAT-GT7-938: made-up pictures where the game's own come too late (PERF-GT7-930).
        public const string Fill = "SHADGT_VR_FILL";
        /// What each line of its list stands for. Not set is "0" too.
        public static readonly string[] FillValues = { "0", "1", "2", "3" };
        public static readonly string[] FillNames = { "Off", "Guess ahead", "Blend", "Blend at half rate" };
        /// FEAT-GT7-1191: 0 leaves the game's window black while the headset runs. 1 and more show it.
        public const string Monitor = "SHADGT_VR_MONITOR_EVERY";
        public static bool ReadMonitor(IEnumerable<EnvVar> env) { return Read(env, Monitor, 1) != 0; }
        /// FEAT-GT7-1196: 1 hands the pictures over through Direct3D 11, which other programs' overlays need.
        public const string Direct3D = "SHADGT_VR_DIRECT3D";
        /// The lines of its list: 0 and 1.
        public static readonly string[] ApiNames = { "Vulkan", "Direct3D 11 (supports overlays)" };
        public static bool ReadDirect3D(IEnumerable<EnvVar> env) { return Read(env, Direct3D, 0) == 1; }
        /// The value set, also one the list does not know; "0" without one that is on.
        public static string ReadFill(IEnumerable<EnvVar> env)
        {
            string value = "0";
            foreach (EnvVar entry in env)
                if (entry.Enabled && entry.Name == Fill) value = string.IsNullOrWhiteSpace(entry.Value) ? "0" : entry.Value.Trim();
            return value;
        }
        /// The renderer's own values when nothing is set (ryty_vr.cpp).
        public const double CarsDefault = 3.4, SceneryDefault = 1.5;
        /// What the renderer takes at most.
        public const double Least = 0.5, Most = 10;

        public static string Text(double value) { return value.ToString("0.0###", CultureInfo.InvariantCulture); }

        /// The value the game would use: the variable's, or the renderer's own without one that is on and a number.
        public static double Read(IEnumerable<EnvVar> env, string name, double standard)
        {
            double value = standard;
            foreach (EnvVar entry in env)
            {
                double set;
                if (entry.Enabled && entry.Name == name &&
                    double.TryParse(entry.Value, NumberStyles.Float, CultureInfo.InvariantCulture, out set)) value = set;
            }
            return value;
        }

        /// Written out for the default too: an older game file has another default.
        public static void Write(List<EnvVar> env, string name, double value) { Write(env, name, Text(value)); }
        public static void Write(List<EnvVar> env, string name, string value)
        {
            int at = env.FindIndex(e => e.Name == name);
            var entry = new EnvVar { Enabled = true, Name = name, Value = value };
            env.RemoveAll(e => e.Name == name);
            if (at < 0 || at > env.Count) env.Add(entry); else env.Insert(at, entry);
        }

        /// The scenery list: what each line stands for, finest first. 0 leaves the game's own numbers alone.
        public static readonly double[] SceneryValues = { 1, SceneryDefault, 2, 0 };
        public static readonly string[] SceneryNames = { "Finest (slowest)", "Fine (default)", "Medium (faster)", "As the game made it" };
    }

    /// FEAT-GT7-974/975: the sharp view that follows the eyes, in percent and degrees. The game works the pixels out for the headset it finds.
    static class VrFocus
    {
        public const string On = "SHADGT_VR_FOCUS", Outer = "SHADGT_VR_OUTER_PERCENT", Width = "SHADGT_VR_FOCUS_WIDTH", Density = "SHADGT_VR_SHARP_DENSITY",
                            Still = "SHADGT_VR_FOCUS_STILL", Outline = "SHADGT_VR_FOCUS_OUTLINE";
        /// The older settings in pixels, used while the ones above are not set.
        public const string OuterPixels = "SHADGT_VR_EYE_PIXELS", SharpPixels = "SHADGT_VR_SHARP_PIXELS";
        public const int SharpStandard = 150, WidthStandard = 30, OuterStandardPixels = 1280;

        /// The headset the game last ran with (user\vr-headset.txt, written by ryty_vr.cpp): its name, the pixels it asks for, and the
        /// tangents of its view up and down added. Null before that.
        public sealed class Headset
        {
            public string Name;
            public double Height, High;
            public static Headset Read(string root)
            {
                try
                {
                    string[] lines = File.ReadAllLines(Path.Combine(root, "user", "vr-headset.txt"));
                    string[] numbers = lines[1].Split(' ');
                    var one = new Headset { Name = lines[0].Trim(), Height = double.Parse(numbers[1], CultureInfo.InvariantCulture), High = double.Parse(numbers[2], CultureInfo.InvariantCulture) };
                    return one.Height >= 100 && one.Height < 100000 && one.High > 0.5 && one.High < 10 ? one : null;
                }
                catch { return null; }
            }
        }

        static int Sixteens(double pixels) { return (int)Math.Floor(pixels / 16 + 0.5) * 16; }
        static double Tan(double degrees) { return Math.Tan(degrees * Math.PI / 180); }
        /// As EyePixels and SharpPixels in ryty_vr.cpp.
        public static int OuterSide(Headset headset, double percent) { return Math.Max(960, Math.Min(3216, Sixteens(headset.Height * percent / 100))); }
        public static int SharpSide(Headset headset, double width, double density) { return Math.Max(640, Math.Min(4096, Sixteens(2 * Tan(width / 2) * headset.Height / headset.High * density / 100))); }
        public static double WidthOf(Headset headset, double pixels, double density) { return Math.Atan(pixels * headset.High / headset.Height * 100 / density / 2) * 360 / Math.PI; }
        /// OuterStandardPixels in percent of what the headset asks for.
        public static int OuterStandard(Headset headset) { return (int)Math.Max(15, Math.Min(100, Math.Round(OuterStandardPixels * 100 / headset.Height))); }
        /// The renderer's own when nothing is set.
        public static double StillStandard(double density) { return Math.Round(Math.Atan(5 / density) * 180 / Math.PI, 1); }

        /// Whether the settings can be shown as percent and degrees: they are set so, or the headset is known.
        public static bool OuterKnown(List<EnvVar> env, Headset headset) { return headset != null || VrDetail.Read(env, Outer, 0) > 0; }
        public static bool WidthKnown(List<EnvVar> env, Headset headset) { return headset != null || VrDetail.Read(env, Width, 0) > 0; }
        /// What the renderer takes when no size is set (EyePixels).
        static double UnsetPixels(Headset headset) { return Math.Max(960, Math.Min(2048, Sixteens(headset.Height * 0.6))); }
        public static double OuterOf(List<EnvVar> env, Headset headset)
        {
            double percent = VrDetail.Read(env, Outer, 0), pixels = VrDetail.Read(env, OuterPixels, 0);
            if (percent > 0) return percent;
            return headset == null ? 0 : (pixels > 0 ? pixels : RigPrograms.On(env, On) ? UnsetPixels(headset) : GamesHeight) * 100 / headset.Height;
        }
        public static double WidthOf(List<EnvVar> env, Headset headset, double density)
        {
            double width = VrDetail.Read(env, Width, 0), pixels = VrDetail.Read(env, SharpPixels, 0);
            if (width > 0) return width;
            if (headset == null) return 0;
            // Without a size of its own the focus has as many pixels as the outer view.
            return WidthOf(headset, pixels > 0 ? Math.Min(pixels, headset.Height) : OuterSide(headset, OuterOf(env, headset)), density);
        }

        /// What the game draws for an eye when neither the focus nor a size is set.
        const int GamesWidth = 1344, GamesHeight = 1512;
        /// The same without the focus: one picture for each eye.
        public static string SaysOff(List<EnvVar> env, Headset headset)
        {
            if (headset == null) return "Start the game once with your headset connected: then its resolution is known.";
            double percent = VrDetail.Read(env, Outer, 0), pixels = VrDetail.Read(env, OuterPixels, 0);
            if (percent <= 0 && pixels <= 0)
                return string.Format(CultureInfo.InvariantCulture, "Drawn for each eye: {0} x {1}, the game's own size. Move the outer resolution for another.", GamesWidth, GamesHeight);
            int side = percent > 0 ? OuterSide(headset, percent) : (int)Math.Max(960, Math.Min(4096, pixels)) / 16 * 16; // as EyePixels in ryty_vr.cpp
            return string.Format(CultureInfo.InvariantCulture, "Drawn for each eye: {0} x {0}, everything alike.", side) +
                   (side < headset.Height / 2 ? " That is coarse without foveated rendering: raise the outer resolution." : "");
        }

        /// What the settings come to; names no headset and none of its own numbers.
        public static string Says(Headset headset, double outer, double width, double density, double still)
        {
            if (headset == null) return "Start the game once with your headset connected: then its resolution is known, and what cannot be set yet can be.";
            int eye = OuterSide(headset, outer), sharp = SharpSide(headset, width, density);
            string text = string.Format(CultureInfo.InvariantCulture, "Drawn for each eye: focus {0} x {0}, outer {1} x {1}, together {2:0.0} times the default.",
                                        sharp, eye, (double)(sharp * (long)sharp + eye * (long)eye) /
                                        (Math.Pow(SharpSide(headset, WidthStandard, SharpStandard), 2) + Math.Pow(OuterSide(headset, OuterStandard(headset)), 2)));
            double real = WidthOf(headset, sharp, density), most = Math.Atan(0.8 * Tan(real / 2)) * 180 / Math.PI;
            if (Math.Abs(real - width) > 1) text += string.Format(CultureInfo.InvariantCulture, " The focus is drawn {0:0}\u00b0 wide: its picture has 640 to 4096 pixels.", real);
            if (Math.Abs(eye - headset.Height * outer / 100) > 24) text += " The outer picture has 960 to 3216 pixels.";
            if (still > most) text += string.Format(CultureInfo.InvariantCulture, " The focus follows after {0:0.0}\u00b0 at the latest, before the eyes reach its edge.", most);
            return text;
        }
    }

    /// FEAT-GT7-1283: the headset's color correction. GT7's variables for the start of the game, and user\vr-color.txt, which the
    /// running game reads (ryty_gpu/ryty_vr_color.h).
    static class VrColor
    {
        public const string On = "SHADGT_VR_COLOR";

        public class Setting
        {
            public string Name, Label;
            public int Least, Most, Standard, Step; // in the slider's steps; Scale of them are 1 in the variable
            public double Scale = 1;
            public Func<int, string> Format;
            public string Text(int value) { return (value / Scale).ToString(Scale == 1 ? "0" : "0.00", CultureInfo.InvariantCulture); }
            public int Read(IEnumerable<EnvVar> env)
            {
                double value = VrDetail.Read(env, Name, Standard / Scale) * Scale;
                return double.IsNaN(value) ? Standard : (int)Math.Round(Math.Max(Least, Math.Min(Most, value)));
            }
        }

        static string Signed(int value) { return value > 0 ? "+" + value : value.ToString(CultureInfo.InvariantCulture); }

        /// In the file's order.
        public static readonly Setting[] Settings =
        {
            new Setting { Name = "SHADGT_VR_COLOR_BRIGHTNESS", Label = "Brightness", Least = 50, Most = 150, Standard = 100, Step = 5, Format = v => v + "%" },
            new Setting { Name = "SHADGT_VR_COLOR_CONTRAST", Label = "Contrast", Least = 50, Most = 150, Standard = 100, Step = 5, Format = v => v + "%" },
            new Setting { Name = "SHADGT_VR_COLOR_GAMMA", Label = "Gamma", Least = 50, Most = 200, Standard = 100, Step = 5, Scale = 100, Format = v => (v / 100.0).ToString("0.00", CultureInfo.InvariantCulture) },
            new Setting { Name = "SHADGT_VR_COLOR_SATURATION", Label = "Saturation", Least = 0, Most = 200, Standard = 100, Step = 10, Format = v => v + "%" },
            new Setting { Name = "SHADGT_VR_COLOR_TEMPERATURE", Label = "Temperature", Least = -100, Most = 100, Standard = 0, Step = 10, Format = Signed },
            new Setting { Name = "SHADGT_VR_COLOR_TINT", Label = "Tint", Least = -100, Most = 100, Standard = 0, Step = 10, Format = Signed },
        };

        public static bool IsOn(IEnumerable<EnvVar> env) { return VrDetail.Read(env, On, 0) == 1; }

        /// The line the running game reads.
        public static string Line(IEnumerable<EnvVar> env)
        {
            string line = IsOn(env) ? "1" : "0";
            foreach (Setting one in Settings) line += " " + one.Text(one.Read(env));
            return line + " end";
        }

        /// Tells a running game. Without one it does no harm: a game that starts takes the variables.
        public static void Tell(string root, IEnumerable<EnvVar> env)
        {
            try
            {
                string folder = Path.Combine(root, "user");
                if (Directory.Exists(folder)) File.WriteAllText(Path.Combine(folder, "vr-color.txt"), Line(env));
            }
            catch (IOException) { } // the settings are saved all the same
            catch (UnauthorizedAccessException) { }
        }
    }

    partial class LoaderForm
    {
        /// FEAT-GT7-1282: VR or the monitor, on GT7's Display page.
        void AddVrSwitch(TableLayoutPanel page, TableLayoutPanel panel)
        {
            var where = new Segmented("MONITOR", "VR") { Name = "PlayOn", AccessibleName = "Play in VR or on the monitor" };
            panel.Controls.Add(new SettingRow("Play on", where) { NoLine = true });
            var hint = Hint(VrDetail.RendererHasVr(state.RootOf(GameKind.GT7)) == false
                ? "The installed renderer was built without VR (OpenXR). Leave this on Monitor: VR would show nothing in the headset and turns off some of the monitor's speed-ups."
                : "VR: races in the headset with head tracking, the menus on a flat screen in front of you. Start the headset's software first. " +
                  "More for the headset is on the Graphics page.");
            hint.Name = "PlayOnHint";
            panel.Controls.Add(hint);
            bool reading = false;
            Action read = delegate
            {
                reading = true;
                try { where.SelectedIndex = VrDetail.ReadVr(SettingsOf(GameKind.GT7).Env) ? 1 : 0; }
                finally { reading = false; }
            };
            read();
            page.VisibleChanged += delegate { if (page.Visible) read(); }; // the Advanced page may have changed it
            where.SelectedIndexChanged += delegate
            {
                if (reading) return;
                var s = SettingsOf(GameKind.GT7);
                VrDetail.Write(s.Env, VrDetail.Headset, where.SelectedIndex == 1 ? "1" : "0");
                try { s.Save(); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
        }

        void BuildVrDetail(TableLayoutPanel graphicsPage)
        {
            var vr = Section(graphicsPage, "VR headset");
            var monitor = new ToggleRow { Text = "Show the game on the monitor too", NoLine = true, AccessibleName = "Show the game on the monitor too in VR" };
            vr.Controls.Add(monitor);
            vr.Controls.Add(Hint("Off: once the headset runs, nothing is drawn in the game's window, which leaves the graphics card more time for the headset. " +
                                 "Names cannot be typed in then: a new one keeps the game's suggestion. Takes effect when the game starts."));
            var api = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Width = 230, FlatStyle = FlatStyle.Flat, AccessibleName = "Send pictures to the headset with" };
            api.Items.AddRange(VrDetail.ApiNames);
            vr.Controls.Add(new SettingRow("Send pictures to the headset with", api) { NoLine = true });
            vr.Controls.Add(Hint("Vulkan is the default. Most overlays require Direct3D. " +
                                 "The game itself is drawn the same way with both. OpenXR Toolkit is kept out of GT7 with Direct3D 11. Takes effect when the game starts."));
            var fill = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Width = 230, FlatStyle = FlatStyle.Flat, AccessibleName = "Fill in missing pictures in VR" };
            vr.Controls.Add(new SettingRow("Fill in missing pictures", fill) { NoLine = true });
            vr.Controls.Add(Hint("Smoother motion when the game is slower than the headset: when it is late with a picture, the headset gets a made-up one. " +
                                 "Guess ahead makes it from the last picture and costs about 1% of the speed. Blend makes it from the pictures before and after where the later one is there already, " +
                                 "else as Guess ahead. Blend takes about 0.5 GB more graphics memory. Both normally add no delay. " +
                                 "Blend at half rate holds races at half the headset's rate (45 at 90 Hz) and blends one picture between each two: always even, but with more delay, and the car answers later. The fps display shows real and made-up pictures separately. Used in the headset only."));
            var row = new FlowLayoutPanel { AutoSize = true, WrapContents = false, Margin = new Padding(0), BackColor = Color.Transparent };
            var cars = new Slider { Minimum = 10, Maximum = 60, SmallChange = 1, LargeChange = 5, Size = new Size(230, 28), AccessibleName = "Car detail in VR",
                                    Format = v => VrDetail.Text(v / 10.0) };
            var standard = new Button { Text = "Default", Size = new Size(74, 26), Margin = new Padding(6, 1, 0, 1), AccessibleName = "Car detail in VR: default" };
            row.Controls.Add(cars);
            row.Controls.Add(standard);
            vr.Controls.Add(new SettingRow("Car detail", row));
            vr.Controls.Add(Hint("How far away cars keep their finer models. " + VrDetail.Text(VrDetail.CarsDefault) + " is the default; lower is faster with many cars in view, " +
                                 "and distant cars get simpler sooner. Used in the headset only."));
            var scenery = new DarkComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Width = 230, FlatStyle = FlatStyle.Flat, AccessibleName = "Scenery detail in VR" };
            vr.Controls.Add(new SettingRow("Scenery detail", scenery));
            vr.Controls.Add(Hint("Makes a difference on tracks that GT7 simplifies for the headset, such as Spa, Goodwood, Kyoto, Le Mans and Mount Panorama. " +
                                 "It acts on cars there too. Used in the headset only."));

            var foveated = new ToggleRow { Text = "Foveated rendering", NoLine = true, AccessibleName = "Foveated rendering in VR" };
            vr.Controls.Add(foveated);
            vr.Controls.Add(Hint("The part you look at is drawn sharp, the rest coarser. Without eye tracking the sharp part stays in the middle. " +
                                 "Off: everything is drawn at the outer resolution below. Takes effect when the game starts."));
            Func<string, int, int, int, Func<int, string>, Slider> focusSlider = delegate (string name, int least, int most, int large, Func<int, string> format)
            {
                var slider = new Slider { Minimum = least, Maximum = most, SmallChange = 1, LargeChange = large, Size = new Size(310, 28), AccessibleName = name + " in VR", Format = format };
                vr.Controls.Add(new SettingRow(name, slider));
                return slider;
            };
            bool widthKnown = true, outerKnown = true;
            var sharpness = focusSlider("Focus resolution", 50, 200, 10, v => v + "%");
            var width = focusSlider("Focus area width", 15, 60, 5, v => widthKnown ? v + "\u00b0" : "?");
            var outer = focusSlider("Outer resolution", 15, 100, 5, v => outerKnown ? v + "%" : "?");
            var still = focusSlider("Eye movement before the focus follows", 5, 150, 5, v => (v / 10.0).ToString("0.0", CultureInfo.InvariantCulture) + "\u00b0");
            var outline = new ToggleRow { Text = "Show the focus area's outline", NoLine = true, AccessibleName = "Show the focus area's outline in VR" };
            vr.Controls.Add(outline);
            vr.Controls.Add(Hint("A green line around the part that is drawn sharp, to see where it is and how it follows your eyes. Takes effect when the game starts."));
            var load = Hint("");
            vr.Controls.Add(load);
            var focusStandard = new Button { Text = "Default", Size = new Size(74, 26), Margin = new Padding(0, 1, 0, 1), AccessibleName = "Foveated rendering: default" };
            vr.Controls.Add(new SettingRow("All four back to the default", focusStandard));
            vr.Controls.Add(Hint("Percent of the resolution your headset asks for; above 100% the picture is finer than that and is scaled down. Wider and finer cost speed. " +
                                 "A larger eye movement leaves less sharp picture around quick glances. " +
                                 "Takes effect when the game starts."));

            var color = new ToggleRow { Name = VrColor.On, Text = "Color correction", NoLine = true, AccessibleName = "Color correction in VR" };
            vr.Controls.Add(color);
            var colors = new Slider[VrColor.Settings.Length];
            for (int i = 0; i < colors.Length; ++i)
            {
                var one = VrColor.Settings[i];
                colors[i] = new Slider { Name = one.Name, Minimum = one.Least, Maximum = one.Most, SmallChange = 1, LargeChange = one.Step, Size = new Size(310, 28),
                                         AccessibleName = one.Label + " in VR", Format = one.Format };
                vr.Controls.Add(new SettingRow(one.Label, colors[i]));
            }
            var colorStandard = new Button { Name = "VrColorDefault", Text = "Default", Size = new Size(74, 26), Margin = new Padding(0, 1, 0, 1), AccessibleName = "Color correction: default" };
            vr.Controls.Add(new SettingRow("All six back to the default", colorStandard));
            vr.Controls.Add(Hint("Changes the race and the menus in the headset, not the picture on the monitor. Higher gamma lifts the dark parts. " +
                                 "Temperature goes from cool to warm, tint from green to magenta. " +
                                 "The switch takes effect when the game starts; if it was on then, the sliders also work while you play."));

            bool reading = false;
            var values = new List<double>();
            var fillValues = new List<string>();
            Action read = delegate
            {
                reading = true;
                try
                {
                    var env = SettingsOf(GameKind.GT7).Env;
                    monitor.Checked = VrDetail.ReadMonitor(env);
                    color.Checked = VrColor.IsOn(env);
                    for (int i = 0; i < colors.Length; ++i)
                    {
                        colors[i].Value = VrColor.Settings[i].Read(env);
                        colors[i].Enabled = color.Checked;
                    }
                    colorStandard.Enabled = color.Checked;
                    api.SelectedIndex = VrDetail.ReadDirect3D(env) ? 1 : 0;
                    string filled = VrDetail.ReadFill(env);
                    fillValues.Clear();
                    fillValues.AddRange(VrDetail.FillValues);
                    fill.Items.Clear();
                    fill.Items.AddRange(VrDetail.FillNames);
                    if (!fillValues.Contains(filled)) { fillValues.Add(filled); fill.Items.Add("Own value (" + filled + ")"); }
                    fill.SelectedIndex = fillValues.IndexOf(filled);
                    int tenths = (int)Math.Round(Math.Max(VrDetail.Least, Math.Min(VrDetail.Most, VrDetail.Read(env, VrDetail.Cars, VrDetail.CarsDefault))) * 10);
                    // A value from the Advanced page beyond the slider's ends makes it longer.
                    cars.Minimum = Math.Min(10, tenths);
                    cars.Maximum = Math.Max(60, tenths);
                    cars.Value = tenths;
                    double kept = VrDetail.Read(env, VrDetail.Scenery, VrDetail.SceneryDefault);
                    var headset = VrFocus.Headset.Read(state.RootOf(GameKind.GT7));
                    double density = Math.Max(50, Math.Min(200, VrDetail.Read(env, VrFocus.Density, 1) * 100));
                    double eye = VrFocus.OuterOf(env, headset), wide = VrFocus.WidthOf(env, headset, density), move = VrDetail.Read(env, VrFocus.Still, 0);
                    if (move <= 0) move = VrFocus.StillStandard(density);
                    widthKnown = VrFocus.WidthKnown(env, headset);
                    outerKnown = VrFocus.OuterKnown(env, headset);
                    sharpness.Value = (int)Math.Round(density);
                    width.Value = (int)Math.Round(wide);
                    outer.Value = (int)Math.Round(eye);
                    still.Value = (int)Math.Round(move * 10);
                    bool on = RigPrograms.On(env, VrFocus.On);
                    foreach (Control one in new Control[] { sharpness, width, still, outline, focusStandard }) one.Enabled = on;
                    foveated.Checked = on;
                    outline.Checked = VrDetail.Read(env, VrFocus.Outline, 0) == 1;
                    width.Enabled = on && widthKnown;
                    outer.Enabled = outerKnown; // without the focus it is the whole picture's
                    width.Invalidate();
                    outer.Invalidate();
                    load.Text = on ? VrFocus.Says(headset, eye, wide, density, move) : VrFocus.SaysOff(env, headset);
                    values.Clear();
                    values.AddRange(VrDetail.SceneryValues);
                    scenery.Items.Clear();
                    scenery.Items.AddRange(VrDetail.SceneryNames);
                    if (!values.Contains(kept)) { values.Add(kept); scenery.Items.Add("Own value (" + VrDetail.Text(kept) + ")"); }
                    scenery.SelectedIndex = values.IndexOf(kept);
                }
                finally { reading = false; }
            };
            Action<string, string> write = delegate (string name, string value)
            {
                if (reading) return;
                var s = SettingsOf(GameKind.GT7);
                VrDetail.Write(s.Env, name, value);
                try { s.Save(); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
            // Each slider writes its own setting. The width goes with the resolution and the outer view too where it is still in pixels: it would change with them.
            Action<Action<List<EnvVar>>> writeFocus = delegate (Action<List<EnvVar>> change)
            {
                if (reading) return;
                var s = SettingsOf(GameKind.GT7);
                change(s.Env);
                try { s.Save(); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
                read();
            };
            Action<List<EnvVar>> keepWidth = delegate (List<EnvVar> env) { if (VrDetail.Read(env, VrFocus.Width, 0) <= 0 && widthKnown) VrDetail.Write(env, VrFocus.Width, width.Value); };
            read();
            graphicsPage.VisibleChanged += delegate { if (graphicsPage.Visible) read(); }; // the Advanced page may have changed them
            cars.ValueChanged += delegate { write(VrDetail.Cars, VrDetail.Text(cars.Value / 10.0)); };
            Action<Action<List<EnvVar>>> writeColor = delegate (Action<List<EnvVar>> change)
            {
                if (reading) return;
                writeFocus(change);
                VrColor.Tell(state.RootOf(GameKind.GT7), SettingsOf(GameKind.GT7).Env);
            };
            color.CheckedChanged += delegate { writeColor(env => VrDetail.Write(env, VrColor.On, color.Checked ? "1" : "0")); };
            for (int i = 0; i < colors.Length; ++i)
            {
                var slider = colors[i];
                var one = VrColor.Settings[i];
                slider.ValueChanged += delegate { writeColor(env => VrDetail.Write(env, one.Name, one.Text(slider.Value))); };
            }
            colorStandard.Click += delegate { writeColor(env => { foreach (var one in VrColor.Settings) VrDetail.Write(env, one.Name, one.Text(one.Standard)); }); };
            monitor.CheckedChanged += delegate { write(VrDetail.Monitor, monitor.Checked ? "1" : "0"); };
            api.SelectedIndexChanged += delegate { if (api.SelectedIndex >= 0) write(VrDetail.Direct3D, api.SelectedIndex == 1 ? "1" : "0"); };
            fill.SelectedIndexChanged += delegate { if (fill.SelectedIndex >= 0) write(VrDetail.Fill, fillValues[fill.SelectedIndex]); };
            foveated.CheckedChanged += delegate { writeFocus(env => { if (foveated.Checked) VrDetail.Write(env, VrFocus.On, "1"); else env.RemoveAll(e => e.Name == VrFocus.On); }); };
            outline.CheckedChanged += delegate { write(VrFocus.Outline, outline.Checked ? "1" : "0"); };
            sharpness.ValueChanged += delegate { writeFocus(env => { VrDetail.Write(env, VrFocus.Density, sharpness.Value / 100.0); keepWidth(env); }); };
            width.ValueChanged += delegate { writeFocus(env => VrDetail.Write(env, VrFocus.Width, width.Value)); };
            still.ValueChanged += delegate { writeFocus(env => VrDetail.Write(env, VrFocus.Still, still.Value / 10.0)); };
            outer.ValueChanged += delegate { writeFocus(env => { VrDetail.Write(env, VrFocus.Outer, outer.Value); keepWidth(env); }); };
            focusStandard.Click += delegate
            {
                writeFocus(env =>
                {
                    VrDetail.Write(env, VrFocus.Density, VrFocus.SharpStandard / 100.0);
                    VrDetail.Write(env, VrFocus.Width, VrFocus.WidthStandard);
                    var headset = VrFocus.Headset.Read(state.RootOf(GameKind.GT7));
                    if (headset != null) VrDetail.Write(env, VrFocus.Outer, VrFocus.OuterStandard(headset));
                    else
                    {
                        env.RemoveAll(e => e.Name == VrFocus.Outer);
                        VrDetail.Write(env, VrFocus.OuterPixels, VrFocus.OuterStandardPixels.ToString(CultureInfo.InvariantCulture));
                    }
                    env.RemoveAll(e => e.Name == VrFocus.Still); // it goes with the resolution then
                });
            };
            standard.Click += delegate { cars.Value = (int)Math.Round(VrDetail.CarsDefault * 10); };
            scenery.SelectedIndexChanged += delegate { if (scenery.SelectedIndex >= 0) write(VrDetail.Scenery, VrDetail.Text(values[scenery.SelectedIndex])); };
        }
    }
}
