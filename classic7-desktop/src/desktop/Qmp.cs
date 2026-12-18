using System;
using System.Collections.Generic;
using System.IO;
using System.Net.Sockets;
using System.Text;
using System.Web.Script.Serialization;

sealed class Qmp : IDisposable
{
    readonly TcpClient client;
    readonly StreamReader reader;
    readonly StreamWriter writer;
    readonly object gate = new object();
    long requestSequence;
    readonly JavaScriptSerializer json = new JavaScriptSerializer();

    public Qmp(int port)
    {
        client = new TcpClient();
        try
        {
            client.NoDelay = true;
            client.SendTimeout = 5000;
            client.Connect("127.0.0.1", port);
            client.ReceiveTimeout = 5000;
            reader = new StreamReader(client.GetStream(), Encoding.UTF8);
            writer = new StreamWriter(client.GetStream(), new UTF8Encoding(false));
            writer.AutoFlush = true;
            if (reader.ReadLine() == null)
                throw new IOException("QMP greeting missing");
            Call("qmp_capabilities", null);
        }
        catch
        {
            client.Close();
            throw;
        }
    }

    public object Call(string command, object args)
    {
        lock (gate)
        {
            long requestId = ++requestSequence;
            var req = new Dictionary<string, object>();
            req["execute"] = command;
            req["id"] = requestId;
            if (args != null)
                req["arguments"] = args;
            writer.WriteLine(json.Serialize(req));
            for (int n = 0; n < 200; n++)
            {
                string line = reader.ReadLine();
                if (line == null)
                    throw new IOException("模拟器控制连接已关闭");
                var value = json.Deserialize<Dictionary<string, object>>(line);
                // A timed-out request can leave its response in the stream. Match
                // IDs before interpreting either success or error; events have no ID.
                if (
                    !value.ContainsKey("id")
                    || Convert.ToString(value["id"]) != requestId.ToString()
                )
                    continue;
                if (value.ContainsKey("error"))
                    throw new IOException(json.Serialize(value["error"]));
                if (value.ContainsKey("return"))
                    return value["return"];
            }
            throw new IOException("控制响应超时");
        }
    }

    public string Find(string type, string path, int depth)
    {
        if (depth <= 0)
            return null;
        object value = Call("qom-list", new { path = path });
        var children = value as System.Collections.IEnumerable;
        if (children == null)
            return null;
        foreach (var obj in children)
        {
            var row = obj as Dictionary<string, object>;
            if (row == null)
                continue;
            string t = Convert.ToString(row["type"]),
                name = Convert.ToString(row["name"]);
            if (t == "child<" + type + ">")
                return path + "/" + name;
        }
        foreach (var obj in children)
        {
            var row = obj as Dictionary<string, object>;
            if (row == null)
                continue;
            if (Convert.ToString(row["type"]).StartsWith("child<"))
            {
                string found = Find(type, path + "/" + row["name"], depth - 1);
                if (found != null)
                    return found;
            }
        }
        return null;
    }

    public object Get(string path, string property)
    {
        return Call("qom-get", new { path = path, property = property });
    }

    public void Set(string path, string property, object value)
    {
        Call(
            "qom-set",
            new
            {
                path = path,
                property = property,
                value = value,
            }
        );
    }

    public void Dispose()
    {
        client.Close();
    }
}
