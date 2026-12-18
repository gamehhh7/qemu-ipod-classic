using System;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Threading.Tasks;
using System.Windows.Forms;

sealed class FirmwareForm : Form
{
    readonly TextBox status;
    readonly FlowLayoutPanel actions;
    string selected;
    bool working;
    internal string Result { get; private set; }

    public FirmwareForm(string reason, string file)
    {
        selected = file;
        Text = "Classic 7  ·  首次启动";
        Font = new Font("Microsoft YaHei UI", 9F);
        AutoScaleMode = AutoScaleMode.Dpi;
        AutoScaleDimensions = new SizeF(96F, 96F);
        ClientSize = new Size(628, 397);
        StartPosition = FormStartPosition.CenterScreen;
        MaximizeBox = false;
        FormBorderStyle = FormBorderStyle.FixedDialog;
        BackColor = Color.White;
        AllowDrop = true;
        LabelAt("iPod Classic 7   /   2.0.4", 22, 36, 16F, true);
        LabelAt("将自己的 .c7fw 拖到这里，或选择旧版模拟器的 paths.local.json。", 75, 24, 10F, false);
        LabelAt("分开导入时，先准备已解密的 OSOS，再下载 Apple IPSW。", 104, 24, 10F, false);
        LabelAt("首次启动会在 userdata 创建 8 GiB 虚拟盘，按需占用空间。", 133, 24, 10F, false);
        status = new TextBox
        {
            Location = new Point(27, 174), Size = new Size(574, 82),
            Multiline = true, ScrollBars = ScrollBars.Vertical, ReadOnly = true,
            BackColor = Color.FromArgb(244, 247, 252), BorderStyle = BorderStyle.None,
            ForeColor = Color.FromArgb(50, 66, 90), Text = reason, TabStop = false
        };
        Controls.Add(status);
        actions = new FlowLayoutPanel
        {
            Location = new Point(21, 270), Size = new Size(595, 110), WrapContents = true
        };
        Controls.Add(actions);
        var choose = ActionButton("选择固件…", 152, Choose);
        choose.BackColor = Color.FromArgb(26, 95, 201);
        choose.ForeColor = Color.White;
        choose.FlatStyle = FlatStyle.Flat;
        choose.FlatAppearance.BorderSize = 0;
        ActionButton("下载 Apple IPSW", 186, (s, e) => RunSetup(true));
        ActionButton("重新检查并继续", 198, (s, e) => { selected = null; RunSetup(false); });
        ActionButton("打开固件目录", 152, (s, e) => Open(PortableProgram.Firmware));
        ActionButton("查看使用指南", 186, (s, e) => Open(PortableProgram.Guide));
        var cancel = ActionButton("退出", 198, (s, e) => Close());
        CancelButton = cancel;
        AcceptButton = choose;
        DragEnter += (s, e) =>
        {
            if (!working && e.Data.GetDataPresent(DataFormats.FileDrop))
                e.Effect = DragDropEffects.Copy;
        };
        DragDrop += (s, e) =>
        {
            var files = e.Data.GetData(DataFormats.FileDrop) as string[];
            if (!working && files != null && files.Length == 1 && File.Exists(files[0]))
            {
                selected = files[0];
                RunSetup(false);
            }
            else status.Text = "请一次拖入一个固件包，或将两份文件放入 firmware 目录后重新检查。";
        };
        FormClosing += (s, e) => { if (working && e.CloseReason == CloseReason.UserClosing) e.Cancel = true; };
    }

    void LabelAt(string text, int top, int height, float size, bool bold)
    {
        Controls.Add(new Label
        {
            Location = new Point(23, top), Size = new Size(584, height), Text = text,
            ForeColor = Color.FromArgb(30, 43, 65),
            Font = new Font(Font.FontFamily, size, bold ? FontStyle.Bold : FontStyle.Regular)
        });
    }

    Button ActionButton(string text, int width, EventHandler handler)
    {
        var button = new Button
        {
            Text = text, Size = new Size(width, 38), Margin = new Padding(6, 4, 6, 7),
            UseVisualStyleBackColor = true
        };
        button.Click += handler;
        actions.Controls.Add(button);
        return button;
    }

    void Open(string path)
    {
        try { Process.Start(new ProcessStartInfo(path) { UseShellExecute = true }); }
        catch (Exception ex) { status.Text = ex.Message; }
    }

    void Choose(object sender, EventArgs e)
    {
        using (var dialog = new OpenFileDialog())
        {
            dialog.Title = "选择 .c7fw、旧版配置、OSOS 或同目录的 IPSW";
            dialog.InitialDirectory = PortableProgram.Firmware;
            dialog.Filter = "固件和旧版配置|*.c7fw;paths.local.json;*.bin;*.decrypted;*.ipsw;Firmware-35.9.0.4|所有文件|*.*";
            if (dialog.ShowDialog(this) == DialogResult.OK)
            {
                selected = dialog.FileName;
                RunSetup(false);
            }
        }
    }

    async void RunSetup(bool download)
    {
        if (working) return;
        working = true;
        actions.Enabled = false;
        UseWaitCursor = true;
        status.Text = download ? "正在从 Apple 下载并校验 IPSW，约 58 MiB…" : "正在检查固件和虚拟磁盘…";
        try
        {
            string message = "";
            int code = await Task.Run(() => PortableProgram.Setup(selected, download, false, out message));
            status.Text = message;
            if (code == 0)
            {
                Result = message;
                working = false;
                DialogResult = DialogResult.OK;
            }
        }
        catch (Exception ex) { status.Text = ex.Message; }
        finally
        {
            working = false;
            actions.Enabled = true;
            UseWaitCursor = false;
        }
    }
}
