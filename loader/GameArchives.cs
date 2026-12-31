// FEAT-RT-185: the archives (gt*.vol) GT7 and GT Sport read their data from, and whether a player's copy has them all.
// With some of them missing a game starts and its menus work, but what is in them never loads: GT7's races stay on the
// loading screen forever (RyGT #218, #455). The data index gt.idx says which version a copy is. For a version listed in
// GameArchiveLists.cs the size of every archive is known, and its SHA-256 for the check on the Game page. For any other
// version only the names are checked; they may differ there, so the launcher tells and asks, and never stops the game.
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Threading;
using Microsoft.Win32.SafeHandles;

namespace RyGT
{
    internal sealed class ArchiveInfo
    {
        public string Name;   // from the game's top folder
        public long Size;     // -1: not known
        public string Sha256; // null: not known
        public string Sample; // SampleHash; null: not known
    }

    internal sealed class ArchiveVersion
    {
        public string Label; // "GT7 1.73 (US and Europe)"; null when the version is not listed
        public List<ArchiveInfo> Files;
        public bool Known { get { return Label != null; } }
    }

    static partial class GameArchives
    {
        static readonly Dictionary<string, string> indexHashes = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);

        public static string Folder(GameKind game) { return game == GameKind.GT7 ? "contents\\" : ""; }

        /// The version a copy is by its gt.idx, with its archives. `find` gives a file's path from its name, or null.
        public static ArchiveVersion Version(GameKind game, Func<string, string> find)
        {
            string index = find(Folder(game) + "gt.idx");
            string hash = index != null && File.Exists(index) ? IndexHash(index) : null;
            foreach (var list in Lists)
            {
                var lines = list.Split(new[] { '\n' }, StringSplitOptions.RemoveEmptyEntries).Select(l => l.Trim()).Where(l => l.Length > 0).ToList();
                var head = lines[0].Split('|');
                if (head[0] != game.ToString() || head[2] != hash) continue;
                return new ArchiveVersion
                {
                    Label = head[1],
                    Files = lines.Skip(1).Select(l => l.Split(' ')).Select(p => new ArchiveInfo { Name = Folder(game) + p[0], Size = long.Parse(p[1]), Sha256 = p[2], Sample = p[3] }).ToList()
                };
            }
            return new ArchiveVersion { Files = Names(game).Select(n => new ArchiveInfo { Name = n, Size = -1 }).ToList() };
        }

        static string IndexHash(string path)
        {
            var file = new FileInfo(path);
            string key = path + "|" + file.Length + "|" + file.LastWriteTimeUtc.Ticks, hash;
            lock (indexHashes)
            {
                if (!indexHashes.TryGetValue(key, out hash)) indexHashes[key] = hash = Hash(path, null, null);
                return hash;
            }
        }

        /// The names in the versions seen so far (GT7 1.71 US and 1.73 US and Europe, GT Sport 1.69).
        public static List<string> Names(GameKind game)
        {
            return game == GameKind.GT7
                ? Range("contents\\", 1, 5, 10, 14, 16, 18, 20, 23, 30, 31, 40, 46, 60, 64, 70, 70, 99, 99)
                : Range("", 0, 11, 20, 27, 38, 42, 50, 72, 81, 81, 83, 98).Concat(new[] { "gtuc.vol", "gtui.vol", "gtun.vol" }).ToList();
        }

        static List<string> Range(string folder, params int[] ends)
        {
            var names = new List<string>();
            for (int i = 0; i < ends.Length; i += 2)
                for (int n = ends[i]; n <= ends[i + 1]; n++) names.Add(folder + "gt" + n.ToString("00") + ".vol");
            return names;
        }

        /// What is wrong with the archives without reading them: "gt30.vol" for a missing or empty one, "gt44.vol (cut
        /// short)" or "(wrong size)" for a listed version.
        public static List<string> Problems(GameKind game, Func<string, string> find)
        {
            var problems = new List<string>();
            foreach (var file in Version(game, find).Files)
            {
                string path = find(file.Name), name = Path.GetFileName(file.Name);
                long size = path == null || !File.Exists(path) ? 0 : new FileInfo(path).Length;
                if (size == 0) problems.Add(name);
                else if (file.Size >= 0 && size != file.Size) problems.Add(name + (size < file.Size ? " (cut short)" : " (wrong size)"));
            }
            return problems;
        }

        /// The same for the folders on the Game page: the update's files come before the base game's.
        public static List<string> Problems(GameKind game, string baseFolder, string updateFolder)
        {
            return Problems(game, InFolders(updateFolder, baseFolder));
        }

        /// Text and Effect together, for the Game page and Set up's log; null when nothing is wrong, or when the files can't
        /// be looked at: that must not stop the launcher or Set up.
        public static string Warning(GameKind game, Func<string, string> find)
        {
            try
            {
                string text = Text(game, Problems(game, find));
                return text == null ? null : text + " " + Effect(game);
            }
            catch (Exception e)
            {
                if (!(e is IOException || e is UnauthorizedAccessException || e is ArgumentException || e is NotSupportedException ||
                      e is System.Security.SecurityException)) throw;
                return null;
            }
        }

        public static Func<string, string> InFolders(params string[] folders)
        {
            return name => folders.Where(f => !string.IsNullOrWhiteSpace(f)).Select(f => Path.Combine(f, name)).FirstOrDefault(File.Exists);
        }

        /// What the Game page, Set up's log and Play say about them, naming `most` of them; null when nothing is wrong.
        public static string Text(GameKind game, List<string> problems, int most = int.MaxValue)
        {
            if (problems.Count == 0) return null;
            return (problems.Count == 1 ? "1 game file is missing or damaged" : problems.Count + " game files are missing or damaged") +
                   (game == GameKind.GT7 ? " in the contents folder: " : ": ") + string.Join(", ", problems.Take(most)) +
                   (problems.Count > most ? " and " + (problems.Count - most) + " more (all of them are in the log)." : ".");
        }

        public static string Effect(GameKind game)
        {
            return game == GameKind.GT7 ? "Races may never finish loading without them." : "Parts of the game may never load without them.";
        }

        /// A file's SHA-256 in small letters. `read` gets the bytes read since the last call; `stop` ends it early (null).
        public static string Hash(string path, Action<long> read, Func<bool> stop)
        {
            using (var sha = SHA256.Create())
            using (var stream = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite, 1 << 16, FileOptions.SequentialScan))
            {
                var buffer = new byte[4 << 20];
                int count;
                while ((count = stream.Read(buffer, 0, buffer.Length)) > 0)
                {
                    if (stop != null && stop()) return null;
                    sha.TransformBlock(buffer, 0, count, null, 0);
                    if (read != null) read(count);
                }
                sha.TransformFinalBlock(buffer, 0, 0);
                return string.Concat(sha.Hash.Select(b => b.ToString("x2")));
            }
        }

        const int SampleBytes = 256 << 10;
        const long SampleStep = 32L << 20;

        /// The places SampleHash reads: 256 KB every 32 MB, and the end of the file. About 1 GB for all of GT7's 127 GB.
        static List<long> SamplePlaces(long size)
        {
            var places = new List<long>();
            for (long at = 0; at < size; at += SampleStep) places.Add(at);
            long end = Math.Max(0, size - SampleBytes);
            if (end > places[places.Count - 1]) places.Add(end);
            return places;
        }

        static long SampleSize(long size) { return SamplePlaces(size).Sum(at => Math.Min(SampleBytes, size - at)); }

        /// SHA-256 of samples from the whole file: finds holes of 32 MB and more, not every small damage.
        public static string SampleHash(string path, Action<long> read, Func<bool> stop)
        {
            using (var sha = SHA256.Create())
            using (var stream = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite, 1, FileOptions.RandomAccess))
            {
                var buffer = new byte[SampleBytes];
                foreach (long at in SamplePlaces(stream.Length))
                {
                    if (stop != null && stop()) return null;
                    stream.Position = at;
                    int got = 0, count;
                    while (got < buffer.Length && (count = stream.Read(buffer, got, buffer.Length - got)) > 0) got += count;
                    sha.TransformBlock(buffer, 0, got, null, 0);
                    if (read != null) read(got);
                }
                sha.TransformFinalBlock(buffer, 0, 0);
                return string.Concat(sha.Hash.Select(b => b.ToString("x2")));
            }
        }

        /// The check on the Game page: samples from every archive or, when `full`, all of them; on an SSD several at once.
        /// `report` gets a line for each file, in full as GameArchiveLists.cs has them and with the result behind it.
        /// `progress` gets the bytes read and the bytes in all. Returns the problems, or null when stopped.
        public static List<string> Verify(GameKind game, Func<string, string> find, bool full, Action<string> report, Action<long, long> progress, Func<bool> stop)
        {
            var version = Version(game, find);
            var files = version.Files;
            var paths = files.Select(f => find(f.Name)).ToArray();
            var sizes = paths.Select(p => p == null ? 0 : new FileInfo(p).Length).ToArray();
            var hashes = new string[files.Count];
            var samples = new string[files.Count];
            // The biggest first, so that none is left over at the end.
            var order = Enumerable.Range(0, files.Count).Where(i => sizes[i] > 0).OrderByDescending(i => sizes[i]).ToList();
            long total = full ? sizes.Sum() : order.Sum(i => SampleSize(sizes[i])), done = 0;
            int next = -1;
            bool stopped = false;
            Exception failure = null;
            var gate = new object();
            ThreadStart work = delegate
            {
                try
                {
                    int at;
                    while (!stopped && (at = Interlocked.Increment(ref next)) < order.Count)
                    {
                        int file = order[at];
                        Action<long> read = n => { lock (gate) { done += n; progress(done, total); } };
                        Func<bool> end = () => stopped || stop();
                        if (full) hashes[file] = Hash(paths[file], read, end);
                        samples[file] = SampleHash(paths[file], full ? null : read, end);
                        if (samples[file] == null || (full && hashes[file] == null)) stopped = true;
                    }
                }
                catch (Exception e) { lock (gate) if (failure == null) failure = e; stopped = true; }
            };
            int count = order.All(i => OnSsd(paths[i])) ? Math.Max(1, Math.Min(4, Environment.ProcessorCount / 2)) : 1;
            var threads = Enumerable.Range(0, count).Select(i => new Thread(work) { IsBackground = true, Priority = ThreadPriority.BelowNormal }).ToList();
            foreach (var thread in threads) thread.Start();
            foreach (var thread in threads) thread.Join();
            if (failure != null) throw new IOException(failure.Message, failure);
            if (stopped) return null;

            var problems = new List<string>();
            for (int i = 0; i < files.Count; i++)
            {
                string name = Path.GetFileName(files[i].Name);
                if (sizes[i] == 0) { problems.Add(name); report(name + " missing or empty"); continue; }
                string bad = files[i].Size < 0 ? null : sizes[i] < files[i].Size ? "cut short" : sizes[i] > files[i].Size ? "wrong size" :
                             samples[i] != files[i].Sample || (full && hashes[i] != files[i].Sha256) ? "damaged" : null;
                if (bad != null) problems.Add(name + " (" + bad + ")");
                report(name + " " + sizes[i] + " " + (hashes[i] ?? "-") + " " + samples[i] + " " + (bad ?? (version.Known ? "ok" : "not known")));
            }
            return problems;
        }

        static readonly Dictionary<string, bool> drives = new Dictionary<string, bool>(StringComparer.OrdinalIgnoreCase);

        /// Whether a file is on a drive without a seek penalty. False when Windows doesn't say: a hard disk gets slower
        /// when several files are read at once.
        internal static bool OnSsd(string path)
        {
            string drive = Path.GetPathRoot(Path.GetFullPath(path)).TrimEnd('\\');
            lock (drives)
            {
                bool ssd;
                if (drives.TryGetValue(drive, out ssd)) return ssd;
                if (drive.Length == 2 && drive[1] == ':')
                    using (var handle = CreateFile(@"\\.\" + drive, 0, 3, IntPtr.Zero, 3, 0, IntPtr.Zero)) // asks only, so no rights are needed
                    {
                        var query = new byte[12];
                        query[0] = 7; // StorageDeviceSeekPenaltyProperty
                        var answer = new byte[12]; // version, size, IncursSeekPenalty
                        int got;
                        ssd = !handle.IsInvalid && DeviceIoControl(handle, 0x2D1400, query, query.Length, answer, answer.Length, out got, IntPtr.Zero) && got >= 9 && answer[8] == 0;
                    }
                return drives[drive] = ssd;
            }
        }

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern SafeFileHandle CreateFile(string name, uint access, uint share, IntPtr security, uint creation, uint flags, IntPtr template);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool DeviceIoControl(SafeFileHandle device, uint code, byte[] input, int inputSize, byte[] output, int outputSize, out int returned, IntPtr overlapped);
    }
}