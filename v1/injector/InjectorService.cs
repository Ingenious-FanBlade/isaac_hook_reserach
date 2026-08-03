using System.ComponentModel;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text;

namespace IsaacSync.Injector;

internal static class InjectorService
{
    private const string NativeModuleName = "IsaacSync.Native.dll";
    private const uint RequiredAccess = NativeMethods.ProcessQueryInformation |
        NativeMethods.ProcessCreateThread | NativeMethods.ProcessVmOperation |
        NativeMethods.ProcessVmWrite | NativeMethods.ProcessVmRead;

    public static IpcSession Inject(uint processId, string dllPath)
    {
        string absoluteDll = Path.GetFullPath(dllPath);
        if (!File.Exists(absoluteDll))
            throw new FileNotFoundException("找不到 Native DLL。", absoluteDll);

        IntPtr process = OpenAndValidateTarget(processId);
        try
        {
            if (FindRemoteModule(processId, NativeModuleName) != IntPtr.Zero)
                throw new InvalidOperationException("IsaacSync.Native.dll 已加载，请先卸载。 ");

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
                    {
                        throw NativeMethods.LastError("WriteProcessMemory 失败");
                    }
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
                    if (state is not RuntimeState.Empty and not RuntimeState.Initializing) break;
                    Thread.Sleep(20);
                }
                return session;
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
        string absoluteDll = Path.GetFullPath(dllPath);
        if (!File.Exists(absoluteDll))
            throw new FileNotFoundException("卸载需要与远端模块匹配的 Native DLL。", absoluteDll);

        IntPtr process = OpenAndValidateTarget(processId);
        try
        {
            IntPtr remoteModule = FindRemoteModule(processId, NativeModuleName);
            if (remoteModule == IntPtr.Zero)
                throw new InvalidOperationException("目标进程中没有加载 IsaacSync.Native.dll。");

            IntPtr localModule = NativeMethods.LoadLibraryExW(
                absoluteDll, IntPtr.Zero, NativeMethods.DontResolveDllReferences);
            if (localModule == IntPtr.Zero) throw NativeMethods.LastError("LoadLibraryExW 失败");
            try
            {
                IntPtr localExport = NativeMethods.GetProcAddress(localModule, "IsaacSyncShutdown");
                if (localExport == IntPtr.Zero)
                    throw new InvalidDataException("DLL 未导出 IsaacSyncShutdown。");
                long offset = localExport.ToInt64() - localModule.ToInt64();
                IntPtr remoteExport = new(remoteModule.ToInt64() + offset);
                uint result = RunRemoteThread(process, remoteExport, IntPtr.Zero, 10_000);
                if (result != 0)
                    throw new InvalidOperationException($"Native DLL 拒绝或未能安全卸载，错误码 {result}。");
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

    private static IntPtr OpenAndValidateTarget(uint processId)
    {
        IntPtr process = NativeMethods.OpenProcess(RequiredAccess, false, processId);
        if (process == IntPtr.Zero)
            throw NativeMethods.LastError("OpenProcess 失败；请确认游戏与注入器权限级别一致");
        try
        {
            char[] path = new char[1024];
            uint length = (uint)path.Length;
            if (!NativeMethods.QueryFullProcessImageNameW(process, 0, path, ref length))
                throw NativeMethods.LastError("QueryFullProcessImageNameW 失败");
            string image = new(path, 0, (int)length);
            if (!string.Equals(Path.GetFileName(image), "isaac-ng.exe",
                    StringComparison.OrdinalIgnoreCase))
            {
                throw new InvalidOperationException("所选 PID 不是 isaac-ng.exe。");
            }
            if (!Is32BitTarget(process))
                throw new InvalidOperationException("目标不是 x86 进程；V1 仅支持 32 位 isaac-ng.exe。");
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
            {
                throw NativeMethods.LastError("IsWow64Process2 失败");
            }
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
        long offset = localExport.ToInt64() - localModule.ToInt64();
        return new IntPtr(remoteModule.ToInt64() + offset);
    }

    private static uint RunRemoteThread(IntPtr process, IntPtr startAddress, IntPtr parameter,
        uint timeoutMilliseconds)
    {
        IntPtr thread = NativeMethods.CreateRemoteThread(process, IntPtr.Zero, UIntPtr.Zero,
            startAddress, parameter, 0, out _);
        if (thread == IntPtr.Zero) throw NativeMethods.LastError("CreateRemoteThread 失败");
        try
        {
            if (NativeMethods.WaitForSingleObject(thread, timeoutMilliseconds) !=
                NativeMethods.WaitObject0)
            {
                throw new TimeoutException("等待远端线程超时。");
            }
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
                if (string.Equals(entry.szModule, moduleName, StringComparison.OrdinalIgnoreCase))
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
