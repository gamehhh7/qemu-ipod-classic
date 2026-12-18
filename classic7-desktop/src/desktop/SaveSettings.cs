using System;
using System.Drawing;
using System.IO;
using System.Threading.Tasks;

sealed partial class Engine
{
    volatile TaskCompletionSource<bool> dock;

    void OnDockReply(string reply)
    {
        var pending = dock;
        if (pending != null && (reply == "C7_DOCK_OK" || reply == "C7_DOCK_FAILED"))
            pending.TrySetResult(reply == "C7_DOCK_OK");
    }

    public void SavePreferences()
    {
        lock (controlGate)
        {
            if (!Ready || closed || !NativeUsb || Hold || Usb)
                throw new IOException("请先进入主菜单，解锁 Hold 并断开 USB");
            StartHost();
            if (closed || hostInput == null)
                throw new IOException("无法启动设置保存服务");
            var pending = new TaskCompletionSource<bool>();
            dock = pending;
            try
            {
                qmp.Set(PmuPath, "usb-connected", true);
                if (!Convert.ToBoolean(qmp.Get(PmuPath, "usb-connected")))
                    throw new IOException("未能连接虚拟底座");
                hostInput.WriteLine("{\"cable\":true,\"save_preferences\":true}");
                if (!pending.Task.Wait(15000) || !pending.Task.Result)
                    throw new IOException("未确认偏好文件，请回到主菜单后重试");
                Log("preferences_verified", new { windows = false });
            }
            finally
            {
                dock = null;
                qmp.Set(PmuPath, "usb-connected", false);
                Usb = Convert.ToBoolean(qmp.Get(PmuPath, "usb-connected"));
                Notify();
            }
        }
    }
}

sealed partial class ClassicForm
{
    RectangleF saveButton;
    volatile bool saving;
    bool saveKeyDown;

    void SaveSettings()
    {
        if (saving || closing || mouseHeld) return;
        if (!engine.Ready || engine.Usb || engine.Hold)
        {
            notice = "请先进入主菜单，解锁 Hold 并断开 USB";
            RequestPaint();
            return;
        }
        saving = true;
        notice = "正在保存设置，请稍候…";
        RequestPaint();
        Queue(() =>
        {
            try
            {
                engine.SavePreferences();
                notice = "已确认偏好文件 · Ctrl+S 保存设置";
            }
            catch (Exception error)
            {
                notice = error.Message;
                engine.Log("settings_error", error.Message);
            }
            finally
            {
                saving = false;
                RequestPaint();
            }
        }, true);
    }
}
