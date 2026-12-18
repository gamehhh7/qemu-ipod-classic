using System;
using System.IO;
using System.Windows.Forms;

enum Scenario
{
    None,
    Controls,
    Initialize,
    Usb,
    EarlyUsb,
    PostBootUsb,
    ReconnectUsb,
}

sealed class LaunchOptions
{
    public int Seconds,
        RfbPort;
    public bool ConnectOnStart,
        StateSamples,
        DisplayTest,
        Render;
    public Scenario Test;

    static int Number(string[] args, ref int i, int maximum)
    {
        int value;
        if (++i >= args.Length || !int.TryParse(args[i], out value) || value < 1 || value > maximum)
            throw new ArgumentException("参数超出范围 " + args[i - 1]);
        return value;
    }

    public static LaunchOptions Parse(string[] args)
    {
        var options = new LaunchOptions();
        for (int i = 0; i < args.Length; i++)
        {
            switch (args[i])
            {
                case "--max-seconds":
                    options.Seconds = Number(args, ref i, int.MaxValue);
                    break;
                case "--connect-usb":
                    options.ConnectOnStart = true;
                    break;
                case "--state-samples":
                    options.StateSamples = true;
                    break;
                case "--self-test":
                    if (options.Test == Scenario.None)
                        options.Test = Scenario.Controls;
                    break;
                case "--persist-init":
                    options.Test = Scenario.Initialize;
                    break;
                case "--usb-test":
                    options.Test = Scenario.Usb;
                    break;
                case "--early-usb":
                    options.Test = Scenario.EarlyUsb;
                    break;
                case "--postboot-usb":
                    options.Test = Scenario.PostBootUsb;
                    break;
                case "--reconnect-usb":
                    options.Test = Scenario.ReconnectUsb;
                    break;
                case "--rfb-test":
                    options.RfbPort = Number(args, ref i, 65535);
                    options.DisplayTest = true;
                    break;
                case "--display-test":
                    options.DisplayTest = true;
                    break;
                case "--render-regression":
                    options.Render = options.DisplayTest = true;
                    break;
                default:
                    throw new ArgumentException("未知参数 " + args[i]);
            }
        }
        return options;
    }
}

static class Program
{
    [STAThread]
    static void Main(string[] args)
    {
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        var options = LaunchOptions.Parse(args);
        var root = Path.GetFullPath(Path.Combine(AppDomain.CurrentDomain.BaseDirectory, ".."));
        using (var form = new ClassicForm(root, options))
        {
            if (options.Render)
                form.RenderRegression();
            else
                Application.Run(form);
        }
    }
}
