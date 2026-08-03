# Isaac Sync V1（M1+M2）

这是与根目录旧 CMake 验证探针完全分离的 Visual Studio 2022 solution。首批实现只完成生产骨架、兼容性发现、正式 wire protocol/握手状态机和 C# GUI 注入器。

## 安全边界

- Native DLL 只支持当前文档记录的 x86 `isaac-ng.exe` 构建。
- 运行时始终保持 `DORMANT`，不会发送或轮询 channel `0xFD`。
- 不启用 custom ready gate、Lua API 或确定性分发。
- 首批只透明包装输入推进 call，并观察 `SteamInternal_ContextInit`；不修改 Steam 虚表或原版 channel `0`。
- EOS、超过两个输入设备、本地身份不一致、TractorBeam/未知 Steam Hook 都 fail closed。

## 构建与测试

```powershell
dotnet restore .\v1\injector\IsaacSync.Injector.csproj `
  --configfile .\v1\NuGet.Config --packages .\out\v1\packages

& "D:\VisualStudio2022\MSBuild\Current\Bin\MSBuild.exe" `
  .\v1\IsaacSyncV1.sln /m /p:Configuration=Release /p:Platform=Win32

.\out\v1\Release\IsaacSync.Native.Tests.exe
.\out\v1\Release\IsaacSync.Injector.exe --self-test
.\out\v1\Release\IsaacSync.Injector.exe
```

Debug 与 Release 产物分别位于 `out/v1/Debug/` 和 `out/v1/Release/`。GUI 和 Native DLL 保持同目录即可使用。
`NuGet.Config` 清空了所有外部 package source；当前 WinForms 工程没有第三方包，还原只使用本机安装的 .NET reference packs。

GUI 会自动发现 `isaac-ng.exe`、创建 `Local\\IsaacSyncV1.<pid>` 共享映射、注入 DLL、显示兼容性状态并将 IPC 事件持续写入同目录的 `logs/`。权限不足时不会自动提权；请让游戏和 GUI 使用相同权限级别。
