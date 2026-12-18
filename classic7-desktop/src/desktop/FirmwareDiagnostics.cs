using System;
using System.Collections.Generic;
using System.IO;
using System.Text.RegularExpressions;

sealed partial class Engine
{
    uint[] ReadWords(uint address, int count)
    {
        if (
            count < 1
            || count > 8
            || (address & 3) != 0
            || address < 0x08000000
            || address > 0x10000000 - count * 4
        )
            throw new IOException("bounded RAM read");
        string raw = Convert.ToString(
            qmp.Call(
                "human-monitor-command",
                new Dictionary<string, object>
                {
                    { "command-line", "xp /" + count + "wx 0x" + address.ToString("x") },
                }
            )
        );
        var words = new List<uint>();
        foreach (string line in raw.Split('\n'))
        {
            int colon = line.IndexOf(':');
            if (colon >= 0)
                foreach (
                    System.Text.RegularExpressions.Match m in System.Text.RegularExpressions.Regex.Matches(
                        line.Substring(colon + 1),
                        "0x([0-9a-fA-F]{8})\\b"
                    )
                )
                    words.Add(Convert.ToUInt32(m.Groups[1].Value, 16));
        }
        if (words.Count != count)
            throw new IOException("RAM read response shape: " + raw);
        return words.ToArray();
    }

    public void SampleState(int label)
    {
        lock (controlGate)
        {
            if (!Ready)
                return;
            var task = ReadWords(0x08a6e76c, 8);
            var getter = ReadWords(0x0814e230, 3);
            if (getter[0] != 0xe59f0018 || getter[1] != 0xe92d4010 || getter[2] != 0xe5900004)
                throw new IOException("UI getter runtime code mismatch");
            uint globalBase = ReadWords(0x0814e250, 1)[0];
            var global = ReadWords(globalBase, 2);
            uint pointer = global[1];
            var objectHead =
                (pointer >= 0x08000000 && pointer < 0x0ffffff0 && (pointer & 3) == 0)
                    ? ReadWords(pointer, 4)
                    : null;
            uint[] ui = null,
                usb = null;
            if (pointer >= 0x08000000 && pointer < 0x0fffff40 && (pointer & 3) == 0)
                ui = ReadWords(pointer + 0xb0, 4);
            if (
                task[0] == 0x089865f8
                && task[6] >= 0x08000000
                && task[6] < 0x0fffff30
                && (task[6] & 3) == 0
            )
                usb = ReadWords(task[6] + 0xb0, 8);
            Log(
                "readonly_firmware_state",
                new
                {
                    at = label,
                    task_words = task,
                    task_vtable_match = task[0] == 0x089865f8,
                    task_state = (task[1] >> 16) & 255,
                    ui_getter = getter,
                    ui_global_base = globalBase,
                    ui_global = global,
                    ui_object_head = objectHead,
                    ui_b0_words = ui,
                    usb_b0_words = usb,
                }
            );
        }
    }
}
