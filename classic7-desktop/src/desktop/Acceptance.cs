using System;
using System.Drawing;
using System.Drawing.Imaging;
using System.IO;
using System.Runtime.InteropServices;
using System.Windows.Forms;

sealed partial class ClassicForm
{
    void SaveView(string label)
    {
        string dir = Path.Combine(engine.RunDir, "captures");
        Directory.CreateDirectory(dir);
        using (var bmp = new Bitmap(ClientSize.Width, ClientSize.Height))
        {
            using (var graphics = Graphics.FromImage(bmp))
                OnPaint(new PaintEventArgs(graphics, new Rectangle(Point.Empty, ClientSize)));
            bmp.Save(Path.Combine(dir, label + "-window.png"), ImageFormat.Png);
        }
        engine.SaveFrame(Path.Combine(dir, label + "-lcd.png"));
        try
        {
            CaptureWindow.Remember(root, engine.RunDir, label);
        }
        catch (IOException ex)
        {
            engine.Log("capture_retention_error", ex.Message);
        }
        catch (UnauthorizedAccessException ex)
        {
            engine.Log("capture_retention_error", ex.Message);
        }
    }

    void SelfTestTick()
    {
        double t = (DateTime.UtcNow - started).TotalSeconds;
        if (!engine.Ready)
            return;
        if (options.StateSamples)
            foreach (int at in new[] { 20, 40, 55, 85, 125, 145, 175, 215, 280, 315 })
                if (t > at && snapshotTimes.Add(1000 + at))
                    Queue(() => engine.SampleState(at));
        if (options.Test == Scenario.ReconnectUsb)
        {
            if (t > 32 && testStage == 0)
            {
                testStage++;
                SaveView("reconnect-01-language");
                TestClick(
                    new Point(
                        (int)(center.X + center.Width / 2),
                        (int)(center.Y + center.Height / 2)
                    )
                );
            }
            else if (t > 43 && testStage == 1)
            {
                testStage++;
                Queue(() => engine.SetHold(true));
            }
            else if (t > 46 && testStage == 2)
            {
                testStage++;
                SaveView("reconnect-02-hold");
                Queue(() => engine.SetHold(false));
            }
            else if (t > 55 && testStage == 3)
            {
                testStage++;
                SaveView("reconnect-03-mainmenu");
                Queue(() => engine.SetUsb(true));
            }
            else if (t > 85 && testStage == 4)
            {
                testStage++;
                SaveView("reconnect-04-connected1");
            }
            else if (t > 110 && testStage == 5)
            {
                testStage++;
                SaveView("reconnect-05-connected1-long");
                Queue(() => engine.SetUsb(false));
            }
            else if (t > 125 && testStage == 6)
            {
                testStage++;
                SaveView("reconnect-06-disconnected");
            }
            else if (t > 135 && testStage == 7)
            {
                testStage++;
                Queue(() => engine.SetUsb(true));
            }
            else if (t > 170 && testStage == 8)
            {
                testStage++;
                SaveView("reconnect-07-connected2");
            }
            else if (t > 215 && testStage == 9)
            {
                testStage++;
                SaveView("reconnect-08-connected2-long");
            }
            else if (t > 280 && testStage == 10)
            {
                testStage++;
                SaveView("reconnect-09-connected2-final");
            }
            else if (t > 300 && testStage == 11)
            {
                testStage++;
                Queue(() => engine.SetUsb(false));
            }
            else if (t > 315 && testStage == 12)
            {
                testStage++;
                SaveView("reconnect-10-disconnected-final");
            }
            return;
        }
        if (options.Test == Scenario.EarlyUsb)
        {
            if (t > 2 && testStage == 0)
            {
                testStage++;
                Queue(() => engine.SetUsb(true));
            }
            foreach (int at in new[] { 20, 30, 45, 65, 95, 120, 145, 175, 195, 205 })
                if (t > at && snapshotTimes.Add(at))
                    SaveView("initialized-eject-early-" + at);
            return;
        }
        if (options.Test == Scenario.Initialize)
        {
            if (t > 32 && testStage == 0)
            {
                testStage++;
                SaveView("persistent-before-select");
                TestClick(
                    new Point(
                        (int)(center.X + center.Width / 2),
                        (int)(center.Y + center.Height / 2)
                    )
                );
            }
            if (t > 40 && testStage == 1)
            {
                testStage++;
                SaveSettings();
            }
            if (t > 65 && testStage == 2)
            {
                testStage++;
                SaveView("persistent-after-select");
            }
            return;
        }
        if (options.Test == Scenario.Usb || options.Test == Scenario.PostBootUsb)
        {
            foreach (int at in new[] { 175, 195, 205, 285, 315, 325 })
                if (t > at && snapshotTimes.Add(at))
                    SaveView("initialized-eject-final-" + at);
            if (t > 32 && testStage == 0)
            {
                testStage++;
                SaveView("usb-01-language");
                if (options.Test != Scenario.PostBootUsb)
                    TestClick(
                        new Point(
                            (int)(center.X + center.Width / 2),
                            (int)(center.Y + center.Height / 2)
                        )
                    );
            }
            else if (t > 48 && testStage == 1)
            {
                testStage++;
                SaveView("usb-02-mainmenu");
                TestClick(
                    new Point(
                        (int)(usbButton.X + usbButton.Width / 2),
                        (int)(usbButton.Y + usbButton.Height / 2)
                    )
                );
            }
            else if (t > 60 && testStage == 2)
            {
                testStage++;
                SaveView("usb-03-after-connect");
            }
            else if (t > 85 && testStage == 3)
            {
                testStage++;
                SaveView("usb-04-after-enumeration");
            }
            else if (t > 125 && testStage == 4)
            {
                testStage++;
                SaveView("usb-05-connected-long");
            }
            else if (t > 145 && testStage == 5)
            {
                testStage++;
                SaveView("usb-06-final");
            }
            return;
        }
        if (t > 32 && testStage == 0)
        {
            testStage++;
            SaveView("01-before-input");
            TestClick(
                new Point((int)(center.X + center.Width / 2), (int)(center.Y + center.Height / 2))
            );
        }
        else if (t > 43 && testStage == 1)
        {
            testStage++;
            SaveView("02-select");
            TestClick(
                new Point(
                    (int)(holdSwitch.X + holdSwitch.Width / 2),
                    (int)(holdSwitch.Y + holdSwitch.Height / 2)
                )
            );
        }
        else if (t > 49 && testStage == 2)
        {
            testStage++;
            SaveView("03-hold");
            Queue(() =>
            {
                bool refused = false;
                try
                {
                    try
                    {
                        engine.Buttons(16);
                    }
                    catch (IOException ex)
                    {
                        if (!ex.Message.Contains("Physical HOLD is on"))
                            throw;
                        refused = true;
                    }
                    engine.Log("hold_test", new { refused });
                    if (!refused)
                    {
                        engine.Buttons(0);
                        throw new IOException("Hold 未拦截按键");
                    }
                }
                finally
                {
                    engine.SetHold(false);
                }
            });
        }
        else if (t > 55 && testStage == 3)
        {
            testStage++;
            SaveView("04-unlock");
            TestClick(
                new Point(
                    (int)(usbButton.X + usbButton.Width / 2),
                    (int)(usbButton.Y + usbButton.Height / 2)
                )
            );
        }
        else if (t > 62 && testStage == 4)
        {
            testStage++;
            SaveView("05-usb-connected");
            TestClick(
                new Point(
                    (int)(usbButton.X + usbButton.Width / 2),
                    (int)(usbButton.Y + usbButton.Height / 2)
                )
            );
        }
        else if (t > 68 && testStage == 5)
        {
            testStage++;
            SaveView("06-usb-disconnected");
            int cx = (int)(wheel.X + wheel.Width / 2),
                cy = (int)(wheel.Y + wheel.Height / 2),
                rr = (int)(wheel.Width * .36f);
            OnMouseDown(new MouseEventArgs(MouseButtons.Left, 1, cx, cy - rr, 0));
            OnMouseMove(new MouseEventArgs(MouseButtons.Left, 1, cx + rr, cy, 0));
            OnMouseUp(new MouseEventArgs(MouseButtons.Left, 1, cx + rr, cy, 0));
        }
        else if (t > 75 && testStage == 6)
        {
            testStage++;
            SaveView("07-wheel");
        }
    }

    void TestClick(Point p)
    {
        OnMouseDown(new MouseEventArgs(MouseButtons.Left, 1, p.X, p.Y, 0));
        OnMouseUp(new MouseEventArgs(MouseButtons.Left, 1, p.X, p.Y, 0));
    }

    static Bitmap Pattern(int index)
    {
        var bmp = new Bitmap(320, 240, PixelFormat.Format32bppRgb);
        byte[] bytes = new byte[320 * 240 * 4];
        for (int y = 0; y < 240; y++)
        for (int x = 0; x < 320; x++)
        {
            int p = (y * 320 + x) * 4;
            bytes[p] = (byte)(x ^ y);
            bytes[p + 1] = (byte)y;
            bytes[p + 2] = (byte)(x + index);
        }
        var data = bmp.LockBits(
            new Rectangle(0, 0, 320, 240),
            ImageLockMode.WriteOnly,
            PixelFormat.Format32bppRgb
        );
        Marshal.Copy(bytes, 0, data.Scan0, bytes.Length);
        bmp.UnlockBits(data);
        return bmp;
    }

    public void RenderRegression()
    {
        Directory.CreateDirectory(Path.Combine(root, "display-test"));
        using (var pattern = Pattern(0))
        {
            engine.Publish(pattern);
            foreach (
                var size in new[]
                {
                    new Size(528, 820),
                    new Size(740, 920),
                    new Size(1056, 1640),
                    new Size(600, 900),
                }
            )
            {
                ClientSize = size;
                LayoutDevice();
                using (var view = new Bitmap(size.Width, size.Height))
                {
                    using (var graphics = Graphics.FromImage(view))
                        OnPaint(new PaintEventArgs(graphics, new Rectangle(Point.Empty, size)));
                    int mismatch = 0;
                    for (int y = 0; y < 240; y++)
                    for (int x = 0; x < 320; x++)
                    for (int dy = 0; dy < lcdScale; dy++)
                    for (int dx = 0; dx < lcdScale; dx++)
                        if (
                            view.GetPixel(
                                    (int)lcd.X + x * lcdScale + dx,
                                    (int)lcd.Y + y * lcdScale + dy
                                )
                                .ToArgb() != pattern.GetPixel(x, y).ToArgb()
                        )
                            mismatch++;
                    view.Save(
                        Path.Combine(
                            root,
                            "display-test",
                            "mapping-" + size.Width + "x" + size.Height + ".png"
                        )
                    );
                    if (mismatch != 0)
                        throw new Exception("Pixel mapping mismatch: " + mismatch);
                }
            }
        }
        File.WriteAllText(
            Path.Combine(root, "display-test", "pixel-mapping.txt"),
            "4 sizes, 320x240 source, every pixel and integer replica matched "
                + "exactly; SYNTHETIC DISPLAY ONLY"
        );
    }
}
