using System;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Threading;
using System.Windows.Forms;

sealed partial class ClassicForm
{
    static GraphicsPath Round(RectangleF r, float radius)
    {
        var p = new GraphicsPath();
        float d = radius * 2;
        p.AddArc(r.X, r.Y, d, d, 180, 90);
        p.AddArc(r.Right - d, r.Y, d, d, 270, 90);
        p.AddArc(r.Right - d, r.Bottom - d, d, d, 0, 90);
        p.AddArc(r.X, r.Bottom - d, d, d, 90, 90);
        p.CloseFigure();
        return p;
    }

    static void FillRound(Graphics g, Brush brush, RectangleF r, float radius)
    {
        using (var p = Round(r, radius))
            g.FillPath(brush, p);
    }

    static void TextAt(Graphics g, string text, float size, Color color, RectangleF area, bool bold)
    {
        using (
            var f = new Font(
                "Segoe UI",
                size,
                bold ? FontStyle.Bold : FontStyle.Regular,
                GraphicsUnit.Pixel
            )
        )
        using (var b = new SolidBrush(color))
        using (
            var sf = new StringFormat
            {
                Alignment = StringAlignment.Center,
                LineAlignment = StringAlignment.Center,
            }
        )
            g.DrawString(text, f, b, area, sf);
    }

    float offsetY;

    void LayoutDevice()
    {
        lcdScale = Math.Max(
            1,
            (int)
                Math.Floor(
                    Math.Min(ClientSize.Width / 440.0, ClientSize.Height / 690.0) * 270.0 / 320
                )
        );
        sx = 320f * lcdScale / 270f;
        float x = (ClientSize.Width - 440 * sx) / 2;
        offsetY = Math.Max(0, (ClientSize.Height - 690 * sx) / 2);
        body = new RectangleF(x + 58 * sx, offsetY + 36 * sx, 324 * sx, 542 * sx);
        lcd = new RectangleF(
            (int)Math.Round(body.X + 27 * sx),
            (int)Math.Round(body.Y + 34 * sx),
            320 * lcdScale,
            240 * lcdScale
        );
        wheel = new RectangleF(body.X + 55 * sx, body.Y + 295 * sx, 214 * sx, 214 * sx);
        center = new RectangleF(wheel.X + 75 * sx, wheel.Y + 75 * sx, 64 * sx, 64 * sx);
        holdSwitch = new RectangleF(body.X + 44 * sx, body.Y - 5 * sx, 59 * sx, 11 * sx);
        usbButton = new RectangleF(x + 61 * sx, offsetY + 603 * sx, 186 * sx, 39 * sx);
        saveButton = new RectangleF(x + 259 * sx, offsetY + 603 * sx, 120 * sx, 39 * sx);
    }

    int DeviceDpiValue()
    {
        using (var g = CreateGraphics())
            return (int)g.DpiX;
    }

    protected override void WndProc(ref Message m)
    {
        base.WndProc(ref m);
        if (m.Msg == 0x84 && m.Result == (IntPtr)1 && WindowState == FormWindowState.Normal)
        {
            long packed = m.LParam.ToInt64();
            Point point = PointToClient(
                new Point((short)(packed & 65535), (short)((packed >> 16) & 65535))
            );
            if (point.X >= ClientSize.Width - 18 && point.Y >= ClientSize.Height - 18)
                m.Result = (IntPtr)17;
        }
    }

    protected override void OnResize(EventArgs e)
    {
        base.OnResize(e);
        Invalidate();
    }

    protected override void OnPaint(PaintEventArgs e)
    {
        base.OnPaint(e);
        LayoutDevice();
        paintCount++;
        if (chrome == null || !paintedChrome.Matches(this))
        {
            var next = new Bitmap(Math.Max(1, ClientSize.Width), Math.Max(1, ClientSize.Height));
            using (var cg = Graphics.FromImage(next))
            {
                cg.Clear(BackColor);
                paintedChrome = new ChromeState(this);
                DrawChrome(cg);
            }
            if (chrome != null)
                chrome.Dispose();
            chrome = next;
        }
        if (uiFrame == null || !lcd.Contains(e.ClipRectangle))
            e.Graphics.DrawImageUnscaled(chrome, 0, 0);
        if (
            Interlocked.Read(ref engine.FrameSequence) != shownSequence
            && engine.TryCopyFrame(ref uiFrame, ref shownSequence)
        )
            presentCount++;
        if (uiFrame != null)
        {
            var g = e.Graphics;
            var saved = g.Save();
            g.SetClip(lcd, CombineMode.Intersect);
            g.SmoothingMode = SmoothingMode.None;
            g.InterpolationMode = InterpolationMode.NearestNeighbor;
            g.PixelOffsetMode = PixelOffsetMode.Half;
            g.CompositingMode = CompositingMode.SourceCopy;
            if (lcdScale == 1)
                g.DrawImageUnscaled(uiFrame, (int)lcd.X, (int)lcd.Y);
            else
                g.DrawImage(
                    uiFrame,
                    Rectangle.Round(lcd),
                    0,
                    0,
                    uiFrame.Width,
                    uiFrame.Height,
                    GraphicsUnit.Pixel
                );
            g.Restore(saved);
        }
    }

    // Compare the actual values. Concatenating a key twice per video frame
    // allocated strings and could confuse two adjacent status fields.
    struct ChromeState
    {
        public readonly Size Size;
        public readonly bool Hold,
            Usb;
        public readonly string Notice,
            Status;

        public ChromeState(ClassicForm form)
        {
            Size = form.ClientSize;
            Hold = form.engine.Hold;
            Usb = form.engine.Usb;
            Notice = form.notice;
            Status = form.engine.Status;
        }

        public bool Matches(ClassicForm form)
        {
            return Size == form.ClientSize
                && Hold == form.engine.Hold
                && Usb == form.engine.Usb
                && Notice == form.notice
                && Status == form.engine.Status;
        }
    }

    void DrawChrome(Graphics g)
    {
        g.SmoothingMode = SmoothingMode.AntiAlias;
        ControlPaint.DrawSizeGrip(
            g,
            Color.FromArgb(190, 190, 190),
            ClientSize.Width - 16,
            ClientSize.Height - 16,
            16,
            16
        );
        TextAt(
            g,
            "iPod classic",
            19 * sx,
            Color.FromArgb(58, 61, 64),
            new RectangleF(0, offsetY + 2 * sx, ClientSize.Width, 27 * sx),
            false
        );
        DrawCase(g);
        DrawWheel(g);
        DrawSwitches(g);
    }

    void DrawCase(Graphics g)
    {
        using (var b = new SolidBrush(Color.FromArgb(3, 0, 0, 0)))
            for (int i = 9; i > 0; i--)
                FillRound(
                    g,
                    b,
                    new RectangleF(
                        body.X - i * sx,
                        body.Y + 6 * sx,
                        body.Width + 2 * i * sx,
                        body.Height + i * sx
                    ),
                    31 * sx
                );
        using (
            var metallic = new LinearGradientBrush(
                body,
                Color.FromArgb(234, 235, 235),
                Color.FromArgb(184, 186, 187),
                LinearGradientMode.Horizontal
            )
        )
            FillRound(g, metallic, body, 28 * sx);
        var face = new RectangleF(
            body.X + 4 * sx,
            body.Y + 3 * sx,
            body.Width - 8 * sx,
            body.Height - 7 * sx
        );
        using (
            var finish = new LinearGradientBrush(
                face,
                Color.FromArgb(224, 225, 225),
                Color.FromArgb(208, 209, 210),
                LinearGradientMode.Horizontal
            )
        )
            FillRound(g, finish, face, 25 * sx);
        using (var path = Round(face, 25 * sx))
        {
            var save = g.Save();
            g.SetClip(path);
            using (var light = new Pen(Color.FromArgb(9, 255, 255, 255), sx * .5f))
            using (var dark = new Pen(Color.FromArgb(4, 255, 255, 255), sx * .5f))
            {
                for (int i = 0; i < 640; i++)
                {
                    float xx = face.X + i * face.Width / 640;
                    g.DrawLine(i % 3 == 0 ? light : dark, xx, face.Y, xx, face.Bottom);
                }
            }
            g.Restore(save);
        }
        using (var path = Round(body, 28 * sx))
        using (var p = new Pen(Color.FromArgb(151, 153, 155), 1.2f * sx))
            g.DrawPath(p, path);
        using (var b = new SolidBrush(Color.FromArgb(87, 88, 88)))
            FillRound(
                g,
                b,
                new RectangleF(
                    lcd.X - 7 * sx,
                    lcd.Y - 7 * sx,
                    lcd.Width + 14 * sx,
                    lcd.Height + 14 * sx
                ),
                7 * sx
            );
        using (var b = new SolidBrush(Color.FromArgb(35, 36, 37)))
            g.FillRectangle(b, lcd);
        if (uiFrame == null)
            TextAt(g, paintedChrome.Status, 12 * sx, Color.Silver, lcd, false);
        using (var p = new Pen(Color.FromArgb(115, 115, 115), sx))
            g.DrawRectangle(p, lcd.X, lcd.Y, lcd.Width, lcd.Height);
    }

    void DrawWheel(Graphics g)
    {
        using (
            var b = new LinearGradientBrush(
                wheel,
                Color.FromArgb(248, 248, 246),
                Color.FromArgb(226, 227, 225),
                LinearGradientMode.ForwardDiagonal
            )
        )
            g.FillEllipse(b, wheel);
        using (var p = new Pen(Color.FromArgb(178, 180, 179), 1.3f * sx))
            g.DrawEllipse(p, wheel);
        using (
            var b = new LinearGradientBrush(
                center,
                Color.FromArgb(225, 226, 225),
                Color.FromArgb(249, 249, 247),
                LinearGradientMode.ForwardDiagonal
            )
        )
            g.FillEllipse(b, center);
        using (var p = new Pen(Color.FromArgb(179, 181, 180), sx))
            g.DrawEllipse(p, center);
        Color ink = Color.FromArgb(148, 150, 149);
        float cx = wheel.X + wheel.Width / 2,
            cy = wheel.Y + wheel.Height / 2;
        TextAt(
            g,
            "MENU",
            12 * sx,
            ink,
            new RectangleF(cx - 30 * sx, wheel.Y + 19 * sx, 60 * sx, 19 * sx),
            true
        );
        DrawSkip(g, cx - 78 * sx, cy, false, ink);
        DrawSkip(g, cx + 78 * sx, cy, true, ink);
        using (var b = new SolidBrush(ink))
        {
            float yy = cy + 77 * sx;
            g.FillPolygon(
                b,
                new[]
                {
                    new PointF(cx - 10 * sx, yy - 5 * sx),
                    new PointF(cx - 10 * sx, yy + 5 * sx),
                    new PointF(cx - 2 * sx, yy),
                }
            );
            g.FillRectangle(b, cx + 2 * sx, yy - 5 * sx, 2 * sx, 10 * sx);
            g.FillRectangle(b, cx + 6 * sx, yy - 5 * sx, 2 * sx, 10 * sx);
        }
    }

    void DrawSwitches(Graphics g)
    {
        using (var b = new SolidBrush(Color.FromArgb(95, 96, 95)))
            FillRound(g, b, holdSwitch, 4 * sx);
        if (paintedChrome.Hold)
            using (var b = new SolidBrush(Color.FromArgb(225, 117, 44)))
                FillRound(
                    g,
                    b,
                    new RectangleF(
                        holdSwitch.X + 3 * sx,
                        holdSwitch.Y + 2 * sx,
                        holdSwitch.Width - 6 * sx,
                        holdSwitch.Height - 4 * sx
                    ),
                    3 * sx
                );
        var tab = new RectangleF(
            holdSwitch.X + (paintedChrome.Hold ? 30 : 2) * sx,
            holdSwitch.Y + 1 * sx,
            27 * sx,
            9 * sx
        );
        using (
            var b = new LinearGradientBrush(
                tab,
                Color.WhiteSmoke,
                Color.Gray,
                LinearGradientMode.Vertical
            )
        )
            FillRound(g, b, tab, 3 * sx);
        TextAt(
            g,
            paintedChrome.Hold ? "HOLD · 已锁定" : "HOLD",
            9 * sx,
            Color.FromArgb(124, 125, 126),
            new RectangleF(body.X + 103 * sx, body.Y - 9 * sx, 89 * sx, 15 * sx),
            false
        );
        Color button = paintedChrome.Usb
            ? Color.FromArgb(54, 76, 68)
            : Color.FromArgb(229, 230, 227);
        using (var b = new SolidBrush(button))
            FillRound(g, b, usbButton, 20 * sx);
        TextAt(
            g,
            paintedChrome.Usb ? "USB 线缆已连接 · 断开" : "连接 USB 线缆",
            13 * sx,
            paintedChrome.Usb ? Color.White : Color.FromArgb(69, 72, 71),
            usbButton,
            true
        );
        using (var b = new SolidBrush(Color.FromArgb(226, 233, 240)))
            FillRound(g, b, saveButton, 20 * sx);
        TextAt(g, "保存设置", 13 * sx,
            paintedChrome.Usb || paintedChrome.Hold ? Color.Gray : Color.FromArgb(44, 73, 99),
            saveButton, true);
        string footer =
            paintedChrome.Notice.Length > 0 ? paintedChrome.Notice
            : paintedChrome.Hold ? "机身 Hold 已锁定"
            : "沿滚轮滑动 · 按压滚轮四个方向";
        TextAt(
            g,
            footer,
            10.5f * sx,
            Color.FromArgb(136, 139, 138),
            new RectangleF(12 * sx, offsetY + 657 * sx, ClientSize.Width - 24 * sx, 19 * sx),
            false
        );
    }

    void DrawSkip(Graphics g, float x, float y, bool forward, Color ink)
    {
        float sign = forward ? 1 : -1;
        using (var b = new SolidBrush(ink))
        {
            for (int n = 0; n < 2; n++)
            {
                float xx = x + (n - 1) * 7 * sx * sign;
                g.FillPolygon(
                    b,
                    new[]
                    {
                        new PointF(xx - 3 * sx * sign, y - 4 * sx),
                        new PointF(xx - 3 * sx * sign, y + 4 * sx),
                        new PointF(xx + 3 * sx * sign, y),
                    }
                );
            }
            g.FillRectangle(b, x + 7 * sx * sign - sx, y - 4 * sx, 1.5f * sx, 8 * sx);
        }
    }
}
