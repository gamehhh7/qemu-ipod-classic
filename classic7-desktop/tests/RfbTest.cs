// Real loopback RFB handshake, raw full frames and partial rectangles.
// The peer never boots a guest or touches the user's display or disk.
using System;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Threading;

static class TestRfb
{
    const int Width = 320,
        Height = 240;

    static void Check(bool ok)
    {
        if (!ok)
            throw new Exception("RFB regression");
    }

    static byte[] Read(Stream stream, int n)
    {
        byte[] b = new byte[n];
        for (int i = 0; i < n; )
        {
            int got = stream.Read(b, i, n - i);
            if (got == 0)
                throw new EndOfStreamException();
            i += got;
        }
        return b;
    }

    static void Send(Stream stream, byte[] data)
    {
        stream.Write(data, 0, data.Length);
    }

    static void Set16(byte[] buf, int offset, int value)
    {
        buf[offset] = (byte)(value >> 8);
        buf[offset + 1] = (byte)value;
    }

    static void Hello(Stream stream)
    {
        Send(stream, Encoding.ASCII.GetBytes("RFB 003.008\n"));
        Check(Encoding.ASCII.GetString(Read(stream, 12)) == "RFB 003.008\n");
        Send(stream, new byte[] { 1, 1 });
        Check(Read(stream, 1)[0] == 1);
        Send(stream, new byte[4]);
        Check(Read(stream, 1)[0] == 1);
        byte[] init = new byte[24];
        Set16(init, 0, Width);
        Set16(init, 2, Height);
        Send(stream, init);
        Check(Read(stream, 20)[0] == 0);
        Check(Read(stream, 8)[0] == 2);
        Check(Read(stream, 10)[1] == 0);
    }

    static byte[] Packet(int x, int y, int w, int h)
    {
        byte[] data = new byte[16 + w * h * 4];
        data[3] = 1;
        Set16(data, 4, x);
        Set16(data, 6, y);
        Set16(data, 8, w);
        Set16(data, 10, h);
        return data;
    }

    static void Run(Stream stream, Engine engine, int frames)
    {
        byte[] whole = Packet(0, 0, Width, Height),
            part = Packet(7, 5, 173, 45);
        byte[] band = Packet(0, 100, Width, 3);
        byte[] cut = new byte[] { 2, 3, 0, 0, 0, 0, 0, 0, 3, 1, 2, 3 };
        Send(stream, cut);
        var timer = new Stopwatch();
        int collections = 0;
        long before = 0;
        using (var process = Process.GetCurrentProcess())
        {
            var cpu = TimeSpan.Zero;
            Bitmap current = null;
            long seq = 0;
            int basePixel = 0;
            try
            {
                for (int i = 0; i < frames + 20; i++)
                {
                    if (i == 20)
                    {
                        collections = GC.CollectionCount(2);
                        before = AppDomain.CurrentDomain.MonitoringTotalAllocatedMemorySize;
                        cpu = process.TotalProcessorTime;
                        timer.Start();
                    }
                    int kind = i % 4;
                    byte[] msg =
                        kind == 1 ? part
                        : kind == 3 ? band
                        : whole;
                    int col = kind == 1 ? 7 : 0,
                        row = kind == 1 ? 5
                        : kind == 3 ? 100
                        : 0;
                    byte b = (byte)(1 + i % 254);
                    msg[16] = b;
                    msg[17] = 15;
                    msg[18] = 99;
                    msg[msg.Length - 4] = b;
                    if (msg == whole)
                        basePixel = b;
                    if (i == 2)
                    {
                        stream.Write(msg, 0, 23);
                        stream.Write(msg, 23, msg.Length - 23);
                    }
                    else
                        Send(stream, msg);
                    var request = Read(stream, 10);
                    Check(request[0] == 3 && request[1] == 1);
                    Check(engine.TryCopyFrame(ref current, ref seq));
                    Check(
                        seq == i + 1
                            && current.GetPixel(col, row).B == b
                            && current.GetPixel(0, 0).B == basePixel
                    );
                    int x = kind == 1 ? 179 : 319;
                    int y =
                        kind == 1 ? 49
                        : kind == 3 ? 102
                        : 239;
                    Check(current.GetPixel(x, y).B == b);
                }
                timer.Stop();
                double cpuMs = (process.TotalProcessorTime - cpu).TotalMilliseconds;
                long allocated =
                    AppDomain.CurrentDomain.MonitoringTotalAllocatedMemorySize - before;
                Console.WriteLine(
                    "RFB PASS frames={0} elapsed_ms={1:F3} cpu_ms={2:F3} "
                        + "allocated_bytes={3} gen2={4}",
                    frames,
                    timer.Elapsed.TotalMilliseconds,
                    cpuMs,
                    allocated,
                    GC.CollectionCount(2) - collections
                );
                Send(stream, Packet(319, 239, 2, 2));
                Check(SpinWait.SpinUntil(() => engine.Status.Contains("显示连接中断"), 3000));
                Check(Interlocked.Read(ref engine.FrameSequence) == seq);
            }
            finally
            {
                if (current != null)
                    current.Dispose();
            }
        }
    }

    public static void Main(string[] args)
    {
        AppDomain.MonitoringIsEnabled = true;
        var listener = new TcpListener(IPAddress.Loopback, 0);
        listener.Start();
        string path = Path.Combine(Path.GetTempPath(), "rfb-" + Guid.NewGuid().ToString("N"));
        try
        {
            using (var engine = new Engine(path))
            {
                engine.StartRfbTest(((IPEndPoint)listener.LocalEndpoint).Port);
                using (var peer = listener.AcceptTcpClient())
                {
                    peer.NoDelay = true;
                    peer.SendTimeout = peer.ReceiveTimeout = 5000;
                    using (var stream = peer.GetStream())
                    {
                        Hello(stream);
                        Run(stream, engine, args.Length == 0 ? 80 : Int32.Parse(args[0]));
                    }
                }
            }
        }
        finally
        {
            listener.Stop();
        }
    }
}
