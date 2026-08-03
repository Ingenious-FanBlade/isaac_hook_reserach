using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text;

namespace IsaacSyncV2.Injector;

internal static class InjectorService
{
    private const string NativeModuleName = "IsaacSyncV2.Native.dll";
    private const uint RequiredAccess = NativeMethods.ProcessQueryInformation |
        NativeMethods.ProcessCreateThread | NativeMethods.ProcessVmOperation |
        NativeMethods.ProcessVmWrite | NativeMethods.ProcessVmRead;

    public static IpcSession Inject(uint processId, string dllPath)
    {
        string absoluteDll = ValidateDll(dllPath);
        IntPtr process = OpenAndValidateTarget(processId);
        try
        {
            if (FindRemoteModule(processId, NativeModuleName) != IntPtr.Zero)
                throw new InvalidOperationException("IsaacSyncV2.Native.dll 已加载，请先安全卸载。");

            IpcSession session = IpcSession.Create(processId);
            try
            {
                IntPtr remoteLoadLibrary = ResolveRemoteKernelExport(processId, "LoadLibraryW");
                byte[] pathBytes = Encoding.Unicode.GetBytes(absoluteDll + '\0');
                IntPtr remotePath = NativeMethods.VirtualAllocEx(process, IntPtr.Zero,
                    (UIntPtr)pathBytes.Length, NativeMethods.MemCommit | NativeMethods.MemReserve,
                    NativeMethods.PageReadWrite);
                if (remotePath == IntPtr.Zero) throw NativeMethods.LastError("VirtualAllocEx 失败");
                try
                {
                    if (!NativeMethods.WriteProcessMemory(process, remotePath, pathBytes,
                            (UIntPtr)pathBytes.Length, out UIntPtr written) ||
                        written.ToUInt64() != (ulong)pathBytes.Length)
                        throw NativeMethods.LastError("WriteProcessMemory 失败");
                    uint result = RunRemoteThread(process, remoteLoadLibrary, remotePath, 10_000);
                    if (result == 0) throw new InvalidOperationException("目标进程中的 LoadLibraryW 失败。");
                }
                finally
                {
                    NativeMethods.VirtualFreeEx(process, remotePath, UIntPtr.Zero, NativeMethods.MemRelease);
                }

                DateTime deadline = DateTime.UtcNow.AddSeconds(10);
                while (DateTime.UtcNow < deadline)
                {
                    RuntimeState state = session.ReadSnapshot().Runtime;
                    if (state is not RuntimeState.Empty and not RuntimeState.Initializing) return session;
                    Thread.Sleep(20);
                }
                throw new TimeoutException("V2 DLL 未在 10 秒内发布初始化结果。");
            }
            catch
            {
                session.Dispose();
                throw;
            }
        }
        finally
        {
            NativeMethods.CloseHandle(process);
        }
    }

    public static void Unload(uint processId, string dllPath)
    {
        string absoluteDll = ValidateDll(dllPath);
        IntPtr process = OpenAndValidateTarget(processId);
        try
        {
            IntPtr remoteModule = FindRemoteModule(processId, NativeModuleName);
            if (remoteModule == IntPtr.Zero)
                throw new InvalidOperationException("目标进程中没有 IsaacSyncV2.Native.dll。");
            IntPtr localModule = NativeMethods.LoadLibraryExW(
                absoluteDll, IntPtr.Zero, NativeMethods.DontResolveDllReferences);
            if (localModule == IntPtr.Zero) throw NativeMethods.LastError("LoadLibraryExW 失败");
            try
            {
                IntPtr localExport = NativeMethods.GetProcAddress(localModule, "IsaacSyncShutdown");
                if (localExport == IntPtr.Zero)
                    throw new InvalidDataException("DLL 未导出 IsaacSyncShutdown。");
                long offset = localExport.ToInt64() - localModule.ToInt64();
                uint result = RunRemoteThread(process, new IntPtr(remoteModule.ToInt64() + offset),
                    IntPtr.Zero, 12_000);
                if (result != 0)
                    throw new InvalidOperationException($"Native DLL 拒绝或未能安全卸载，返回码 {result}。");
            }
            finally
            {
                NativeMethods.FreeLibrary(localModule);
            }
            DateTime deadline = DateTime.UtcNow.AddSeconds(5);
            while (DateTime.UtcNow < deadline)
            {
                if (FindRemoteModule(processId, NativeModuleName) == IntPtr.Zero) return;
                Thread.Sleep(25);
            }
            throw new TimeoutException("DLL 报告卸载成功，但远端模块仍存在。");
        }
        finally
        {
            NativeMethods.CloseHandle(process);
        }
    }

    public static bool IsModuleLoaded(uint processId) =>
        FindRemoteModule(processId, NativeModuleName) != IntPtr.Zero;

    private static string ValidateDll(string dllPath)
    {
        string absolute = Path.GetFullPath(dllPath);
        if (!File.Exists(absolute)) throw new FileNotFoundException("找不到 V2 Native DLL。", absolute);
        if (!Path.GetFileName(absolute).Equals(NativeModuleName, StringComparison.OrdinalIgnoreCase))
            throw new InvalidDataException($"DLL 文件名必须为 {NativeModuleName}，避免混用 V1/V2。");
        using (FileStream stream = File.OpenRead(absolute))
        using (var reader = new BinaryReader(stream))
        {
            if (stream.Length < 0x40 || reader.ReadUInt16() != 0x5A4D)
                throw new InvalidDataException("Native DLL 不是有效 PE 文件。");
            stream.Position = 0x3C;
            uint peOffset = reader.ReadUInt32();
            if (peOffset > stream.Length - 6) throw new InvalidDataException("Native DLL PE header 无效。");
            stream.Position = peOffset;
            if (reader.ReadUInt32() != 0x00004550 || reader.ReadUInt16() != NativeMethods.ImageFileMachineI386)
                throw new InvalidDataException("Native DLL 必须是 x86 PE。");
        }
        IntPtr module = NativeMethods.LoadLibraryExW(absolute, IntPtr.Zero,
            NativeMethods.DontResolveDllReferences);
        if (module == IntPtr.Zero) throw NativeMethods.LastError("无法验证 V2 Native DLL");
        try
        {
            if (NativeMethods.GetProcAddress(module, "IsaacSyncShutdown") == IntPtr.Zero)
                throw new InvalidDataException("Native DLL 缺少稳定导出 IsaacSyncShutdown。");
        }
        finally
        {
            NativeMethods.FreeLibrary(module);
        }
        return absolute;
    }

    private static IntPtr OpenAndValidateTarget(uint processId)
    {
        IntPtr process = NativeMethods.OpenProcess(RequiredAccess, false, processId);
        if (process == IntPtr.Zero)
            throw NativeMethods.LastError("OpenProcess 失败；请确保游戏与注入器权限级别一致（不会自动提权）");
        try
        {
            char[] path = new char[1024];
            uint length = (uint)path.Length;
            if (!NativeMethods.QueryFullProcessImageNameW(process, 0, path, ref length))
                throw NativeMethods.LastError("QueryFullProcessImageNameW 失败");
            string image = new(path, 0, checked((int)length));
            if (!Path.GetFileName(image).Equals("isaac-ng.exe", StringComparison.OrdinalIgnoreCase))
                throw new InvalidOperationException("所选 PID 不是 isaac-ng.exe。");
            if (!Is32BitTarget(process))
                throw new InvalidOperationException("目标不是 x86 进程；V2/M4 仅支持 32 位 isaac-ng.exe。");
            return process;
        }
        catch
        {
            NativeMethods.CloseHandle(process);
            throw;
        }
    }

    private static bool Is32BitTarget(IntPtr process)
    {
        try
        {
            if (!NativeMethods.IsWow64Process2(process, out ushort processMachine,
                    out ushort nativeMachine))
                throw NativeMethods.LastError("IsWow64Process2 失败");
            return processMachine == NativeMethods.ImageFileMachineI386 ||
                (processMachine == NativeMethods.ImageFileMachineUnknown &&
                 nativeMachine == NativeMethods.ImageFileMachineI386);
        }
        catch (EntryPointNotFoundException)
        {
            if (!Environment.Is64BitOperatingSystem) return true;
            if (!NativeMethods.IsWow64Process(process, out bool wow64))
                throw NativeMethods.LastError("IsWow64Process 失败");
            return wow64;
        }
    }

    private static IntPtr ResolveRemoteKernelExport(uint processId, string exportName)
    {
        IntPtr localModule = NativeMethods.GetModuleHandleW("kernel32.dll");
        IntPtr localExport = NativeMethods.GetProcAddress(localModule, exportName);
        IntPtr remoteModule = FindRemoteModule(processId, "kernel32.dll");
        if (localModule == IntPtr.Zero || localExport == IntPtr.Zero || remoteModule == IntPtr.Zero)
            throw new InvalidOperationException($"无法解析远端 kernel32!{exportName}。");
        return new IntPtr(remoteModule.ToInt64() + localExport.ToInt64() - localModule.ToInt64());
    }

    private static uint RunRemoteThread(IntPtr process, IntPtr startAddress, IntPtr parameter,
        uint timeoutMilliseconds)
    {
        IntPtr thread = NativeMethods.CreateRemoteThread(process, IntPtr.Zero, UIntPtr.Zero,
            startAddress, parameter, 0, out _);
        if (thread == IntPtr.Zero) throw NativeMethods.LastError("CreateRemoteThread 失败");
        try
        {
            if (NativeMethods.WaitForSingleObject(thread, timeoutMilliseconds) != NativeMethods.WaitObject0)
                throw new TimeoutException("等待远端线程超时。");
            if (!NativeMethods.GetExitCodeThread(thread, out uint exitCode))
                throw NativeMethods.LastError("GetExitCodeThread 失败");
            return exitCode;
        }
        finally
        {
            NativeMethods.CloseHandle(thread);
        }
    }

    private static IntPtr FindRemoteModule(uint processId, string moduleName)
    {
        IntPtr snapshot = NativeMethods.CreateToolhelp32Snapshot(
            NativeMethods.Th32csSnapModule | NativeMethods.Th32csSnapModule32, processId);
        if (snapshot == new IntPtr(-1)) return IntPtr.Zero;
        try
        {
            var entry = new NativeMethods.ModuleEntry32
            {
                dwSize = (uint)Marshal.SizeOf<NativeMethods.ModuleEntry32>(),
                szModule = string.Empty,
                szExePath = string.Empty,
            };
            if (!NativeMethods.Module32FirstW(snapshot, ref entry)) return IntPtr.Zero;
            do
            {
                if (entry.szModule.Equals(moduleName, StringComparison.OrdinalIgnoreCase))
                    return entry.modBaseAddr;
            } while (NativeMethods.Module32NextW(snapshot, ref entry));
            return IntPtr.Zero;
        }
        finally
        {
            NativeMethods.CloseHandle(snapshot);
        }
    }
}
