using System.IO.MemoryMappedFiles;
using System.Text;
using System.Text.Json;

namespace IsaacSyncV2.Injector;

internal enum RuntimeState
{
    Empty = 0, Initializing = 1, Dormant = 2, Discovering = 3, Hello = 4,
    Warmup = 5, Active = 6, Stopping = 7, Stopped = 8,
    FailedPreActive = 9, FailedFatal = 10, Unloading = 11, Unloaded = 12,
}

internal enum CompatibilityState
{
    Unknown = 0, Checking = 1, Ready = 2, WaitingForSteam = 3,
    WaitingForRoster = 4, Unsupported = 5,
}

internal enum BackendKind { Unknown = 0, Steam = 2, Eos = 3 }

internal enum TestCommandResult
{
    None = 0, Accepted = 1, NotActive = 2, WrongManifest = 3,
    InvalidDelay = 4, Busy = 5,
}

internal enum DispatchGuardState
{
    Idle = 0, Prepared = 1, Dispatched = 2, Failed = 3,
}

internal sealed record IpcSnapshot(
    RuntimeState Runtime,
    CompatibilityState Compatibility,
    int ErrorCode,
    BackendKind Backend,
    uint OnlineFrame,
    uint Flags,
    long ChannelFdCalls,
    long ChannelFdSends,
    long ChannelFdPolls,
    long ChannelFdReceives,
    long PacketsSent,
    long PacketsReceived,
    long PacketsRejected,
    long BatchesSent,
    long BatchesReceived,
    long RecordsSent,
    long RecordsReceived,
    long DuplicateRecords,
    long HandlerInvocations,
    ulong LocalPeerToken,
    ulong RemotePeerToken,
    uint MainThreadId,
    uint ManifestCount,
    uint ActivationFrame,
    uint SealedThrough,
    uint ReceivedThrough,
    uint ConsumedThrough,
    uint StallFrame,
    int StallRetries,
    int StallCurrentMs,
    long StallTotalMs,
    long StallMaxMs,
    string BuildHash,
    string ManifestHash,
    string SessionId,
    string Status,
    string ErrorDetail,
    long OverwrittenEvents,
    long SendAccepted,
    long SendRejected,
    long PendingLocalRecords,
    long NonEmptySent,
    long NonEmptyReceived,
    long DispatchFailures,
    uint LastSendTarget,
    int LastSendRejectError,
    uint DispatchGuardFrame,
    DispatchGuardState DispatchGuard,
    uint LastDispatchFrame,
    uint LastDispatchSlot,
    ushort LastDispatchPort,
    ushort LastDispatchOpcode,
    int LastDispatchPayload,
    uint PeerCount,
    uint LocalSlot,
    uint CoordinatorSlot,
    uint FrozenSlotMask,
    uint ActivationReadyMask,
    uint FanoutPendingMask,
    ulong[] PeerTokens,
    uint[] ReceivedThroughBySlot,
    long[] NextReceiveSequenceBySlot,
    long[] PacketsSentBySlot,
    long[] PacketsReceivedBySlot,
    long[] RecordsReceivedBySlot,
    long[] HandlerInvocationsBySlot,
    long FanoutRetryCount);

internal sealed record IpcEventRecord(
    long Sequence,
    long Qpc,
    uint Type,
    uint State,
    uint Error,
    uint OnlineFrame,
    ulong MessageSequence,
    ulong SessionToken,
    ulong PeerToken,
    ulong Value0,
    ulong Value1,
    uint Crc32,
    ushort Kind,
    ushort Count,
    uint OperationFrame,
    uint SenderSlot,
    uint RecipientSlot,
    ushort Port,
    ushort Opcode,
    int Payload,
    string Message)
{
    public string ToJson() => JsonSerializer.Serialize(new
    {
        sequence = Sequence,
        qpc = Qpc,
        eventType = Type,
        state = State,
        error = Error,
        onlineFrame = OnlineFrame,
        messageSequence = MessageSequence,
        sessionToken = SessionToken,
        peerToken = PeerToken,
        frameFirst = Value0,
        packetBytes = Value1,
        crc32 = Crc32,
        messageKind = Kind,
        recordCount = Count,
        operationFrame = OperationFrame,
        senderSlot = SenderSlot,
        recipientSlot = RecipientSlot,
        port = Port,
        opcode = Opcode,
        payload = Payload,
        message = Message,
    });
}

internal static class IpcLayout
{
    public const uint Magic = 0x354D5349;
    public const uint AbiVersion = 4;
    public const int SharedSize = 1901648;
    public const int EventCapacity = 8192;
    public const int EventOffset = 1104;
    public const int EventSize = 232;
    public const string MappingPrefix = @"Local\IsaacSyncV2.M5.";
}

internal sealed class IpcSession : IDisposable
{
    private readonly MemoryMappedFile _mapping;
    private readonly MemoryMappedViewAccessor _view;
    private readonly StreamWriter _log;
    private readonly object _sync = new();
    private long _nextSequence = 1;
    private bool _disposed;

    private IpcSession(uint processId, MemoryMappedFile mapping, MemoryMappedViewAccessor view)
    {
        ProcessId = processId;
        _mapping = mapping;
        _view = view;
        string directory = Path.Combine(AppContext.BaseDirectory, "logs");
        Directory.CreateDirectory(directory);
        LogPath = Path.Combine(directory,
            $"isaac-sync-v2-m5-{processId}-{DateTime.Now:yyyyMMdd-HHmmss-fff}.jsonl");
        _log = new StreamWriter(LogPath, append: false, new UTF8Encoding(false)) { AutoFlush = true };
    }

    public uint ProcessId { get; }
    public string LogPath { get; }

    public static IpcSession Create(uint processId)
    {
        string name = IpcLayout.MappingPrefix + processId;
        MemoryMappedFile mapping = MemoryMappedFile.CreateOrOpen(
            name, IpcLayout.SharedSize, MemoryMappedFileAccess.ReadWrite);
        MemoryMappedViewAccessor view = mapping.CreateViewAccessor(
            0, IpcLayout.SharedSize, MemoryMappedFileAccess.ReadWrite);
        try
        {
            byte[] empty = new byte[IpcLayout.SharedSize];
            view.WriteArray(0, empty, 0, empty.Length);
            view.Write(0, IpcLayout.Magic);
            view.Write(4, IpcLayout.AbiVersion);
            view.Write(8, (uint)IpcLayout.SharedSize);
            view.Write(12, processId);
            view.Flush();
            return new IpcSession(processId, mapping, view);
        }
        catch
        {
            view.Dispose();
            mapping.Dispose();
            throw;
        }
    }

    public static IpcSession Open(uint processId)
    {
        string name = IpcLayout.MappingPrefix + processId;
        MemoryMappedFile mapping = MemoryMappedFile.OpenExisting(
            name, MemoryMappedFileRights.ReadWrite);
        MemoryMappedViewAccessor view = mapping.CreateViewAccessor(
            0, IpcLayout.SharedSize, MemoryMappedFileAccess.ReadWrite);
        try
        {
            ValidateHeader(view, processId);
            return new IpcSession(processId, mapping, view);
        }
        catch
        {
            view.Dispose();
            mapping.Dispose();
            throw;
        }
    }

    private static void ValidateHeader(MemoryMappedViewAccessor view, uint processId)
    {
        if (view.ReadUInt32(0) != IpcLayout.Magic ||
            view.ReadUInt32(4) != IpcLayout.AbiVersion ||
            view.ReadUInt32(8) != IpcLayout.SharedSize ||
            view.ReadUInt32(12) != processId)
        {
            throw new InvalidDataException("共享内存不是 Isaac Sync V2/M5 / ABI 4。");
        }
    }

    public IpcSnapshot ReadSnapshot()
    {
        lock (_sync)
        {
            ThrowIfDisposed();
            return new IpcSnapshot(
                (RuntimeState)_view.ReadInt32(16),
                (CompatibilityState)_view.ReadInt32(20),
                _view.ReadInt32(24),
                (BackendKind)_view.ReadUInt32(28),
                _view.ReadUInt32(32),
                _view.ReadUInt32(36),
                _view.ReadInt64(56), _view.ReadInt64(64), _view.ReadInt64(72), _view.ReadInt64(80),
                _view.ReadInt64(88), _view.ReadInt64(96), _view.ReadInt64(104),
                _view.ReadInt64(112), _view.ReadInt64(120),
                _view.ReadInt64(128), _view.ReadInt64(136), _view.ReadInt64(144),
                _view.ReadInt64(152), _view.ReadUInt64(160), _view.ReadUInt64(168),
                _view.ReadUInt32(180), _view.ReadUInt32(184),
                _view.ReadUInt32(188), _view.ReadUInt32(192), _view.ReadUInt32(196),
                _view.ReadUInt32(200), _view.ReadUInt32(204), _view.ReadInt32(208),
                _view.ReadInt32(212), _view.ReadInt64(216), _view.ReadInt64(224),
                ReadHex(256, 32), ReadHex(288, 32), ReadHex(320, 16),
                ReadUtf8(336, 192), ReadUtf8(528, 256), _view.ReadInt64(48),
                _view.ReadInt64(784), _view.ReadInt64(792), _view.ReadInt64(800),
                _view.ReadInt64(808), _view.ReadInt64(816), _view.ReadInt64(824),
                _view.ReadUInt32(832), _view.ReadInt32(836), _view.ReadUInt32(840),
                (DispatchGuardState)_view.ReadInt32(844), _view.ReadUInt32(848),
                _view.ReadUInt32(852), _view.ReadUInt16(856), _view.ReadUInt16(858),
                _view.ReadInt32(860),
                _view.ReadUInt32(864), _view.ReadUInt32(868), _view.ReadUInt32(872),
                _view.ReadUInt32(876), _view.ReadUInt32(880), _view.ReadUInt32(884),
                ReadUInt64Array(888, 4), ReadUInt32Array(920, 4),
                ReadInt64Array(936, 4), ReadInt64Array(968, 4),
                ReadInt64Array(1000, 4), ReadInt64Array(1032, 4),
                ReadInt64Array(1064, 4), _view.ReadInt64(1096));
        }
    }

    public IReadOnlyList<IpcEventRecord> DrainEvents()
    {
        lock (_sync)
        {
            ThrowIfDisposed();
            var records = new List<IpcEventRecord>();
            long last = _view.ReadInt64(40);
            if (last - _nextSequence >= IpcLayout.EventCapacity)
                _nextSequence = last - IpcLayout.EventCapacity + 1;
            while (_nextSequence <= last)
            {
                int offset = IpcLayout.EventOffset +
                    (int)((_nextSequence - 1) % IpcLayout.EventCapacity) * IpcLayout.EventSize;
                long published = _view.ReadInt64(offset);
                if (published != _nextSequence) break;
                var record = new IpcEventRecord(
                    published, _view.ReadInt64(offset + 8), _view.ReadUInt32(offset + 16),
                    _view.ReadUInt32(offset + 20), _view.ReadUInt32(offset + 24),
                    _view.ReadUInt32(offset + 28), _view.ReadUInt64(offset + 32),
                    _view.ReadUInt64(offset + 40), _view.ReadUInt64(offset + 48),
                    _view.ReadUInt64(offset + 56), _view.ReadUInt64(offset + 64),
                    _view.ReadUInt32(offset + 72), _view.ReadUInt16(offset + 76),
                    _view.ReadUInt16(offset + 78), _view.ReadUInt32(offset + 80),
                    _view.ReadUInt32(offset + 84), _view.ReadUInt32(offset + 88),
                    _view.ReadUInt16(offset + 92), _view.ReadUInt16(offset + 94),
                    _view.ReadInt32(offset + 96), ReadUtf8(offset + 100, 128));
                if (_view.ReadInt64(offset) != published) break;
                records.Add(record);
                _log.WriteLine(record.ToJson());
                _nextSequence++;
            }
            return records;
        }
    }

    public TestCommandResult RequestTestDelay(int milliseconds, TimeSpan timeout)
    {
        lock (_sync)
        {
            ThrowIfDisposed();
            if (milliseconds is < 1 or > 1000)
                throw new ArgumentOutOfRangeException(nameof(milliseconds), "延迟必须在 1–1000 ms。");
            long command = _view.ReadInt64(232);
            long ack = _view.ReadInt64(240);
            if (command != ack) throw new InvalidOperationException("已有尚未确认的测试命令。");
            command = command == long.MaxValue ? 1 : command + 1;
            _view.Write(248, milliseconds);
            _view.Write(252, (int)TestCommandResult.None);
            _view.Write(232, command);
            _view.Flush();
            DateTime deadline = DateTime.UtcNow + timeout;
            while (DateTime.UtcNow < deadline)
            {
                if (_view.ReadInt64(240) == command)
                    return (TestCommandResult)_view.ReadInt32(252);
                Thread.Sleep(10);
            }
            throw new TimeoutException("2 秒内未收到 V2 test command ack。");
        }
    }

    private string ReadHex(int offset, int count)
    {
        byte[] bytes = new byte[count];
        _view.ReadArray(offset, bytes, 0, bytes.Length);
        return Convert.ToHexString(bytes);
    }

    private string ReadUtf8(int offset, int capacity)
    {
        byte[] bytes = new byte[capacity];
        _view.ReadArray(offset, bytes, 0, bytes.Length);
        int length = Array.IndexOf(bytes, (byte)0);
        if (length < 0) length = bytes.Length;
        return Encoding.UTF8.GetString(bytes, 0, length);
    }

    private ulong[] ReadUInt64Array(int offset, int count)
    {
        var result = new ulong[count];
        for (int index = 0; index < count; ++index)
            result[index] = _view.ReadUInt64(offset + index * sizeof(ulong));
        return result;
    }

    private uint[] ReadUInt32Array(int offset, int count)
    {
        var result = new uint[count];
        for (int index = 0; index < count; ++index)
            result[index] = _view.ReadUInt32(offset + index * sizeof(uint));
        return result;
    }

    private long[] ReadInt64Array(int offset, int count)
    {
        var result = new long[count];
        for (int index = 0; index < count; ++index)
            result[index] = _view.ReadInt64(offset + index * sizeof(long));
        return result;
    }

    private void ThrowIfDisposed() => ObjectDisposedException.ThrowIf(_disposed, this);

    public void Dispose()
    {
        lock (_sync)
        {
            if (_disposed) return;
            _disposed = true;
            _log.Dispose();
            _view.Dispose();
            _mapping.Dispose();
        }
    }
}
