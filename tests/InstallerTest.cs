using System;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Security.AccessControl;
using System.Security.Principal;
using System.Text;
using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using System.Net.Security;
using System.Security.Authentication;
using Microsoft.Win32;

internal static class InstallerTest
{
    static void Require(bool condition, string message)
    {
        if (!condition) throw new InvalidOperationException(message);
    }

    // Windows registers this SID for Microsoft.Windows.ShellExperienceHost_cw5n1h2txyewy.
    static readonly SecurityIdentifier ShellSid = new SecurityIdentifier(
        "S-1-15-2-155514346-2573954481-755741238-1654018636-1233331829-3075935687-2861478708");

    static void CheckShellAccess(string module, string settings)
    {
        bool canLoad = false;
        foreach (FileSystemAccessRule rule in File.GetAccessControl(module).GetAccessRules(true, false, typeof(SecurityIdentifier)))
            if (rule.IdentityReference.Equals(ShellSid) && rule.AccessControlType == AccessControlType.Allow &&
                (rule.FileSystemRights & FileSystemRights.ReadAndExecute) == FileSystemRights.ReadAndExecute)
                canLoad = true;
        Require(canLoad, "ShellExperienceHost needs read and execute access to the module.");
        foreach (FileSystemAccessRule rule in File.GetAccessControl(settings).GetAccessRules(true, true, typeof(SecurityIdentifier)))
            Require(!rule.IdentityReference.Equals(ShellSid), "Setup granted the shell access to the settings.");
    }

    static void CheckHttp(string launcher, string settings)
    {
        var listener = new TcpListener(IPAddress.Loopback, 0);
        listener.Start();
        try
        {
            int port = ((IPEndPoint)listener.LocalEndpoint).Port;
            const string fixtureUser = "loopback-test";
            string fixturePassword = Guid.NewGuid().ToString("N");
            string authorization = "Authorization: Basic " + Convert.ToBase64String(
                Encoding.ASCII.GetBytes(fixtureUser + ":" + fixturePassword));
            Setup.WriteSettings(settings, "http://127.0.0.1:" + port + "/me/personal", fixtureUser, fixturePassword, false);
            var accept = listener.AcceptTcpClientAsync();
            DateTime localDay = DateTime.Today;
            using (Process process = Process.Start(new ProcessStartInfo(launcher, "--check " + Setup.Quote(settings))
            { UseShellExecute = false, RedirectStandardError = true }))
            {
                try
                {
                    if (!accept.Wait(10000)) throw new InvalidOperationException("The launcher did not connect over HTTP. " +
                        (process.HasExited ? process.StandardError.ReadToEnd() : "The request is still running."));
                    using (TcpClient client = accept.Result)
                    using (NetworkStream stream = client.GetStream())
                    using (var reader = new StreamReader(stream, Encoding.ASCII))
                    {
                        stream.ReadTimeout = 4000;
                        Require(reader.ReadLine() == "REPORT /me/personal/ HTTP/1.1", "Expected a plain HTTP CalDAV REPORT.");
                        bool authorized = false;
                        int length = 0;
                        string header;
                        while (!string.IsNullOrEmpty(header = reader.ReadLine()))
                        {
                            authorized |= string.Equals(header, authorization, StringComparison.Ordinal);
                            const string lengthHeader = "Content-Length:";
                            if (header.StartsWith(lengthHeader, StringComparison.OrdinalIgnoreCase))
                                length = int.Parse(header.Substring(lengthHeader.Length), CultureInfo.InvariantCulture);
                        }
                        Require(authorized, "The CalDAV request did not include the configured login.");
                        Require(length > 0 && length < 4096, "Expected a calendar query body.");
                        char[] buffer = new char[length];
                        Require(reader.ReadBlock(buffer, 0, length) == length, "The calendar query was incomplete.");
                        string report = new string(buffer);
                        Require(report.Contains(CalendarQueryRange(localDay)) || report.Contains(CalendarQueryRange(DateTime.Today)),
                            "The calendar query must include zero-duration events at local midnight.");
                        const string body = "<d:multistatus xmlns:d=\"DAV:\"/>";
                        byte[] response = Encoding.ASCII.GetBytes("HTTP/1.1 207 Multi-Status\r\nContent-Length: " + body.Length +
                            "\r\nContent-Type: application/xml\r\nConnection: close\r\n\r\n" + body);
                        stream.Write(response, 0, response.Length);
                    }
                    var verify = listener.AcceptTcpClientAsync();
                    Require(verify.Wait(10000), "An empty REPORT should trigger a collection check.");
                    using (TcpClient client = verify.Result)
                    using (NetworkStream stream = client.GetStream())
                    using (var reader = new StreamReader(stream, Encoding.ASCII))
                    {
                        stream.ReadTimeout = 4000;
                        Require(reader.ReadLine() == "PROPFIND /me/personal/ HTTP/1.1", "Expected a collection check over HTTP.");
                        bool depthZero = false;
                        string header;
                        while (!string.IsNullOrEmpty(header = reader.ReadLine()))
                            depthZero |= string.Equals(header, "Depth: 0", StringComparison.OrdinalIgnoreCase);
                        Require(depthZero, "Expected a Depth: 0 collection check.");
                        const string body = "<d:multistatus xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">" +
                            "<d:response><d:propstat><d:prop><d:resourcetype><d:collection/><c:calendar/></d:resourcetype>" +
                            "</d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>";
                        byte[] response = Encoding.ASCII.GetBytes("HTTP/1.1 207 Multi-Status\r\nContent-Length: " + body.Length +
                            "\r\nContent-Type: application/xml\r\nConnection: close\r\n\r\n" + body);
                        stream.Write(response, 0, response.Length);
                    }
                    Require(process.WaitForExit(10000) && process.ExitCode == 0, "The launcher did not verify the empty calendar.");
                }
                finally
                {
                    if (!process.HasExited) { process.Kill(); process.WaitForExit(); }
                }
            }
        }
        finally { listener.Stop(); }
        Console.WriteLine("Plain HTTP CalDAV connection and Basic authentication passed.");
        CheckInstantHttp(launcher, settings);
    }

    static void CheckInstantHttp(string launcher, string settings)
    {
        var listener = new TcpListener(IPAddress.Loopback, 0);
        listener.Start();
        try
        {
            int port = ((IPEndPoint)listener.LocalEndpoint).Port;
            Setup.WriteSettings(settings, "http://127.0.0.1:" + port + "/point-events", "", "", false);
            var accept = listener.AcceptTcpClientAsync();
            using (Process process = Process.Start(new ProcessStartInfo(launcher, "--check " + Setup.Quote(settings))
            { UseShellExecute = false, RedirectStandardError = true }))
            {
                try
                {
                    Require(accept.Wait(10000), "The point-event query did not reach the loopback server.");
                    using (TcpClient client = accept.Result)
                    using (NetworkStream stream = client.GetStream())
                    using (var reader = new StreamReader(stream, Encoding.ASCII))
                    {
                        stream.ReadTimeout = 4000;
                        Require(reader.ReadLine() == "REPORT /point-events/ HTTP/1.1", "Expected a point-event calendar REPORT.");
                        int length = 0;
                        string header;
                        while (!string.IsNullOrEmpty(header = reader.ReadLine()))
                            if (header.StartsWith("Content-Length:", StringComparison.OrdinalIgnoreCase))
                                length = int.Parse(header.Substring("Content-Length:".Length), CultureInfo.InvariantCulture);
                        Require(length > 0 && length < 4096, "Expected a bounded point-event query body.");
                        Require(reader.ReadBlock(new char[length], 0, length) == length, "The point-event query was incomplete.");
                        string stamp = DateTime.Today.AddHours(12).ToUniversalTime().ToString("yyyyMMdd'T'HHmmss'Z'", CultureInfo.InvariantCulture);
                        string body = "<d:multistatus xmlns:d=\"DAV:\" xmlns:c=\"urn:ietf:params:xml:ns:caldav\">" +
                            "<d:response><d:propstat><d:prop><c:calendar-data><![CDATA[BEGIN:VCALENDAR\r\n" +
                            "BEGIN:VEVENT\r\nDTSTART:" + stamp + "\r\nDTEND:" + stamp +
                            "\r\nSUMMARY:Instantaneous fixture event\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n]]>" +
                            "</c:calendar-data></d:prop><d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response></d:multistatus>";
                        byte[] response = Encoding.ASCII.GetBytes("HTTP/1.1 207 Multi-Status\r\nContent-Length: " + body.Length +
                            "\r\nContent-Type: application/xml\r\nConnection: close\r\n\r\n" + body);
                        stream.Write(response, 0, response.Length);
                    }
                    Require(process.WaitForExit(10000) && process.ExitCode == 0,
                        "An expanded zero-length event must not make the launcher report a refresh error.");
                }
                finally { if (!process.HasExited) { process.Kill(); process.WaitForExit(); } }
            }
        }
        finally { listener.Stop(); }
        Console.WriteLine("Expanded zero-length timed event HTTP integration passed.");
    }

    static string CalendarQueryRange(DateTime day)
    {
        const string format = "yyyyMMdd'T'HHmmss'Z'";
        string start = day.ToUniversalTime().AddSeconds(-1).ToString(format, CultureInfo.InvariantCulture);
        string end = day.AddDays(1).ToUniversalTime().ToString(format, CultureInfo.InvariantCulture);
        return "<C:time-range start=\"" + start + "\" end=\"" + end + "\"";
    }

    static void CheckSettingsValidation(string root)
    {
        string path = Path.Combine(root, "validation.bin");
        Action<Action, string> rejects = (action, message) =>
        {
            bool rejected = false;
            try { action(); } catch (ArgumentException) { rejected = true; }
            Require(rejected, message);
        };
        rejects(() => Setup.WriteSettings(path, "http://calendar.example.invalid/events/", "fixture", "secret", false),
            "New non-loopback HTTP connections must require explicit consent.");
        Setup.WriteSettings(path, "http://calendar.example.invalid/events/", "fixture", "secret", false, true, true, false, true, 15);
        var value = Setup.ReadSavedSettings(path);
        Require(value.Flags == (Setup.AllowHttp | Setup.RemindersOn | Setup.ShowTitles) && value.Minutes == 15,
            "HTTP consent and reminder preferences did not round-trip.");
        Setup.WriteSettings(path, "https://calendar.example.invalid/events/", "fixture", "secret", false);
        value = Setup.ReadSavedSettings(path);
        Require(value.Flags == (Setup.RemindersOn | Setup.SoundOn) && value.Minutes == 5,
            "Secure defaults must hide notification titles and use a five-minute reminder.");
        var golden = new Setup.SavedSettings { Url = "https://example.invalid/calendar/", User = "fixture", Password = "secret" };
        Require(Encoding.Unicode.GetString(Setup.ConnectionEntropy(golden)) == "7159651fa7c39305558630d4d9ece1403d5f688cb6cd3f783fa47544c8914e5e",
            "Managed cache entropy must match the native serialization contract.");
        string migration = Path.Combine(root, "migration.bin");
        byte[] contents = Encoding.Unicode.GetBytes("legacy cache fixture");
        File.WriteAllBytes(migration, ProtectedData.Protect(contents, File.ReadAllBytes(path), DataProtectionScope.CurrentUser));
        value.Flags ^= Setup.SoundOn;
        Setup.MigrateCache(path, migration, value);
        byte[] restored = ProtectedData.Unprotect(File.ReadAllBytes(migration), Setup.ConnectionEntropy(value), DataProtectionScope.CurrentUser);
        Require(Convert.ToBase64String(restored) == Convert.ToBase64String(contents), "Reminder settings must preserve a previous encrypted cache.");
        string migrated = Convert.ToBase64String(File.ReadAllBytes(migration));
        Setup.MigrateCache(path, migration, value);
        Require(Convert.ToBase64String(File.ReadAllBytes(migration)) == migrated, "An already migrated cache should remain unchanged.");
        value.User = "different-account";
        Setup.MigrateCache(path, migration, value);
        Require(Convert.ToBase64String(File.ReadAllBytes(migration)) == migrated, "Account changes must not migrate another account's cache.");
        File.Delete(migration);
        rejects(() => Setup.WriteSettings(path, "https://calendar.example.invalid/events/\r\n", "", "", false), "URL controls must be rejected.");
        rejects(() => Setup.WriteSettings(path, "https://calendar.example.invalid/events/", "fixture", "secret\0hidden", false), "Embedded credential terminators must be rejected.");
        rejects(() => Setup.WriteSettings(path, "https://calendar.example.invalid/events/", "fixture", "secret", false, false, true, true, false, 1441), "Reminder lead times must be bounded.");
        File.Delete(path);
        Console.WriteLine("Managed HTTP consent, reminder preferences and settings validation passed.");
    }

    static void CheckSlowHttp(string launcher, string settings, bool headers)
    {
        var listener = new TcpListener(IPAddress.Loopback, 0);
        listener.Start();
        try
        {
            int port = ((IPEndPoint)listener.LocalEndpoint).Port;
            Setup.WriteSettings(settings, "http://127.0.0.1:" + port + "/slow", "", "", false);
            var accept = listener.AcceptTcpClientAsync();
            using (Process process = Process.Start(new ProcessStartInfo(launcher, "--check " + Setup.Quote(settings))
            { UseShellExecute = false, RedirectStandardError = true }))
            {
                try
                {
                    Require(accept.Wait(10000), "The slow-server test did not connect.");
                    var elapsed = Stopwatch.StartNew();
                    using (TcpClient client = accept.Result)
                    using (NetworkStream stream = client.GetStream())
                    using (var reader = new StreamReader(stream, Encoding.ASCII))
                    {
                        stream.ReadTimeout = 5000;
                        reader.ReadLine();
                        string line;
                        int length = 0;
                        while (!string.IsNullOrEmpty(line = reader.ReadLine()))
                            if (line.StartsWith("Content-Length:", StringComparison.OrdinalIgnoreCase))
                                length = int.Parse(line.Substring(15), CultureInfo.InvariantCulture);
                        Require(length > 0 && length < 4096 && reader.ReadBlock(new char[length], 0, length) == length, "Expected the full bounded test request.");
                        byte[] prefix = Encoding.ASCII.GetBytes(headers ? "HTTP/1.1 207 Multi-Status\r\nX-Slow: " :
                            "HTTP/1.1 207 Multi-Status\r\nContent-Length: 100000\r\nConnection: close\r\n\r\n");
                        stream.Write(prefix, 0, prefix.Length);
                        while (!process.HasExited && elapsed.ElapsedMilliseconds < 45000)
                        {
                            try { stream.WriteByte(32); stream.Flush(); } catch (IOException) { break; }
                            System.Threading.Thread.Sleep(250);
                        }
                    }
                    Require(process.WaitForExit(5000) && process.ExitCode != 0 && elapsed.ElapsedMilliseconds < 45000,
                        "Trickled response " + (headers ? "headers" : "body") + " must hit a total reception deadline.");
                }
                finally { if (!process.HasExited) { process.Kill(); process.WaitForExit(); } }
            }
        }
        finally { listener.Stop(); }
        Console.WriteLine("Slow response " + (headers ? "header" : "body") + " deadline passed.");
    }

    static void CheckInvalidTls(string launcher, string settings)
    {
        // The certificate exists only in memory; no trust-store changes or keys
        // are written to disk. The client must reject it before sending HTTP.
        using (RSA key = RSA.Create(2048))
        {
            var request = new CertificateRequest("CN=localhost", key, HashAlgorithmName.SHA256, RSASignaturePadding.Pkcs1);
            using (X509Certificate2 certificate = request.CreateSelfSigned(DateTimeOffset.UtcNow.AddMinutes(-1), DateTimeOffset.UtcNow.AddDays(1)))
            {
                var listener = new TcpListener(IPAddress.Loopback, 0);
                listener.Start();
                try
                {
                    int port = ((IPEndPoint)listener.LocalEndpoint).Port;
                    Setup.WriteSettings(settings, "https://127.0.0.1:" + port + "/calendar", "tls-fixture", Guid.NewGuid().ToString("N"), false);
                    var accept = listener.AcceptTcpClientAsync();
                    using (Process process = Process.Start(new ProcessStartInfo(launcher, "--check " + Setup.Quote(settings))
                    { UseShellExecute = false, RedirectStandardError = true }))
                    {
                        try
                        {
                            Require(accept.Wait(10000), "The TLS fixture did not receive a connection.");
                            bool receivedApplicationData = false;
                            using (TcpClient client = accept.Result)
                            using (var stream = new SslStream(client.GetStream(), false))
                            {
                                stream.ReadTimeout = 5000;
                                stream.WriteTimeout = 5000;
                                try
                                {
                                    var handshake = stream.AuthenticateAsServerAsync(certificate, false, SslProtocols.Tls12, false);
                                    if (handshake.Wait(10000)) receivedApplicationData = stream.ReadByte() >= 0;
                                }
                                catch (AggregateException) { }
                                catch (AuthenticationException) { }
                                catch (IOException) { }
                            }
                            Require(!receivedApplicationData && process.WaitForExit(10000) && process.ExitCode != 0,
                                "An untrusted TLS certificate must be rejected before any HTTP credentials are sent.");
                        }
                        finally { if (!process.HasExited) { process.Kill(); process.WaitForExit(); } }
                    }
                }
                finally { listener.Stop(); }
            }
        }
        Console.WriteLine("Untrusted TLS certificate and credential-protection test passed.");
    }

    static int Main(string[] args)
    {
        string suffix = "wincal-test-" + Guid.NewGuid().ToString("N");
        string root = Path.Combine(Path.GetTempPath(), suffix);
        string registry = @"Software\" + suffix;
        bool registryTest = args.Length == 1 && args[0] == "--registry";
        bool httpTest = args.Length == 1 && args[0] == "--http";
        bool slowTest = args.Length == 1 && args[0] == "--slow-http";
        bool tlsTest = args.Length == 1 && args[0] == "--tls";
        try
        {
            if (!registryTest) Directory.CreateDirectory(root);
            string launcher = Path.Combine(root, Setup.Launcher);
            string tap = Path.Combine(root, Setup.Tap);
            string settings = Path.Combine(root, Setup.SettingsFile);
            if (registryTest)
            {
                Require(!Setup.Install(root, registry, "", "", "", true), "First install reported itself as an update.");
                CheckShellAccess(Path.Combine(root, Setup.FlyoutModule), settings);
            }
            else
            {
                Setup.Extract(Setup.Launcher, launcher);
                Setup.WriteSettings(settings, "", "", "", true);
            }
            File.WriteAllText(tap, "legacy module test fixture");
            CheckSettingsValidation(root);
            using (Process process = Process.Start(launcher, "--check " + Setup.Quote(settings)))
            {
                Require(process.WaitForExit(10000), "Test launcher did not complete.");
                Require(process.ExitCode == 0, "Launcher could not read the encrypted settings.");
            }
            if (httpTest) CheckHttp(launcher, settings);
            if (slowTest) { CheckSlowHttp(launcher, settings, true); CheckSlowHttp(launcher, settings, false); }
            if (tlsTest) CheckInvalidTls(launcher, settings);
            if (registryTest)
            {
                Require(Setup.Install(root, registry, "", "", "", true), "Settings update reported itself as a fresh install.");
                using (RegistryKey startup = Registry.CurrentUser.OpenSubKey(registry + @"\Run", true))
                {
                    Require(startup.GetValue(Setup.InstallId) != null, "Install did not register startup.");
                    startup.SetValue("Unrelated", "keep");
                }
                string saved = Convert.ToBase64String(File.ReadAllBytes(settings));
                string cache = Path.Combine(root, "events.bin");
                File.WriteAllText(cache, "existing cache fixture");
                string installedAppKey = registry + @"\Uninstall\Win11CalendarFix";
                using (RegistryKey entry = Registry.CurrentUser.OpenSubKey(installedAppKey, true))
                    entry.SetValue("DisplayName", "Win11CalendarFix");
                string module = Path.Combine(root, Setup.FlyoutModule);
                var access = File.GetAccessControl(module, AccessControlSections.Access);
                access.PurgeAccessRules(ShellSid);
                File.SetAccessControl(module, access);
                File.WriteAllText(tap, "legacy module test fixture");
                using (FileStream oldTap = File.Open(tap, FileMode.Open, FileAccess.Read, FileShare.Read))
                    Setup.StageUpdate(root, registry);
                CheckShellAccess(module, settings);
                // Simulate an upgrade while the shell still holds the previous
                // version of the DLL. A new filename must carry the new code.
                const string oldModuleName = "CalendarFlyout-060.dll";
                string oldModule = Path.Combine(root, oldModuleName);
                File.WriteAllText(oldModule, "previous version fixture");
                File.Delete(module);
                using (FileStream lockedOldModule = File.Open(oldModule, FileMode.Open, FileAccess.Read, FileShare.Read))
                {
                    Setup.StageUpdate(root, registry);
                    Require(File.Exists(oldModule), "The update should defer removal of a locked previous module.");
                    Require(Setup.FlyoutModule != oldModuleName, "A changed flyout must use a new versioned filename.");
                    using (Stream expected = typeof(Setup).Assembly.GetManifestResourceStream(Setup.FlyoutModule))
                    using (var bytes = new MemoryStream())
                    {
                        expected.CopyTo(bytes);
                        Require(Convert.ToBase64String(File.ReadAllBytes(module)) == Convert.ToBase64String(bytes.ToArray()),
                            "The upgrade did not install the embedded current flyout module.");
                    }
                    CheckShellAccess(module, settings);
                }
                Setup.StageUpdate(root, registry);
                Require(!File.Exists(oldModule), "A subsequent update should remove the unlocked previous module.");
                Require(Convert.ToBase64String(File.ReadAllBytes(settings)) == saved, "The update touched the saved settings.");
                Require(File.ReadAllText(cache) == "existing cache fixture", "The update touched the saved event cache.");
                using (RegistryKey entry = Registry.CurrentUser.OpenSubKey(installedAppKey))
                    Require((string)entry.GetValue("DisplayName") == "wincal", "The upgrade did not rename the existing app entry.");
                using (RegistryKey startup = Registry.CurrentUser.OpenSubKey(registry + @"\Run"))
                    Require((string)startup.GetValue(Setup.InstallId) == Setup.Quote(launcher) + " --background",
                        "The startup entry did not select the updated launcher.");
            }
            File.WriteAllText(Path.Combine(root, "keep.txt"), "keep");
            File.WriteAllText(tap, "locked legacy module fixture");
            Func<bool> undo = registryTest ? (Func<bool>)(() => Setup.Undo(root, registry)) : (() => Setup.RemoveFiles(root));
            using (FileStream locked = File.Open(tap, FileMode.Open, FileAccess.Read, FileShare.Read))
            {
                Require(!undo(), "Undo should defer a locked module.");
                if (registryTest)
                    using (RegistryKey pending = Registry.CurrentUser.OpenSubKey(registry + @"\RunOnce"))
                        Require(pending.GetValue(Setup.InstallId) != null, "Undo did not register its deferred cleanup.");
            }
            Require(undo(), "Deferred cleanup did not complete after the file became available.");
            Require(!File.Exists(tap) && !File.Exists(launcher) && !File.Exists(settings), "Undo left installed files or settings.");
            Require(File.Exists(Path.Combine(root, "keep.txt")), "Undo deleted an unrelated file.");
            if (registryTest)
            {
                using (RegistryKey startup = Registry.CurrentUser.OpenSubKey(registry + @"\Run"))
                    Require(startup.GetValue(Setup.InstallId) == null && (string)startup.GetValue("Unrelated") == "keep", "Undo changed unexpected startup entries.");
                using (RegistryKey entry = Registry.CurrentUser.OpenSubKey(registry + @"\Uninstall\" + Setup.InstallId))
                    Require(entry == null, "Undo left the Installed Apps entry.");
            }
            Console.WriteLine(registryTest ? "Installer registry and undo tests passed." : "Encrypted settings round-trip and file cleanup tests passed.");
            return 0;
        }
        catch (Exception error)
        {
            Console.Error.WriteLine(error);
            return 1;
        }
        finally
        {
            if (Directory.Exists(root))
            {
                foreach (string file in Directory.GetFiles(root)) File.Delete(file);
                Directory.Delete(root);
            }
            if (registryTest)
                foreach (string key in new[] { @"\Uninstall\" + Setup.InstallId, @"\Uninstall", @"\Run", @"\RunOnce", "" })
                    Registry.CurrentUser.DeleteSubKey(registry + key, false);
        }
    }
}
