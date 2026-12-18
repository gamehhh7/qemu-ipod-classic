using System;
using System.Collections.Generic;
using System.IO;
using System.Text;
using System.Text.RegularExpressions;

// Only sessions explicitly closed by this launcher qualify for rotation.
// An edited file, an unknown file, or a linked directory is never pruned.
static class RunHistory
{
    const int Keep = 5;
    const string Marker = "classic7-completed.txt";
    static readonly Regex RunName = new Regex(@"^\d{8}T\d{6}Z-\d{1,10}\z");
    static readonly Regex SessionName = new Regex(@"^usb-session-\d{3,10}\z");
    static readonly HashSet<string> LogFiles = new HashSet<string>
    {
        "events.jsonl",
        "backend.log",
        "qemu.log",
        "guest-ipc.jsonl",
        "LOADED-MODULES.json",
        "ACTUAL-ATA-IDENTIFY.bin",
        "ACTUAL-BACKEND-PROFILE.json",
    };
    static readonly HashSet<string> UsbFiles = new HashSet<string>
    {
        "HOST-TRACE.jsonl",
        "HOST-RESET-RESULT.json",
        "USBIP-LISTENER.json",
        "WINDOWS-ATTACH.json",
        "WINDOWS-DETACH.json",
        "NATIVE-TIMING.jsonl",
        "USBIP-URB-SUMMARY.json",
    };

    static bool DirectoryOk(string path)
    {
        return Directory.Exists(path) && !CaptureWindow.Reparse(path);
    }

    static bool FileOk(string path)
    {
        return File.Exists(path) && !CaptureWindow.Reparse(path);
    }

    static IEnumerable<string> Managed(string run)
    {
        foreach (string name in LogFiles)
        {
            if (FileOk(Path.Combine(run, name)))
                yield return name;
        }
        foreach (string folder in Directory.EnumerateDirectories(run, "usb-session-*"))
        {
            string child = Path.GetFileName(folder);
            if (!SessionName.IsMatch(child) || !DirectoryOk(folder))
                continue;
            foreach (string name in UsbFiles)
            {
                if (FileOk(Path.Combine(folder, name)))
                    yield return Path.Combine(child, name);
            }
        }
    }

    static void RemoveEmpty(string path)
    {
        if (DirectoryOk(path) && Directory.GetFileSystemEntries(path).Length == 0)
            Directory.Delete(path, false);
    }

    static void Expire(string run)
    {
        string marker = Path.Combine(run, Marker);
        if (!FileOk(marker) || new FileInfo(marker).Length > 1024 * 1024)
            return;
        var saved = new HashSet<string>(File.ReadAllLines(marker, Encoding.UTF8));
        foreach (string name in Managed(run))
        {
            string file = Path.Combine(run, name);
            if (saved.Contains(CaptureWindow.Identity(file) + "|" + name))
                File.Delete(file);
        }
        File.Delete(marker);
        foreach (string folder in Directory.GetDirectories(run, "usb-session-*"))
        {
            if (SessionName.IsMatch(Path.GetFileName(folder)))
                RemoveEmpty(folder);
        }
        RemoveEmpty(Path.Combine(run, "tmp"));
        RemoveEmpty(Path.Combine(run, "captures"));
        RemoveEmpty(run);
    }

    public static void Complete(string root, string run)
    {
        string runs = Path.GetFullPath(Path.Combine(root, "runs"));
        if (
            String.IsNullOrEmpty(run)
            || !DirectoryOk(runs)
            || !DirectoryOk(run)
            || !String.Equals(
                Path.GetDirectoryName(Path.GetFullPath(run)),
                runs,
                StringComparison.OrdinalIgnoreCase
            )
            || !RunName.IsMatch(Path.GetFileName(run))
        )
            return;
        var marker = Path.Combine(run, Marker);
        using (
            var file = new FileStream(marker, FileMode.CreateNew, FileAccess.Write, FileShare.None)
        )
        using (var writer = new StreamWriter(file, new UTF8Encoding(false)))
        {
            foreach (string name in Managed(run))
                writer.WriteLine(CaptureWindow.Identity(Path.Combine(run, name)) + "|" + name);
        }
        var closed = new List<string>();
        foreach (string folder in Directory.EnumerateDirectories(runs))
        {
            if (
                RunName.IsMatch(Path.GetFileName(folder))
                && DirectoryOk(folder)
                && FileOk(Path.Combine(folder, Marker))
            )
                closed.Add(folder);
        }
        closed.Sort(StringComparer.Ordinal);
        for (int i = 0; i < closed.Count - Keep; i++)
            Expire(closed[i]);
    }
}

// A callback that arrives after shutdown cannot write to a disposed stream.
sealed class RunLog : IDisposable
{
    readonly object gate = new object();
    readonly long maximum;
    StreamWriter writer;

    public RunLog(string path, int megabytes = 4)
    {
        maximum = megabytes * 1024L * 1024;
        writer = new StreamWriter(path, false, new UTF8Encoding(false));
    }

    public void Write(string line)
    {
        if (line == null)
            return;
        lock (gate)
        {
            if (writer == null)
                return;
            try
            {
                if (writer.BaseStream.Position + Encoding.UTF8.GetByteCount(line) + 2 <= maximum)
                {
                    writer.WriteLine(line);
                    writer.Flush();
                }
            }
            catch (IOException)
            {
                Dispose();
            }
        }
    }

    public void Dispose()
    {
        lock (gate)
        {
            if (writer == null)
                return;
            try
            {
                writer.Dispose();
            }
            catch (IOException ex)
            {
                System.Diagnostics.Trace.WriteLine(ex.Message);
            }
            finally
            {
                writer = null;
            }
        }
    }
}
