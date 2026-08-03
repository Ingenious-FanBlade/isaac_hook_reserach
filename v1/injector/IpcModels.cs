using System.IO.MemoryMappedFiles;
using System.Text;
using System.Text.Json;

namespace IsaacSync.Injector;

internal enum RuntimeState
{
    Empty = 0,
    Initializing = 1,
    Dormant = 2,
    Discovering = 3,
    Hello = 4,
    Warmup = 5,
    Active = 6,
    Stopping = 7,
    Stopped = 8,
    FailedPreActive = 9,
    FailedFatal = 10,
    Unloading = 11,
    Unloaded = 12,
}

internal enum CompatibilityState
{
    Unknown = 0,
    Checking = 1,
    Ready = 2,
    WaitingForSteam = 3,
    WaitingForRoster = 4,
    Unsupported = 5,
}

internal enum BackendKind
{
    Unknown = 0,
    Steam = 2,
    Eos = 3,
}

internal sealed record IpcSnapshot(
    RuntimeState Runtime,
    CompatibilityState Compatibility,
    int ErrorCode,
    BackendKind Backend,
    uint OnlineFrame,
    long ChannelFdCalls,
    ulong LocalPeerToken,
    ulong RemotePeerToken,
    uint MainThreadId,
    string BuildHash,
    string Status,
    string ErrorDetail,
    long OverwrittenEvents);

internal sealed record IpcEventRecord(
    long Sequence,
    long Qpc,
    uint Type,
    uint State,
    uint Error,
    uint OnlineFrame,
    ulong Value0,
    ulong Value1,
    string Message)
{
    public string ToJson() => JsonSerializer.Serialize(new
    {
        sequence = Sequence,
        qpc = Qpc,
        type = Type,
        state = State,
        error = Error,
        onlineFrame = OnlineFrame,
        value0 = Value0,
        value1 = Value1,
        message = Message,
    });
}

internal static class IpcLayout
{
    public const uint Magic = 0x31565349;
    public const uint AbiVersion = 1;
    public const int SharedSize = 180792;
    public const int EventCapacity = 1024;
    public const int EventOffset = 568;
    public const int EventSize = 176;
    public const string MappingPrefix = @"Local\IsaacSyncV1.";
}

internal sealed class IpcSession : IDisposable
{
    private readonly MemoryMappedFile _mapping;
    private readonly MemoryMappedViewAccessor _view;
    private readonly StreamWriter _log;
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
            $"isaac-sync-v1-{processId}-{DateTime.Now:yyyyMMdd-HHmmss}.jsonl");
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
            if (view.ReadUInt32(0) != IpcLayout.Magic ||
                view.ReadUInt32(4) != IpcLayout.AbiVersion ||
                view.ReadUInt32(8) != IpcLayout.SharedSize ||
                view.ReadUInt32(12) != processId)
            {
                throw new InvalidDataException("共享内存 ABI 与 GUI 不兼容。");
            }
            return new IpcSession(processId, mapping, view);
        }
        catch
        {
            view.Dispose();
            mapping.Dispose();
            throw;
        }
    }

    public IpcSnapshot ReadSnapshot()
    {
        ThrowIfDisposed();
        byte[] hash = new byte[32];
        _view.ReadArray(88, hash, 0, hash.Length);
        return new IpcSnapshot(
            (RuntimeState)_view.ReadInt32(16),
            (CompatibilityState)_view.ReadInt32(20),
            _view.ReadInt32(24),
            (BackendKind)_view.ReadUInt32(28),
            _view.ReadUInt32(32),
            _view.ReadInt64(56),
            _view.ReadUInt64(64),
            _view.ReadUInt64(72),
            _view.ReadUInt32(84),
            Convert.ToHexString(hash),
            ReadUtf8(120, 192),
            ReadUtf8(312, 256),
            _view.ReadInt64(48));
    }

    public IReadOnlyList<IpcEventRecord> DrainEvents()
    {
        ThrowIfDisposed();
        var records = new List<IpcEventRecord>();
        long last = _view.ReadInt64(40);
        if (last - _nextSequence >= IpcLayout.EventCapacity)
        {
            _nextSequence = last - IpcLayout.EventCapacity + 1;
        }
        while (_nextSequence <= last)
        {
            int offset = IpcLayout.EventOffset +
                (int)((_nextSequence - 1) % IpcLayout.EventCapacity) * IpcLayout.EventSize;
            long published = _view.ReadInt64(offset);
            if (published != _nextSequence) break;
            var record = new IpcEventRecord(
                published,
                _view.ReadInt64(offset + 8),
                _view.ReadUInt32(offset + 16),
                _view.ReadUInt32(offset + 20),
                _view.ReadUInt32(offset + 24),
                _view.ReadUInt32(offset + 28),
                _view.ReadUInt64(offset + 32),
                _view.ReadUInt64(offset + 40),
                ReadUtf8(offset + 48, 128));
            if (_view.ReadInt64(offset) != published) break;
            records.Add(record);
            _log.WriteLine(record.ToJson());
            _nextSequence++;
        }
        return records;
    }

    private string ReadUtf8(int offset, int capacity)
    {
        byte[] bytes = new byte[capacity];
        _view.ReadArray(offset, bytes, 0, bytes.Length);
        int length = Array.IndexOf(bytes, (byte)0);
        if (length < 0) length = bytes.Length;
        return Encoding.UTF8.GetString(bytes, 0, length);
    }

    private void ThrowIfDisposed()
    {
        ObjectDisposedException.ThrowIf(_disposed, this);
    }

    public void Dispose()
    {
        if (_disposed) return;
        _disposed = true;
        _log.Dispose();
        _view.Dispose();
        _mapping.Dispose();
    }
}
