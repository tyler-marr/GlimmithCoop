// GlimmithCoop-Setup.exe: a self-contained installer. The release zip (Install.cmd, installer\,
// mod\) is embedded as a resource; this extracts it to a temp folder and runs installer\install.ps1
// in this console window. Any arguments are passed through (e.g. -Uninstall).
// Built by tools\package.ps1 with the .NET Framework's csc.exe (no extra SDK needed).
using System;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Reflection;

[assembly: AssemblyTitle("GlimmithCoop installer")]
[assembly: AssemblyProduct("GlimmithCoop")]
[assembly: AssemblyDescription("Installs the GlimmithCoop co-op mod for The Artisan of Glimmith")]

static class Setup
{
    static int Main(string[] args)
    {
        Console.Title = "GlimmithCoop installer";
        string dir = Path.Combine(Path.GetTempPath(), "GlimmithCoop-setup-" + Guid.NewGuid().ToString("N").Substring(0, 8));
        try
        {
            Directory.CreateDirectory(dir);
            using (Stream s = Assembly.GetExecutingAssembly().GetManifestResourceStream("payload.zip"))
            using (ZipArchive zip = new ZipArchive(s, ZipArchiveMode.Read))
                zip.ExtractToDirectory(dir);

            string script = Path.Combine(dir, "installer", "install.ps1");
            string extra = "";
            foreach (string a in args) extra += " " + (a.StartsWith("/") ? "-" + a.Substring(1) : a);
            ProcessStartInfo psi = new ProcessStartInfo("powershell.exe",
                "-NoProfile -ExecutionPolicy Bypass -File \"" + script + "\"" + extra);
            psi.UseShellExecute = false; // same console window
            using (Process p = Process.Start(psi))
            {
                p.WaitForExit();
                return p.ExitCode;
            }
        }
        catch (Exception e)
        {
            Console.ForegroundColor = ConsoleColor.Red;
            Console.WriteLine("Setup failed: " + e.Message);
            Console.ResetColor();
            Console.WriteLine("Press Enter to close");
            Console.ReadLine();
            return 1;
        }
        finally
        {
            try { Directory.Delete(dir, true); } catch { }
        }
    }
}
