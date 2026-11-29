// SPDX-License-Identifier: GPL-2.0-only
// The launcher's own version (semantic versioning: MAJOR.MINOR.PATCH). It is separate from the
// game, emulator and release-package versions. FIX-RT-065: it changes only at a release
// (ci/launcher_release.py, which also names loader/CHANGELOG.md's Unreleased section); pull
// requests leave it alone and add their lines under "## Unreleased" in the changelog.
[assembly: System.Reflection.AssemblyVersion(RyGT.LauncherVersion.Value)]
[assembly: System.Reflection.AssemblyFileVersion(RyGT.LauncherVersion.Value)]
[assembly: System.Reflection.AssemblyInformationalVersion(RyGT.LauncherVersion.Value)]

namespace RyGT
{
    static class LauncherVersion
    {
        public const string Value = "0.3.31";

        /// "RyGT Launcher 0.3.1", the first line of each setup log.
        public const string Banner = "RyGT Launcher " + Value;
    }
}
