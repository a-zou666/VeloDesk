using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Security.Cryptography;
using System.Text;
using System.Threading;
using System.Web.Script.Serialization;

// Synthetic lifecycle backend: never opens a browser or captures desktop/input/audio.
internal static class TrayBackendFixture
{
    static void Main(string[] args)
    {
        string root=AppDomain.CurrentDomain.BaseDirectory, dir=Path.Combine(root,"client");
        for(int i=0;i+1<args.Length;i++)if(args[i]=="--session-dir")dir=Path.GetFullPath(args[i+1]);
        Directory.CreateDirectory(dir);
        string key=new string('a',43), phase="sharing";
        var json=new JavaScriptSerializer();
        var listener=new TcpListener(IPAddress.Loopback,0);listener.Start();
        string origin="http://127.0.0.1:"+((IPEndPoint)listener.LocalEndpoint).Port;
        string name;
        using(var hash=SHA256.Create())name="Local\\RDPPlus-Desktop-"+BitConverter.ToString(hash.ComputeHash(Encoding.UTF8.GetBytes(dir))).Replace("-","").ToLowerInvariant();
        using(var singleton=new Mutex(false,name)) {
            File.WriteAllText(Path.Combine(dir,"window.json"),json.Serialize(new {url=origin+"/#"+key}));
            File.WriteAllText(Path.Combine(dir,"fixture-env.txt"),Environment.GetEnvironmentVariable("RDPPLUS_DESKTOP_TRAY")+":"+Environment.GetEnvironmentVariable("RDPPLUS_DESKTOP_PARENT"));
            File.WriteAllText(Path.Combine(dir,"fixture-pid.txt"),Process.GetCurrentProcess().Id.ToString());
            bool quitting=false;
            while(!quitting)using(var client=listener.AcceptTcpClient())using(var stream=client.GetStream()) {
                stream.ReadTimeout=5000;
                var bytes=new List<byte>();
                while(bytes.Count<16384) {
                    int b=stream.ReadByte();if(b<0)break;bytes.Add((byte)b);
                    int n=bytes.Count;if(n>=4&&bytes[n-4]==13&&bytes[n-3]==10&&bytes[n-2]==13&&bytes[n-1]==10)break;
                }
                string headers=Encoding.UTF8.GetString(bytes.ToArray());int length=0;
                foreach(string line in headers.Split('\n'))if(line.StartsWith("Content-Length:",StringComparison.OrdinalIgnoreCase))length=int.Parse(line.Substring(15).Trim());
                byte[] body=new byte[length];int read=0;while(read<length){int n=stream.Read(body,read,length-read);if(n<=0)break;read+=n;}
                var request=json.Deserialize<Dictionary<string,object>>(Encoding.UTF8.GetString(body));
                string action=(string)request["action"];
                bool auth=headers.Contains("Authorization: Bearer "+key)&&headers.Contains("Origin: "+origin);
                int status=auth?200:403;
                if(auth) {
                    File.AppendAllText(Path.Combine(dir,"fixture-actions.txt"),action+"\n");
                    if(action=="shutdown") {if(File.Exists(Path.Combine(dir,"legacy")))status=400;else quitting=true;}
                    if(action=="window-closed"&&File.Exists(Path.Combine(dir,"legacy")))quitting=true;
                    if(action=="stop"){Thread.Sleep(250);phase="idle";}
                    if(File.Exists(Path.Combine(dir,"connected"))) {File.Delete(Path.Combine(dir,"connected"));phase="connected";}
                }
                string result=json.Serialize(new {phase=phase,exiting=quitting,ok=true});
                byte[] response=Encoding.UTF8.GetBytes(result),head=Encoding.ASCII.GetBytes("HTTP/1.1 "+status+" OK\r\nContent-Type: application/json\r\nContent-Length: "+response.Length+"\r\nConnection: close\r\n\r\n");
                stream.Write(head,0,head.Length);stream.Write(response,0,response.Length);
            }
            listener.Stop();Thread.Sleep(150);
        }
    }
}
