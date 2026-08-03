using System.Diagnostics;

namespace IsaacSync.Injector;

internal sealed class MainForm : Form
{
    private sealed record ProcessItem(uint Id)
    {
        public override string ToString() => $"isaac-ng.exe (PID {Id})";
    }

    private readonly ComboBox _processes = new() { DropDownStyle = ComboBoxStyle.DropDownList, Dock = DockStyle.Fill };
    private readonly TextBox _dllPath = new() { Dock = DockStyle.Fill };
    private readonly Button _refresh = new() { Text = "刷新进程", AutoSize = true };
    private readonly Button _browse = new() { Text = "浏览…", AutoSize = true };
    private readonly Button _inject = new() { Text = "注入", AutoSize = true };
    private readonly Button _unload = new() { Text = "安全卸载", AutoSize = true };
    private readonly Label _runtime = ValueLabel();
    private readonly Label _compatibility = ValueLabel();
    private readonly Label _backend = ValueLabel();
    private readonly Label _frame = ValueLabel();
    private readonly Label _peers = ValueLabel();
    private readonly Label _buildHash = ValueLabel();
    private readonly Label _channelCalls = ValueLabel();
    private readonly Label _error = ValueLabel();
    private readonly TextBox _events = new()
    {
        Dock = DockStyle.Fill,
        Multiline = true,
        ReadOnly = true,
        ScrollBars = ScrollBars.Both,
        WordWrap = false,
        Font = new Font(FontFamily.GenericMonospace, 9),
    };
    private readonly ToolStripStatusLabel _footer = new() { Spring = true, TextAlign = ContentAlignment.MiddleLeft };
    private readonly System.Windows.Forms.Timer _timer = new() { Interval = 250 };
    private IpcSession? _session;
    private uint _sessionPid;
    private string? _activeDllPath;
    private bool _busy;

    public MainForm()
    {
        Text = "Isaac Sync V1 注入器 — M1+M2 DORMANT";
        StartPosition = FormStartPosition.CenterScreen;
        MinimumSize = new Size(860, 620);
        Size = new Size(1040, 760);
        _dllPath.Text = Path.Combine(AppContext.BaseDirectory, "IsaacSync.Native.dll");
        BuildLayout();
        WireEvents();
    }

    private static Label ValueLabel() => new()
    {
        AutoSize = true,
        Dock = DockStyle.Fill,
        Text = "—",
        Padding = new Padding(0, 5, 0, 5),
    };

    private void BuildLayout()
    {
        var root = new TableLayoutPanel
        {
            Dock = DockStyle.Fill,
            ColumnCount = 1,
            RowCount = 3,
            Padding = new Padding(12),
        };
        root.RowStyles.Add(new RowStyle(SizeType.AutoSize));
        root.RowStyles.Add(new RowStyle(SizeType.AutoSize));
        root.RowStyles.Add(new RowStyle(SizeType.Percent, 100));

        var controls = new GroupBox { Text = "目标与注入", Dock = DockStyle.Top, AutoSize = true };
        var controlGrid = new TableLayoutPanel
        {
            Dock = DockStyle.Fill, AutoSize = true, ColumnCount = 4, Padding = new Padding(8),
        };
        controlGrid.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        controlGrid.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        controlGrid.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        controlGrid.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        controlGrid.Controls.Add(new Label { Text = "游戏进程", AutoSize = true, Anchor = AnchorStyles.Left }, 0, 0);
        controlGrid.Controls.Add(_processes, 1, 0);
        controlGrid.Controls.Add(_refresh, 2, 0);
        var actionPanel = new FlowLayoutPanel { AutoSize = true, WrapContents = false, Dock = DockStyle.Fill };
        actionPanel.Controls.AddRange([_inject, _unload]);
        controlGrid.Controls.Add(actionPanel, 3, 0);
        controlGrid.Controls.Add(new Label { Text = "Native DLL", AutoSize = true, Anchor = AnchorStyles.Left }, 0, 1);
        controlGrid.Controls.Add(_dllPath, 1, 1);
        controlGrid.SetColumnSpan(_dllPath, 2);
        controlGrid.Controls.Add(_browse, 3, 1);
        controls.Controls.Add(controlGrid);

        var status = new GroupBox { Text = "运行状态（首批始终不启动 sidecar）", Dock = DockStyle.Top, AutoSize = true };
        var statusGrid = new TableLayoutPanel
        {
            Dock = DockStyle.Fill, AutoSize = true, ColumnCount = 4, Padding = new Padding(8),
        };
        statusGrid.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        statusGrid.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 50));
        statusGrid.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        statusGrid.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 50));
        AddStatus(statusGrid, 0, "Runtime", _runtime, "兼容性", _compatibility);
        AddStatus(statusGrid, 1, "网络后端", _backend, "Online frame", _frame);
        AddStatus(statusGrid, 2, "Peer（截断）", _peers, "0xFD 调用", _channelCalls);
        AddStatus(statusGrid, 3, "Build hash", _buildHash, "错误", _error);
        status.Controls.Add(statusGrid);

        var log = new GroupBox { Text = "IPC 事件与 JSONL", Dock = DockStyle.Fill };
        log.Controls.Add(_events);
        root.Controls.Add(controls, 0, 0);
        root.Controls.Add(status, 0, 1);
        root.Controls.Add(log, 0, 2);

        var strip = new StatusStrip();
        strip.Items.Add(_footer);
        Controls.Add(root);
        Controls.Add(strip);
    }

    private static void AddStatus(TableLayoutPanel panel, int row, string leftName, Control left,
        string rightName, Control right)
    {
        panel.Controls.Add(new Label { Text = leftName, AutoSize = true, Anchor = AnchorStyles.Left }, 0, row);
        panel.Controls.Add(left, 1, row);
        panel.Controls.Add(new Label { Text = rightName, AutoSize = true, Anchor = AnchorStyles.Left }, 2, row);
        panel.Controls.Add(right, 3, row);
    }

    private void WireEvents()
    {
        Load += (_, _) =>
        {
            RefreshProcesses();
            _timer.Start();
        };
        _refresh.Click += (_, _) => RefreshProcesses();
        _browse.Click += (_, _) => BrowseDll();
        _inject.Click += async (_, _) => await InjectAsync();
        _unload.Click += async (_, _) => await UnloadAsync();
        _processes.SelectedIndexChanged += (_, _) => TryAttachSelected();
        _timer.Tick += (_, _) => PollIpc();
        FormClosing += OnFormClosing;
    }

    private ProcessItem? SelectedProcess => _processes.SelectedItem as ProcessItem;

    private void RefreshProcesses()
    {
        uint selected = SelectedProcess?.Id ?? _sessionPid;
        var items = Process.GetProcessesByName("isaac-ng")
            .Select(process =>
            {
                try { return new ProcessItem((uint)process.Id); }
                finally { process.Dispose(); }
            })
            .OrderBy(item => item.Id)
            .ToArray();
        _processes.BeginUpdate();
        _processes.Items.Clear();
        _processes.Items.AddRange(items);
        _processes.EndUpdate();
        if (items.Length > 0)
        {
            _processes.SelectedItem = items.FirstOrDefault(item => item.Id == selected) ?? items[0];
            _footer.Text = $"发现 {items.Length} 个 isaac-ng.exe";
        }
        else
        {
            _footer.Text = "未发现 isaac-ng.exe；启动游戏后点击刷新。";
        }
        UpdateButtons();
    }

    private void BrowseDll()
    {
        using var dialog = new OpenFileDialog
        {
            Filter = "Isaac Sync Native DLL|IsaacSync.Native.dll|DLL|*.dll|所有文件|*.*",
            FileName = _dllPath.Text,
            CheckFileExists = true,
        };
        if (dialog.ShowDialog(this) == DialogResult.OK) _dllPath.Text = dialog.FileName;
    }

    private async Task InjectAsync()
    {
        ProcessItem? process = SelectedProcess;
        if (process is null)
        {
            MessageBox.Show(this, "请先选择 isaac-ng.exe。", "无法注入",
                MessageBoxButtons.OK, MessageBoxIcon.Warning);
            return;
        }
        SetBusy(true, "正在验证目标并注入…");
        try
        {
            DisposeSession();
            IpcSession session = await Task.Run(() => InjectorService.Inject(process.Id, _dllPath.Text));
            _session = session;
            _sessionPid = process.Id;
            _activeDllPath = Path.GetFullPath(_dllPath.Text);
            AppendLog($"GUI: 注入完成；JSONL: {session.LogPath}");
            PollIpc();
        }
        catch (Exception exception)
        {
            ShowError("注入失败", exception);
            TryAttachSelected();
        }
        finally
        {
            SetBusy(false, _session is null ? "未连接" : $"已连接 PID {_sessionPid}");
        }
    }

    private async Task UnloadAsync()
    {
        ProcessItem? process = SelectedProcess;
        uint pid = _sessionPid != 0 ? _sessionPid : process?.Id ?? 0;
        if (pid == 0) return;
        SetBusy(true, "正在请求安全卸载…");
        try
        {
            string dllPath = _activeDllPath ?? _dllPath.Text;
            await Task.Run(() => InjectorService.Unload(pid, dllPath));
            PollIpc();
            AppendLog("GUI: Native DLL 已安全卸载。");
            DisposeSession();
            ClearStatus();
        }
        catch (Exception exception)
        {
            ShowError("卸载失败", exception);
        }
        finally
        {
            SetBusy(false, _session is null ? "未连接" : $"已连接 PID {_sessionPid}");
        }
    }

    private void TryAttachSelected()
    {
        if (_busy || _session is not null) return;
        ProcessItem? process = SelectedProcess;
        if (process is null) return;
        try
        {
            if (!InjectorService.IsModuleLoaded(process.Id)) return;
            _session = IpcSession.Open(process.Id);
            _sessionPid = process.Id;
            _activeDllPath = Path.GetFullPath(_dllPath.Text);
            AppendLog($"GUI: 已连接现有 IPC；JSONL: {_session.LogPath}");
            PollIpc();
        }
        catch (FileNotFoundException)
        {
        }
        catch (Exception exception)
        {
            AppendLog($"GUI: 无法连接现有 IPC：{exception.Message}");
        }
        UpdateButtons();
    }

    private void PollIpc()
    {
        if (_session is null)
        {
            TryAttachSelected();
            return;
        }
        try
        {
            IpcSnapshot snapshot = _session.ReadSnapshot();
            _runtime.Text = RuntimeText(snapshot.Runtime);
            _compatibility.Text = CompatibilityText(snapshot.Compatibility);
            _backend.Text = snapshot.Backend switch
            {
                BackendKind.Steam => "Steam (2)",
                BackendKind.Eos => "EOS (3，不支持)",
                _ => "等待识别",
            };
            _frame.Text = snapshot.OnlineFrame == uint.MaxValue ? "—" : snapshot.OnlineFrame.ToString();
            _peers.Text = $"本地 {PeerText(snapshot.LocalPeerToken)} / 远端 {PeerText(snapshot.RemotePeerToken)}";
            _buildHash.Text = snapshot.BuildHash.All(ch => ch == '0') ? "—" : snapshot.BuildHash[..16] + "…";
            _channelCalls.Text = snapshot.ChannelFdCalls.ToString();
            _channelCalls.ForeColor = snapshot.ChannelFdCalls == 0 ? Color.DarkGreen : Color.DarkRed;
            _error.Text = snapshot.ErrorCode == 0 ? "无" : $"{snapshot.ErrorCode}: {snapshot.ErrorDetail}";
            _error.ForeColor = snapshot.ErrorCode == 0 ? SystemColors.ControlText : Color.DarkRed;
            _footer.Text = $"PID {_sessionPid} · {snapshot.Status} · 覆盖事件 {snapshot.OverwrittenEvents} · {Path.GetFileName(_session.LogPath)}";
            foreach (IpcEventRecord item in _session.DrainEvents())
            {
                AppendLog($"#{item.Sequence} F={item.OnlineFrame} T={item.Type} {item.Message}");
            }
        }
        catch (Exception exception)
        {
            AppendLog($"GUI: IPC 读取失败：{exception.Message}");
            DisposeSession();
            ClearStatus();
        }
        UpdateButtons();
    }

    private static string RuntimeText(RuntimeState state) => state switch
    {
        RuntimeState.Initializing => "初始化中",
        RuntimeState.Dormant => "DORMANT（未启动 sidecar）",
        RuntimeState.FailedPreActive => "激活前失败（原版继续）",
        RuntimeState.FailedFatal => "致命失败",
        RuntimeState.Unloading => "卸载中",
        RuntimeState.Unloaded => "已卸载",
        _ => state.ToString(),
    };

    private static string CompatibilityText(CompatibilityState state) => state switch
    {
        CompatibilityState.Checking => "检查中",
        CompatibilityState.Ready => "Steam 双 peer 已就绪",
        CompatibilityState.WaitingForSteam => "等待 Steam 后端",
        CompatibilityState.WaitingForRoster => "等待双 peer roster",
        CompatibilityState.Unsupported => "不支持（fail closed）",
        _ => "未知",
    };

    private static string PeerText(ulong value) => value == 0 ? "—" : $"…{value % 1_000_000:D6}";

    private void AppendLog(string text)
    {
        if (_events.TextLength > 200_000) _events.Text = _events.Text[^100_000..];
        _events.AppendText($"{DateTime.Now:HH:mm:ss.fff}  {text}{Environment.NewLine}");
    }

    private void ShowError(string title, Exception exception)
    {
        AppendLog($"GUI: {title}：{exception.Message}");
        MessageBox.Show(this, exception.Message, title, MessageBoxButtons.OK, MessageBoxIcon.Error);
    }

    private void SetBusy(bool busy, string footer)
    {
        _busy = busy;
        _footer.Text = footer;
        UpdateButtons();
    }

    private void UpdateButtons()
    {
        bool selected = SelectedProcess is not null;
        _refresh.Enabled = !_busy && _session is null;
        _browse.Enabled = !_busy && _session is null;
        _dllPath.ReadOnly = _busy || _session is not null;
        _processes.Enabled = !_busy && _session is null;
        _inject.Enabled = !_busy && selected && _session is null;
        _unload.Enabled = !_busy && selected && (_session is not null ||
            (SelectedProcess is { } process && InjectorService.IsModuleLoaded(process.Id)));
    }

    private void ClearStatus()
    {
        foreach (Label label in new[] { _runtime, _compatibility, _backend, _frame, _peers,
                     _buildHash, _channelCalls, _error })
        {
            label.Text = "—";
            label.ForeColor = SystemColors.ControlText;
        }
    }

    private void DisposeSession()
    {
        _session?.Dispose();
        _session = null;
        _sessionPid = 0;
        _activeDllPath = null;
    }

    private void OnFormClosing(object? sender, FormClosingEventArgs eventArgs)
    {
        _timer.Stop();
        if (_sessionPid != 0 && InjectorService.IsModuleLoaded(_sessionPid))
        {
            DialogResult result = MessageBox.Show(this,
                "Native DLL 仍在游戏中加载。关闭 GUI 不会强制卸载，且关闭期间事件环可能覆盖。\n\n仍要关闭吗？",
                "DLL 仍在运行", MessageBoxButtons.YesNo, MessageBoxIcon.Warning,
                MessageBoxDefaultButton.Button2);
            if (result != DialogResult.Yes)
            {
                eventArgs.Cancel = true;
                _timer.Start();
                return;
            }
        }
        DisposeSession();
    }
}
