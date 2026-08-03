using System.Text;
using System.Text.Json;

namespace IsaacSyncV2.Injector;

internal static class PairLogAnalyzer
{
    private sealed class AcceptanceException(string message) : Exception(message);

    private sealed record PacketKey(
        ulong SessionToken, ulong SenderToken, ulong MessageSequence,
        ushort Kind, uint Crc32, ulong FrameFirst, ushort RecordCount);

    private sealed record PacketEvent(PacketKey Key, bool Sent, string File, int Line);

    private sealed record OperationKey(
        ulong SessionToken, ulong SenderToken, uint Frame, uint SenderSlot,
        ushort Port, ushort Opcode, int Payload);

    private sealed record OperationEvent(
        OperationKey Key, uint Type, ulong Sequence, string File, int Line);

    private sealed record ParsedLog(
        List<PacketEvent> Packets, List<OperationEvent> Operations);

    public static int Analyze(string firstPath, string secondPath, TextWriter output)
    {
        try
        {
            ParsedLog first = Read(firstPath);
            ParsedLog second = Read(secondPath);
            List<PacketEvent> packets = [.. first.Packets, .. second.Packets];
            if (first.Packets.Count == 0 || second.Packets.Count == 0)
                throw new AcceptanceException("两份日志都必须包含正式 0xFD packet 事件。");
            int terminalGoodbyes = ValidatePackets(packets, output);
            List<OperationEvent> operations = [.. first.Operations, .. second.Operations];
            int operationCount = ValidateOperations(operations, firstPath, secondPath, output);
            int pairedPackets = packets.Count(item => item.Sent) - terminalGoodbyes;
            output.WriteLine($"PASS: {pairedPackets} 个发送包完成一一配对；{operationCount} 条非空操作完成 Send→seal→receive，并在两端各 exactly-once dispatch；" +
                $"{terminalGoodbyes} 个末尾 GOODBYE 按 best-effort 规则接受。");
            return 0;
        }
        catch (AcceptanceException exception)
        {
            output.WriteLine($"FAIL: {exception.Message}");
            return 1;
        }
        catch (ArgumentException exception)
        {
            output.WriteLine($"ERROR: {exception.Message}");
            return 2;
        }
        catch (IOException exception)
        {
            output.WriteLine($"ERROR: {exception.Message}");
            return 2;
        }
        catch (JsonException exception)
        {
            output.WriteLine($"ERROR: {exception.Message}");
            return 2;
        }
    }

    private static int ValidatePackets(List<PacketEvent> events, TextWriter output)
    {
        var sent = Count(events.Where(item => item.Sent).Select(item => item.Key));
        var received = Count(events.Where(item => !item.Sent).Select(item => item.Key));
        int mismatches = 0;
        int terminalGoodbyes = 0;
        foreach (PacketKey key in sent.Keys.Union(received.Keys))
        {
            sent.TryGetValue(key, out int sentCount);
            received.TryGetValue(key, out int receivedCount);
            if (sentCount == 1 && receivedCount == 1) continue;
            if (key.Kind == 7 && sentCount == 1 && receivedCount == 0 &&
                !events.Any(item => item.Key.SessionToken == key.SessionToken &&
                                    item.Key.SenderToken == key.SenderToken &&
                                    item.Key.MessageSequence > key.MessageSequence))
            {
                terminalGoodbyes++;
                continue;
            }
            mismatches++;
            output.WriteLine($"MISMATCH packet session={key.SessionToken:X16} sender={key.SenderToken:D6} " +
                $"seq={key.MessageSequence} kind={key.Kind} crc={key.Crc32:X8} " +
                $"frame={key.FrameFirst} count={key.RecordCount}: sent={sentCount}, received={receivedCount}");
        }
        if (sent.Count == 0) throw new AcceptanceException("日志中没有可配对的 0xFD 发送事件。");
        if (mismatches != 0) throw new AcceptanceException($"{mismatches} 个 packet key 未一一配对。");
        foreach (var stream in sent.Keys.GroupBy(key => (key.SessionToken, key.SenderToken)))
        {
            ulong expected = 1;
            foreach (PacketKey key in stream.OrderBy(key => key.MessageSequence))
            {
                if (key.MessageSequence != expected)
                    throw new AcceptanceException(
                        $"session={key.SessionToken:X16} sender={key.SenderToken:D6} 的 message sequence 在 {expected}→{key.MessageSequence} 处不连续。");
                expected++;
            }
        }
        return terminalGoodbyes;
    }

    private static int ValidateOperations(List<OperationEvent> events, string firstPath,
        string secondPath, TextWriter output)
    {
        OperationEvent[] accepted = [.. events.Where(item => item.Type == 41)];
        OperationEvent[] sealedRecords = [.. events.Where(item => item.Type == 43)];
        OperationEvent[] received = [.. events.Where(item => item.Type == 44)];
        OperationEvent[] dispatched = [.. events.Where(item => item.Type == 45)];
        if (sealedRecords.Length == 0)
            throw new AcceptanceException("日志中没有 M4 非空 sealed record。");
        var acceptedCounts = Count(accepted.Select(item => item.Key));
        var sealedCounts = Count(sealedRecords.Select(item => item.Key));
        var receivedCounts = Count(received.Select(item => item.Key));
        var allKeys = acceptedCounts.Keys.Union(sealedCounts.Keys).Union(receivedCounts.Keys)
            .Union(dispatched.Select(item => item.Key)).ToArray();
        int mismatches = 0;
        foreach (OperationKey key in allKeys)
        {
            acceptedCounts.TryGetValue(key, out int acceptedCount);
            sealedCounts.TryGetValue(key, out int sealedCount);
            receivedCounts.TryGetValue(key, out int receivedCount);
            int firstDispatch = dispatched.Count(item => item.Key == key &&
                Path.GetFullPath(item.File).Equals(Path.GetFullPath(firstPath), StringComparison.OrdinalIgnoreCase));
            int secondDispatch = dispatched.Count(item => item.Key == key &&
                Path.GetFullPath(item.File).Equals(Path.GetFullPath(secondPath), StringComparison.OrdinalIgnoreCase));
            if (acceptedCount == 1 && sealedCount == 1 && receivedCount == 1 &&
                firstDispatch == 1 && secondDispatch == 1) continue;
            mismatches++;
            output.WriteLine($"MISMATCH operation session={key.SessionToken:X16} sender={key.SenderToken:D6} " +
                $"frame={key.Frame} slot={key.SenderSlot} port={key.Port:X4} opcode={key.Opcode} payload={key.Payload}: " +
                $"accepted={acceptedCount}, sealed={sealedCount}, received={receivedCount}, dispatchA={firstDispatch}, dispatchB={secondDispatch}");
        }
        if (mismatches != 0) throw new AcceptanceException($"{mismatches} 个非空 operation tuple 不一致。");
        foreach (var fileGroup in dispatched.GroupBy(item => item.File, StringComparer.OrdinalIgnoreCase))
        {
            foreach (var frameGroup in fileGroup.GroupBy(item => (item.Key.SessionToken, item.Key.Frame)))
            {
                uint previousSlot = 0;
                bool firstItem = true;
                foreach (OperationEvent item in frameGroup.OrderBy(item => item.Sequence))
                {
                    if (!firstItem && item.Key.SenderSlot < previousSlot)
                        throw new AcceptanceException($"{item.File}:{item.Line} 的 dispatch 顺序不是 slot 0→1。");
                    previousSlot = item.Key.SenderSlot;
                    firstItem = false;
                }
            }
        }
        return sealedRecords.Length;
    }

    private static Dictionary<T, int> Count<T>(IEnumerable<T> values) where T : notnull
    {
        var result = new Dictionary<T, int>();
        foreach (T value in values) result[value] = result.GetValueOrDefault(value) + 1;
        return result;
    }

    private static ParsedLog Read(string path)
    {
        if (string.IsNullOrWhiteSpace(path)) throw new ArgumentException("日志路径为空。");
        if (!File.Exists(path)) throw new FileNotFoundException("找不到 JSONL 日志。", path);
        var packets = new List<PacketEvent>();
        var operations = new List<OperationEvent>();
        int lineNumber = 0;
        ulong? previousSequence = null;
        foreach (string line in File.ReadLines(path, Encoding.UTF8))
        {
            lineNumber++;
            if (string.IsNullOrWhiteSpace(line)) continue;
            using JsonDocument document = JsonDocument.Parse(line);
            JsonElement root = document.RootElement;
            ulong sequence = GetUInt64(root, "sequence");
            if (previousSequence.HasValue &&
                (previousSequence.Value == ulong.MaxValue || sequence != previousSequence.Value + 1))
                throw new AcceptanceException($"{path}:{lineNumber} 的 IPC event sequence 不连续。");
            previousSequence = sequence;
            uint type = GetUInt32(root, "eventType");
            uint state = GetUInt32(root, "state");
            uint error = GetUInt32(root, "error");
            if (error != 0 || state == (uint)RuntimeState.FailedFatal || type is 7 or 36 or 42 or 46)
                throw new AcceptanceException(
                    $"{path}:{lineNumber} 包含失败状态或错误事件（state={state}, error={error}, type={type}）。");
            if (type is 30 or 32 or 33)
            {
                string message = root.TryGetProperty("message", out JsonElement messageElement)
                    ? messageElement.GetString() ?? string.Empty : string.Empty;
                bool sent = type == 32 || (type == 30 && message.Contains(" sent", StringComparison.Ordinal));
                bool receivedPacket = type == 33 ||
                    (type == 30 && message.Contains(" received", StringComparison.Ordinal));
                if (sent || receivedPacket)
                {
                    ushort kind = checked((ushort)GetUInt32(root, "messageKind"));
                    ulong frame = kind == 5 ? GetUInt64(root, "frameFirst") : 0;
                    ushort count = kind == 5
                        ? checked((ushort)GetUInt32(root, "recordCount")) : (ushort)0;
                    packets.Add(new PacketEvent(new PacketKey(
                        GetUInt64(root, "sessionToken"), GetUInt64(root, "peerToken"),
                        GetUInt64(root, "messageSequence"), kind, GetUInt32(root, "crc32"),
                        frame, count), sent, path, lineNumber));
                }
            }
            if (type is 41 or 43 or 44 or 45)
            {
                ushort port = checked((ushort)GetUInt32(root, "port"));
                if (port == 0) throw new AcceptanceException($"{path}:{lineNumber} 的非空事件使用 port 0。");
                operations.Add(new OperationEvent(new OperationKey(
                    GetUInt64(root, "sessionToken"), GetUInt64(root, "peerToken"),
                    GetUInt32(root, "operationFrame"), GetUInt32(root, "senderSlot"),
                    port, checked((ushort)GetUInt32(root, "opcode")), GetInt32(root, "payload")),
                    type, sequence, path, lineNumber));
            }
        }
        return new ParsedLog(packets, operations);
    }

    private static uint GetUInt32(JsonElement root, string name)
    {
        if (!root.TryGetProperty(name, out JsonElement value) || !value.TryGetUInt32(out uint result))
            throw new JsonException($"缺少或无效的字段 {name}。");
        return result;
    }

    private static int GetInt32(JsonElement root, string name)
    {
        if (!root.TryGetProperty(name, out JsonElement value) || !value.TryGetInt32(out int result))
            throw new JsonException($"缺少或无效的字段 {name}。");
        return result;
    }

    private static ulong GetUInt64(JsonElement root, string name)
    {
        if (!root.TryGetProperty(name, out JsonElement value) || !value.TryGetUInt64(out ulong result))
            throw new JsonException($"缺少或无效的字段 {name}。");
        return result;
    }

    public static bool SelfTest(string directory)
    {
        string first = Path.Combine(directory, "pair-a.jsonl");
        string second = Path.Combine(directory, "pair-b.jsonl");
        static string Base(ulong sequence, uint type, string extra) =>
            $"{{\"sequence\":{sequence},\"eventType\":{type},\"state\":6,\"error\":0,{extra}}}";
        const string tuple = "\"sessionToken\":9,\"peerToken\":123456,\"operationFrame\":40," +
            "\"senderSlot\":0,\"port\":4609,\"opcode\":1,\"payload\":1,\"messageSequence\":0," +
            "\"frameFirst\":0,\"packetBytes\":0,\"crc32\":0,\"messageKind\":0,\"recordCount\":0,\"message\":\"op\"";
        string[] firstLines = [
            Base(1, 32, "\"messageSequence\":1,\"sessionToken\":9,\"peerToken\":123456,\"frameFirst\":40,\"crc32\":99,\"messageKind\":5,\"recordCount\":1,\"message\":\"channel 0xFD packet sent\""),
            Base(2, 41, tuple), Base(3, 43, tuple), Base(4, 45, tuple),
            Base(5, 30, "\"messageSequence\":2,\"sessionToken\":9,\"peerToken\":123456,\"frameFirst\":0,\"crc32\":100,\"messageKind\":7,\"recordCount\":0,\"message\":\"channel 0xFD packet sent\"")
        ];
        string[] secondLines = [
            Base(1, 33, "\"messageSequence\":1,\"sessionToken\":9,\"peerToken\":123456,\"frameFirst\":40,\"crc32\":99,\"messageKind\":5,\"recordCount\":1,\"message\":\"channel 0xFD packet received\""),
            Base(2, 44, tuple), Base(3, 45, tuple)
        ];
        File.WriteAllLines(first, firstLines, new UTF8Encoding(false));
        File.WriteAllLines(second, secondLines, new UTF8Encoding(false));
        try
        {
            using var writer = new StringWriter();
            if (Analyze(first, second, writer) != 0 ||
                !writer.ToString().Contains("PASS", StringComparison.Ordinal)) return false;
            File.WriteAllLines(second, secondLines[..2], new UTF8Encoding(false));
            writer.GetStringBuilder().Clear();
            return Analyze(first, second, writer) == 1;
        }
        finally
        {
            File.Delete(first);
            File.Delete(second);
        }
    }
}
