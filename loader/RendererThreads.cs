// FEAT-GT7-1311: the list of renderers on the Display page has Native (Multithreaded), which records the long passes with
// several threads (PERF-SGT-516, docs/dev/SEVERAL-RECORDERS.md). GT Sport's list is in GtsPages.cs. Kept as one of the
// game's variables, which the renderer reads and the Advanced page shows too; there 2 or 4 threads can be asked for as well.
// SPDX-License-Identifier: GPL-2.0-only

using System;
using System.Collections.Generic;
using System.Linq;
using System.Windows.Forms;

namespace RyGT
{
    static class RendererThreads
    {
        public const string Name = "SHADGT_RECORDERS";
        public const string Several = "3";
        /// The sentence for it in both games' lists. Two players with 6 cores fell from about 50 to 30 fps when one renderer
        /// thread took a core for itself (FIX-GT7-165, rygt7 issue 41).
        public const string Advice = "Not advised with a processor of 6 cores or fewer, which the game already fills.";

        /// Whether several were chosen, here or on the Advanced page, as the game takes it: the last one that is on counts.
        public static bool Chosen(IEnumerable<EnvVar> env)
        {
            bool several = false;
            foreach (EnvVar entry in env)
            {
                if (!entry.Enabled || entry.Name != Name || string.IsNullOrEmpty(entry.Value)) continue;
                int threads;
                several = int.TryParse(entry.Value.Split(',')[0].Trim(), out threads) && threads > 1;
            }
            return several;
        }

        /// One thread is the renderer's own default, so choosing it leaves nothing behind.
        public static void Write(List<EnvVar> env, bool several)
        {
            if (several) VrDetail.Write(env, Name, Several);
            else env.RemoveAll(e => e.Name == Name);
        }
    }

    partial class LoaderForm
    {
        /// Whether GT7 runs on an NVIDIA or AMD card; false when the cards cannot be listed.
        static bool OnMultithreadedGpu(string uuid, int index)
        {
            try { return VulkanDevices.PlaysOnMultithreadedGpu(VulkanDevices.Enumerate(), uuid ?? "", index); }
            catch { return false; }
        }

        void AddRendererThreads(TableLayoutPanel page, TableLayoutPanel panel)
        {
            var renderer = new DarkComboBox { Name = "RendererThreads", DropDownStyle = ComboBoxStyle.DropDownList, Width = 230, FlatStyle = FlatStyle.Flat, AccessibleName = "Renderer" };
            bool supportedGpu = OnMultithreadedGpu(ReadStringSetting("Vulkan", "device_uuid", ""), ReadIntSetting("Vulkan", "gpu_id", -1));
            renderer.Items.AddRange(new object[] { "Native (default)", "Native (Multithreaded)" });
            panel.Controls.Add(new SettingRow("Renderer", renderer) { NoLine = true });
            var hint = Hint("Multithreaded: three processor threads draw the long parts of a picture together instead of one, for more pictures a second in races with many cars. " +
                            (supportedGpu ? "NVIDIA and AMD cards, on a monitor; in a headset the game runs as with Native. " : "It needs an NVIDIA or AMD card: with this one the game runs as with Native. ") +
                            RendererThreads.Advice + " Takes effect when the game starts.");
            hint.Name = "RendererThreadsHint";
            panel.Controls.Add(hint);
            bool reading = false;
            Action read = delegate
            {
                reading = true;
                try { renderer.SelectedIndex = RendererThreads.Chosen(SettingsOf(GameKind.GT7).Env) ? 1 : 0; }
                finally { reading = false; }
            };
            read();
            page.VisibleChanged += delegate { if (page.Visible) read(); }; // the Advanced page may have changed it
            renderer.SelectedIndexChanged += delegate
            {
                if (reading) return;
                var s = SettingsOf(GameKind.GT7);
                RendererThreads.Write(s.Env, renderer.SelectedIndex == 1);
                try { s.Save(); }
                catch (Exception e) { MessageBox.Show(this, "Could not save the setting: " + e.Message); }
            };
        }
    }
}
