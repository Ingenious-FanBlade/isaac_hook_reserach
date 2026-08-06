using System.Diagnostics;

namespace IsaacSyncV2.Injector;

internal sealed class MainForm : Form
{
    private sealed record ProcessItem(uint Id)
    {
        public override string ToString() => $"isaac-ng.exe (PID {Id})";
    }

    private readonly ComboBox _processes = new()
        { DropDownStyle = ComboBoxStyle.DropDownList, Dock = DockStyle.Fill };
    private readonly TextBox _dllPath = new() { Dock = DockStyle.Fill };
    private readonly Button _refresh = new() { Text = "刷新进程", AutoSize = true };
    private readonly Button _browse = new() { Text = "浏览…", AutoSize = true };
    private readonly Button _inject = new() { Text = "注入 V2", AutoSize = true };
    private readonly Button _unload = new() { Text = "安全卸载", AutoSize = true };
    private readonly Label _runtime = ValueLabel();
    private readonly Label _compatibility = ValueLabel();
    private readonly Label _backend = ValueLabel();
    private readonly Label _peers = ValueLabel();
    private readonly Label _manifest = ValueLabel();
    private readonly Label _sessionInfo = ValueLabel();
    private readonly Label _progress = ValueLabel();
    private readonly Label _packets = ValueLabel();
    private readonly Label _records = ValueLabel();
    private readonly Label _operations = ValueLabel();
    private readonly Label _dispatch = ValueLabel();
    private readonly Label _stall = ValueLabel();
    private readonly Label _channel = ValueLabel();
    private readonly Label _error = ValueLabel();
    private readonly TextBox _events = new()
    {
        Dock = DockStyle.Fill, Multiline = true, ReadOnly = true,
        ScrollBars = ScrollBars.Both, WordWrap = false,
        Font = new Font(FontFamily.GenericMonospace, 9),
    };
    private readonly ToolStripStatusLabel _footer = new()
        { Spring = true, TextAlign = ContentAlignment.MiddleLeft };
    private readonly System.Windows.Forms.Timer _timer = new() { Interval = 250 };
    private IpcSession? _session;
    private uint _sessionPid;
    private string? _activeDllPath;
    private bool _busy;
    private bool _polling;

    public MainForm()
    {
        Text = "Isaac Sync V2 注入器 — M5 multi-peer deterministic dispatch";
        StartPosition = FormStartPosition.CenterScreen;
        MinimumSize = new Size(980, 680);
        Size = new Size(1180, 820);
        _dllPath.Text = Path.Combine(AppContext.BaseDirectory, "IsaacSyncV2.Native.dll");
        BuildLayout();
        WireEvents();
    }

    private static Label ValueLabel() => new()
    {
        AutoSize = true, Dock = DockStyle.Fill, Text = "—",
        Padding = new Padding(0, 4, 0, 4),
    };

    private void BuildLayout()
    {
        var root = new TableLayoutPanel
        {
            Dock = DockStyle.Fill, ColumnCount = 1, RowCount = 4, Padding = new Padding(12),
        };
        root.RowStyles.Add(new RowStyle(SizeType.AutoSize));
        root.RowStyles.Add(new RowStyle(SizeType.AutoSize));
        root.RowStyles.Add(new RowStyle(SizeType.AutoSize));
        root.RowStyles.Add(new RowStyle(SizeType.Percent, 100));

        var warning = new Label
        {
            Text = "重要：全部 2–4 端必须部署 out/M5 的相同 DLL、GUI 与 Mod（protocol v3 / IPC ABI 4）；不得与 M4 混用。",
            AutoSize = true, Dock = DockStyle.Fill, ForeColor = Color.DarkRed,
            Font = new Font(SystemFonts.DefaultFont, FontStyle.Bold), Padding = new Padding(4, 4, 4, 8),
        };

        var controls = new GroupBox { Text = "目标与注入", Dock = DockStyle.Top, AutoSize = true };
        var controlGrid = new TableLayoutPanel
        {
            Dock = DockStyle.Fill, AutoSize = true, ColumnCount = 4, Padding = new Padding(8),
        };
        controlGrid.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        controlGrid.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        controlGrid.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        controlGrid.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        controlGrid.Controls.Add(FieldName("游戏进程"), 0, 0);
        controlGrid.Controls.Add(_processes, 1, 0);
        controlGrid.Controls.Add(_refresh, 2, 0);
        var actions = new FlowLayoutPanel { AutoSize = true, WrapContents = false, Dock = DockStyle.Fill };
        actions.Controls.AddRange([_inject, _unload]);
        controlGrid.Controls.Add(actions, 3, 0);
        controlGrid.Controls.Add(FieldName("Native DLL"), 0, 1);
        controlGrid.Controls.Add(_dllPath, 1, 1);
        controlGrid.SetColumnSpan(_dllPath, 2);
        controlGrid.Controls.Add(_browse, 3, 1);
        controls.Controls.Add(controlGrid);

        var status = new GroupBox { Text = "V2/M5 群组监控（Start/Send 仅由 Mod 发起）", Dock = DockStyle.Top, AutoSize = true };
        var statusGrid = new TableLayoutPanel
        {
            Dock = DockStyle.Fill, AutoSize = true, ColumnCount = 4, Padding = new Padding(8),
        };
        statusGrid.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        statusGrid.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 50));
        statusGrid.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        statusGrid.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 50));
        AddStatus(statusGrid, 0, "Runtime", _runtime, "兼容性", _compatibility);
        AddStatus(statusGrid, 1, "后端 / frame", _backend, "Peer（脱敏）", _peers);
        AddStatus(statusGrid, 2, "Manifest", _manifest, "Session / activation", _sessionInfo);
        AddStatus(statusGrid, 3, "Frame store", _progress, "Packet / batch", _packets);
        AddStatus(statusGrid, 4, "Record", _records, "Stall", _stall);
        AddStatus(statusGrid, 5, "Channel 0xFD", _channel, "错误", _error);
        AddStatus(statusGrid, 6, "Send / pending", _operations, "Dispatch", _dispatch);
        status.Controls.Add(statusGrid);

        var log = new GroupBox { Text = "IPC 事件（持续写入具名字段 JSONL）", Dock = DockStyle.Fill };
        log.Controls.Add(_events);
        root.Controls.Add(warning, 0, 0);
        root.Controls.Add(controls, 0, 1);
        root.Controls.Add(status, 0, 2);
        root.Controls.Add(log, 0, 3);
        var strip = new StatusStrip();
        strip.Items.Add(_footer);
        Controls.Add(root);
        Controls.Add(strip);
    }

    private static Label FieldName(string text) => new()
        { Text = text, AutoSize = true, Anchor = AnchorStyles.Left };

    private static void AddStatus(TableLayoutPanel panel, int row, string leftName, Control left,
        string rightName, Control right)
    {
        panel.Controls.Add(FieldName(leftName), 0, row);
        panel.Controls.Add(left, 1, row);
        panel.Controls.Add(FieldName(rightName), 2, row);
        panel.Controls.Add(right, 3, row);
    }

    private void WireEvents()
    {
        Load += (_, _) => { RefreshProcesses(); _timer.Start(); };
        _refresh.Click += (_, _) => RefreshProcesses();
        _browse.Click += (_, _) => BrowseDll();
        _inject.Click += async (_, _) => await InjectAsync();
        _unload.Click += async (_, _) => await UnloadAsync();
        _processes.SelectedIndexChanged += (_, _) => TryAttachSelected();
        _timer.Tick += async (_, _) => await PollIpcAsync();
        FormClosing += OnFormClosing;
    }

    private ProcessItem? SelectedProcess => _processes.SelectedItem as ProcessItem;

    private void RefreshProcesses()
    {
        uint selected = SelectedProcess?.Id ?? _sessionPid;
        ProcessItem[] items = Process.GetProcessesByName("isaac-ng")
            .Select(process =>
            {
                try { return new ProcessItem((uint)process.Id); }
                finally { process.Dispose(); }
            })
            .OrderBy(item => item.Id).ToArray();
        _processes.BeginUpdate();
        _processes.Items.Clear();
        _processes.Items.AddRange(items);
        _processes.EndUpdate();
        if (items.Length != 0)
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
            Filter = "Isaac Sync V2 Native DLL|IsaacSyncV2.Native.dll|DLL|*.dll",
            FileName = _dllPath.Text, CheckFileExists = true,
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
        SetBusy(true, "正在验证 x86 目标并注入 V2…");
        try
        {
            DisposeSession();
            _session = await Task.Run(() => InjectorService.Inject(process.Id, _dllPath.Text));
            _sessionPid = process.Id;
            _activeDllPath = Path.GetFullPath(_dllPath.Text);
            AppendLog($"GUI: V2 注入完成；JSONL: {_session.LogPath}");
            await PollIpcAsync();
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
        uint pid = _sessionPid != 0 ? _sessionPid : SelectedProcess?.Id ?? 0;
        if (pid == 0) return;
        SetBusy(true, "正在请求 Lua 清理与安全卸载…");
        try
        {
            await Task.Run(() => InjectorService.Unload(pid, _activeDllPath ?? _dllPath.Text));
            await PollIpcAsync();
            AppendLog("GUI: V2 Native DLL 已安全卸载。");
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
        if (_busy || _session is not null || SelectedProcess is not { } process) return;
        try
        {
            if (!InjectorService.IsModuleLoaded(process.Id)) return;
            _session = IpcSession.Open(process.Id);
            _sessionPid = process.Id;
            _activeDllPath = Path.GetFullPath(_dllPath.Text);
            AppendLog($"GUI: 重连 V2 IPC；JSONL: {_session.LogPath}");
            _ = PollIpcAsync();
        }
        catch (FileNotFoundException)
        {
        }
        catch (Exception exception)
        {
            AppendLog($"GUI: 无法连接现有 V2 IPC：{exception.Message}");
        }
        UpdateButtons();
    }

    private async Task PollIpcAsync()
    {
        if (_polling || _busy) return;
        if (_session is null) { TryAttachSelected(); return; }
        IpcSession current = _session;
        _polling = true;
        try
        {
            var poll = await Task.Run(() =>
                (Snapshot: current.ReadSnapshot(), Events: current.DrainEvents()));
            if (!ReferenceEquals(current, _session)) return;
            IpcSnapshot s = poll.Snapshot;
            _runtime.Text = RuntimeText(s.Runtime);
            _compatibility.Text = CompatibilityText(s.Compatibility);
            _backend.Text = $"{BackendText(s.Backend)} / {FrameText(s.OnlineFrame)}";
            _peers.Text = s.PeerCount is < 2 or > 4
                ? "roster 未冻结"
                : $"N={s.PeerCount} local=S{SlotText(s.LocalSlot)} coord=S{SlotText(s.CoordinatorSlot)} · " +
                  SlotSummary(s.PeerCount, slot => $"S{slot}:{PeerText(s.PeerTokens[slot])}");
            _manifest.Text = $"{s.ManifestCount} 项 / {ShortHash(s.ManifestHash)} / handler={s.HandlerInvocations}";
            _sessionInfo.Text = $"{ShortHash(s.SessionId)} / activation {FrameText(s.ActivationFrame)} · " +
                $"frozen=0x{s.FrozenSlotMask:X} ready=0x{s.ActivationReadyMask:X} fanout=0x{s.FanoutPendingMask:X}";
            _progress.Text = $"sealed {FrameText(s.SealedThrough)} · min recv {FrameText(s.ReceivedThrough)} · consumed {FrameText(s.ConsumedThrough)} · " +
                SlotSummary(s.PeerCount, slot => $"S{slot}:{FrameText(s.ReceivedThroughBySlot[slot])}");
            _packets.Text = $"包 ↑{s.PacketsSent} ↓{s.PacketsReceived} 拒{s.PacketsRejected} · 批 ↑{s.BatchesSent} ↓{s.BatchesReceived} · " +
                SlotSummary(s.PeerCount, slot => $"S{slot}↑{s.PacketsSentBySlot[slot]}/↓{s.PacketsReceivedBySlot[slot]}");
            _records.Text = $"↑{s.RecordsSent} ↓{s.RecordsReceived} · duplicate {s.DuplicateRecords} · retry {s.FanoutRetryCount} · " +
                SlotSummary(s.PeerCount, slot => $"S{slot}:R{s.RecordsReceivedBySlot[slot]}/D{s.HandlerInvocationsBySlot[slot]}");
            _operations.Text = $"接受{s.SendAccepted} 拒绝{s.SendRejected} · pending {s.PendingLocalRecords} · 非空↑{s.NonEmptySent} ↓{s.NonEmptyReceived} · last target {FrameText(s.LastSendTarget)} / err {s.LastSendRejectError}";
            _dispatch.Text = $"handler {s.HandlerInvocations} / fail {s.DispatchFailures} · guard {s.DispatchGuard}@{FrameText(s.DispatchGuardFrame)} · last {FrameText(s.LastDispatchFrame)}/S{(s.LastDispatchSlot == uint.MaxValue ? "—" : s.LastDispatchSlot)} P{s.LastDispatchPort:X4} O{s.LastDispatchOpcode} V{s.LastDispatchPayload}";
            _stall.Text = $"frame {FrameText(s.StallFrame)} · retry {s.StallRetries} · {s.StallCurrentMs}ms / 总{s.StallTotalMs}ms / 最大{s.StallMaxMs}ms";
            _channel.Text = $"总{s.ChannelFdCalls} · send {s.ChannelFdSends} · poll {s.ChannelFdPolls} · recv {s.ChannelFdReceives}";
            _error.Text = s.ErrorCode == 0 ? "无" : $"{s.ErrorCode}: {s.ErrorDetail}";
            _error.ForeColor = s.ErrorCode == 0 ? SystemColors.ControlText : Color.DarkRed;
            _footer.Text = $"PID {_sessionPid} · {s.Status} · 覆盖事件 {s.OverwrittenEvents} · {Path.GetFileName(_session.LogPath)}";
            foreach (IpcEventRecord item in poll.Events)
                AppendLog($"#{item.Sequence} F={item.OnlineFrame} T={item.Type} M={item.MessageSequence}" +
                    (item.RecipientSlot == uint.MaxValue ? $" S{SlotText(item.SenderSlot)}" :
                        $" S{SlotText(item.SenderSlot)}→S{SlotText(item.RecipientSlot)}") +
                    (item.Port == 0 ? string.Empty : $" op=({item.OperationFrame},S{item.SenderSlot},{item.Port:X4},{item.Opcode},{item.Payload})") +
                    $" {item.Message}");
        }
        catch (Exception exception)
        {
            AppendLog($"GUI: IPC 读取失败：{exception.Message}");
            DisposeSession();
            ClearStatus();
        }
        finally
        {
            _polling = false;
        }
        UpdateButtons();
    }

    private static string SlotText(uint slot) => slot == uint.MaxValue ? "—" : slot.ToString();

    private static string SlotSummary(uint peerCount, Func<int, string> formatter) =>
        peerCount is >= 2 and <= 4
            ? string.Join(" ", Enumerable.Range(0, (int)peerCount).Select(formatter))
            : "—";

    private static string RuntimeText(RuntimeState state) => state switch
    {
        RuntimeState.Dormant => "DORMANT",
        RuntimeState.Discovering => "DISCOVERING",
        RuntimeState.Hello => "HELLO",
        RuntimeState.Warmup => "WARMUP",
        RuntimeState.Active => "ACTIVE",
        RuntimeState.FailedPreActive => "FAILED_PRE_ACTIVE（原版继续）",
        RuntimeState.FailedFatal => "FAILED_FATAL（frame 停止）",
        _ => state.ToString(),
    };

    private static string CompatibilityText(CompatibilityState state) => state switch
    {
        CompatibilityState.Ready => "Steam 双 peer Ready",
        CompatibilityState.WaitingForSteam => "等待 Steam",
        CompatibilityState.WaitingForRoster => "等待双 peer roster",
        CompatibilityState.Unsupported => "不支持（fail closed）",
        _ => state.ToString(),
    };

    private static string BackendText(BackendKind value) => value switch
        { BackendKind.Steam => "Steam (2)", BackendKind.Eos => "EOS（不支持）", _ => "未识别" };
    private static string FrameText(uint value) => value == uint.MaxValue ? "—" : value.ToString();
    private static string PeerText(ulong value) => value == 0 ? "—" : $"…{value % 1_000_000:D6}";
    private static string ShortHash(string value) => value.All(ch => ch == '0') ? "—" : value[..12] + "…";

    private void AppendLog(string text)
    {
        if (_events.TextLength > 300_000) _events.Text = _events.Text[^150_000..];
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
        foreach (Label label in new[] { _runtime, _compatibility, _backend, _peers,
                     _manifest, _sessionInfo, _progress, _packets, _records, _operations,
                     _dispatch, _stall, _channel, _error })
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
                "V2 Native DLL 仍在游戏中加载。关闭 GUI 不会强制卸载，事件环可能覆盖。\n\n仍要关闭吗？",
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
