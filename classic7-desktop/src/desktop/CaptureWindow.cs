using System;
using System.Collections.Generic;
using System.IO;
using System.Text;

// Keep the four newest PNGs written by automatic desktop acceptance runs.
// Never enumerate personal pictures. Only remove our own indexed file when
// its location and bytes are unchanged. Normal playback makes no captures.
static class CaptureWindow
{
    const int Maximum = 4;

    internal static bool Reparse(string path)
    {
        return (File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0;
    }

    internal static string Identity(string path)
    {
        using (var sha = System.Security.Cryptography.SHA256.Create())
        using (var f = File.OpenRead(path))
            return BitConverter.ToString(sha.ComputeHash(f)).Replace("-", "");
    }

    static bool Owned(string runs, string relative)
    {
        if (
            !System.Text.RegularExpressions.Regex.IsMatch(
                relative,
                @"^\d{8}T\d{6}Z-\d{1,10}\\captures\\[A-Za-z0-9_-]{1,96}-(window|lcd)\.png\z"
            )
        )
            return false;
        string full = Path.Combine(runs, relative);
        if (!File.Exists(full))
            return false;
        var dir = Path.GetDirectoryName(full);
        return !Reparse(Path.GetDirectoryName(dir)) && !Reparse(dir) && !Reparse(full);
    }

    public static void Remember(string root, string run, string label)
    {
        string runs = Path.GetFullPath(Path.Combine(root, "runs"));
        if (
            !string.Equals(
                Path.GetDirectoryName(Path.GetFullPath(run)),
                runs,
                StringComparison.OrdinalIgnoreCase
            ) || Reparse(runs)
        )
            return;
        string index = Path.Combine(runs, "classic7-capture-window.txt");
        if (File.Exists(index) && Reparse(index))
            return;
        var files = new List<string>();
        using (
            var stream = new FileStream(
                index,
                FileMode.OpenOrCreate,
                FileAccess.ReadWrite,
                FileShare.None
            )
        )
        {
            if (stream.Length > 4096)
                return;
            using (var reader = new StreamReader(stream, Encoding.UTF8, true, 1024, true))
            {
                string line;
                while ((line = reader.ReadLine()) != null)
                {
                    if (line.Length < 66 || line[64] != '|')
                        continue;
                    string rel = line.Substring(65);
                    if (
                        Owned(runs, rel)
                        && Identity(Path.Combine(runs, rel)) == line.Substring(0, 64)
                    )
                        files.Add(line);
                }
            }
            foreach (var suffix in new[] { "-window.png", "-lcd.png" })
            {
                string rel = Path.Combine(Path.GetFileName(run), "captures", label + suffix);
                if (!Owned(runs, rel))
                    continue;
                files.RemoveAll(x =>
                    string.Equals(x.Substring(65), rel, StringComparison.OrdinalIgnoreCase)
                );
                files.Add(Identity(Path.Combine(runs, rel)) + "|" + rel);
            }
            while (files.Count > Maximum)
            {
                var first = files[0];
                string rel = first.Substring(65);
                string path = Path.Combine(runs, rel);
                if (Owned(runs, rel) && Identity(path) == first.Substring(0, 64))
                    File.Delete(path);
                files.RemoveAt(0);
            }
            stream.Position = 0;
            stream.SetLength(0);
            using (var w = new StreamWriter(stream, new UTF8Encoding(false), 1024, true))
                foreach (var entry in files)
                    w.WriteLine(entry);
        }
    }
}
