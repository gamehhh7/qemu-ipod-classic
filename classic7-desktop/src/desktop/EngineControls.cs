using System;
using System.Diagnostics;
using System.IO;

sealed partial class Engine
{
    public void Buttons(int bits)
    {
        lock (controlGate)
        {
            if (!Ready)
                return;
            qmp.Set(WheelPath, "physical-buttons", bits.ToString());
            Log("buttons", bits);
        }
    }

    public void Touch(int position)
    {
        lock (controlGate)
        {
            if (!Ready)
                return;
            qmp.Set(WheelPath, "touch-position", position.ToString());
        }
    }

    public void SetHold(bool value)
    {
        lock (controlGate)
        {
            if (!Ready)
                return;
            if (value)
            {
                qmp.Set(WheelPath, "physical-buttons", "0");
                qmp.Set(WheelPath, "touch-position", "-1");
            }
            qmp.Set(WheelPath, "physical-hold", value);
            Hold = Convert.ToBoolean(qmp.Get(WheelPath, "physical-hold"));
            if (Hold != value)
                throw new IOException("Hold 状态回读不一致");
            Log("hold_readback", Hold);
            Notify();
        }
    }

    void StartHost()
    {
        var info = Info(
            Python,
            "-X utf8 -u -B "
                + Quote(Path.Combine(root, "host", "desktop_host.py"))
                + " "
                + Quote(RunDir)
                + " "
                + nativePort
        );
        info.RedirectStandardInput = true;
        info.EnvironmentVariables["CLASSIC7_DOCK_SEED"] = seed;
        lock (lifetime)
        {
            if (closed)
                return;
            if (Host != null && !Host.HasExited)
                return;
            if (Host != null)
            {
                Host.Dispose();
                Host = null;
                hostInput = null;
            }
            StartChild(
                ref Host,
                info,
                line =>
                {
                    Log("host_stdout", line);
                    OnDockReply(line);
                    if (line.StartsWith("USB: "))
                    {
                        Status = line.Substring(5);
                        Notify();
                    }
                },
                line => Log("host_error", line)
            );
            hostInput = Host.StandardInput;
            hostInput.AutoFlush = true;
            Log("host_started", new { pid = Host.Id, port = nativePort });
        }
    }

    public void SetUsb(bool value)
    {
        lock (controlGate)
        {
            if (!Ready)
                return;
            if (NativeUsb && value)
            {
                StartHost();
                if (closed)
                    return;
            }
            if (NativeUsb && !value && hostInput != null && !Host.HasExited)
                hostInput.WriteLine("{\"cable\":false}");
            qmp.Set(PmuPath, "usb-connected", value);
            Usb = Convert.ToBoolean(qmp.Get(PmuPath, "usb-connected"));
            if (Usb != value)
                throw new IOException("USB 状态回读不一致");
            Log("usb_readback", Usb);
            if (NativeUsb && value)
                hostInput.WriteLine("{\"cable\":true}");
            Notify();
        }
    }

    public void Poll()
    {
        lock (controlGate)
        {
            if (!Ready)
                return;
            bool hold = Convert.ToBoolean(qmp.Get(WheelPath, "physical-hold"));
            bool usb = Convert.ToBoolean(qmp.Get(PmuPath, "usb-connected"));
            if (Hold != hold || Usb != usb)
            {
                Hold = hold;
                Usb = usb;
                Notify();
            }
        }
    }
}
