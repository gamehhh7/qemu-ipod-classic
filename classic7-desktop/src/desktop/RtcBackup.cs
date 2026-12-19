using System;
using System.IO;
using System.Text;

sealed partial class Engine
{
    // The PMU retains the firmware's six timezone bytes. The calendar and
    // alarm list remain owned by the guest and its Preferences/alarms files.
    string RtcPath
    {
        get { return Path.Combine(root, "userdata", "rtc-backup.hex"); }
    }

    static bool ValidRtcBackup(string s)
    {
        if (s == null || s.Length != 12 || !s.StartsWith("56637472", StringComparison.Ordinal))
            return false;
        for (int i = 8; i < 12; i++)
            if (!Uri.IsHexDigit(s[i]))
                return false;
        return true;
    }

    string ReadRtcBackup()
    {
        var file = new FileInfo(RtcPath);
        if (!file.Exists || file.Length != 12)
            return "";
        string value = File.ReadAllText(file.FullName, Encoding.ASCII);
        return ValidRtcBackup(value) ? value : "";
    }

    void SaveRtcBackup()
    {
        if (String.IsNullOrEmpty(PmuPath) || Guest == null || Guest.HasExited)
            return;
        string value = Convert.ToString(qmp.Get(PmuPath, "rtc-backup"));
        if (!ValidRtcBackup(value) || ReadRtcBackup() == value)
            return;
        string tmp = RtcPath + "." + Guid.NewGuid().ToString("N") + ".tmp";
        try
        {
            File.WriteAllText(tmp, value, Encoding.ASCII);
            if (File.Exists(RtcPath))
                File.Replace(tmp, RtcPath, null);
            else
                File.Move(tmp, RtcPath);
        }
        finally
        {
            if (File.Exists(tmp))
                File.Delete(tmp);
        }
    }
}
