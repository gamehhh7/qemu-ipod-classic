using System;
using System.IO;

static class TestCapture
{
    public static void Main()
    {
        string root = Path.GetFullPath("tmp/captest" + Guid.NewGuid().ToString("N"));
        string changed = null;
        for (int n = 0; n < 9; n++)
        {
            string run = Path.Combine(root, "runs", "20261212T1150" + n + "1Z-22");
            string cap = Path.Combine(run, "captures");
            Directory.CreateDirectory(cap);
            string label = "01-select";
            foreach (var s in new[] { "window", "lcd" })
                File.WriteAllText(Path.Combine(cap, label + "-" + s + ".png"), n.ToString());
            CaptureWindow.Remember(root, run, label);
            if (n == 0)
            {
                File.WriteAllText(Path.Combine(cap, "private.png"), "test");
                changed = Path.Combine(cap, label + "-window.png");
                File.WriteAllText(changed, "edited");
            }
        }
        string[] names = Directory.GetFiles(root, "*.png", SearchOption.AllDirectories);
        if (names.Length != 6 || File.ReadAllText(changed) != "edited")
            throw new Exception("cleanup mismatch");
        int retained = 0;
        foreach (var f in names)
        {
            var data = File.ReadAllText(f);
            if (data == "7" || data == "8")
                retained++;
        }
        if (retained != 4)
            throw new Exception("wrong age");
        Console.WriteLine("4 most recent files retained, 2 unowned or edited files preserved.");
    }
}
