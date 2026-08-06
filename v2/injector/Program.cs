using System.Globalization;
using System.Text;

namespace IsaacSyncV2.Injector;

internal static class Program
{
    [STAThread]
    private static int Main(string[] args)
    {
        if (args.Length != 0)
        {
            AttachParentConsole();
            return RunCommand(args);
        }
        ApplicationConfiguration.Initialize();
        Application.Run(new MainForm());
        return 0;
    }

    private static int RunCommand(string[] args)
    {
        if (args.Length == 1 && args[0].Equals("--self-test", StringComparison.OrdinalIgnoreCase))
            return InjectorSelfTest.Run(Console.Out);
        if (args.Length == 3 && args[0].Equals("--test-delay", StringComparison.OrdinalIgnoreCase))
        {
            if (!uint.TryParse(args[1], NumberStyles.None, CultureInfo.InvariantCulture, out uint pid) ||
                !int.TryParse(args[2], NumberStyles.None, CultureInfo.InvariantCulture, out int delay) ||
                delay is < 1 or > 1000)
            {
                Console.Error.WriteLine("用法：IsaacSyncV2.Injector.exe --test-delay <pid> <1-1000ms>");
                return 2;
            }
            try
            {
                using IpcSession session = IpcSession.Open(pid);
                TestCommandResult result = session.RequestTestDelay(delay, TimeSpan.FromSeconds(2));
                Console.WriteLine($"test-delay ack: {result}");
                return result == TestCommandResult.Accepted ? 0 : 1;
            }
            catch (Exception exception)
            {
                Console.Error.WriteLine($"test-delay failed: {exception.Message}");
                return 1;
            }
        }
        if (args.Length == 3 && args[0].Equals("--analyze-pair", StringComparison.OrdinalIgnoreCase))
            return GroupLogAnalyzer.Analyze(args[1..], Console.Out);
        if (args.Length is >= 3 and <= 5 &&
            args[0].Equals("--analyze-group", StringComparison.OrdinalIgnoreCase))
            return GroupLogAnalyzer.Analyze(args[1..], Console.Out);
        Console.Error.WriteLine("用法：--self-test | --test-delay <pid> <ms> | --analyze-group <log1> <log2> [log3] [log4] | --analyze-pair <logA> <logB>");
        return 2;
    }

    private static void AttachParentConsole()
    {
        NativeMethods.AttachConsole(NativeMethods.AttachParentProcess);
        try
        {
            Console.SetOut(new StreamWriter(Console.OpenStandardOutput(), new UTF8Encoding(false))
            { AutoFlush = true });
            Console.SetError(new StreamWriter(Console.OpenStandardError(), new UTF8Encoding(false))
            { AutoFlush = true });
        }
        catch (IOException)
        {
        }
    }
}
