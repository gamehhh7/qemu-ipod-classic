using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Text;
using System.Windows.Forms;

static class PortableProgram
{
    internal static readonly string Root = AppDomain.CurrentDomain.BaseDirectory;
    internal static readonly string Python = Path.Combine(Root, "runtime", "python", "python.exe");
    internal static readonly string Firmware = Path.Combine(Root, "firmware");
    internal static readonly string Guide = Path.Combine(Root, "使用指南.txt");
    static readonly string ErrorFile = Path.Combine(Root, "startup-error.txt");

    static string Quoted(string path)
    {
        if (path.IndexOf('"') >= 0)
            throw new ArgumentException("文件名含无效字符。");
        return "\"" + path + "\"";
    }

    internal static int Setup(string file, bool download, bool export, out string message)
    {
        string args = "-B -X utf8 " + Quoted(Path.Combine(Root, "storage", "portable_setup.py"));
        if (file != null)
            args += " --import " + Quoted(file);
        if (download)
            args += " --download";
        if (export)
            args += " --export " + Quoted(Path.Combine(Firmware, "Classic7-2.0.4.c7fw"));
        var info = new ProcessStartInfo(Python, args)
        {
            UseShellExecute = false,
            CreateNoWindow = true,
            WorkingDirectory = Root,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            StandardOutputEncoding = Encoding.UTF8,
            StandardErrorEncoding = Encoding.UTF8,
        };
        info.EnvironmentVariables.Remove("CLASSIC7_OVERLAY");
        info.EnvironmentVariables.Remove("CLASSIC7_VIRTUAL_DISK_JSON");
        using (var proc = Process.Start(info))
        {
            var stdout = proc.StandardOutput.ReadToEndAsync();
            var stderr = proc.StandardError.ReadToEndAsync();
            proc.WaitForExit();
            message = (stdout.Result + stderr.Result).Trim();
            if (message.Length > 1200)
                message = message.Substring(message.Length - 1200);
            return proc.ExitCode;
        }
    }

    [STAThread]
    static int Main(string[] args)
    {
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        bool batch = Array.IndexOf(args, "--prepare-only") >= 0
            || Array.IndexOf(args, "--max-seconds") >= 0;
        try
        {
            var remaining = new List<string>();
            bool export = false, disk = false, prepare = false;
            string file = null;
            for (int i = 0; i < args.Length; ++i)
            {
                switch (args[i])
                {
                    case "--prepare-only": prepare = true; break;
                    case "--export-firmware": export = true; break;
                    case "--create-disk": disk = true; break;
                    case "--import":
                        if (++i >= args.Length) throw new ArgumentException("缺少固件文件路径。");
                        file = Path.GetFullPath(args[i]);
                        break;
                    default:
                        if (args.Length == 1 && File.Exists(args[i]))
                            file = Path.GetFullPath(args[i]);
                        else
                            remaining.Add(args[i]);
                        break;
                }
            }
            var options = LaunchOptions.Parse(remaining.ToArray());
            Directory.CreateDirectory(Firmware);
            string message;
            int code = Setup(file, false, export, out message);
            if (code != 0 && !batch && !export)
            {
                using (var welcome = new FirmwareForm(message, file))
                {
                    if (welcome.ShowDialog() != DialogResult.OK) return code;
                    message = welcome.Result;
                    code = 0;
                }
            }
            if (code != 0)
            {
                Report(message, batch);
                return code;
            }
            if (File.Exists(ErrorFile))
                File.Delete(ErrorFile);
            if (prepare || disk || export)
            {
                if (!batch)
                    MessageBox.Show(message, "Classic 7", MessageBoxButtons.OK, MessageBoxIcon.Information);
                return 0;
            }
            using (var form = new ClassicForm(Root, options))
            {
                if (options.Render) form.RenderRegression();
                else Application.Run(form);
            }
            return 0;
        }
        catch (Exception error)
        {
            Report(error.Message, batch);
            return 1;
        }
    }

    static void Report(string message, bool batch)
    {
        try { File.WriteAllText(ErrorFile, message, Encoding.UTF8); }
        catch (IOException) { }
        catch (UnauthorizedAccessException) { }
        if (!batch)
            MessageBox.Show(message, "Classic 7", MessageBoxButtons.OK, MessageBoxIcon.Warning);
    }
}
