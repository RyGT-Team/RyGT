// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

using System;
using System.Collections.Generic;
using System.Windows.Forms;

namespace RyGT
{
    /// FEAT-GT7-1222: GT7's switch for objects that something else hides, with a headset and without one.
    static class HiddenObjects
    {
        public const string WetRoad = "SHADGT_GT7_SKIP_HIDDEN_WET";
        /// On unless it is set to 0.
        public static bool Read(IEnumerable<EnvVar> env, string name) { return VrDetail.Read(env, name, 1) != 0; }
    }

    partial class LoaderForm
    {
        void BuildHiddenObjects(TableLayoutPanel graphicsPage)
        {
            var card = Section(graphicsPage, "Hidden objects");
            var wet = new ToggleRow { Text = "Skip hidden objects in wet road reflections", NoLine = true, AccessibleName = "Skip hidden objects in wet road reflections" };
            card.Controls.Add(wet);
            card.Controls.Add(Hint("Leaves out objects that are fully behind something else in what a wet road mirrors, which gives the processor less to do. An object that comes into view may show up in the reflection a moment later. Takes effect when the game starts."));
            bool reading = false;
            Action read = delegate
            {
                reading = true;
                try
                {
                    var env = SettingsOf(GameKind.GT7).Env;
                    wet.Checked = HiddenObjects.Read(env, HiddenObjects.WetRoad);
                }
                finally { reading = false; }
            };
            Action<string, bool> write = delegate (string name, bool on)
            {
                if (reading) return;
                var s = SettingsOf(GameKind.GT7);
                VrDetail.Write(s.Env, name, on ? "1" : "0");
                try { s.Save(); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
            read();
            graphicsPage.VisibleChanged += delegate { if (graphicsPage.Visible) read(); }; // the Advanced page may have changed them
            wet.CheckedChanged += delegate { write(HiddenObjects.WetRoad, wet.Checked); };
        }
    }
}
