using System;
using System.Diagnostics;
using System.IO;
using System.Security.AccessControl;
using System.Security.Principal;

internal static class WindowsServerConfiguration
{
    static int checks;
    static string root;
    static readonly string First = Configuration("https://first.example.test:25565", 'A');
    static readonly string Second = Configuration("https://second.example.test:25565", 'B');

    static int Main(string[] args)
    {
        try {
            if (args.Length == 2 && args[0] == "--reload") {
                Assert(ServerConfiguration.ParseAddress(File.ReadAllText(args[1])).Host == "second.example.test", "Reloaded address differs");
                AssertPrivate(args[1]);
                return 0;
            }
            // All fixtures, including failed imports, stay inside the workspace.
            root = Path.GetFullPath(Path.Combine("tmp", "server-config-tests-" + Guid.NewGuid().ToString("N")));
            Directory.CreateDirectory(root);
            Console.WriteLine("Administrator token: " + new WindowsPrincipal(WindowsIdentity.GetCurrent()).IsInRole(WindowsBuiltInRole.Administrator));
            string source = Path.Combine(root, "input.json"), target = Path.Combine(root, "public-server.json");
            File.WriteAllText(source, First);
            byte[] originalSource = File.ReadAllBytes(source);
            ServerConfiguration.Import(source, target);
            Assert(File.ReadAllText(target) == First, "First import did not persist");
            Assert(Convert.ToBase64String(File.ReadAllBytes(source)) == Convert.ToBase64String(originalSource), "Import modified source");
            AssertPrivate(target);
            AssertNoStagingFiles();

            File.WriteAllText(source, Second);
            ServerConfiguration.Import(source, target);
            Assert(File.ReadAllText(target) == Second, "Re-import did not replace the old configuration");
            AssertPrivate(target);
            ServerConfiguration.Import(target, target);
            Assert(File.ReadAllText(target) == Second, "Selecting installed configuration changed it");
            AssertPrivate(target);
            AssertNoStagingFiles();

            // A new process must be able to read what the import saved.
            using (var child = Process.Start(new ProcessStartInfo(Process.GetCurrentProcess().MainModule.FileName, "--reload \"" + target + "\"") {
                UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, RedirectStandardError = true
            })) {
                if (!child.WaitForExit(10000)) { child.Kill(); throw new Exception("Reload test timed out"); }
                Assert(child.ExitCode == 0, "Reload in a fresh process failed");
            }

            foreach (string invalid in new[] { "", "{", "null", "{}", new string('x', 16385), First.Replace("https://", "http://"), First.Replace("first.example.test", "user:password@first.example.test"), First.Replace(new string('a', 64), "invalid-pin"), First.Replace(new string('A', 43), "invalid-token") }) {
                File.WriteAllText(source, invalid);
                ExpectFailure(delegate { ServerConfiguration.Import(source, target); });
                Assert(File.ReadAllText(target) == Second, "Invalid input damaged previous configuration");
                AssertNoStagingFiles();
            }
            string missingTarget = Path.Combine(root, "never-created.json");
            ExpectFailure(delegate { ServerConfiguration.Import(source, missingTarget); });
            Assert(!File.Exists(missingTarget), "Failed first import left an empty configuration");
            ExpectFailure(delegate { ServerConfiguration.Import(Path.Combine(root, "missing-source.json"), target); });
            Assert(File.ReadAllText(target) == Second, "Missing source damaged previous configuration");

            File.WriteAllText(source, First);
            using (var locked = new FileStream(target, FileMode.Open, FileAccess.Read, FileShare.Read)) {
                ExpectFailure(delegate { ServerConfiguration.Import(source, target); });
                Assert(File.ReadAllText(target) == Second, "Sharing violation damaged previous configuration");
                AssertNoStagingFiles();
            }
            File.SetAttributes(target, File.GetAttributes(target) | FileAttributes.ReadOnly);
            try {
                ExpectFailure(delegate { ServerConfiguration.Import(source, target); });
                Assert(File.ReadAllText(target) == Second, "Read-only failure damaged previous configuration");
                AssertNoStagingFiles();
            } finally { File.SetAttributes(target, File.GetAttributes(target) & ~FileAttributes.ReadOnly); }
            ExpectFailure(delegate { ServerConfiguration.Import(source, Path.Combine(root, "missing-directory", "public-server.json")); });
            AssertNoStagingFiles();

            // Repair the zero-byte, inherited-ACL file left by the old launcher.
            string legacy = Path.Combine(root, "legacy-empty.json");
            File.WriteAllText(legacy, "");
            var broad = File.GetAccessControl(legacy);
            broad.AddAccessRule(new FileSystemAccessRule(new SecurityIdentifier(WellKnownSidType.WorldSid, null), FileSystemRights.Read, AccessControlType.Allow));
            File.SetAccessControl(legacy, broad);
            ServerConfiguration.Import(source, legacy);
            Assert(File.ReadAllText(legacy) == First, "Legacy empty file was not repaired");
            AssertPrivate(legacy);
            AssertNoStagingFiles();
            Console.WriteLine("PASS: " + checks + " server configuration checks (first import, replacement, same file, fresh-process reload, validation, failure preservation, private ACL, legacy recovery).");
            return 0;
        } catch (Exception e) {
            Console.Error.WriteLine(e.GetType().Name + ": " + e.Message);
            return 1;
        }
    }

    static string Configuration(string server, char token)
    {
        return "{\"server\":\"" + server + "\",\"pin\":\"" + new string('a', 64) + "\",\"enrollmentToken\":\"" + new string(token, 43) + "\"}";
    }
    static void Assert(bool value, string message) { checks++; if (!value) throw new Exception(message); }
    static void ExpectFailure(Action action)
    {
        bool failed = false;
        try { action(); }
        catch (IOException) { failed = true; }
        catch (UnauthorizedAccessException) { failed = true; }
        Assert(failed, "Expected import failure");
    }
    static void AssertPrivate(string path)
    {
        var acl = File.GetAccessControl(path);
        Assert(acl.AreAccessRulesProtected, "Configuration inherits broader folder access");
        var rules = acl.GetAccessRules(true, true, typeof(SecurityIdentifier));
        Assert(rules.Count == 1, "Configuration grants access to extra identities");
        var rule = (FileSystemAccessRule)rules[0];
        Assert(!rule.IsInherited && rule.AccessControlType == AccessControlType.Allow && rule.IdentityReference.Equals(WindowsIdentity.GetCurrent().User), "Configuration is not private to the current user");
        Assert((rule.FileSystemRights & FileSystemRights.FullControl) == FileSystemRights.FullControl, "Current user cannot manage saved configuration");
    }
    static void AssertNoStagingFiles() { Assert(Directory.GetFiles(root, ".rdpplus-config-*.tmp").Length == 0, "Import left a staging file"); }
}
