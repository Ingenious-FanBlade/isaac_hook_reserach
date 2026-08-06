using System.IO.MemoryMappedFiles;

namespace IsaacSyncV2.Injector;

internal static class InjectorSelfTest
{
    public static int Run(TextWriter output)
    {
        try
        {
            if (Environment.Is64BitProcess) return Fail(output, 10, "进程不是 x86");
            int[] actualLayout = [
                unchecked((int)IpcLayout.Magic), unchecked((int)IpcLayout.AbiVersion),
                IpcLayout.SharedSize, IpcLayout.EventOffset, IpcLayout.EventSize,
                IpcLayout.EventCapacity,
            ];
            int[] expectedLayout = [
                unchecked((int)0x354D5349u), 4, 1901648, 1104, 232, 8192,
            ];
            if (!actualLayout.SequenceEqual(expectedLayout))
                return Fail(output, 11, "C# IPC ABI 常量不匹配");

            uint pid = (uint)Environment.ProcessId;
            using IpcSession session = IpcSession.Create(pid);
            IpcSnapshot snapshot = session.ReadSnapshot();
            if (snapshot.Runtime != RuntimeState.Empty || snapshot.ChannelFdCalls != 0 ||
                snapshot.SendAccepted != 0 || snapshot.PendingLocalRecords != 0 ||
                snapshot.BuildHash.Length != 64 || snapshot.ManifestHash.Length != 64 ||
                snapshot.SessionId.Length != 32 || snapshot.PeerTokens.Length != 4 ||
                snapshot.ReceivedThroughBySlot.Length != 4 ||
                snapshot.NextReceiveSequenceBySlot.Length != 4)
                return Fail(output, 12, "共享映射初始快照异常");
            if (session.DrainEvents().Count != 0 || !File.Exists(session.LogPath))
                return Fail(output, 13, "事件环或 JSONL 初始化异常");
            if (InjectorService.IsModuleLoaded(pid))
                return Fail(output, 14, "当前进程被误识别为 Native DLL 目标");

            Task ack = Task.Run(() => AckOneCommand(pid));
            TestCommandResult result = session.RequestTestDelay(250, TimeSpan.FromSeconds(2));
            ack.GetAwaiter().GetResult();
            if (result != TestCommandResult.Accepted)
                return Fail(output, 15, "test command/ack 字段不匹配");

            PopulateWrappedEventRing(pid, IpcLayout.EventCapacity + 1);
            IReadOnlyList<IpcEventRecord> wrapped = session.DrainEvents();
            if (wrapped.Count != IpcLayout.EventCapacity || wrapped[0].Sequence != 2 ||
                wrapped[^1].Sequence != IpcLayout.EventCapacity + 1)
                return Fail(output, 16, "8192 项事件环覆盖读取不匹配");

            string testDirectory = Path.Combine(AppContext.BaseDirectory, "self-test-temp");
            Directory.CreateDirectory(testDirectory);
            if (!GroupLogAnalyzer.SelfTest(testDirectory))
                return Fail(output, 17, "group analyzer 合成日志未通过");
            Directory.Delete(testDirectory);
            output.WriteLine("Isaac Sync V2/M5 injector self-test passed");
            output.WriteLine($"  IPC ABI={IpcLayout.AbiVersion}, size={IpcLayout.SharedSize}, events={IpcLayout.EventCapacity}");
            return 0;
        }
        catch (Exception exception)
        {
            output.WriteLine($"self-test exception: {exception}");
            return 99;
        }
    }

    private static void AckOneCommand(uint pid)
    {
        using MemoryMappedFile mapping = MemoryMappedFile.OpenExisting(
            IpcLayout.MappingPrefix + pid, MemoryMappedFileRights.ReadWrite);
        using MemoryMappedViewAccessor view = mapping.CreateViewAccessor(
            0, IpcLayout.SharedSize, MemoryMappedFileAccess.ReadWrite);
        DateTime deadline = DateTime.UtcNow.AddSeconds(1);
        while (DateTime.UtcNow < deadline)
        {
            long command = view.ReadInt64(232);
            if (command != 0)
            {
                view.Write(252, (int)TestCommandResult.Accepted);
                view.Write(240, command);
                view.Flush();
                return;
            }
            Thread.Sleep(1);
        }
        throw new TimeoutException("self-test command 未发布");
    }

    private static void PopulateWrappedEventRing(uint pid, int count)
    {
        using MemoryMappedFile mapping = MemoryMappedFile.OpenExisting(
            IpcLayout.MappingPrefix + pid, MemoryMappedFileRights.ReadWrite);
        using MemoryMappedViewAccessor view = mapping.CreateViewAccessor(
            0, IpcLayout.SharedSize, MemoryMappedFileAccess.ReadWrite);
        for (long sequence = 1; sequence <= count; ++sequence)
        {
            int offset = IpcLayout.EventOffset +
                (int)((sequence - 1) % IpcLayout.EventCapacity) * IpcLayout.EventSize;
            view.Write(offset + 8, sequence * 10);
            view.Write(offset + 16, 1u);
            view.Write(offset + 20, 0u);
            view.Write(offset + 24, 0u);
            view.Write(offset + 28, uint.MaxValue);
            view.Write(offset, sequence);
        }
        view.Write(40, (long)count);
        view.Write(48, 1L);
        view.Flush();
    }

    private static int Fail(TextWriter output, int code, string message)
    {
        output.WriteLine($"self-test failed ({code}): {message}");
        return code;
    }
}
