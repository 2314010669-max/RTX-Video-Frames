using System;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.IO.Compression;
using System.Reflection;
using System.Security.Cryptography;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Forms;

internal sealed class Setup : Form
{
    private const string AppName = "RTX Video Frames";
    private const string RuntimeUrl =
        "https://pypi.nvidia.com/nvidia-vfx/nvidia_vfx-0.2.0.0-cp312-abi3-win_amd64.whl";
    private const string RuntimeHash = "cebaa12411f7e22b39293205c5c4d07b8073d14ca1e0e7727ee4375207a36445";
    private const long RuntimeSize = 435807359;
    private const string RuntimePrefix = "nvvfx/libs/";
    private const string LicensePrefix = "nvidia_vfx-0.2.0.0.dist-info/licenses/packaging/";
    private readonly string installDir = Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "Programs", AppName);
    private readonly Label status = new Label();
    private readonly ProgressBar progress = new ProgressBar();
    private readonly Button install = new Button();
    private CancellationTokenSource activeInstall;

    [STAThread]
    private static void Main()
    {
        using (var instance = new Mutex(false, "Local\\RTXVideoFramesSetup"))
        {
            if (!instance.WaitOne(0))
            {
                MessageBox.Show("安装程序已经打开。", AppName);
                return;
            }
            try
            {
                Application.EnableVisualStyles();
                Application.SetCompatibleTextRenderingDefault(false);
                Application.Run(new Setup());
            }
            finally
            {
                instance.ReleaseMutex();
            }
        }
    }

    private Setup()
    {
        Text = AppName + " 安装";
        ClientSize = new Size(510, 212);
        AutoScaleMode = AutoScaleMode.Font;
        Font = SystemFonts.MessageBoxFont;
        StartPosition = FormStartPosition.CenterScreen;
        FormBorderStyle = FormBorderStyle.FixedDialog;
        MaximizeBox = false;
        MinimizeBox = false;

        var heading = new Label {
            Text = AppName, Font = new Font(Font.FontFamily, 18, FontStyle.Bold),
            AutoSize = true, Location = new Point(24, 22)
        };
        status.Text = "安装仅用于当前 Windows 用户。首次安装会从 NVIDIA 官方下载约 416 MiB 的运行库并校验，完成后自动打开。";
        status.SetBounds(25, 72, 460, 49);
        progress.SetBounds(26, 123, 458, 20);
        install.Text = "安装并打开";
        install.SetBounds(367, 162, 117, 32);
        install.Click += InstallClick;
        AcceptButton = install;
        Controls.AddRange(new Control[] { heading, status, progress, install });
        FormClosing += delegate(object sender, FormClosingEventArgs args) {
            if (activeInstall != null)
            {
                args.Cancel = true;
                activeInstall.Cancel();
                status.Text = "正在取消安装…";
            }
        };
    }

    private async void InstallClick(object sender, EventArgs e)
    {
        install.Enabled = false;
        progress.Value = 0;
        activeInstall = new CancellationTokenSource();
        try
        {
            var updates = new Progress<int>(value => {
                if (progress.Style == ProgressBarStyle.Continuous) progress.Value = value;
            });
            string runtime = Path.Combine(installDir, "nvidia-runtime");
            Directory.CreateDirectory(installDir);
            if (!File.Exists(Path.Combine(runtime, RuntimeHash + ".ready")) ||
                !File.Exists(Path.Combine(runtime, "nvVFXVideoFrameGeneration.dll")) ||
                !File.Exists(Path.Combine(runtime, "NVVideoEffects.dll")) ||
                !File.Exists(Path.Combine(runtime, "NVCVImage.dll")) ||
                !File.Exists(Path.Combine(runtime, "cudart64_12.dll")))
            {
                status.Text = "正在从 NVIDIA 下载运行库…";
                progress.Style = ProgressBarStyle.Continuous;
                await InstallRuntime(runtime, updates, activeInstall.Token);
            }

            progress.Style = ProgressBarStyle.Marquee;
            status.Text = "正在安装应用…";
            string application = Path.Combine(installDir, "RTX-Video-Frames.exe");
            SaveResource("App.exe", application);
            SaveResource("README.md", Path.Combine(installDir, "README.md"));
            SaveResource("THIRD_PARTY.md", Path.Combine(installDir, "THIRD_PARTY.md"));
            CreateShortcut(application);
            Process.Start(new ProcessStartInfo(application) { WorkingDirectory = installDir });
            activeInstall.Dispose();
            activeInstall = null;
            Close();
        }
        catch (OperationCanceledException)
        {
            status.Text = "安装已取消。可点击按钮重试。";
        }
        catch (Exception ex)
        {
            status.Text = "安装未完成。请检查网络、磁盘空间，或关闭已打开的软件以后重试。";
            MessageBox.Show(ex.Message, AppName, MessageBoxButtons.OK, MessageBoxIcon.Error);
        }
        finally
        {
            if (activeInstall != null)
            {
                activeInstall.Dispose();
                activeInstall = null;
                progress.Style = ProgressBarStyle.Continuous;
                install.Enabled = true;
            }
        }
    }

    private static async Task InstallRuntime(string runtime, IProgress<int> updates, CancellationToken token)
    {
        string staging = Path.Combine(Path.GetDirectoryName(runtime), ".setup-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(staging);
        string wheel = Path.Combine(staging, "runtime.whl");
        try
        {
            await DownloadRuntime(wheel, updates, token).ConfigureAwait(false);
            await Task.Run(() => VerifyAndExtract(wheel, staging, runtime, token), token).ConfigureAwait(false);
        }
        finally
        {
            Directory.Delete(staging, true);
        }
    }

    private static async Task DownloadRuntime(string wheel, IProgress<int> updates, CancellationToken token)
    {
        var start = new ProcessStartInfo {
            FileName = Path.Combine(Environment.SystemDirectory, "curl.exe"),
            Arguments = "--fail --silent --show-error --location --proto =https --proto-redir =https " +
                "--connect-timeout 20 --max-time 1800 --max-filesize " + RuntimeSize +
                " --output \"" + wheel + "\" \"" + RuntimeUrl + "\"",
            UseShellExecute = false,
            CreateNoWindow = true,
            RedirectStandardError = true
        };
        using (var download = Process.Start(start))
        {
            Task<string> errors = download.StandardError.ReadToEndAsync();
            int displayed = -1;
            try
            {
                while (!download.HasExited)
                {
                    var file = new FileInfo(wheel);
                    int percent = file.Exists ? (int)Math.Min(99, file.Length * 100 / RuntimeSize) : 0;
                    if (percent != displayed) updates.Report(displayed = percent);
                    await Task.Delay(200, token).ConfigureAwait(false);
                }
                token.ThrowIfCancellationRequested();
                if (download.ExitCode != 0)
                    throw new IOException("NVIDIA 下载失败。\n" + (await errors.ConfigureAwait(false)).Trim());
                if (new FileInfo(wheel).Length != RuntimeSize)
                    throw new IOException("NVIDIA 运行包下载不完整。");
                updates.Report(100);
            }
            finally
            {
                if (!download.HasExited)
                {
                    download.Kill();
                    download.WaitForExit();
                }
            }
        }
    }

    private static void VerifyAndExtract(string wheel, string staging, string runtime, CancellationToken token)
    {
        using (var input = File.OpenRead(wheel))
        using (var sha = SHA256.Create())
        {
            string hash = BitConverter.ToString(sha.ComputeHash(input)).Replace("-", "");
            if (!String.Equals(hash, RuntimeHash, StringComparison.OrdinalIgnoreCase))
                throw new IOException("NVIDIA 运行包 SHA-256 校验失败。");
        }

        string extracted = Path.Combine(staging, "nvidia-runtime");
        Directory.CreateDirectory(extracted);
        using (var stream = File.OpenRead(wheel))
        using (var archive = new ZipArchive(stream))
        {
            foreach (var entry in archive.Entries)
            {
                token.ThrowIfCancellationRequested();
                if (entry.Name.Length == 0) continue;
                string directory;
                if (entry.FullName.StartsWith(RuntimePrefix, StringComparison.Ordinal))
                    directory = extracted;
                else if (entry.FullName.StartsWith(LicensePrefix, StringComparison.Ordinal))
                    directory = Path.Combine(extracted, "licenses");
                else
                    continue;
                if (entry.Name != Path.GetFileName(entry.Name) || entry.Name == "." || entry.Name == "..")
                    throw new IOException("NVIDIA 运行包中包含无效的文件名。");
                Directory.CreateDirectory(directory);
                using (var input = entry.Open())
                using (var output = File.Create(Path.Combine(directory, entry.Name)))
                    input.CopyTo(output);
            }
        }
        if (!File.Exists(Path.Combine(extracted, "nvVFXVideoFrameGeneration.dll")))
            throw new IOException("NVIDIA 运行包缺少插帧组件。");
        token.ThrowIfCancellationRequested();
        if (Directory.Exists(runtime))
        {
            foreach (var source in Directory.GetFiles(extracted))
                File.Copy(source, Path.Combine(runtime, Path.GetFileName(source)), true);
            string licenses = Path.Combine(runtime, "licenses");
            Directory.CreateDirectory(licenses);
            foreach (var source in Directory.GetFiles(Path.Combine(extracted, "licenses")))
                File.Copy(source, Path.Combine(licenses, Path.GetFileName(source)), true);
        }
        else
        {
            Directory.Move(extracted, runtime);
        }
        File.WriteAllText(Path.Combine(runtime, RuntimeHash + ".ready"), "");
    }

    private static void SaveResource(string name, string path)
    {
        using (var input = Assembly.GetExecutingAssembly().GetManifestResourceStream(name))
        using (var output = File.Create(path))
            input.CopyTo(output);
    }

    private void CreateShortcut(string application)
    {
        string programs = Environment.GetFolderPath(Environment.SpecialFolder.Programs);
        dynamic shell = Activator.CreateInstance(Type.GetTypeFromProgID("WScript.Shell"));
        dynamic shortcut = shell.CreateShortcut(Path.Combine(programs, AppName + ".lnk"));
        shortcut.TargetPath = application;
        shortcut.WorkingDirectory = installDir;
        shortcut.Save();
    }
}
