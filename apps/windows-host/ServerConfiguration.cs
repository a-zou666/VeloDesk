using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.AccessControl;
using System.Security.Principal;
using System.Text.RegularExpressions;
using System.Web.Script.Serialization;

internal static class ServerConfiguration
{
    public static Uri ParseAddress(string data)
    {
        if (data.Length > 16384) throw new IOException("配置文件过大。");
        Dictionary<string, object> values;
        try { values = new JavaScriptSerializer().Deserialize<Dictionary<string, object>>(data); }
        catch (ArgumentException) { throw new IOException("配置文件格式不正确，请选择 public-server.json。"); }
        catch (InvalidOperationException) { throw new IOException("配置文件格式不正确，请选择 public-server.json。"); }
        if (values == null || !values.ContainsKey("server") || !values.ContainsKey("pin") || !values.ContainsKey("enrollmentToken"))
            throw new IOException("这不是有效的服务器配置文件，请选择 public-server.json。");
        Uri uri;
        if (!Uri.TryCreate(Convert.ToString(values["server"]), UriKind.Absolute, out uri) || uri.Scheme != "https" || uri.UserInfo.Length != 0)
            throw new IOException("服务器地址需要使用 HTTPS。");
        if (!Regex.IsMatch(Convert.ToString(values["pin"]), "\\A[a-fA-F0-9]{64}\\z") || !Regex.IsMatch(Convert.ToString(values["enrollmentToken"]), "\\A[A-Za-z0-9_-]{43}\\z"))
            throw new IOException("配置中的验证信息不完整，请重新选择服务器配置文件。");
        return uri;
    }

    public static void Import(string sourcePath, string destinationPath)
    {
        // Read and validate before touching the installed configuration. This
        // also permits selecting the currently installed file again.
        string data = File.ReadAllText(sourcePath);
        ParseAddress(data);
        string destination = Path.GetFullPath(destinationPath);
        string temporary = Path.Combine(Path.GetDirectoryName(destination), ".rdpplus-config-" + Guid.NewGuid().ToString("N") + ".tmp");
        bool created = false;
        try {
            var security = new FileSecurity();
            security.SetAccessRuleProtection(true, false);
            security.AddAccessRule(new FileSystemAccessRule(WindowsIdentity.GetCurrent().User, FileSystemRights.FullControl, AccessControlType.Allow));
            // Apply the DACL at creation, before any secret bytes are written.
            // SetAccessControl on a FileAccess.Write handle lacks WRITE_DAC.
            using (var stream = new FileStream(temporary, FileMode.CreateNew, FileSystemRights.Write, FileShare.None, 4096, FileOptions.WriteThrough, security)) {
                created = true;
                using (var writer = new StreamWriter(stream)) {
                    writer.Write(data);
                    writer.Flush();
                    stream.Flush(true);
                }
            }
            // Same-directory rename keeps the new file's private DACL. Do not
            // use File.Replace, which merges the old destination's permissions,
            // or truncate/delete the old file before the replacement succeeds.
            if (!MoveFileEx(temporary, destination, 0x1 | 0x8)) {
                int error = Marshal.GetLastWin32Error();
                throw new IOException("无法保存服务器配置，请确认程序目录可以写入，且配置文件未被其他程序占用。原有配置未更改。", new Win32Exception(error));
            }
            created = false;
        } finally {
            if (created) {
                try { File.Delete(temporary); }
                catch (IOException) { }
                catch (UnauthorizedAccessException) { }
            }
        }
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    static extern bool MoveFileEx(string existingFile, string newFile, int flags);
}
