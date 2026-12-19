using System;
using System.Drawing;
using System.IO;
using System.Threading.Tasks;

// The same host process handles successive requests. A reply can outlive
// the 15-second wait, so it is only valid for the attempt that sent it.
sealed class DockRequest
{
    internal readonly string Id = Guid.NewGuid().ToString("N");
    readonly TaskCompletionSource<bool> result = new TaskCompletionSource<bool>();

    internal string Command()
    {
        return "{\"cable\":true,\"save_preferences\":true,\"dock_id\":\"" + Id + "\"}";
    }

    internal void Reply(string line)
    {
        if (line == "C7_DOCK_OK " + Id)
            result.TrySetResult(true);
        else if (line == "C7_DOCK_FAILED " + Id)
            result.TrySetResult(false);
    }

    internal void Stop()
    {
        result.TrySetResult(false);
    }

    internal bool Wait(int timeout)
    {
        return result.Task.Wait(timeout) && result.Task.Result;
    }
}

sealed partial class Engine
{
    volatile DockRequest dock;

    void OnDockReply(string reply)
    {
        var pending = dock;
        if (pending != null)
            pending.Reply(reply);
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
            var pending = new DockRequest();
            dock = pending;
            try
            {
                if (closed)
                    throw new IOException("模拟器已关闭");
                qmp.Set(PmuPath, "usb-connected", true);
                if (!Convert.ToBoolean(qmp.Get(PmuPath, "usb-connected")))
                    throw new IOException("未能连接虚拟底座");
                hostInput.WriteLine(pending.Command());
                if (!pending.Wait(15000))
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
        if (saving || closing)
            return;
        if (mouseHeld || keys.Active)
        {
            notice = "请先松开滚轮和按键，再保存设置";
            RequestPaint();
            return;
        }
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
