namespace IsaacSync.Injector;

internal static class InjectorSelfTest
{
    public static int Run()
    {
        try
        {
            if (Environment.Is64BitProcess) return 10;
            uint pid = (uint)Environment.ProcessId;
            using IpcSession session = IpcSession.Create(pid);
            IpcSnapshot snapshot = session.ReadSnapshot();
            if (snapshot.Runtime != RuntimeState.Empty || snapshot.ChannelFdCalls != 0 ||
                snapshot.BuildHash.Length != 64)
                return 12;
            if (session.DrainEvents().Count != 0 || !File.Exists(session.LogPath)) return 13;
            if (InjectorService.IsModuleLoaded(pid)) return 14;
            return 0;
        }
        catch
        {
            return 99;
        }
    }
}
