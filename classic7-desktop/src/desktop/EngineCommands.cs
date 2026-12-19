using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Web.Script.Serialization;

sealed partial class Engine
{
    readonly JavaScriptSerializer json = new JavaScriptSerializer();
    readonly object logGate = new object();
    string runtime,
        seed,
        payload,
        dlls,
        bios;
#if CLASSIC7_PORTABLE
    static string Python { get { return PortableProgram.Python; } }
#else
    static readonly string Python =
        Environment.GetEnvironmentVariable("CLASSIC7_PYTHON")
        ?? Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
            "Programs",
            "Python",
            "Python311",
            "python.exe"
        );

#endif

    string Configured(Dictionary<string, string> config, string key)
    {
        string value = Environment.GetEnvironmentVariable("CLASSIC7_" + key.ToUpperInvariant());
        if (string.IsNullOrEmpty(value))
            config.TryGetValue(key, out value);
        if (string.IsNullOrEmpty(value) || !Path.IsPathRooted(value))
            throw new IOException("请在 paths.local.json 中填写绝对路径 " + key);
        return Path.GetFullPath(value);
    }

    void ReadPaths()
    {
#if CLASSIC7_PORTABLE
        runtime = Path.Combine(root, "runtime");
        seed = Path.Combine(root, "userdata", "system", "seed.img");
        payload = Path.Combine(root, "userdata", "system", "osos.payload.bin");
        dlls = Path.Combine(root, "engine");
        bios = Path.Combine(runtime, "pc-bios");
#else
        var path = Path.Combine(root, "paths.local.json");
        var config = File.Exists(path)
            ? new JavaScriptSerializer().Deserialize<Dictionary<string, string>>(
                File.ReadAllText(path)
            )
            : new Dictionary<string, string>();
        runtime = Configured(config, "runtime");
        seed = Configured(config, "seed");
        payload = Configured(config, "payload");
        dlls = Path.Combine(Configured(config, "mingw"), "bin");
        bios = Path.Combine(Configured(config, "qemu_source"), "pc-bios");
#endif
        foreach (string dir in new[] { runtime, dlls, bios })
            if (!Directory.Exists(dir))
                throw new DirectoryNotFoundException(dir);
        foreach (
            string file in new[]
            {
                Python,
                seed,
                payload,
                Path.Combine(root, "engine", "qemu-system-arm-classic7.exe"),
            }
        )
            if (!File.Exists(file))
                throw new FileNotFoundException("缺少模拟器运行文件 " + file, file);
    }

    public void Log(string kind, object data)
    {
        lock (logGate)
        {
            if (events != null)
                events.Write(
                    json.Serialize(
                        new
                        {
                            utc = DateTime.UtcNow.ToString("o"),
                            kind = kind,
                            data = data,
                        }
                    )
                );
        }
    }

    static string Quote(string value)
    {
        if (value.Contains("\""))
            throw new ArgumentException("Invalid file name");
        return "\"" + value + "\"";
    }

    ProcessStartInfo StorageCommand()
    {
#if CLASSIC7_PORTABLE
        string script = Path.Combine(root, "storage", "ata.py");
        string profile = "";
#else
        string script = Path.Combine(root, "storage", "backend_persistent.py");
        string profile = " --firmware-profile stock15";
#endif
        var backendInfo = Info(
            Python,
            "-X utf8 -u -B "
                + Quote(script)
                + " --tcp 127.0.0.1:"
                + ipcPort
                + " --image "
                + Quote(seed)
                + profile
        );
        var env = backendInfo.EnvironmentVariables;
        env["HIGH_LBA_IPC_LOG"] = Path.Combine(RunDir, "guest-ipc.jsonl");
        string data = Path.Combine(root, "userdata");
        string config = Path.Combine(data, "windows-disk.json");
#if CLASSIC7_PORTABLE
        string overlay = null;
        if (!File.Exists(config))
            throw new IOException("缺少便携版磁盘配置，已停止以保护现有曲库。");
#else
        string overlay = Environment.GetEnvironmentVariable("CLASSIC7_OVERLAY");
#endif
        if (File.Exists(config))
        {
            var media = new JavaScriptSerializer().Deserialize<Dictionary<string, object>>(
                File.ReadAllText(config)
            );
            string name = Convert.ToString(media["overlay_file"]);
            if (
                string.IsNullOrEmpty(name)
                || Path.GetFileName(name) != name
                || !name.EndsWith(".sqlite3", StringComparison.OrdinalIgnoreCase)
            )
                throw new IOException("虚拟磁盘文件名无效");
            env["CLASSIC7_VIRTUAL_DISK_JSON"] = config;
            overlay = overlay ?? Path.Combine(data, name);
        }
        else if (File.Exists(Path.Combine(data, "windows-8g.sqlite3")))
        {
            throw new IOException("缺少 windows-disk.json，已停止以保护现有曲库");
        }
        env["CLASSIC7_OVERLAY"] = overlay ?? Path.Combine(data, "disk.sqlite3");
        env["CLASSIC7_RUNTIME"] = runtime;
        return backendInfo;
    }

    string Machine()
    {
        string machine = "iPod-Classic";
        string identityPath = Path.Combine(root, "userdata", "device-identity.json");
        if (File.Exists(identityPath))
        {
            var identity = new JavaScriptSerializer().Deserialize<Dictionary<string, object>>(
                File.ReadAllText(identityPath)
            );
            string serial = Convert.ToString(identity["serial"]),
                model = Convert.ToString(identity["model"]);
            if (
                !System.Text.RegularExpressions.Regex.IsMatch(serial, "^[A-Z0-9]{11,12}$")
                || !System.Text.RegularExpressions.Regex.IsMatch(model, "^[A-Z0-9]{5,15}$")
            )
                throw new IOException("虚拟设备身份格式无效");
            machine += ",serial-number=" + serial + ",model-number=" + model;
            if (identity.ContainsKey("firewire_guid"))
            {
                string guid = Convert.ToString(identity["firewire_guid"]);
                if (!System.Text.RegularExpressions.Regex.IsMatch(guid, "^[0-9A-F]{16}$"))
                    throw new IOException("虚拟GUID格式无效");
                machine += ",firewire-guid=" + guid;
            }
        }

        return machine;
    }

    ProcessStartInfo GuestCommand()
    {
        string exe = Path.Combine(root, "engine", "qemu-system-arm-classic7.exe");
        string machine = Machine();
        // Peripheral deadlines must track emulated CPU progress. With host-time
        // clocking, I2C can finish the next byte before the previous ISR tail
        // clears/resumes it, replaying IICDS and corrupting PMU measurements.
        // Keep the unpaced clock available only as an explicit diagnostic mode.
        string icountShift = Environment.GetEnvironmentVariable("CLASSIC7_ICOUNT_SHIFT") ?? "auto";
        if (icountShift != "3" && icountShift != "auto")
            throw new IOException("Invalid instruction clock mode");
        string timing = deterministic
            ? " -icount shift=" + icountShift + ",align=off,sleep=on"
            : "";
        // QEMU opens these arguments through a narrow Windows CRT path.
        // ProcessStartInfo sets the working directory via Unicode Win32 APIs.
#if CLASSIC7_PORTABLE
        const string biosArgument = "pc-bios";
        const string payloadArgument = "../userdata/system/osos.payload.bin";
#else
        string biosArgument = bios, payloadArgument = payload;
#endif
        string args =
            "-L "
            + Quote(biosArgument)
            + " -M "
            + machine
            + " -kernel "
            + Quote(payloadArgument)
            +
            // This Windows build commits the entire TCG buffer at startup.
            // Keep room above the observed boot, playback and USB code footprint.
            " -accel tcg,thread=single,tb-size=128"
            + timing
            + (
                " -display none -serial null -monitor none -audio "
                + "dsound,id=classic7,out.frequency=44100,out.buffer-length=200000,out."
                + "channels=2,out.format=s16 -qmp tcp:127.0.0.1:"
            )
            + qmpPort
            + ",server=on,wait=off -vnc 127.0.0.1:"
            + (vncPort - 5900)
            + (
                " -global pcf50635.usb-connected=off -global "
                + "s5l8702-usb-device-core.experimental-link-v0=on"
            );
        string debugPortText = Environment.GetEnvironmentVariable("CLASSIC7_GDB_PORT");
        int debugPort;
        if (!String.IsNullOrEmpty(debugPortText))
        {
            if (
                !Int32.TryParse(debugPortText, out debugPort)
                || debugPort < 1024
                || debugPort > 65535
            )
                throw new IOException("Invalid local debugger port");
            args += " -gdb tcp:127.0.0.1:" + debugPort;
        }
        Log(
            "execution_mode",
            new
            {
                tcg = "normal dynamic translation",
                clock = deterministic ? "instruction-count" : "standard virtual clock",
                diagnostics = diagnostics,
            }
        );
        var qi = Info(exe, args);
        qi.EnvironmentVariables["CLASSIC7_AUDIO_SYNC"] = "1";
        qi.EnvironmentVariables["CLASSIC7_PIEZO"] = "1";
        qi.EnvironmentVariables["CLASSIC7_ALARM_204"] =
            Environment.GetEnvironmentVariable("CLASSIC7_RAW_RTC") == "1" ? "0" : "1";
        qi.EnvironmentVariables["CLASSIC7_RTC_BACKUP"] = ReadRtcBackup();
        qi.EnvironmentVariables["FC1307_BACKEND"] = "1";
        qi.EnvironmentVariables["FC1307_IPC_ADDR"] = "127.0.0.1:" + ipcPort;
        if (diagnostics)
            qi.EnvironmentVariables["FC1307TRACE"] = "1";
        qi.EnvironmentVariables["IPOD_USB_CORE"] = "1";
        qi.EnvironmentVariables["IPOD_PMU_EXTON2"] = "1";
        if (diagnostics)
        {
            qi.EnvironmentVariables["PMUTRACE"] = "1";
            qi.EnvironmentVariables["WHEELTRACE"] = "1";
            qi.EnvironmentVariables["IPOD_USB_EP0_CAUSE"] = "1";
            qi.EnvironmentVariables["IPOD_USB_RX_JOURNAL"] = "1";
            qi.EnvironmentVariables["IPOD_I2C_JOURNAL"] = "1";
        }
        if (!diagnostics)
            qi.EnvironmentVariables.Remove("CLASSIC7_DIAGNOSTICS");
        qi.EnvironmentVariables["IPOD_FULL_TB_OBSERVER"] = "0";
        if (NativeUsb)
        {
            qi.EnvironmentVariables["IPOD_USB_DESKTOP_SERVICE"] = "1";
            qi.EnvironmentVariables["IPOD_USB_NATIVE_HOST"] = "1";
            qi.EnvironmentVariables["IPOD_USB_NATIVE_PORT"] = nativePort.ToString();
            qi.EnvironmentVariables["IPOD_USB_NATIVE_LIFETIME_MS"] = "350000";
            if (diagnostics)
            {
                qi.EnvironmentVariables["IPOD_USB_MMIO_OBSERVER"] = "1";
                qi.EnvironmentVariables["USBTRACE"] = "1";
                qi.EnvironmentVariables["PMUUSBTRACE"] = "1";
            }
        }

        return qi;
    }

    ProcessStartInfo Info(string exe, string args)
    {
        var i = new ProcessStartInfo(exe, args);
        i.UseShellExecute = false;
        i.CreateNoWindow = true;
        i.RedirectStandardError = true;
        i.RedirectStandardOutput = true;
        i.StandardOutputEncoding = i.StandardErrorEncoding = System.Text.Encoding.UTF8;
        i.WorkingDirectory = runtime;
        var remove = new List<string>();
        foreach (string key in i.EnvironmentVariables.Keys)
            if (
                key.StartsWith("HLE_", StringComparison.OrdinalIgnoreCase)
                || key.StartsWith("SM1", StringComparison.OrdinalIgnoreCase)
                || key.StartsWith("IPOD_USB_", StringComparison.OrdinalIgnoreCase)
                || key.StartsWith("IPOD_PCDUMP", StringComparison.OrdinalIgnoreCase)
                || key == "SHA1_ZERO"
                || key == "SHA1_OFF"
                || key == "PMUCHARGER"
            )
                remove.Add(key);
        foreach (string key in remove)
            i.EnvironmentVariables.Remove(key);
        foreach (
            string key in new[]
            {
                "USBTRACE",
                "PMUUSBTRACE",
                "PMUTRACE",
                "WHEELTRACE",
                "FC1307TRACE",
            }
        )
            i.EnvironmentVariables.Remove(key);
        i.EnvironmentVariables["PATH"] = dlls + ";" + i.EnvironmentVariables["PATH"];
        i.EnvironmentVariables["PYTHONIOENCODING"] = "utf-8";
        i.EnvironmentVariables["TMP"] = i.EnvironmentVariables["TEMP"] = Path.Combine(
            RunDir,
            "tmp"
        );
        i.EnvironmentVariables["DISP_ALPHA"] = "1";
        i.EnvironmentVariables["SM1ENGINE"] = "1";
        i.EnvironmentVariables["AUDIOPACE"] = "1";
        i.EnvironmentVariables["AUDIOLIVE"] = "1";
        if (diagnostics)
            i.EnvironmentVariables["SM1FLOWTRACE"] = "1";
        return i;
    }
}
