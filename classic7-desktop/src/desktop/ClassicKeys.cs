using System;
using System.Collections.Generic;
using System.Windows.Forms;

// A hardware press is a change of level. Windows repeats KeyDown while a
// key is held. Repeating a 150 ms press on every notification can bury the
// actual release or Hold switch behind seconds of queued button events.
sealed class ClassicKeys
{
    readonly HashSet<Keys> down = new HashSet<Keys>();
    int levels;

    public bool Active
    {
        get { return levels != 0; }
    }

    public static int Button(Keys code)
    {
        switch (code)
        {
            case Keys.Enter:
                return 1;
            case Keys.Right:
                return 2;
            case Keys.Left:
                return 4;
            case Keys.Space:
            case Keys.Down:
                return 8;
            case Keys.M:
            case Keys.Up:
                return 16;
            default:
                return 0;
        }
    }

    public int Change(Keys code, bool pressed)
    {
        if (Button(code) == 0 || !(pressed ? down.Add(code) : down.Remove(code)))
            return -1;
        int next = 0;
        foreach (Keys key in down)
            next |= Button(key);
        if (next == levels)
            return -1;
        levels = next;
        return levels;
    }

    public bool Clear()
    {
        down.Clear();
        bool active = levels != 0;
        levels = 0;
        return active;
    }
}
