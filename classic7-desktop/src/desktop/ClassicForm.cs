using System;
using System.Collections.Generic;
using System.Drawing;
using System.IO;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Forms;
using Timer = System.Windows.Forms.Timer;

sealed partial class ClassicForm : Form
{
    readonly Engine engine;
    readonly string root;
    readonly LaunchOptions options;
    readonly DateTime started = DateTime.UtcNow;
    readonly HashSet<int> snapshotTimes = new HashSet<int>();
    int testStage;

    RectangleF body,
        lcd,
        wheel,
        center,
        holdSwitch,
        usbButton;
    float sx = 1;
    PointF downPoint;
    bool mouseHeld,
        dragged,
        longHeld,
        hKeyDown;
    int pressed,
        rotaryPosition;
    readonly Timer holdTimer = new Timer { Interval = 420 };
    readonly Timer pollTimer = new Timer { Interval = 600 };
    readonly Timer paintTimer = new Timer();
    readonly Queue<Action> inputs = new Queue<Action>();
    readonly AutoResetEvent inputSignal = new AutoResetEvent(false);
    readonly Thread inputThread;
    volatile bool closing;
    volatile string notice = "";
    int dirty = 1,
        paintPosted,
        lcdScale;
    long shownSequence,
        paintCount,
        presentCount,
        metricReceived,
        metricPresented;
    DateTime metricTime = DateTime.UtcNow;
    Bitmap chrome,
        uiFrame;
    ChromeState paintedChrome;

    public ClassicForm(string path, LaunchOptions settings)
    {
        root = path;
        options = settings;
#if CLASSIC7_PORTABLE
        Text = "iPod Classic 7 · R146 Portable";
#else
        Text = "iPod Classic 7 · R146";
#endif
        AutoScaleMode = AutoScaleMode.None;
        ClientSize = new Size(528, 820);
        MinimumSize = new Size(538, 859);
        BackColor = Color.FromArgb(245, 245, 243);
        SetStyle(
            ControlStyles.AllPaintingInWmPaint
                | ControlStyles.OptimizedDoubleBuffer
                | ControlStyles.UserPaint,
            true
        );
        Icon = SystemIcons.Application;
        KeyPreview = true;
        StartPosition = FormStartPosition.CenterScreen;

        engine = new Engine(root)
        {
            NativeUsb =
                options.Test != Scenario.Controls || options.ConnectOnStart,
            ConnectOnStart = options.ConnectOnStart,
        };
        engine.Changed += RequestPaint;
        inputThread = new Thread(HandleInput) { IsBackground = true, Name = "Classic7 controls" };
        holdTimer.Tick += HoldTick;
        pollTimer.Tick += PollTick;
        // RFB pushes updates directly. Only a synthetic animation needs a
        // per-frame timer. The slow timer also retries a missed mailbox read.
        paintTimer.Interval = options.DisplayTest && options.RfbPort == 0 ? 15 : 250;
        paintTimer.Tick += PaintTick;
        Shown += Start;
        FormClosing += BeforeClose;
    }

    void Start(object sender, EventArgs args)
    {
        inputThread.Start();
        pollTimer.Start();
        paintTimer.Start();
        if (!options.DisplayTest)
            Task.Run(() => engine.Start());
        else if (options.RfbPort > 0)
            engine.StartRfbTest(options.RfbPort);
        else
        {
            engine.BeginDisplayTest("display-test");
            ClientSize = new Size(850, 900);
            using (var pattern = Pattern(0))
                engine.Publish(pattern);
        }
    }

    void BeforeClose(object sender, FormClosingEventArgs args)
    {
        if (saving && args.CloseReason == CloseReason.UserClosing && options.Seconds == 0)
        {
            args.Cancel = true;
            notice = "请等待设置保存完成，再关闭窗口";
            RequestPaint();
            return;
        }
        if (args.Cancel || options.Seconds == 0 || !engine.Ready)
            return;
        try
        {
            SaveView("bounded-final");
        }
        catch (Exception ex)
        {
            engine.Log("capture_error", ex.Message);
        }
    }

    protected override void Dispose(bool disposing)
    {
        if (disposing && !closing)
        {
            closing = true;
            engine.Changed -= RequestPaint;
            holdTimer.Dispose();
            pollTimer.Dispose();
            paintTimer.Dispose();
            lock (inputs)
                inputs.Clear();
            inputSignal.Set();
            engine.Dispose();
            if (!inputThread.IsAlive || inputThread.Join(1200))
                inputSignal.Dispose();
            if (chrome != null)
                chrome.Dispose();
            if (uiFrame != null)
                uiFrame.Dispose();
        }
        base.Dispose(disposing);
    }

    void HandleInput()
    {
        while (!closing)
        {
            inputSignal.WaitOne();
            while (!closing)
            {
                Action action;
                lock (inputs)
                {
                    if (inputs.Count == 0)
                        break;
                    action = inputs.Dequeue();
                }
                try
                {
                    action();
                }
                catch (Exception ex)
                {
                    notice = ex.Message;
                    engine.Log("input_error", ex.Message);
                    RequestPaint();
                }
            }
        }
    }

    void Queue(Action action, bool release = false)
    {
        lock (inputs)
        {
            // Drag updates can be dropped. Never lose a key release or Hold.
            if (closing || (!release && inputs.Count >= 64))
                return;
            inputs.Enqueue(action);
        }
        inputSignal.Set();
    }

    void HoldTick(object sender, EventArgs args)
    {
        holdTimer.Stop();
        if (mouseHeld && !dragged && !engine.Hold && pressed != 0)
        {
            longHeld = true;
            int heldBits = pressed;
            Queue(() =>
            {
                engine.Buttons(heldBits);
                Thread.Sleep(150);
            });
            Invalidate();
        }
    }

    void PollTick(object sender, EventArgs args)
    {
        // Poll only on an idle input queue. A slow QMP round trip or a
        // settings save must not accumulate stale polls ahead of key-up.
        if (engine.Ready && !saving)
        {
            lock (inputs)
            {
                if (!closing && inputs.Count == 0)
                {
                    inputs.Enqueue(engine.Poll);
                    inputSignal.Set();
                }
            }
        }
        if (
            options.Seconds > 0
            && (
                (DateTime.UtcNow - started).TotalSeconds > options.Seconds
                || engine.Status.StartsWith("启动失败")
            )
        )
        {
            Close();
            return;
        }
        if (options.Test != Scenario.None)
            SelfTestTick();
    }

    void PaintTick(object sender, EventArgs args)
    {
        RefreshIfNeeded();
        if (options.DisplayTest && options.RfbPort == 0)
        {
            using (var pattern = Pattern((int)(DateTime.UtcNow - started).TotalMilliseconds / 16))
                engine.Publish(pattern);
        }
        double dt = (DateTime.UtcNow - metricTime).TotalSeconds;
        if (dt >= 3)
        {
            long received = Interlocked.Read(ref engine.FrameSequence);
            engine.Log(
                "display_metrics",
                new
                {
                    seconds = dt,
                    received_fps = (received - metricReceived) / dt,
                    presented_fps = (presentCount - metricPresented) / dt,
                    received_total = received,
                    presented_total = presentCount,
                    paints = paintCount,
                    pixel_scale = lcdScale,
                    lcd_x = lcd.X,
                    lcd_y = lcd.Y,
                    lcd_w = lcd.Width,
                    lcd_h = lcd.Height,
                    client_w = ClientSize.Width,
                    client_h = ClientSize.Height,
                    dpi = DeviceDpiValue(),
                }
            );
            metricReceived = received;
            metricPresented = presentCount;
            metricTime = DateTime.UtcNow;
        }
    }

    void RefreshIfNeeded()
    {
        if (closing || WindowState == FormWindowState.Minimized)
            return;
        if (
            Interlocked.Exchange(ref dirty, 0) == 0
            && Interlocked.Read(ref engine.FrameSequence) == shownSequence
        )
            return;
        if (chrome != null && uiFrame != null && paintedChrome.Matches(this))
            Invalidate(Rectangle.Round(lcd));
        else
            Invalidate();
    }

    void RequestPaint()
    {
        Interlocked.Exchange(ref dirty, 1);
        if (closing || !IsHandleCreated || Interlocked.Exchange(ref paintPosted, 1) != 0)
            return;
        try
        {
            BeginInvoke(
                (Action)(
                    () =>
                    {
                        Interlocked.Exchange(ref paintPosted, 0);
                        RefreshIfNeeded();
                    }
                )
            );
        }
        catch (InvalidOperationException)
        {
            Interlocked.Exchange(ref paintPosted, 0);
        }
    }
}
