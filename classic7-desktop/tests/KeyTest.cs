using System;
using System.Windows.Forms;

static class TestControls
{
    static void Check(bool ok)
    {
        if (!ok)
            throw new Exception("Classic control levels");
    }

    public static void Main()
    {
        var keys = new ClassicKeys();
        int count = 0;
        foreach (
            Keys k in new[]
            {
                Keys.Enter,
                Keys.M,
                Keys.Up,
                Keys.Right,
                Keys.Left,
                Keys.Space,
                Keys.Down,
            }
        )
        {
            int value = ClassicKeys.Button(k);
            Check(value > 0 && keys.Change(k, true) == value);
            for (int i = 0; i < 200; i++)
            {
                Check(keys.Change(k, true) < 0);
                count++;
            }
            Check(keys.Change(Keys.F1, false) < 0);
            Check(keys.Change(k, false) == 0 && keys.Change(k, false) < 0);
        }
        Check(keys.Change(Keys.M, true) == 16);
        Check(keys.Change(Keys.Up, true) == -1);
        Check(keys.Change(Keys.M, false) == -1);
        Check(keys.Change(Keys.Enter, true) == 17);
        Check(keys.Change(Keys.Up, false) == 1);
        Check(keys.Clear() && !keys.Clear());
        Check(keys.Change(Keys.Enter, false) == -1);
        Check(keys.Change(Keys.H, true) == -1);
        Console.WriteLine(
            "Controls PASS {0} repeat events, chords, aliases and focus reset",
            count
        );
    }
}
