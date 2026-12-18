using System;
using System.Drawing;
using System.Drawing.Imaging;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

// The RFB worker owns its current image. Only complete updates cross the
// mailbox. No GDI+ object is shared between the worker, painter or PNG writer.
sealed partial class Engine
{
    const int Width = 320,
        Height = 240,
        RowBytes = Width * 4,
        ImageBytes = RowBytes * Height;
    readonly object imageGate = new object();
    readonly byte[] published = new byte[ImageBytes];
    public long FrameSequence,
        ReceivedPixels;
    TcpClient vnc;
    Thread displayThread;

    static void Transfer(Bitmap bitmap, byte[] bytes, bool toBitmap)
    {
        if (bitmap.Width != Width || bitmap.Height != Height)
            throw new ArgumentException("LCD size");
        var area = new Rectangle(0, 0, Width, Height);
        var mode = toBitmap ? ImageLockMode.WriteOnly : ImageLockMode.ReadOnly;
        var data = bitmap.LockBits(area, mode, PixelFormat.Format32bppRgb);
        try
        {
            if (data.Stride == RowBytes)
            {
                if (toBitmap)
                    Marshal.Copy(bytes, 0, data.Scan0, ImageBytes);
                else
                    Marshal.Copy(data.Scan0, bytes, 0, ImageBytes);
            }
            else
            {
                for (int y = 0; y < Height; y++)
                {
                    var row = IntPtr.Add(data.Scan0, y * data.Stride);
                    if (toBitmap)
                        Marshal.Copy(bytes, y * RowBytes, row, RowBytes);
                    else
                        Marshal.Copy(row, bytes, y * RowBytes, RowBytes);
                }
            }
        }
        finally
        {
            bitmap.UnlockBits(data);
        }
    }

    void Publish(byte[] image)
    {
        lock (imageGate)
        {
            Buffer.BlockCopy(image, 0, published, 0, ImageBytes);
            Interlocked.Increment(ref FrameSequence);
        }
        Notify();
    }

    // Used by synthetic display fixtures.
    public void Publish(Bitmap image)
    {
        lock (imageGate)
        {
            Transfer(image, published, false);
            Interlocked.Increment(ref FrameSequence);
        }
        Notify();
    }

    public bool TryCopyFrame(ref Bitmap destination, ref long sequence)
    {
        if (!Monitor.TryEnter(imageGate))
            return false;
        try
        {
            if (FrameSequence == 0 || sequence == FrameSequence)
                return false;
            if (destination == null)
                destination = new Bitmap(Width, Height, PixelFormat.Format32bppRgb);
            Transfer(destination, published, true);
            sequence = FrameSequence;
            return true;
        }
        finally
        {
            Monitor.Exit(imageGate);
        }
    }

    public void SaveFrame(string path)
    {
        using (var copy = new Bitmap(Width, Height, PixelFormat.Format32bppRgb))
        {
            lock (imageGate)
            {
                if (FrameSequence == 0)
                    return;
                Transfer(copy, published, true);
            }
            copy.Save(path, ImageFormat.Png);
        }
    }

    void StartDisplay()
    {
        lock (lifetime)
        {
            if (closed)
                return;
            vnc = new TcpClient();
            displayThread = new Thread(ReadDisplay) { IsBackground = true, Name = "Classic7 LCD" };
            displayThread.Start();
        }
    }

    void ReadDisplay()
    {
        try
        {
            using (var client = vnc)
            {
                client.Connect(IPAddress.Loopback, vncPort);
                client.NoDelay = true;
                using (var stream = client.GetStream())
                {
                    var reader = new RfbReader(stream);
                    while (!closed)
                    {
                        long pixels = reader.Next();
                        if (pixels > 0)
                        {
                            Interlocked.Add(ref ReceivedPixels, pixels);
                            Publish(reader.Image);
                        }
                        reader.Request(true);
                    }
                }
            }
        }
        catch (Exception ex)
        {
            if (!closed)
            {
                Status = "显示连接中断：" + ex.Message;
                Log("display_error", Status);
                Notify();
            }
        }
    }

    sealed class RfbReader
    {
        readonly Stream stream;
        readonly byte[] header = new byte[24];
        readonly byte[] scratch = new byte[ImageBytes];
        readonly byte[] request =
        {
            3,
            0,
            0,
            0,
            0,
            0,
            Width >> 8,
            Width & 255,
            Height >> 8,
            Height & 255,
        };
        public readonly byte[] Image = new byte[ImageBytes];

        static int U16(byte[] b, int p)
        {
            return b[p] * 256 + b[p + 1];
        }

        static int I32(byte[] b, int p)
        {
            return (U16(b, p) << 16) | U16(b, p + 2);
        }

        void Read(byte[] buffer, int offset, int length)
        {
            while (length > 0)
            {
                int n = stream.Read(buffer, offset, length);
                if (n == 0)
                    throw new EndOfStreamException();
                offset += n;
                length -= n;
            }
        }

        void Skip(int length, int maximum)
        {
            if (length < 0 || length > maximum)
                throw new IOException("显示数据长度无效");
            while (length > 0)
            {
                int n = Math.Min(length, scratch.Length);
                Read(scratch, 0, n);
                length -= n;
            }
        }

        void Send(byte[] bytes)
        {
            stream.Write(bytes, 0, bytes.Length);
        }

        public RfbReader(Stream source)
        {
            stream = source;
            Read(header, 0, 12);
            if (!Encoding.ASCII.GetString(header, 0, 12).StartsWith("RFB "))
                throw new IOException("未知的显示协议");
            Send(Encoding.ASCII.GetBytes("RFB 003.008\n"));
            Read(header, 0, 1);
            int count = header[0];
            Read(scratch, 0, count);
            if (Array.IndexOf(scratch, (byte)1, 0, count) < 0)
                throw new IOException("本机显示认证类型不支持");
            Send(new byte[] { 1 });
            Read(header, 0, 4);
            if (I32(header, 0) != 0)
                throw new IOException("本机显示连接失败");
            Send(new byte[] { 1 });
            Read(header, 0, 24);
            if (U16(header, 0) != Width || U16(header, 2) != Height)
                throw new IOException("LCD must be 320x240");
            Skip(I32(header, 20), 65536);
            // BGRX, little endian, 8 bits per color. Request only raw rectangles.
            Send(
                new byte[] { 0, 0, 0, 0, 32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0 }
            );
            Send(new byte[] { 2, 0, 0, 1, 0, 0, 0, 0 });
            Request(false);
        }

        public void Request(bool incremental)
        {
            request[1] = (byte)(incremental ? 1 : 0);
            Send(request);
        }

        public long Next()
        {
            while (true)
            {
                Read(header, 0, 1);
                switch (header[0])
                {
                    case 0:
                        return Update();
                    case 2:
                        break; // Bell.
                    case 3:
                        Read(header, 0, 7);
                        Skip(I32(header, 3), 1024 * 1024);
                        break;
                    default:
                        throw new IOException("未知的显示消息");
                }
            }
        }

        long Update()
        {
            Read(header, 0, 3);
            int count = U16(header, 1);
            if (count > 1024)
                throw new IOException("too many rectangles");
            long pixels = 0;
            for (int j = 0; j < count; j++)
            {
                Read(header, 0, 12);
                int x = U16(header, 0),
                    y = U16(header, 2),
                    w = U16(header, 4),
                    h = U16(header, 6);
                if (I32(header, 8) != 0 || w < 1 || h < 1 || x + w > Width || y + h > Height)
                    throw new IOException("显示区域格式无效");
                int offset = y * RowBytes + x * 4;
                if (w == Width)
                {
                    Read(Image, offset, h * RowBytes);
                }
                else
                {
                    int size = w * 4;
                    Read(scratch, 0, h * size);
                    for (int row = 0; row < h; row++)
                        Buffer.BlockCopy(scratch, row * size, Image, offset + row * RowBytes, size);
                }
                pixels += (long)w * h;
            }
            return pixels;
        }
    }
}
