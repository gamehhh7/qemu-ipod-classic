using System;
using System.Drawing;
using System.Threading;
using System.Windows.Forms;

sealed partial class ClassicForm
{
    bool InCircle(PointF p, RectangleF r)
    {
        float x = p.X - (r.X + r.Width / 2),
            y = p.Y - (r.Y + r.Height / 2);
        return x * x + y * y <= r.Width * r.Width / 4;
    }

    double Angle(PointF p)
    {
        return Math.Atan2(p.Y - wheel.Y - wheel.Height / 2, p.X - wheel.X - wheel.Width / 2);
    }

    int Position(PointF p)
    {
        double a = Angle(p) + Math.PI / 2;
        if (a < 0)
            a += Math.PI * 2;
        return ((int)Math.Round(a / (Math.PI * 2) * 96)) % 96;
    }

    int Direction(PointF p)
    {
        double a = Angle(p) * 180 / Math.PI;
        if (a >= -135 && a < -45)
            return 16;
        if (a >= -45 && a < 45)
            return 2;
        if (a >= 45 && a < 135)
            return 8;
        return 4;
    }

    protected override void OnMouseDown(MouseEventArgs e)
    {
        base.OnMouseDown(e);
        LayoutDevice();
        if (e.Button != MouseButtons.Left)
            return;
        if (saving) return;
        if (saveButton.Contains(e.Location))
        {
            SaveSettings();
            return;
        }
        if (holdSwitch.Contains(e.Location))
        {
            ToggleHold();
            return;
        }
        if (usbButton.Contains(e.Location))
        {
            Queue(() => engine.SetUsb(!engine.Usb));
            return;
        }
        if (!engine.Ready || engine.Hold || !InCircle(e.Location, wheel))
            return;
        Capture = true;
        mouseHeld = true;
        dragged = false;
        longHeld = false;
        downPoint = e.Location;
        pressed = InCircle(e.Location, center) ? 1 : Direction(e.Location);
        if (pressed == 1)
        {
            longHeld = true;
            Queue(() =>
            {
                engine.Buttons(1);
                Thread.Sleep(150);
            });
        }
        else
        {
            rotaryPosition = Position(e.Location);
            int p = rotaryPosition;
            Queue(() => engine.Touch(p));
            holdTimer.Start();
        }
    }

    protected override void OnMouseMove(MouseEventArgs e)
    {
        base.OnMouseMove(e);
        if (
            !mouseHeld
            || pressed == 1
            || longHeld
            || engine.Hold
            || !InCircle(e.Location, wheel)
            || InCircle(e.Location, center)
        )
            return;

        if (!dragged && (Math.Abs(e.X - downPoint.X) + Math.Abs(e.Y - downPoint.Y) > 7 * sx))
        {
            dragged = true;
            holdTimer.Stop();
        }
        if (dragged)
        {
            int p = Position(e.Location);
            if (p != rotaryPosition)
            {
                rotaryPosition = p;
                Queue(() => engine.Touch(p));
            }
        }
    }

    protected override void OnMouseUp(MouseEventArgs e)
    {
        base.OnMouseUp(e);
        if (!mouseHeld)
            return;
        mouseHeld = false;
        Capture = false;
        holdTimer.Stop();
        int bits = pressed;
        pressed = 0;
        bool wasHeld = longHeld,
            wasDragged = dragged;
        Queue(
            () =>
            {
                engine.Touch(-1);
                if (wasHeld)
                    engine.Buttons(0);
                else if (!wasDragged && !engine.Hold)
                {
                    engine.Buttons(bits);
                    Thread.Sleep(150);
                    engine.Buttons(0);
                }
            },
            true
        );
        Invalidate();
    }

    protected override void OnMouseWheel(MouseEventArgs e)
    {
        base.OnMouseWheel(e);
        if (saving) return;
        if (!engine.Ready || engine.Hold)
            return;
        int baseline = rotaryPosition,
            delta = e.Delta > 0 ? -6 : 6;
        rotaryPosition = (rotaryPosition + delta + 96) % 96;
        int p = rotaryPosition;
        Queue(() =>
        {
            engine.Touch(baseline);
            engine.Touch(p);
        });
    }

    readonly ClassicKeys keys = new ClassicKeys();

    void ToggleHold()
    {
        CancelPress(false);
        keys.Clear();
        Queue(() => engine.SetHold(!engine.Hold), true);
    }

    protected override void OnKeyDown(KeyEventArgs e)
    {
        base.OnKeyDown(e);
        if (e.Control && e.KeyCode == Keys.S)
        {
            e.Handled = true;
            if (!saveKeyDown) SaveSettings();
            saveKeyDown = true;
            return;
        }
        if (saving) return;
        if (!engine.Ready || closing)
            return;
        if (e.KeyCode == Keys.H)
        {
            if (!hKeyDown)
            {
                hKeyDown = true;
                ToggleHold();
            }
            e.Handled = true;
            return;
        }
        if (engine.Hold || ClassicKeys.Button(e.KeyCode) == 0)
            return;
        int bits = keys.Change(e.KeyCode, true);
        if (bits >= 0)
            Queue(() =>
            {
                if (!engine.Hold)
                {
                    engine.Buttons(bits);
                    Thread.Sleep(150);
                }
            });
        e.Handled = true;
    }

    protected override void OnKeyUp(KeyEventArgs e)
    {
        base.OnKeyUp(e);
        if (e.KeyCode == Keys.S) saveKeyDown = false;
        if (e.KeyCode == Keys.H)
        {
            hKeyDown = false;
            e.Handled = true;
            return;
        }
        int bits = keys.Change(e.KeyCode, false);
        if (bits < 0 || !engine.Ready || closing)
            return;
        Queue(
            () =>
            {
                if (!engine.Hold)
                    engine.Buttons(bits);
            },
            true
        );
        e.Handled = true;
    }

    void CancelPress(bool keyboard)
    {
        bool release = keyboard && keys.Clear();
        if (keyboard)
            hKeyDown = false;
        bool touch = mouseHeld;
        if (touch)
        {
            mouseHeld = false;
            holdTimer.Stop();
            release |= longHeld;
            pressed = 0;
            Capture = false;
            Invalidate();
        }
        if (!closing && engine.Ready && (touch || release))
        {
            Queue(
                () =>
                {
                    if (touch)
                        engine.Touch(-1);
                    if (release)
                        engine.Buttons(0);
                },
                true
            );
        }
    }

    protected override void OnDeactivate(EventArgs e)
    {
        CancelPress(true);
        base.OnDeactivate(e);
        saveKeyDown = false;
    }

    protected override void OnMouseCaptureChanged(EventArgs e)
    {
        if (mouseHeld && !Capture)
            CancelPress(false);
        base.OnMouseCaptureChanged(e);
    }
}
