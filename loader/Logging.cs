using System;
using System.Collections.Generic;
using System.IO;
using System.Text.RegularExpressions;

namespace RyGT
{
    static class LogFiles
    {
        internal static readonly string[] Levels = { "Trace", "Debug", "Info", "Warning", "Error" };
        internal static int LevelIndex(string value)
        {
            for (int i = 0; i < Levels.Length; ++i)
                if (String.Equals(value, Levels[i], StringComparison.OrdinalIgnoreCase)) return i;
            if (String.Equals(value, "Critical", StringComparison.OrdinalIgnoreCase)) return 4;
            return 3; // Warning is the default, including invalid settings.
        }

        /// FIX-RT-026: an archived log keeps its extension: stdout-20261122T172045123Z.log, not
        /// stdout.log.20261122T172045123Z. GitHub refused to attach a file whose extension is a
        /// timestamp, so players could not upload the log of the session that failed. "-1", "-2", ...
        /// resolve a same-millisecond collision (as the runtime's LogFiles.hpp names them).
        internal static string ArchiveName(string directory, string name, string stamp)
        {
            string stem = Path.GetFileNameWithoutExtension(name), extension = Path.GetExtension(name);
            string path = Path.Combine(directory, stem + "-" + stamp + extension);
            for (int i = 1; File.Exists(path); ++i)
                path = Path.Combine(directory, stem + "-" + stamp + "-" + i + extension);
            return path;
        }

        /// A game's log folder: logs\<serial> (CUSA03220 GT Sport, CUSA24769 GT7), so two games' logs
        /// never mix in one folder.
        internal static string Folder(string root, string serial)
        {
            return Path.Combine(root, "logs", serial);
        }

        internal static string PrepareRuntimeLogs(string root, string serial)
        {
            foreach (string name in new[] { "stdout.log", "stderr.log" })
                using (var file = new FileStream(Prepare(root, name, serial), FileMode.Create,
                                                FileAccess.Write, FileShare.ReadWrite)) { }
            return Folder(root, serial);
        }

        /// FIX-RT-073: RecompLauncher (RECOMPLAUNCHER=1, RyGT #181) shows and sends the newest .log in logs\, but
        /// each game's logs are a folder down (logs\<serial>). Under it, the session that just ended is also
        /// logs\last-session.log: a hard link to its stdout.log (no copy; it stays that session's log when the
        /// next start renames stdout.log), or a copy on a drive without hard links. Nothing otherwise.
        internal const string LastSessionName = "last-session.log";

        internal static string ShowLastSession(string root, string serial)
        {
            if (Environment.GetEnvironmentVariable("RECOMPLAUNCHER") != "1") return null;
            string log = Path.Combine(Folder(root, serial), "stdout.log");
            if (!File.Exists(log)) return null;
            string target = Path.Combine(root, "logs", LastSessionName);
            if (File.Exists(target)) File.Delete(target);
            if (!CreateHardLink(target, log, IntPtr.Zero)) File.Copy(log, target);
            return target;
        }

        [System.Runtime.InteropServices.DllImport("kernel32.dll", SetLastError = true, CharSet = System.Runtime.InteropServices.CharSet.Unicode)]
        static extern bool CreateHardLink(string fileName, string existingFileName, IntPtr securityAttributes);

        internal static string Prepare(string root, string name, string serial)
        {
            string directory = Folder(root, serial);
            Directory.CreateDirectory(directory);
            string stamp = DateTime.UtcNow.ToString("yyyyMMdd'T'HHmmssfff'Z'", System.Globalization.CultureInfo.InvariantCulture);
            Archive(Path.Combine(root, name), directory, name, stamp + "-legacy");
            string current = Path.Combine(directory, name);
            Archive(current, directory, name, stamp);
            PruneArchives(directory, name, ArchivesKept);
            return current;
        }

        /// FIX-RT-152: each log keeps its newest archives only. Under Wine the game writes to the
        /// launcher's console instead of stdout.log and stderr.log, and every start used to archive
        /// both empty files: 90 of the 95 files in a GT7 player's logs\CUSA24769 were empty.
        internal const int ArchivesKept = 20;

        /// Moves a previous session's log aside, or deletes it when the session wrote nothing in it.
        static void Archive(string path, string directory, string name, string stamp)
        {
            if (!File.Exists(path)) return;
            if (new FileInfo(path).Length == 0) File.Delete(path);
            else File.Move(path, ArchiveName(directory, name, stamp));
        }

        /// Deletes all but the newest `kept` archives of one log (ArchiveName's names). They go in the
        /// order they were made: by UTC time, then a log moved from the package root before the
        /// session's own (one Prepare gives both its time), then by same-millisecond number; by name
        /// alone "-1" would sort before the first archive of its millisecond and "-10" before "-2".
        /// Empty archives, which older launchers made at every start, go whatever their age. A file
        /// another program holds open stays for the next start.
        internal static void PruneArchives(string directory, string name, int kept)
        {
            string stem = Path.GetFileNameWithoutExtension(name), extension = Path.GetExtension(name);
            var archive = new Regex("^" + Regex.Escape(stem) + @"-(?<stamp>\d{8}T\d{9}Z)(?<legacy>-legacy)?(-(?<number>\d{1,9}))?" +
                                    Regex.Escape(extension) + "$", RegexOptions.IgnoreCase);
            var archives = new List<KeyValuePair<string, Match>>();
            foreach (string path in Directory.GetFiles(directory, stem + "-*" + extension))
            {
                Match match = archive.Match(Path.GetFileName(path));
                if (!match.Success) continue;
                if (new FileInfo(path).Length == 0) TryDelete(path);
                else archives.Add(new KeyValuePair<string, Match>(path, match));
            }
            archives.Sort(delegate(KeyValuePair<string, Match> a, KeyValuePair<string, Match> b)
            {
                int order = String.CompareOrdinal(a.Value.Groups["stamp"].Value, b.Value.Groups["stamp"].Value);
                if (order == 0) order = b.Value.Groups["legacy"].Success.CompareTo(a.Value.Groups["legacy"].Success);
                if (order == 0) order = ArchiveNumber(a.Value).CompareTo(ArchiveNumber(b.Value));
                return order;
            });
            for (int i = 0; i < archives.Count - kept; ++i) TryDelete(archives[i].Key);
        }

        static void TryDelete(string path)
        {
            try { File.Delete(path); }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
        }

        static int ArchiveNumber(Match match)
        {
            return match.Groups["number"].Success ? Int32.Parse(match.Groups["number"].Value) : 0;
        }

    }
}
