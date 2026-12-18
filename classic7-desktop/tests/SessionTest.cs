using System;
using System.IO;
using System.Text;

static class TestSessions
{
    static void Require(bool ok, string message)
    {
        if (!ok)
            throw new Exception(message);
    }

    static void Reject(params string[] args)
    {
        try
        {
            LaunchOptions.Parse(args);
        }
        catch (ArgumentException)
        {
            return;
        }
        throw new Exception("Invalid option was accepted");
    }

    public static void Main()
    {
        var root = Path.GetFullPath("tmp/run-history-" + Guid.NewGuid().ToString("N"));
        var runs = Path.Combine(root, "runs");
        string active = Path.Combine(runs, "20261212T000001Z-12");
        Directory.CreateDirectory(active);
        File.WriteAllText(Path.Combine(active, "qemu.log"), "active");
        string[] dirs = new string[7];
        for (int n = 0; n < dirs.Length; n++)
        {
            var dir = dirs[n] = Path.Combine(runs, "20261212T11230" + n + "Z-12");
            var session = Path.Combine(dir, "usb-session-001");
            Directory.CreateDirectory(session);
            Directory.CreateDirectory(Path.Combine(dir, "tmp"));
            File.WriteAllText(Path.Combine(dir, "qemu.log"), "owned");
            File.WriteAllText(Path.Combine(session, "HOST-TRACE.jsonl"), "trace");
            RunHistory.Complete(root, dir);
            if (n == 0)
            {
                File.WriteAllText(Path.Combine(dir, "qemu.log"), "edited");
                File.WriteAllText(Path.Combine(dir, "personal.txt"), "unknown");
            }
        }
        Require(File.ReadAllText(Path.Combine(active, "qemu.log")) == "active", "open session");
        Require(File.ReadAllText(Path.Combine(dirs[0], "qemu.log")) == "edited", "edited log");
        Require(
            File.ReadAllText(Path.Combine(dirs[0], "personal.txt")) == "unknown",
            "external file"
        );
        Require(!Directory.Exists(Path.Combine(dirs[0], "usb-session-001")), "expired USB log");
        Require(!Directory.Exists(dirs[1]), "empty old session");
        for (int i = 2; i < dirs.Length; i++)
            Require(File.Exists(Path.Combine(dirs[i], "classic7-completed.txt")), "recent session");
        string path = Path.Combine(root, "log");
        var log = new RunLog(path, 1);
        log.Write("已连接");
        log.Write(new string('测', 400000));
        log.Write("已断开");
        log.Dispose();
        log.Write("late callback");
        log.Dispose();
        Require(File.ReadAllText(path, Encoding.UTF8) == "已连接\r\n已断开\r\n", "log byte limit");
        Reject("--rfb-test", "65536");
        Reject("--max-seconds", "0");
        Reject("--max-seconds");
        Reject("--unknown");
        var opts = LaunchOptions.Parse(new[] { "--rfb-test", "5901", "--max-seconds", "2" });
        Require(opts.DisplayTest && opts.RfbPort == 5901 && opts.Seconds == 2, "launch options");
        Console.WriteLine(
            "Sessions PASS: 5 retained, active/edited/unknown untouched, UTF8 byte limit and CLI"
        );
    }
}
