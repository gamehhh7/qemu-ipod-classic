using System;
using System.Diagnostics;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Threading;

sealed partial class Engine : IDisposable
{
    readonly string root;
    readonly object lifetime = new object();
    readonly object controlGate = new object();
    readonly bool diagnostics = Environment.GetEnvironmentVariable("CLASSIC7_DIAGNOSTICS") == "1";
    readonly bool deterministic =
        Environment.GetEnvironmentVariable("CLASSIC7_DETERMINISTIC") != "0";
    volatile bool closed,
        listening;
    public volatile bool Ready,
        Hold,
        Usb;
    public volatile string Status = "正在启动模拟器…";
    public string RunDir,
        WheelPath,
        PmuPath;
    public bool NativeUsb,
        ConnectOnStart;
    public event Action Changed;
    public Process Backend,
        Guest,
        Host;
    StreamWriter hostInput;
    RunLog events,
        backendLog,
        guestLog;
    Qmp qmp;
    int qmpPort,
        ipcPort,
        vncPort,
        nativePort;

    public Engine(string appRoot)
    {
        root = appRoot;
    }

    void Notify()
    {
        var handler = Changed;
        if (!closed && handler != null)
            handler();
    }

    static int FreePort(int port = 0)
    {
        var listener = new TcpListener(IPAddress.Loopback, port);
        try
        {
            listener.Start();
            return ((IPEndPoint)listener.LocalEndpoint).Port;
        }
        finally
        {
            listener.Stop();
        }
    }

    void SelectPorts()
    {
        qmpPort = FreePort();
        do
        {
            ipcPort = FreePort();
        } while (ipcPort == qmpPort);
        for (int port = 5901; port < 6000; port++)
        {
            if (port == qmpPort || port == ipcPort)
                continue;
            try
            {
                vncPort = FreePort(port);
                break;
            }
            catch (SocketException)
            {
                continue;
            }
        }
        if (vncPort == 0)
            throw new IOException("没有可用的本机显示端口");
        do
        {
            nativePort = FreePort();
        } while (nativePort == qmpPort || nativePort == ipcPort || nativePort == vncPort);
    }

    // Call only under lifetime. Ownership transfers before output callbacks
    // start, so an exception in either Begin*ReadLine still stops this child.
    static void StartChild(
        ref Process owner,
        ProcessStartInfo info,
        Action<string> output,
        Action<string> error
    )
    {
        var process = new Process { StartInfo = info };
        process.ErrorDataReceived += (s, e) =>
        {
            if (e.Data != null)
                error(e.Data);
        };
        process.OutputDataReceived += (s, e) =>
        {
            if (e.Data != null)
                output(e.Data);
        };
        try
        {
            if (!process.Start())
                throw new IOException("启动进程失败");
            owner = process;
        }
        catch
        {
            process.Dispose();
            throw;
        }
        process.BeginErrorReadLine();
        process.BeginOutputReadLine();
    }

    void StartBackend()
    {
        var info = StorageCommand();
        backendLog = new RunLog(Path.Combine(RunDir, "backend.log"), diagnostics ? 16 : 4);
        StartChild(ref Backend, info, RecordBackend, RecordBackend);
    }

    void RecordBackend(string line)
    {
        if (
            !diagnostics
            && line.StartsWith("R3TRACE op=", StringComparison.Ordinal)
            && (line.Contains(" out=ok ") || line.Contains(" out=awaiting_pio_write "))
        )
            return;
        backendLog.Write(line);
        if (line.Contains("IPC server (text protocol)"))
            listening = true;
    }

    void StartGuest()
    {
        var info = GuestCommand();
        guestLog = new RunLog(Path.Combine(RunDir, "qemu.log"), 16);
        StartChild(ref Guest, info, guestLog.Write, guestLog.Write);
        Log(
            "processes",
            new
            {
                backend = Backend.Id,
                qemu = Guest.Id,
                exe = info.FileName,
                qmp_port = qmpPort,
                vnc_port = vncPort,
                ipc_port = ipcPort,
            }
        );
    }

    void ConnectControls()
    {
        for (int i = 0; i < 60 && !closed; i++)
        {
            if (Guest.HasExited)
                throw new IOException("模拟器启动失败，请查看运行日志");
            try
            {
                var connection = new Qmp(qmpPort);
                lock (lifetime)
                {
                    if (closed)
                    {
                        connection.Dispose();
                        return;
                    }
                    qmp = connection;
                }
                break;
            }
            catch (SocketException)
            {
                Thread.Sleep(100);
            }
        }
        if (closed)
            return;
        if (qmp == null)
            throw new IOException("模拟器控制端口未就绪");
        WheelPath = qmp.Find("s5l8702.wheel", "/machine", 8);
        PmuPath = qmp.Find("pcf50635", "/machine", 8);
        Log("qom_paths", new { wheel = WheelPath, pmu = PmuPath });
        if (WheelPath == null || PmuPath == null)
            throw new IOException("找不到模拟器的滚轮或电源芯片");
        Hold = Convert.ToBoolean(qmp.Get(WheelPath, "physical-hold"));
        Usb = Convert.ToBoolean(qmp.Get(PmuPath, "usb-connected"));
    }

    public void Start()
    {
        try
        {
            lock (lifetime)
            {
                if (closed)
                    return;
                using (var current = Process.GetCurrentProcess())
                {
                    RunDir = Path.Combine(
                        root,
                        "runs",
                        DateTime.UtcNow.ToString("yyyyMMddTHHmmssZ") + "-" + current.Id
                    );
                }
                if (Directory.Exists(RunDir))
                    throw new IOException("运行目录已存在");
                Directory.CreateDirectory(Path.Combine(RunDir, "tmp"));
                events = new RunLog(Path.Combine(RunDir, "events.jsonl"));
            }
            ReadPaths();
            SelectPorts();
            lock (lifetime)
            {
                if (closed)
                    return;
                StartBackend();
            }
            if (!WaitForStorage(60000, true))
            {
                if (closed)
                    return;
                throw new IOException(
                    Backend.HasExited ? "存储后端启动失败，请查看 backend.log" : "存储后端未就绪"
                );
            }
            lock (lifetime)
            {
                if (closed)
                    return;
                StartGuest();
            }
            ConnectControls();
            lock (lifetime)
            {
                if (closed)
                    return;
                Ready = true;
                Status = "已启动";
                Log(
                    "ready",
                    new
                    {
                        wheel = WheelPath,
                        pmu = PmuPath,
                        hold = Hold,
                        usb = Usb,
                    }
                );
            }
            Notify();
            StartDisplay();
            if (ConnectOnStart)
                SetUsb(true);
        }
        catch (Exception ex)
        {
            if (closed)
                return;
            Status = "启动失败：" + ex.Message;
            Log("error", Status);
            Notify();
            Dispose();
        }
    }

    public void BeginDisplayTest(string folder)
    {
        Status = "SYNTHETIC DISPLAY TEST";
        RunDir = Path.Combine(root, folder);
        Directory.CreateDirectory(RunDir);
        events = new RunLog(Path.Combine(RunDir, "events.jsonl"));
    }

    public void StartRfbTest(int port)
    {
        BeginDisplayTest("rfb-display-test");
        Status = "SYNTHETIC RFB TEST";
        vncPort = port;
        StartDisplay();
    }

    void Cleanup(Action action)
    {
        try
        {
            action();
        }
        catch (Exception ex)
        {
            Log("cleanup_error", ex.Message);
        }
    }

    void StopProcess(Process process, int grace)
    {
        if (process == null)
            return;
        Cleanup(() =>
        {
            if (!process.WaitForExit(grace))
            {
                Log("forced_exit", process.Id);
                process.Kill();
                if (!process.WaitForExit(2000))
                    throw new IOException("子进程未退出");
            }
            // Also drain async stdout/stderr before closing the log writers.
            process.WaitForExit();
        });
    }

    bool WaitForStorage(int timeoutMs, bool stopOnClose)
    {
        var watch = Stopwatch.StartNew();
        while (!listening && watch.ElapsedMilliseconds < timeoutMs)
        {
            if ((stopOnClose && closed) || Backend.WaitForExit(25))
                return false;
        }
        return listening;
    }

    void ShutdownBackend()
    {
        // A close while the overlay is opening can precede the listening banner.
        // Give that owned child a chance to accept SHUTDOWN and close the WAL.
        if (
            Backend == null
            || Backend.HasExited
            || !WaitForStorage(4000, false)
            || Backend.HasExited
        )
            return;
        using (var client = new TcpClient())
        {
            client.SendTimeout = client.ReceiveTimeout = 800;
            client.Connect(IPAddress.Loopback, ipcPort);
            var request = Encoding.ASCII.GetBytes("SHUTDOWN\n");
            var stream = client.GetStream();
            stream.Write(request, 0, request.Length);
            using (var reader = new StreamReader(stream))
            {
                if (reader.ReadLine() != "BYE")
                    throw new IOException("存储服务关闭确认失败");
            }
        }
    }

    public void Dispose()
    {
        lock (lifetime)
        {
            if (closed)
                return;
            closed = true;
            Ready = false;
        }
        var pending = dock;
        if (pending != null)
            pending.Stop();
        if (vnc != null)
            Cleanup(vnc.Close);
        if (hostInput != null)
            Cleanup(hostInput.Close);
        StopProcess(Host, 7000);
        if (qmp != null)
        {
            if (Monitor.TryEnter(controlGate, 300))
            {
                try
                {
                    Cleanup(SaveRtcBackup);
                    Cleanup(() => qmp.Call("quit", null));
                }
                finally
                {
                    Monitor.Exit(controlGate);
                }
            }
            Cleanup(qmp.Dispose);
        }
        StopProcess(Guest, 1200);
        Cleanup(ShutdownBackend);
        // A last WAL checkpoint can outlive the guest by several seconds.
        StopProcess(Backend, 8000);
        if (displayThread != null)
            Cleanup(() => displayThread.Join(1000));
        Log(
            "owned_processes_stopped",
            new { qemu = Guest == null ? 0 : Guest.Id, backend = Backend == null ? 0 : Backend.Id }
        );
        foreach (var process in new[] { Host, Guest, Backend })
            if (process != null)
                process.Dispose();
        foreach (var log in new[] { backendLog, guestLog, events })
            if (log != null)
                log.Dispose();
        if (events != null)
        {
            try
            {
                RunHistory.Complete(root, RunDir);
            }
            catch (IOException ex)
            {
                Trace.WriteLine(ex.Message);
            }
            catch (UnauthorizedAccessException ex)
            {
                Trace.WriteLine(ex.Message);
            }
        }
    }
}
