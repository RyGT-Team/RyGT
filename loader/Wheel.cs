// RyGT loader: the steering wheel and pedal mapping.
// It edits ryty-input.ini (the wheel lines: JOYAXIS / JOYBUTTON / JOYHAT) and ryty-wheel.ini,
// which libScePad reads, and keeps every other line of both files as it is. Live wheel state
// comes from tools\ryty-wheel-probe.exe, which reads joysticks the same way libScePad does, so
// the axis and button numbers here are the ones the game uses.
// SPDX-License-Identifier: GPL-2.0-only

using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Text;

namespace RyGT
{
    class Wheel
    {
        /// One joystick as the probe reports it, with its latest state.
        public class Device
        {
            public int Instance;
            public string Name;
            public string Id = "";   // its USB vendor:product, "36e6:400d"
            public bool Listed;      // on RyGT's or SDL's list of wheels
            public bool Chosen;      // FEAT-RT-176: the player picked it as the wheel
            public bool IsWheel { get { return Listed || Chosen; } }
            public bool Haptic;
            public int[] Axes = new int[0];
            public HashSet<int> Buttons = new HashSet<int>();
            public int[] Hats = new int[0];
            public int[] Rest = new int[0];     // the axes' resting values; empty before the probe captures them
        }

        /// One mappable control: an analog action (JOYAXIS) or a pad button (JOYBUTTON / JOYHAT).
        public class Row
        {
            public string Action, Label;
            public bool Analog;
            public string Source;        // "JOYAXIS:1", "JOYBUTTON:13", "JOYHAT:UP" or null
            public string DeviceName;    // null: the wheel
            public string OwnedLine;     // the ini line this row loaded; null: no line
            public bool Automatic;       // not the player's own mapping: what the game finds by itself (Effective)
            public bool Invert;
        }

        public readonly Row[] Rows = BuildRows();

        // FEAT-RT-031: the models the game can be told it has (wheel settings "Present"); the game
        // uses that model's own force feedback driver and button layout.
        // FEAT-RT-189: every base GT7 knows and RyGT can speak to. The first three are GT Sport's, too.
        public static readonly string[] PresentNames = { "Fanatec Podium", "Logitech G29 / G923", "Thrustmaster T300RS",
                                                         "Fanatec GT DD Pro", "Fanatec GT DD Extreme", "Fanatec CSL Elite",
                                                         "Logitech G PRO", "Logitech RS50",
                                                         "Thrustmaster T-GT", "Thrustmaster T598", "Thrustmaster T150", "MOZA R5 / R16" };
        internal static readonly string[] PresentIds = { "0eb7:0e05", "046d:c24f", "044f:b66d",
                                                         "0eb7:0e07", "0eb7:0e07:0c", "0eb7:0e04", // 0c: the base model behind the same USB ID
                                                         "046d:c269", "046d:c274",
                                                         "044f:b684", "044f:b6a1", "044f:b677", "346e:0004" };
        internal const int PresentPodium = 0, PresentG29 = 1, PresentT300 = 2, PresentGtDdPro = 3, PresentGtDdExtreme = 4, PresentCslElite = 5,
                           PresentGPro = 6, PresentRs50 = 7, PresentTGt = 8, PresentT598 = 9, PresentT150 = 10, PresentMoza = 11;
        /// GT Sport is offered the first three, GT7 all it has a name and a button page for; only GT7 1.73 has a MOZA (FEAT-RT-177).
        internal static string[] PresentNamesFor(bool gt7, bool moza) { return PresentNames.Take(moza ? PresentNames.Length : gt7 ? PresentMoza : PresentGtDdPro).ToArray(); }
        /// The strength of the game's vibration that suits a model: the game sends it to a MOZA and a GT DD Pro only. A GT DD Pro gets it
        /// about ten times as strong from the game (measured: up to full force).
        internal static int VibrationForModel(int present) { return present == PresentMoza ? 200 : present == PresentGtDdPro || present == PresentGtDdExtreme ? 20 : 0; }
        /// Above 100% a GT DD Pro's vibration is far too much; a MOZA's begins much weaker.
        internal static int VibrationMaximum(int present) { return present == PresentMoza ? 400 : 100; }
        internal const string T300ModeHint = "Keep a Thrustmaster wheel itself in PS3/PC mode.";

        // FEAT-RT-176, FEAT-RT-189: the base the game is told, by the real wheel's USB ID on a PC: itself where the game knows it, else
        // the nearest of its make (PresentFor), and a Fanatec Podium for every make the game does not know. A CSL DD, a GT DD Pro and a ClubSport DD have one ID; a T-GT II has a T300RS's.
        // A T150, a T-GT and a T598 begin as a T300RS and an RS50 as a G29; their own names can be picked by hand.
        static readonly Dictionary<string, int> Bases = new Dictionary<string, int>
        {
            { "0eb7:0005", PresentCslElite }, { "0eb7:0e03", PresentCslElite }, { "0eb7:0020", PresentGtDdPro },
            { "0eb7:0001", PresentCslElite }, { "0eb7:0004", PresentCslElite }, { "0eb7:0011", PresentCslElite }, // ClubSport V2 and V2.5, CSR Elite: belts, too
            { "046d:c268", PresentGPro }, { "046d:c269", PresentGPro }, { "046d:c272", PresentGPro },
            { "044f:b66d", PresentT300 }, { "044f:b66e", PresentT300 }, { "044f:b66f", PresentT300 },
            { "044f:b677", PresentT300 }, { "044f:b681", PresentT300 }, { "044f:b684", PresentT300 }, { "044f:b6a1", PresentT300 }
        };
        // libScePad's and SDL's lists of the wheels that are a G29 to the game.
        static readonly int[] LogitechWheels =
        {
            0xc24f, 0xc260, 0xc261, 0xc262, 0xc266, 0xc267, 0xc26d, 0xc26e, 0xc294, 0xc298, 0xc299, 0xc29a, 0xc29b
        };
        static readonly int[] LogitechDirectDrive = { 0xc268, 0xc269, 0xc272, 0xc274, 0xc275, 0xc276 };

        /// Its pedals read the middle until one is touched (FIX-RT-178).
        static bool IsLogitech(string id)
        {
            int product;
            return id.StartsWith("046d:") && int.TryParse(id.Substring(5), NumberStyles.AllowHexSpecifier, CultureInfo.InvariantCulture, out product) &&
                (LogitechWheels.Contains(product) || LogitechDirectDrive.Contains(product));
        }

        /// FEAT-GT7-1102: with a Fanatec or a MOZA the renderer plays GT7's force and follows the force sliders and switches while you drive
        /// (Reread in ryty_wheel.cpp), all but "Fix a force that drops out". With another make, libScePad plays it and reads them once,
        /// at the start. GT Sport: not tried, so it says to restart.
        internal static bool ForceFollows(int present, bool gt7)
        {
            return gt7 && present >= 0 && present < PresentIds.Length && (PresentIds[present].StartsWith("0eb7:") || IsMoza(PresentIds[present]));
        }

        internal static bool IsMoza(string id) { return (id ?? "").StartsWith("346e:"); }

        /// A MOZA is one to the game where the game knows them (`moza`: GT7 1.73), a Podium elsewhere. GT Sport gets the make's own of its three.
        internal static int PresentFor(string id, bool gt7, bool moza)
        {
            if (string.IsNullOrEmpty(id)) return PresentPodium;
            if (IsMoza(id)) return moza ? PresentMoza : PresentPodium;
            int present;
            if (gt7) return Bases.TryGetValue(id, out present) ? present : id.StartsWith("046d:") ? PresentG29 : id.StartsWith("044f:") ? PresentT300 : PresentPodium;
            if (id == "044f:b66d" || id == "044f:b66e" || id == "044f:b66f") return PresentT300;
            return IsLogitech(id) ? PresentG29 : PresentPodium;
        }

        // FEAT-RT-056: an H-shifter is a set of discrete joystick inputs, not pad buttons. The
        // launcher writes GearN = JOYBUTTON:<n> @ <device> (or JOYHAT:<direction> @ <device>) in
        // ryty-input.ini; libScePad reports the held gear on every poll. Gear rows stay last so
        // code that treats Rows[0] as steering is unchanged.
        internal static readonly string[] GearActions = { "Gear1", "Gear2", "Gear3", "Gear4", "Gear5", "Gear6", "Gear7", "GearR" };
        internal static readonly string[] GearLabels =
        {
            "H-shifter 1st gear", "H-shifter 2nd gear", "H-shifter 3rd gear", "H-shifter 4th gear",
            "H-shifter 5th gear", "H-shifter 6th gear", "H-shifter 7th gear", "H-shifter reverse"
        };

        static Row[] BuildRows()
        {
            var rows = new List<Row>
            {
                new Row { Action = "Steering", Label = "Steering", Analog = true },
                new Row { Action = "Throttle", Label = "Throttle pedal", Analog = true },
                new Row { Action = "Brake", Label = "Brake pedal", Analog = true },
                new Row { Action = "Clutch", Label = "Clutch pedal", Analog = true },
                // FEAT-RT-192: optional analog handbrake lever or pedal axis; not part of PedalActions.
                new Row { Action = "Handbrake", Label = "Handbrake", Analog = true },
                new Row { Action = "R1", Label = "Shift up (right paddle, R1)" },
                new Row { Action = "L1", Label = "Shift down (left paddle, L1)" },
                new Row { Action = "Cross", Label = "Cross (confirm)" },
                new Row { Action = "Circle", Label = "Circle (back)" },
                new Row { Action = "Square", Label = "Square" },
                new Row { Action = "Triangle", Label = "Triangle" },
                new Row { Action = "Options", Label = "Options (pause)" },
                new Row { Action = "Up", Label = "D-pad up" },
                new Row { Action = "Down", Label = "D-pad down" },
                new Row { Action = "Left", Label = "D-pad left" },
                new Row { Action = "Right", Label = "D-pad right" },
                new Row { Action = "L2", Label = "L2" },
                new Row { Action = "R2", Label = "R2" },
                new Row { Action = "L3", Label = "L3" },
                new Row { Action = "R3", Label = "R3" },
                new Row { Action = "L4", Label = "L4 (upper paddle)" },
                new Row { Action = "R4", Label = "R4 (upper paddle)" },
                new Row { Action = "RightStickUp", Label = "Right stick up" },
                new Row { Action = "RightStickRight", Label = "Right stick right" },
                new Row { Action = "RightStickDown", Label = "Right stick down" },
                new Row { Action = "RightStickLeft", Label = "Right stick left" },
                new Row { Action = "TouchLeft", Label = "Touchpad (left)" },
            };
            for (int i = 0; i < GearActions.Length; ++i)
                rows.Add(new Row { Action = GearActions[i], Label = GearLabels[i] });
            return rows.ToArray();
        }

        internal static string SettingsPath(string root, GameInfo game)
        {
            return Path.Combine(root, game.TitleId + ".ryty-wheel.ini");
        }

        // Both games can inherit settings from a release made before the per-game files.
        internal static string SettingsSource(string path)
        {
            return File.Exists(path) ? path : Path.Combine(Path.GetDirectoryName(path), "ryty-wheel.ini");
        }

        // FIX-RT-169: SDL's list of wheels has the Simucube 1 and 2 but not the Link Hub, through which a Simucube 3 base
        // reports. Without it the base steers but gets no force. SDL reads more names from this variable; the game and the
        // probe both get it, and names the player has set stay.
        internal const string WheelVariable = "SDL_JOYSTICK_WHEEL_DEVICES";
        const string SimucubeHub = "0x16d0/0x0d66";

        internal static void NameSimucube(ProcessStartInfo start)
        {
            string value = start.EnvironmentVariables[WheelVariable];
            if (string.IsNullOrEmpty(value)) start.EnvironmentVariables[WheelVariable] = SimucubeHub;
            else if (value[0] != '@' && value.IndexOf(SimucubeHub, StringComparison.OrdinalIgnoreCase) < 0)
                start.EnvironmentVariables[WheelVariable] = value + "," + SimucubeHub;
        }

        // ryty-wheel.ini's settings.
        public int Rotation = 900, Gain = 100, Damping = 10, Detail = 0, Smoothing = 50, Vibration, Feel = 0, PedalDeadzone = 2, Present;
        public bool InvertForces, PadIsWheel, RestartForce, MenuSpring;

        /// FEAT-RT-176: what a device can be picked as; also the settings' names in ryty-wheel.ini.
        public enum Role { Device, Pedals, Shifter }
        readonly string[] choices = { "", "", "" };
        bool loading; // the file's own "Present" and vibration count

        /// FEAT-RT-177: this game has its own MOZA support (GT7 1.73).
        internal bool MozaOffered;
        readonly bool Gt7;
        /// The strength of the game's vibration stream that suits a wheel: only a MOZA is made for it.
        internal static int VibrationFor(string id) { return IsMoza(id) ? 200 : 0; }

        /// The device the player picked, as its USB vendor:product; "" is automatic. Any wheel with force feedback in
        /// Windows works this way, without its name in RyGT's list.
        public string ChoiceOf(Role role) { return choices[(int)role]; }
        public string Choice { get { return ChoiceOf(Role.Device); } }

        static readonly string[] PedalActions = { "Throttle", "Brake", "Clutch" }; // the order the game finds them in
        static bool IsPedal(string action) { return Array.IndexOf(PedalActions, action) >= 0; }
        // FEAT-RT-192: the game reads the Handbrake axis like a pedal (WheelInput.cpp, pedalAmount and
        // isPedalAxis), so detection and the live bar must too. It stays out of PedalActions because
        // that list drives Detect all, the automatic pedals and the "My pedals are" choice.
        static bool ReadsAsPedal(string action) { return IsPedal(action) || action == "Handbrake"; }
        static bool IsGear(string action) { return Array.IndexOf(GearActions, action) >= 0; }

        /// Picked as pedals or shifter only (WheelSettings::IsPart).
        bool IsPart(Device device)
        {
            return device.Id.Length > 0 && device.Id != Choice && (device.Id == ChoiceOf(Role.Pedals) || device.Id == ChoiceOf(Role.Shifter));
        }

        Device Picked(Role role)
        {
            var id = ChoiceOf(role);
            return id.Length == 0 ? null : Devices.FirstOrDefault(d => d.Id == id);
        }

        /// "0x36E6/0x400D" and "36e6:400d" both give "36e6:400d"; anything else gives "".
        public static string CleanId(string text)
        {
            var parts = (text ?? "").Trim().ToLowerInvariant().Replace("0x", "").Split(':', '/');
            ushort vendor, product;
            if (parts.Length != 2 ||
                !ushort.TryParse(parts[0].Trim(), NumberStyles.AllowHexSpecifier, CultureInfo.InvariantCulture, out vendor) ||
                !ushort.TryParse(parts[1].Trim(), NumberStyles.AllowHexSpecifier, CultureInfo.InvariantCulture, out product) || vendor == 0) return "";
            return vendor.ToString("x4", CultureInfo.InvariantCulture) + ":" + product.ToString("x4", CultureInfo.InvariantCulture);
        }

        public void Choose(string id) { Choose(Role.Device, id); }

        /// Picks a device. Pedals or gears mapped to another one are cleared, so that the pick counts at once.
        public void Choose(Role role, string id)
        {
            lock (Gate)
            {
                choices[(int)role] = CleanId(id);
                foreach (var device in devices.Values) device.Chosen = Choice.Length > 0 && device.Id == Choice;
                if (role == Role.Device && !loading)
                {
                    var now = Primary();
                    if (Choice.Length > 0 || now != null) Present = PresentFor(Choice.Length > 0 ? Choice : now.Id, Gt7, MozaOffered);
                    if (Choice.Length > 0) Vibration = Math.Max(VibrationForModel(Present), VibrationFor(Choice));
                }
                var picked = role == Role.Device ? null : Picked(role);
                if (picked == null) return;
                foreach (var row in Rows)
                {
                    if (!(role == Role.Pedals ? IsPedal(row.Action) : IsGear(row.Action)) || row.Source == null) continue;
                    var on = Resolve(row);
                    if (on != null && on.Id == picked.Id) continue;
                    row.Source = null;
                    row.DeviceName = null;
                    row.Invert = false;
                }
            }
        }

        /// The row as the game uses it: the player's own mapping, or for the steering and the pedals what the game finds by
        /// itself (WheelInput::addDefaults), so that the page shows it. Take Gate.
        public Row Effective(Row row)
        {
            if (row == null || row.Source != null) return row;
            var primary = Primary();
            Device on = null;
            int axis = -1;
            if (row.Action == "Steering")
            {
                if (primary != null && primary.Axes.Length > 0) { on = primary; axis = 0; }
            }
            else if (IsPedal(row.Action))
            {
                var picked = Picked(Role.Pedals);
                var from = picked != null ? new List<Device> { picked }
                    : primary == null ? new List<Device>()
                    : new[] { primary }.Concat(deviceOrder.Select(id => devices[id]).Where(d => d != primary)).ToList();
                int wanted = Array.IndexOf(PedalActions, row.Action);
                foreach (var device in from)
                {
                    for (int i = device == primary ? 1 : 0; i < device.Rest.Length && on == null; ++i)
                    {
                        if (Math.Abs(device.Rest[i]) <= 30000 || wanted-- > 0) continue;
                        on = device;
                        axis = i;
                    }
                }
            }
            if (on == null) return row;
            var source = "JOYAXIS:" + axis;
            if (Rows.Any(r => r.Source == source && Resolve(r) == on)) return row; // the player gave that axis another job
            return new Row
            {
                Action = row.Action, Label = row.Label, Analog = row.Analog, Source = source, DeviceName = on == primary ? null : on.Name, Automatic = true
            };
        }

        readonly string inputPath, wheelPath, probePath;
        readonly Dictionary<int, Device> devices = new Dictionary<int, Device>();
        readonly List<int> deviceOrder = new List<int>();
        /// Taken around everything that reads the devices (the probe writes them from its thread).
        public readonly object Gate = new object();
        Process probe;

        /// The input file as this window loaded it; the rows' lines come back to their places in it
        /// as long as the file is still ours (see Save).
        List<string> originalLines = new List<string>();

        /// What the last save wrote, to tell an untouched file from one that changed under us.
        List<string> lastWritten;

        /// Whether the original layout still counts; an external edit to the file turns it off for
        /// the rest of the session and Save settles for touching only the lines it recognizes.
        bool positionStable = true;

        /// Rows whose lines this window removed from the file (so mapping them again appends them back).
        readonly HashSet<Row> linesRemoved = new HashSet<Row>();

        /// The tail block the last conservative save wrote (a blank line, the marker, the rows' lines);
        /// the next save takes it back and rewrites it whole, so the block stays one tidy group no
        /// matter how many saves add or drop rows.
        List<string> appendBlock = new List<string>();

        // Detection: the row being detected, the state when it started, and when it gives up.
        Row detecting;
        Dictionary<int, int[]> baseAxes;
        Dictionary<int, HashSet<int>> baseButtons;
        Dictionary<int, int[]> baseHats;
        DateTime detectUntil;

        /// What detection says now ("Now press ...", "Steering: axis 0.").
        public string Status = "";

        public Wheel(string root, GameInfo game)
        {
            inputPath = Path.Combine(root, "ryty-input.ini");
            wheelPath = SettingsPath(root, game);
            Gt7 = game.TitleId == GameInfo.GT7.TitleId;
            MozaOffered = Gt7 && Gt7Update173.Installed(root);
            probePath = Path.Combine(root, "tools", "ryty-wheel-probe.exe");
            if (!File.Exists(probePath)) probePath = Path.Combine(root, "ryty-wheel-probe.exe");
            Load();
        }

        public Row RowOf(string action)
        {
            return Rows.FirstOrDefault(r => r.Action == action);
        }

        // ---------------------------------------------------------------- probe

        public bool Probing { get { return probe != null; } }

        /// FIX-GT7-790: the probe opens the wheel as the game does, for itself alone, and again at each controller that
        /// comes or goes. That took the wheel from a running game: its force stopped, and the wheel turned freely.
        public static bool GameRuns()
        {
            bool runs = false;
            foreach (var game in GameInfo.GT7.Running().Concat(GameInfo.GTSport.Running())) { runs = true; game.Dispose(); }
            return runs;
        }

        bool paused;
        public bool Paused { get { return paused && probe == null; } }
        DateTime nextLook;

        /// Lets go of the wheel while a game runs, and takes it up again after. Called by the page's timer.
        public void WatchGame()
        {
            if (DateTime.UtcNow < nextLook) return;
            nextLook = DateTime.UtcNow.AddSeconds(1);
            bool runs = GameRuns();
            if (runs && probe != null) { StopProbe(); Pause(); }
            else if (!runs && paused) { paused = false; StartProbe(); }
        }

        void Pause()
        {
            paused = true;
            Status = "Paused while the game runs, so that the game keeps the wheel and its force.";
        }

        public void StartProbe()
        {
            if (probe != null) return;
            if (GameRuns()) { Pause(); return; }
            if (!File.Exists(probePath))
            {
                Status = "tools\\ryty-wheel-probe.exe is missing, so the wheel cannot be detected here. " +
                         "You can still edit ryty-input.ini by hand.";
                return;
            }
            try
            {
                var info = new ProcessStartInfo(probePath, Process.GetCurrentProcess().Id.ToString(CultureInfo.InvariantCulture))
                {
                    UseShellExecute = false, RedirectStandardOutput = true, CreateNoWindow = true
                };
                NameSimucube(info);
                probe = new Process { StartInfo = info };
                probe.OutputDataReceived += (sender, e) => { if (e.Data != null) OnProbeLine(e.Data); };
                probe.Start();
                probe.BeginOutputReadLine();
                Status = "Looking for wheels...";
            }
            catch (Exception e)
            {
                probe = null;
                Status = "Could not start the wheel probe: " + e.Message;
            }
        }

        public void StopProbe()
        {
            try { if (probe != null && !probe.HasExited) probe.Kill(); } catch { }
            probe = null;
            lock (Gate)
            {
                devices.Clear();
                deviceOrder.Clear();
                detecting = null;
            }
        }

        internal void OnProbeLine(string line)
        {
            var parts = line.Split(new[] { ' ' }, 10);
            lock (Gate)
            {
                if (parts[0] == "devices")
                {
                    devices.Clear();
                    deviceOrder.Clear();
                }
                else if (parts[0] == "device" && parts.Length >= 9)
                {
                    // The new probe adds a haptic field (parts[5]); an old probe exe sends 9 fields.
                    var device = new Device
                    {
                        Instance = int.Parse(parts[1], CultureInfo.InvariantCulture),
                        Id = CleanId(parts[2] + ":" + parts[3]),
                        Listed = parts[4] == "1",
                        Haptic = parts.Length >= 10 && parts[5] == "1",
                        Name = parts[parts.Length - 1]
                    };
                    device.Chosen = Choice.Length > 0 && device.Id == Choice;
                    devices[device.Instance] = device;
                    deviceOrder.Add(device.Instance);
                }
                else if (parts[0] == "state" && parts.Length >= 5)
                {
                    Device device;
                    if (!devices.TryGetValue(int.Parse(parts[1], CultureInfo.InvariantCulture), out device)) return;
                    device.Axes = parts[2] == "-" ? new int[0] : parts[2].Split(',').Select(v => int.Parse(v, CultureInfo.InvariantCulture)).ToArray();
                    device.Buttons = parts[3] == "-" ? new HashSet<int>() : new HashSet<int>(parts[3].Split(',').Select(v => int.Parse(v, CultureInfo.InvariantCulture)));
                    device.Hats = parts[4] == "-" ? new int[0] : parts[4].Split(',').Select(v => int.Parse(v, CultureInfo.InvariantCulture)).ToArray();
                    // The new probe appends the axes' resting values (parts[5]); an old probe sends five fields.
                    device.Rest = parts.Length >= 6 && parts[5] != "-" ? parts[5].Split(',').Select(v => int.Parse(v, CultureInfo.InvariantCulture)).ToArray() : new int[0];
                }
            }
        }

        // Preference rank for listing and name resolution, WheelInput::primary's order: the player's
        // choice first, then a haptic wheel, then other wheels, then devices with axes, then the rest.
        int Rank(Device d)
        {
            if (d.Chosen) return -2;
            // A picked shifter with force feedback after picked pedals: those may be plugged into the base.
            if (d.IsWheel && d.Haptic) return !IsPart(d) ? -1 : d.Id != ChoiceOf(Role.Shifter) ? 0 : 1;
            if (d.IsWheel) return 2;
            if (d.Axes.Length > 0) return 3;
            return 4;
        }

        // deviceOrder with the haptic wheel first, probe order kept within a rank (take Gate).
        List<int> PriorityOrder()
        {
            return deviceOrder.Select((id, i) => new { id, i, rank = Rank(devices[id]) })
                .OrderBy(x => x.rank).ThenBy(x => x.i).Select(x => x.id).ToList();
        }

        /// The devices the probe found, the haptic wheel first (take Gate).
        public List<Device> Devices { get { return PriorityOrder().Select(id => devices[id]).ToList(); } }

        /// The device libScePad uses when a line names none: the player's choice, else the first wheel that opens a haptic
        /// device (WheelInput::primary's order), else the first wheel, else the first device with axes.
        public Device Primary()
        {
            var order = PriorityOrder();
            foreach (var id in order) if (devices[id].Chosen) return devices[id];
            foreach (var id in order) if (devices[id].IsWheel && devices[id].Haptic) return devices[id]; // (a picked shifter or pedals last)
            foreach (var id in order) if (devices[id].IsWheel) return devices[id];
            foreach (var id in order) if (devices[id].Axes.Length > 0) return devices[id];
            return null;
        }

        /// The device a role's part of the page is about: the wheel, the one with the throttle, or the shifter (take Gate).
        public Device DeviceOf(Role role)
        {
            if (role == Role.Device) return Primary();
            var picked = Picked(role);
            if (picked != null) return picked;
            var row = Effective(RowOf(role == Role.Pedals ? "Throttle" : "Gear1"));
            return row.Source != null ? Resolve(row) : null;
        }

        Device Resolve(Row row)
        {
            if (row.DeviceName == null) return Primary();
            var wanted = row.DeviceName.ToLowerInvariant();
            foreach (var id in PriorityOrder()) if (devices[id].Name.ToLowerInvariant().Contains(wanted)) return devices[id];
            return null;
        }

        /// A row's live value, 0 to 1000 (take Gate). A direction bound to an axis shows what the
        /// game sees of it: a d-pad direction lights once its travel from rest passes a third of
        /// the range (WheelInput's threshold), and a stick direction lights with its deflection.
        public int Live(Row row)
        {
            int value = 0;
            row = Effective(row);
            var device = row.Source != null ? Resolve(row) : null;
            if (device != null)
            {
                var parts = row.Source.Split(':');
                int index;
                if (parts[0] == "JOYAXIS" && int.TryParse(parts[1], out index) && index < device.Axes.Length)
                {
                    int travel = device.Axes[index] - (index < device.Rest.Length ? device.Rest[index] : 0);
                    if (row.Invert) travel = -travel;
                    if (IsDpadDirection(row.Action))
                    {
                        value = travel > 10000 ? 1000 : 0;
                    }
                    else if (IsStickDirection(row.Action))
                    {
                        // The row names one end of the stick axis; travel towards the other reads as negative.
                        int deflection = row.Action == "RightStickRight" || row.Action == "RightStickDown" ? travel : -travel;
                        value = Math.Max(0, Math.Min(32767, deflection)) * 1000 / 32767;
                    }
                    else if (ReadsAsPedal(row.Action) && index < device.Rest.Length)
                    {
                        value = PedalTravel(device.Axes[index], device.Rest[index], row.Invert);
                    }
                    else
                    {
                        value = (device.Axes[index] + 32768) * 1000 / 65535;
                        if (row.Invert) value = 1000 - value;
                    }
                }
                else if (parts[0] == "JOYBUTTON" && int.TryParse(parts[1], out index))
                {
                    value = device.Buttons.Contains(index) ? 1000 : 0;
                }
                else if (parts[0] == "JOYHAT" && device.Hats.Length > 0)
                {
                    value = (device.Hats[0] & HatBit(parts[1])) != 0 ? 1000 : 0;
                }
            }
            return Math.Max(0, Math.Min(1000, value));
        }

        /// A resting position this close to the middle is a centred axis to the game (CentredRestLimit in WheelInput.cpp).
        const int CentredRest = 8000;

        /// How far the game sees a pedal pressed, 0 to 1000 (pedalAmount in WheelInput.cpp): from where it rests, high or low.
        int PedalTravel(int value, int rest, bool invert)
        {
            double amount = rest > 8000 || (rest >= -8000 && invert) ? (rest - value) / (rest + 32768.0) : (value - rest) / (32767.0 - rest);
            double start = PedalDeadzone / 100.0;
            return (int)(1000 * Math.Max(0, Math.Min(1, (amount - start) / (0.97 - start))));
        }

        /// A d-pad direction, which an axis drives past a threshold (the consumer's JOYAXIS rule).
        static bool IsDpadDirection(string action)
        {
            return action == "Up" || action == "Down" || action == "Left" || action == "Right";
        }

        /// A stick direction, which an axis drives proportionally across the whole range.
        static bool IsStickDirection(string action)
        {
            return action == "RightStickUp" || action == "RightStickDown" || action == "RightStickLeft" || action == "RightStickRight";
        }

        /// What the probe reads right now, one line per device, the haptic wheel first (take Gate).
        public string RawInput()
        {
            return string.Join(Environment.NewLine, PriorityOrder().Select(id =>
            {
                var d = devices[id];
                return d.Name + (d.Haptic ? " (haptic)" : "") + ": axes " + string.Join(" ", d.Axes.Select((v, i) => i + ":" + (v * 100 / 32768).ToString(CultureInfo.InvariantCulture) + "%")) +
                       "   buttons " + (d.Buttons.Count == 0 ? "none" : string.Join(",", d.Buttons.OrderBy(b => b))) +
                       (d.Hats.Length > 0 && d.Hats[0] != 0 ? "   hat " + d.Hats[0] : "");
            }).ToArray());
        }

        // ---------------------------------------------------------------- detection

        public Row Detecting { get { return detecting; } }

        public int SecondsLeft { get { return detecting == null ? 0 : Math.Max(0, (int)Math.Ceiling((detectUntil - DateTime.Now).TotalSeconds)); } }

        // FEAT-RT-176: detecting the pedals or the gears one after the other: those still to come, and what was found.
        readonly Queue<Row> toDetect = new Queue<Row>();
        readonly HashSet<string> found = new HashSet<string>();

        /// Detects every pedal, or every gear, in turn. One that is not there is passed over after its time.
        public void DetectAll(Role role)
        {
            CancelDetect();
            foreach (var action in role == Role.Pedals ? PedalActions : GearActions) toDetect.Enqueue(RowOf(action));
            DetectNext();
        }

        void DetectNext()
        {
            if (toDetect.Count > 0) Begin(toDetect.Dequeue());
        }

        public void StartDetect(Row row)
        {
            CancelDetect();
            Begin(row);
        }

        /// The devices to look at: only the picked pedals for a pedal, only the picked shifter for a gear.
        bool Listens(Device device)
        {
            var picked = IsPedal(detecting.Action) ? Picked(Role.Pedals) : IsGear(detecting.Action) ? Picked(Role.Shifter) : null;
            return picked == null || picked == device;
        }

        void Begin(Row row)
        {
            lock (Gate)
            {
                if (deviceOrder.Count == 0)
                {
                    Status = "No wheel found yet.";
                    return;
                }
                detecting = row;
                baseAxes = deviceOrder.ToDictionary(id => id, id => (int[])devices[id].Axes.Clone());
                baseButtons = deviceOrder.ToDictionary(id => id, id => new HashSet<int>(devices[id].Buttons));
                baseHats = deviceOrder.ToDictionary(id => id, id => (int[])devices[id].Hats.Clone());
                detectUntil = DateTime.Now.AddSeconds(10);
                Status = row.Analog
                    ? "Now " + (row.Action == "Steering" ? "turn the wheel well to the right"
                        : row.Action == "Handbrake" ? "pull the handbrake all the way"
                        : "press the " + row.Label.ToLowerInvariant() + " all the way") + "."
                    : IsGear(row.Action) ? "Now put the shifter in " + row.Label.Replace("H-shifter ", "") + "."
                    : "Now press the button, move the stick or press the hat for " + row.Label + ".";
            }
        }

        public void CancelDetect()
        {
            lock (Gate)
            {
                toDetect.Clear();
                found.Clear();
                if (detecting == null) return;
                detecting = null;
                Status = "";
            }
        }

        /// Looks for the input being detected; true when it found one (or gave up). Take Gate.
        public bool StepDetect()
        {
            if (detecting == null) return false;
            if (DateTime.Now > detectUntil)
            {
                Status = "Nothing detected for " + detecting.Label + ".";
                detecting = null;
                DetectNext();
                return true;
            }
            foreach (var id in deviceOrder)
            {
                var device = devices[id];
                int[] start;
                if (!baseAxes.TryGetValue(id, out start) || !Listens(device)) continue;
                if (detecting.Analog)
                {
                    for (int axis = 0; axis < Math.Min(start.Length, device.Axes.Length); ++axis)
                    {
                        int moved = device.Axes[axis] - start[axis];
                        if (Math.Abs(moved) < 20000 || found.Contains(id + " JOYAXIS:" + axis)) continue; // (the last pedal, let go)
                        var row = detecting;
                        bool pedal = ReadsAsPedal(row.Action);
                        // FIX-RT-178: a Logitech's pedals read the middle until one is touched, then all jump up to where they rest.
                        if (pedal && moved > 0 && Math.Abs(start[axis]) <= CentredRest && IsLogitech(device.Id)) continue;
                        int rest = axis < device.Rest.Length ? device.Rest[axis] : start[axis];
                        Assign(device, "JOYAXIS:" + axis);
                        // The game reads a pedal that rests in the middle upwards, unless it is reversed.
                        if (pedal && moved < 0 && Math.Abs(rest) <= CentredRest) row.Invert = true;
                        // Steering was turned right: if that lowered the axis, the game needs it reversed.
                        if (row.Action == "Steering" && moved < 0) row.Invert = true;
                        return true;
                    }
                }
                else
                {
                    foreach (var button in device.Buttons)
                    {
                        if (baseButtons[id].Contains(button)) continue;
                        Assign(device, "JOYBUTTON:" + button);
                        return true;
                    }
                    // A d-pad or stick direction can also be an axis; the consumer rejects an axis
                    // on any other row, so button rows keep looking for buttons and hats only.
                    if (IsDpadDirection(detecting.Action) || IsStickDirection(detecting.Action))
                    {
                        for (int axis = 0; axis < Math.Min(start.Length, device.Axes.Length); ++axis)
                        {
                            if (device == Primary() && axis == 0) continue;   // the steering wheel axis
                            if (Math.Abs(start[axis]) > 30000) continue;       // a pedal: rests at a range end
                            int moved = device.Axes[axis] - start[axis];
                            if (Math.Abs(moved) < 20000) continue;
                            var row = detecting;
                            Assign(device, "JOYAXIS:" + axis);
                            row.Invert = moved < 0;   // Assign clears it; the direction's row names one end of the axis
                            return true;
                        }
                    }
                    var hats = baseHats[id];
                    for (int hat = 0; hat < Math.Min(1, device.Hats.Length); ++hat)
                    {
                        int pressed = device.Hats[hat] & ~(hat < hats.Length ? hats[hat] : 0);
                        foreach (var direction in new[] { "UP", "RIGHT", "DOWN", "LEFT" })
                        {
                            if ((pressed & HatBit(direction)) == 0) continue;
                            Assign(device, "JOYHAT:" + direction);
                            return true;
                        }
                    }
                }
            }
            return false;
        }

        void Assign(Device device, string source)
        {
            var row = detecting;
            detecting = null;
            row.Source = source;
            var primary = Primary();
            row.DeviceName = primary != null && primary.Instance == device.Instance ? null : device.Name;
            row.Invert = false;
            Status = row.Label + ": " + Describe(row) + ".";
            found.Add(device.Instance + " " + source);
            DetectNext();
        }

        static int HatBit(string direction)
        {
            switch (direction.ToUpperInvariant())
            {
                case "UP": return 1;
                case "RIGHT": return 2;
                case "DOWN": return 4;
                case "LEFT": return 8;
            }
            return 0;
        }

        /// "axis 0", "button 13 on Fanatec ...", "hat up" or "(not mapped)".
        public static string Describe(Row row)
        {
            if (row.Source == null) return "(not mapped)";
            var text = Short(row);
            if (row.Invert && row.Source.StartsWith("JOYAXIS")) text += " (inverted)";
            if (row.DeviceName != null) text += " on " + row.DeviceName;
            if (row.Automatic) text += " (automatic)";
            return text;
        }

        /// "Axis 0", "Button 13", "Hat up" or "None".
        public static string Short(Row row)
        {
            if (row.Source == null) return "None";
            var parts = row.Source.Split(':');
            if (parts[0] == "JOYAXIS") return "Axis " + parts[1];
            if (parts[0] == "JOYBUTTON") return "Button " + parts[1];
            return "Hat " + parts[1].ToLowerInvariant();
        }

        // ---------------------------------------------------------------- files

        static string ActionOf(string line, out string source)
        {
            source = null;
            var text = line;
            int comment = text.IndexOfAny(new[] { '#', ';' });
            if (comment >= 0) text = text.Substring(0, comment);
            int eq = text.IndexOf('=');
            if (eq <= 0) return null;
            source = text.Substring(eq + 1).Trim();
            return text.Substring(0, eq).Trim();
        }

        static bool IsJoystickSource(string source)
        {
            if (source == null) return false;
            var upper = source.ToUpperInvariant();
            return upper.StartsWith("JOYAXIS:") || upper.StartsWith("JOYBUTTON:") || upper.StartsWith("JOYHAT:");
        }

        // FIX-RT-067: with gear rows added, only joystick lines that map to a launcher row count
        // as launcher-owned; config-only lines stay in place.
        const string WheelHeader = "# Racing wheel (written by the RyGT launcher)";

        static bool IsWheelHeader(string line)
        {
            var text = line.Trim();
            return text == WheelHeader ||
                   text == "# Racing wheel (written by the RyGTS launcher)" ||
                   text == "# Racing wheel (written by RyGT Launcher)";
        }

        bool IsManagedWheelBinding(string action, string source)
        {
            if (action == null || !IsJoystickSource(source)) return false;
            foreach (var row in Rows)
            {
                if (string.Equals(row.Action, action, StringComparison.OrdinalIgnoreCase)) return true;
            }
            return false;
        }

        void Load()
        {
            var lines = File.Exists(inputPath) ? File.ReadAllLines(inputPath).ToList() : new List<string>();
            originalLines = lines;
            if (lines.Count > 0)
            {
                foreach (var line in lines)
                {
                    string source;
                    var action = ActionOf(line, out source);
                    if (action == null || !IsJoystickSource(source)) continue;
                    var row = Rows.FirstOrDefault(r => string.Equals(r.Action, action, StringComparison.OrdinalIgnoreCase));
                    if (row == null || row.Source != null) continue;
                    string device = null;
                    int at = source.IndexOf('@');
                    if (at >= 0) { device = source.Substring(at + 1).Trim(); source = source.Substring(0, at).Trim(); }
                    var parts = source.Split(':');
                    row.Source = parts[0].Trim().ToUpperInvariant() + ":" + parts[1].Trim().ToUpperInvariant();
                    row.Invert = parts.Length > 2 && parts[2].Trim().ToUpperInvariant() == "INVERT";
                    row.DeviceName = device;
                    row.OwnedLine = line;
                }
            }
            var settings = ReadWheelSettings();
            int value;
            string text;
            if (settings.TryGetValue("rotation", out text) && int.TryParse(text, out value)) Rotation = Math.Max(90, Math.Min(2880, value));
            if (settings.TryGetValue("ffbgain", out text) && int.TryParse(text, out value)) Gain = Math.Max(0, Math.Min(200, value));
            if (settings.TryGetValue("ffbinvert", out text)) InvertForces = text == "1";
            if (settings.TryGetValue("ffbdamping", out text) && int.TryParse(text, out value)) Damping = Math.Max(0, Math.Min(100, value));
            if (settings.TryGetValue("ffbdetail", out text) && int.TryParse(text, out value)) Detail = Math.Max(0, Math.Min(200, value));
            if (settings.TryGetValue("ffbvibration", out text) && int.TryParse(text, out value)) Vibration = Math.Max(0, Math.Min(400, value));
            if (settings.TryGetValue("ffbfeel", out text) && int.TryParse(text, out value)) Feel = Math.Max(0, Math.Min(100, value));
            if (settings.TryGetValue("ffbmenuspring", out text)) MenuSpring = text == "1";
            if (settings.TryGetValue("ffbsmoothing", out text) && int.TryParse(text, out value)) Smoothing = Math.Max(0, Math.Min(100, value));
            if (settings.TryGetValue("padiswheel", out text)) PadIsWheel = text == "1";
            if (settings.TryGetValue("ffbrestart", out text)) RestartForce = text == "1";
            if (settings.TryGetValue("pedaldeadzone", out text) && int.TryParse(text, out value)) PedalDeadzone = Math.Max(0, Math.Min(20, value));
            loading = true;
            foreach (Role role in Enum.GetValues(typeof(Role)))
                if (settings.TryGetValue(role.ToString().ToLowerInvariant(), out text)) Choose(role, text);
            loading = false;
            if (settings.TryGetValue("present", out text))
            {
                int index = Array.FindIndex(PresentIds, id => string.Equals(id, text.Trim(), StringComparison.OrdinalIgnoreCase));
                if (index < 0 && text.Trim().StartsWith("0eb7", StringComparison.OrdinalIgnoreCase)) index = 0;
                if (index >= 0) Present = index;
            }
            // A file from before this setting.
            if (!settings.ContainsKey("ffbvibration")) Vibration = Math.Max(VibrationForModel(Present), VibrationFor(Choice));
        }

        Dictionary<string, string> ReadWheelSettings()
        {
            var result = new Dictionary<string, string>();
            var source = SettingsSource(wheelPath);
            if (!File.Exists(source)) return result;
            foreach (var line in File.ReadAllLines(source))
            {
                string value;
                var key = ActionOf(line, out value);
                if (key != null) result[key.ToLowerInvariant()] = value;
            }
            return result;
        }

        /// The ini line a row's current state writes as.
        static string LineOf(Row row)
        {
            var line = row.Action + " = " + row.Source;
            if (row.Invert && row.Source.StartsWith("JOYAXIS")) line += ":INVERT";
            if (row.DeviceName != null) line += " @ " + row.DeviceName;
            return line;
        }

        public void Save()
        {
            // ryty-input.ini. While the file is still ours, the rows' lines keep their original
            // places: a cleared row is dropped, a re-mapped one comes back in its spot, rows that
            // never had a line collect in one tail block, and every other line - unknown actions,
            // extra bindings for the same action - stays as it is. FIX-RT-067: config-only joystick
            // lines for actions without a launcher row are not launcher-owned and keep their places too.
            // If the file changed under us, we settle for touching only the lines we recognize.
            var inputLines = File.Exists(inputPath) ? File.ReadAllLines(inputPath).ToList() : new List<string>();
            if (positionStable && inputLines.SequenceEqual(lastWritten ?? originalLines))
            {
                var kept = new List<string>();
                var placed = new HashSet<Row>();
                bool headerKept = false;
                foreach (var line in originalLines)
                {
                    // FEAT-RT-056: both games can share one folder; keep one current header only,
                    // in the place the first old one had.
                    if (IsWheelHeader(line))
                    {
                        if (!headerKept)
                        {
                            kept.Add(WheelHeader);
                            headerKept = true;
                        }
                        continue;
                    }
                    string source;
                    var action = ActionOf(line, out source);
                    var row = IsManagedWheelBinding(action, source)
                        ? Rows.FirstOrDefault(r => string.Equals(r.Action, action, StringComparison.OrdinalIgnoreCase))
                        : null;
                    if (row != null && line == row.OwnedLine)
                    {
                        placed.Add(row);
                        if (row.Source != null)
                        {
                            var savedLine = LineOf(row);
                            kept.Add(savedLine);
                            row.OwnedLine = savedLine;
                        }
                        else row.OwnedLine = null;   // a cleared row drops its line
                    }
                    else kept.Add(line);
                }
                var added = new List<string>();
                foreach (var row in Rows)
                {
                    if (row.Source == null || placed.Contains(row)) continue;
                    var addedLine = LineOf(row);
                    added.Add(addedLine);
                    row.OwnedLine = addedLine;
                }
                if (added.Count > 0)
                {
                    while (kept.Count > 0 && kept[kept.Count - 1].Trim().Length == 0) kept.RemoveAt(kept.Count - 1);
                    // Straight after the lines written before (Detect all saves pedal by pedal).
                    string last = null;
                    bool afterOwn = headerKept && kept.Count > 0 && IsManagedWheelBinding(ActionOf(kept[kept.Count - 1], out last), last);
                    if (kept.Count > 0 && !afterOwn) kept.Add("");
                    if (!headerKept) kept.Add(WheelHeader);
                    kept.AddRange(added);
                }
                // FIX-RT-067: the next normal save must start from what this one wrote, or it
                // matches the old OwnedLine, keeps the stale line and appends the new one again.
                lastWritten = new List<string>(kept);
                originalLines = new List<string>(kept);
                File.WriteAllLines(inputPath, kept, new UTF8Encoding(false));
            }
            else
            {
                positionStable = false;
                // Conservative: the file changed under us. Rewrite only the lines we recognize, never
                // add a line for an action the file already has, and keep the tail block tidy.
                // Take back the tail block the last conservative save wrote (still at the end,
                // possibly followed by a trailing blank) so it can be rewritten whole.
                if (appendBlock.Count > 0)
                {
                    int skip = 0;
                    while (skip < inputLines.Count && inputLines[inputLines.Count - 1 - skip].Trim().Length == 0) ++skip;
                    int start = inputLines.Count - skip - appendBlock.Count;
                    if (start >= 0 && inputLines.GetRange(start, appendBlock.Count).SequenceEqual(appendBlock))
                    {
                        foreach (var line in appendBlock)
                        {
                            var row = Rows.FirstOrDefault(r => r.OwnedLine == line);
                            if (row != null) linesRemoved.Add(row);
                        }
                        inputLines.RemoveRange(start, appendBlock.Count + skip);
                    }
                }
                // FEAT-RT-056: older launcher headers must not accumulate in a shared folder.
                for (int i = inputLines.Count - 1; i >= 0; --i)
                    if (IsWheelHeader(inputLines[i]) && inputLines[i].Trim() != WheelHeader) inputLines.RemoveAt(i);
                bool hasHeader = inputLines.Any(IsWheelHeader);
                var owned = new HashSet<Row>();
                for (int i = 0; i < inputLines.Count; ++i)
                {
                    string source;
                    var action = ActionOf(inputLines[i], out source);
                    var row = IsManagedWheelBinding(action, source)
                        ? Rows.FirstOrDefault(r => string.Equals(r.Action, action, StringComparison.OrdinalIgnoreCase))
                        : null;
                    if (row != null && row.OwnedLine != null && !owned.Contains(row) && inputLines[i] == row.OwnedLine)
                    {
                        owned.Add(row);
                        if (row.Source == null)
                        {
                            inputLines.RemoveAt(i);
                            linesRemoved.Add(row);
                            --i;
                        }
                        else
                        {
                            inputLines[i] = LineOf(row);
                            row.OwnedLine = inputLines[i];   // remember the new line for the next save
                            linesRemoved.Remove(row);
                        }
                    }
                }
                // Actions that already have a line in the file (for rows that never had one of their own:
                // a line added by hand after the window opened is kept, not duplicated).
                var present = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
                foreach (var line in inputLines)
                {
                    string source;
                    var action = ActionOf(line, out source);
                    if (action != null) present.Add(action);
                }
                var toAppend = new List<Row>();
                foreach (var row in Rows)
                {
                    // A row appends a line only if it never had one (newly mapped) or this window removed
                    // its line (cleared, then mapped again). If its line is missing for any other reason,
                    // the file changed under us - the line that is there stays, and no second line is added.
                    if (row.Source == null || owned.Contains(row)) continue;
                    if (row.OwnedLine != null && !linesRemoved.Contains(row)) continue;
                    if (row.OwnedLine == null && present.Contains(row.Action)) continue;
                    toAppend.Add(row);
                }
                // The new tail block: a blank line, one header if there is none, then the lines.
                var block = new List<string>();
                if (toAppend.Count > 0)
                {
                    while (inputLines.Count > 0 && inputLines[inputLines.Count - 1].Trim().Length == 0) inputLines.RemoveAt(inputLines.Count - 1);
                    if (inputLines.Count > 0) block.Add("");
                    if (!hasHeader) block.Add(WheelHeader);
                    foreach (var row in toAppend)
                    {
                        var line = LineOf(row);
                        block.Add(line);
                        row.OwnedLine = line;   // the next save finds it here
                        linesRemoved.Remove(row);
                    }
                }
                appendBlock = block;
                inputLines.AddRange(block);
                lastWritten = inputLines;
                File.WriteAllLines(inputPath, inputLines, new UTF8Encoding(false));
            }

            // ryty-wheel.ini: the settings edited here are replaced in place; others stay.
            var values = new Dictionary<string, string>
            {
                { "Rotation", Rotation.ToString(CultureInfo.InvariantCulture) },
                { "FfbGain", Gain.ToString(CultureInfo.InvariantCulture) },
                { "FfbInvert", InvertForces ? "1" : "0" },
                { "FfbDamping", Damping.ToString(CultureInfo.InvariantCulture) },
                { "FfbDetail", Detail.ToString(CultureInfo.InvariantCulture) },
                { "FfbVibration", Vibration.ToString(CultureInfo.InvariantCulture) },
                { "FfbSmoothing", Smoothing.ToString(CultureInfo.InvariantCulture) },
                { "FfbFeel", Feel.ToString(CultureInfo.InvariantCulture) },
                { "FfbMenuSpring", MenuSpring ? "1" : "0" },
                { "PadIsWheel", PadIsWheel ? "1" : "0" },
                { "FfbRestart", RestartForce ? "1" : "0" },
                { "PedalDeadzone", PedalDeadzone.ToString(CultureInfo.InvariantCulture) },
                { "Device", Choice },
                { "Pedals", ChoiceOf(Role.Pedals) },
                { "Shifter", ChoiceOf(Role.Shifter) },
                { "Present", PresentIds[Math.Max(0, Math.Min(PresentIds.Length - 1, Present))] },
            };
            var settingsSource = SettingsSource(wheelPath);
            var lines = File.Exists(settingsSource) ? File.ReadAllLines(settingsSource).ToList() : new List<string> { "# Racing wheel settings for RyGT (also editable in the launcher)." };
            var written = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            for (int i = 0; i < lines.Count; ++i)
            {
                string value;
                var key = ActionOf(lines[i], out value);
                if (key == null) continue;
                var match = values.Keys.FirstOrDefault(k => string.Equals(k, key, StringComparison.OrdinalIgnoreCase));
                if (match == null) continue;
                lines[i] = match + " = " + values[match];
                written.Add(match);
            }
            foreach (var pair in values) if (!written.Contains(pair.Key)) lines.Add(pair.Key + " = " + pair.Value);
            File.WriteAllLines(wheelPath, lines, new UTF8Encoding(false));
        }
    }

    /// FEAT-RT-190: what each button does in GT7. The game keeps one button page for each kind of wheel in the record OPTION of
    /// its save, but only once something on that page was changed; until then it uses its defaults. The save is only read.
    class Gt7Buttons
    {
        // GT7's own numbers of the button pages (KEYASSIGN_DEVICE_*), in the order of Wheel.PresentNames. The GT DD Pro and the
        // GT DD Extreme share a page. -1: not known (an RS50).
        static readonly int[] Pages = { 10, 2, 5, 9, 9, 7, 11, -1, 8, 12, 4, 13 };

        // GT7's numbers of the buttons. The paddles of a Thrustmaster have their own.
        static readonly string[] Actions = { "Up", "Down", "Left", "Right", "Circle", "Cross", "Triangle", "Square", "L1", "R1", "L2", "R2", "L3", "R3", "L4", "R4", "Options",
                                             "RightStickUp", "RightStickDown", "RightStickLeft", "RightStickRight" };
        static readonly byte[] Buttons = { 1, 2, 3, 4, 9, 10, 11, 12, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x63, 0x43, 0x44, 0x45, 0x46 };

        static readonly Dictionary<int, string> Jobs = new Dictionary<int, string>
        {
            { 0, "Nothing" }, { 0x06, "Handbrake" }, { 0x07, "Reverse" }, { 0x08, "Nitrous/Overtake" }, { 0x09, "Gear Up" }, { 0x0a, "Gear Down" },
            { 0x0f, "Look Back" }, { 0x10, "Horn" }, { 0x11, "Left Indicator" }, { 0x12, "Right Indicator" }, { 0x13, "Hazard Lights" },
            { 0x14, "Flash High Beams" }, { 0x17, "Windscreen Wipers" }, { 0x19, "MFD Selection Left" }, { 0x1b, "MFD Selection Right" },
            { 0x1c, "MFD Adjustment Up" }, { 0x1d, "MFD Adjustment Down" }, { 0x23, "Change View" }, { 0x26, "Look Left" }, { 0x27, "Look Right" },
            { 0x28, "Show/Hide Ghost" }, { 0x2b, "Pause Menu" }
        };

        // The defaults as the pages show them: the job of each of Actions, from Up to Options. GT7 1.71 and 1.73 have the same ones.
        // What is alike on all: circle handbrake, cross high beams, triangle reverse, square view, L1 and R1 the gears.
        const string Alike = " 06 14 07 23 0a 09 ";
        const string Look = "28 0f 26 27", Mfd = "1c 1d 19 1b";
        static readonly Dictionary<int, string> Defaults = new Dictionary<int, string>
        {
            { 2, Look + Alike + "11 12 13 08 -- -- 2b" },   // G29, G923
            { 11, Look + Alike + "11 12 13 08 -- -- 2b" },  // G PRO
            { 4, Mfd + Alike + "0f 08 28 13 -- -- 2b" },    // T150
            { 5, Mfd + Alike + "0f 08 28 13 -- -- 2b" },    // T300RS
            { 7, Mfd + Alike + "11 12 0f 08 -- -- 2b" },    // CSL Elite
            { 8, Look + Alike + "11 12 08 13 -- -- 2b" },   // T-GT
            { 9, Look + Alike + "11 12 08 13 11 12 2b" },   // GT DD Pro, GT DD Extreme
            { 13, Look + Alike + "11 12 08 13 -- -- 2b" }   // MOZA
        };

        const byte Pause = 0x2b, OptionsButton = 0x63;
        const int First = 0x98, Empty = 8, Lists = 7, Controller = 6; // where the lists begin; places for a wheel and for the controllers before them

        readonly string path;
        DateTime stamp, looked;
        Dictionary<int, Dictionary<byte, byte>> saved = new Dictionary<int, Dictionary<byte, byte>>();

        public Gt7Buttons(string root) { path = Path.Combine(root, "user", "savedata", GameInfo.GT7.TitleId, "_sd", "gt7offline", "gt7save.bin"); }

        /// The job of a button of ours with this wheel in "Game sees", as GT7 calls it; null: it is not on that wheel's page.
        public string JobOf(int present, string action)
        {
            int page = present >= 0 && present < Pages.Length ? Pages[present] : -1, at = Array.IndexOf(Actions, action), job = -1;
            if (at < 0) return null;
            if (!Knows(present)) return "See its page in GT7";
            Dictionary<byte, byte> own;
            byte found;
            string defaults;
            if (saved.TryGetValue(page, out own))
            {
                if (own.TryGetValue(Buttons[at], out found)) job = found;
                else if (action == "L1" && own.TryGetValue(0x4c, out found)) job = found;
                else if (action == "R1" && own.TryGetValue(0x4d, out found)) job = found;
            }
            else if (Defaults.TryGetValue(page, out defaults))
            {
                var jobs = defaults.Split(' ');
                if (at < jobs.Length && jobs[at] != "--") job = int.Parse(jobs[at], NumberStyles.AllowHexSpecifier, CultureInfo.InvariantCulture);
            }
            if (job < 0) return null;
            string name;
            return Jobs.TryGetValue(job, out name) ? name : "See its page in GT7";
        }

        /// Whether the page's jobs are known: from the save, or its defaults.
        public bool Knows(int present)
        {
            int page = present >= 0 && present < Pages.Length ? Pages[present] : -1;
            LookAgain();
            return page >= 0 && (saved.ContainsKey(page) || Defaults.ContainsKey(page));
        }

        // Reads the save again when the game has written it; looks at most once in two seconds.
        void LookAgain()
        {
            var now = DateTime.UtcNow;
            if (now >= looked && now - looked < TimeSpan.FromSeconds(2)) return;
            looked = now;
            try
            {
                var written = File.Exists(path) ? File.GetLastWriteTimeUtc(path) : DateTime.MinValue;
                if (written == stamp) return;
                saved = written == DateTime.MinValue ? new Dictionary<int, Dictionary<byte, byte>>() : Parse(Gt7SaveLayout.Options(path));
                stamp = written;
            }
            catch (Exception e)
            {
                // Being written, or a save this launcher does not know: the defaults, and another look later.
                if (!(e is IOException || e is InvalidDataException || e is UnauthorizedAccessException || e is System.Security.SecurityException)) throw;
            }
        }

        /// The changed pages in the options: by page, each button's job. A list is its length, that many pairs (button, job) and
        /// seven zeros; an empty one is eight zeros. The controllers have the first places, then every page has seven. The first of a
        /// page's lists that has the Options button on "pause" is the one for races. Anything unexpected: nothing.
        internal static Dictionary<int, Dictionary<byte, byte>> Parse(byte[] options)
        {
            var pages = new Dictionary<int, Dictionary<byte, byte>>();
            if (options == null) return pages;
            int at = First;
            for (int place = 0; place < Controller + Lists * 14; ++place)
            {
                if (at + Empty > options.Length) return new Dictionary<int, Dictionary<byte, byte>>();
                int pairs = options[at];
                // A number on its own, no list: some places have one.
                if (pairs != 0 && options.Skip(at + 1).Take(Empty - 1).All(b => b == 0)) pairs = 0;
                int end = at + 1 + 2 * pairs;
                if (end + Empty - 1 > options.Length || options.Skip(end).Take(Empty - 1).Any(b => b != 0)) return new Dictionary<int, Dictionary<byte, byte>>();
                var list = new Dictionary<byte, byte>();
                for (int i = 0; i < pairs; ++i)
                {
                    if (i > 0 && options[at + 1 + 2 * i] <= options[at - 1 + 2 * i]) return new Dictionary<int, Dictionary<byte, byte>>();
                    list[options[at + 1 + 2 * i]] = options[at + 2 + 2 * i];
                }
                byte job;
                bool race = list.TryGetValue(OptionsButton, out job) && job == Pause;
                if (place == 1 && !race) return pages; // the controller's own list is always there: else this is another layout
                int page = place < Controller ? -1 : (place - Controller) / Lists;
                if (race && page > 0 && !pages.ContainsKey(page)) pages[page] = list;
                at = end + Empty - 1;
            }
            return pages;
        }
    }
}
