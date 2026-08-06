using System.Text.Json;

namespace IsaacSyncV2.Injector;

internal static class GroupLogAnalyzer
{
    private sealed record RosterEvent(
        ulong Session, ulong RosterHash, uint PeerCount, uint LocalSlot,
        uint FrozenMask, int FileIndex, int Line);

    private sealed record PacketKey(
        ulong Session, uint SenderSlot, uint RecipientSlot, ulong MessageSequence,
        uint Kind, uint Crc32, ulong FrameFirst, ushort RecordCount);

    private sealed record PacketEvent(PacketKey Key, bool Sent, int FileIndex, int Line);

    private sealed record OperationKey(
        ulong Session, uint Frame, uint SenderSlot, ushort Port, ushort Opcode, int Payload);

    private sealed record OperationEvent(
        OperationKey Key, uint Type, long Sequence, int FileIndex, int Line);

    private sealed record ParsedLog(
        string Path, List<RosterEvent> Rosters, List<PacketEvent> Packets,
        List<OperationEvent> Operations);

    public static int Analyze(IReadOnlyList<string> paths, TextWriter output)
    {
        try
        {
            if (paths.Count is < 2 or > 4)
                throw new ArgumentException("--analyze-group 需要 2–4 个日志文件。");
            string[] fullPaths = paths.Select(Path.GetFullPath).ToArray();
            if (fullPaths.Distinct(StringComparer.OrdinalIgnoreCase).Count() != fullPaths.Length)
                throw new ArgumentException("日志路径必须互不相同。");
            ParsedLog[] logs = fullPaths.Select((path, index) => Parse(path, index)).ToArray();
            ValidateGroup(logs);
            int packetCount = logs.Sum(log => log.Packets.Count(item => item.Sent));
            int operationCount = logs.SelectMany(log => log.Operations)
                .Where(item => item.Type == 43).Select(item => item.Key).Distinct().Count();
            output.WriteLine($"PASS: {logs.Length} 个 M5 peer；{packetCount} 个有向发送包完成配对；" +
                             $"{operationCount} 条非空操作完成全组 exactly-once dispatch。");
            return 0;
        }
        catch (AcceptanceException exception)
        {
            output.WriteLine($"FAIL: {exception.Message}");
            return 1;
        }
        catch (Exception exception) when (exception is IOException or UnauthorizedAccessException or
                                          JsonException or ArgumentException or OverflowException)
        {
            output.WriteLine($"ERROR: {exception.Message}");
            return 2;
        }
    }

    public static int Analyze(string first, string second, TextWriter output) =>
        Analyze([first, second], output);

    private static void ValidateGroup(ParsedLog[] logs)
    {
        if (logs.Any(log => log.Rosters.Count == 0))
            throw new AcceptanceException("每份日志都必须包含 GroupRosterFrozen。");
        ulong[] sessions = logs.SelectMany(log => log.Rosters.Select(item => item.Session))
            .Distinct().Order().ToArray();
        foreach (ulong session in sessions)
        {
            RosterEvent[] rosters = logs.Select(log =>
                log.Rosters.SingleOrDefault(item => item.Session == session) ??
                throw new AcceptanceException($"{log.Path} 缺少 session {session} 的 roster。"))
                .ToArray();
            uint peerCount = rosters[0].PeerCount;
            uint expectedMask = peerCount is >= 2 and <= 4 ? (1u << (int)peerCount) - 1u : 0;
            if (peerCount != logs.Length || expectedMask == 0 ||
                rosters.Any(item => item.PeerCount != peerCount ||
                                    item.RosterHash != rosters[0].RosterHash ||
                                    item.FrozenMask != expectedMask))
                throw new AcceptanceException($"session {session} 的 peer count/roster/mask 不一致。");
            uint[] localSlots = rosters.Select(item => item.LocalSlot).Order().ToArray();
            if (!localSlots.SequenceEqual(Enumerable.Range(0, (int)peerCount).Select(value => (uint)value)))
                throw new AcceptanceException($"session {session} 的 local slot 集合不完整或重复。");
            ValidatePackets(logs, rosters, session);
            ValidateOperations(logs, rosters, session);
        }
    }

    private static void ValidatePackets(ParsedLog[] logs, RosterEvent[] rosters, ulong session)
    {
        PacketEvent[] events = logs.SelectMany(log => log.Packets)
            .Where(item => item.Key.Session == session).ToArray();
        foreach (PacketEvent item in events)
        {
            uint localSlot = rosters[item.FileIndex].LocalSlot;
            if (item.Key.SenderSlot >= rosters.Length || item.Key.RecipientSlot >= rosters.Length ||
                item.Key.SenderSlot == item.Key.RecipientSlot ||
                (item.Sent ? localSlot != item.Key.SenderSlot : localSlot != item.Key.RecipientSlot))
                throw new AcceptanceException(
                    $"{logs[item.FileIndex].Path}:{item.Line} 的 sender/recipient 归属错误。");
        }

        foreach (var link in events.Where(item => item.Sent)
                     .GroupBy(item => (item.Key.SenderSlot, item.Key.RecipientSlot)))
        {
            ulong expected = 1;
            foreach (PacketEvent item in link.OrderBy(item => item.Key.MessageSequence))
            {
                if (item.Key.MessageSequence != expected)
                    throw new AcceptanceException(
                        $"session {session} 链路 {link.Key.SenderSlot}->{link.Key.RecipientSlot} " +
                        $"sequence 期望 {expected}，实际 {item.Key.MessageSequence}。");
                ++expected;
            }
        }

        foreach (var group in events.GroupBy(item => item.Key))
        {
            int sent = group.Count(item => item.Sent);
            int received = group.Count(item => !item.Sent);
            bool terminalGoodbye = group.Key.Kind == 7 && sent == 1 && received is 0 or 1;
            if (sent != 1 || (received != 1 && !terminalGoodbye))
                throw new AcceptanceException(
                    $"packet {group.Key.SenderSlot}->{group.Key.RecipientSlot}/" +
                    $"seq {group.Key.MessageSequence} 配对失败：sent={sent}, received={received}。");
        }
    }

    private static void ValidateOperations(ParsedLog[] logs, RosterEvent[] rosters, ulong session)
    {
        OperationEvent[] events = logs.SelectMany(log => log.Operations)
            .Where(item => item.Key.Session == session).ToArray();
        foreach (OperationKey key in events.Select(item => item.Key).Distinct())
        {
            int senderFile = Array.FindIndex(rosters, roster => roster.LocalSlot == key.SenderSlot);
            if (senderFile < 0)
                throw new AcceptanceException(
                    $"operation F{key.Frame}/S{key.SenderSlot} 引用了 roster 之外的 sender slot。");
            OperationEvent[] accepted = events.Where(item => item.Key == key && item.Type == 41).ToArray();
            OperationEvent[] sealedRecords = events.Where(item => item.Key == key && item.Type == 43).ToArray();
            OperationEvent[] received = events.Where(item => item.Key == key && item.Type == 44).ToArray();
            OperationEvent[] dispatched = events.Where(item => item.Key == key && item.Type == 45).ToArray();
            if (accepted.Length != 1 || sealedRecords.Length != 1 ||
                accepted[0].FileIndex != senderFile ||
                sealedRecords[0].FileIndex != senderFile)
                throw new AcceptanceException(
                    $"operation F{key.Frame}/S{key.SenderSlot} 的 accepted/sealed 不是 sender 各一次。");
            int[] receiveFiles = received.Select(item => item.FileIndex).Order().ToArray();
            int[] expectedReceivers = Enumerable.Range(0, rosters.Length)
                .Where(index => index != senderFile).ToArray();
            if (!receiveFiles.SequenceEqual(expectedReceivers))
                throw new AcceptanceException(
                    $"operation F{key.Frame}/S{key.SenderSlot} 未在其余 peer 各 receive 一次。");
            int[] dispatchFiles = dispatched.Select(item => item.FileIndex).Order().ToArray();
            if (!dispatchFiles.SequenceEqual(Enumerable.Range(0, rosters.Length)))
                throw new AcceptanceException(
                    $"operation F{key.Frame}/S{key.SenderSlot} 未在全部 peer 各 dispatch 一次。");
        }

        foreach (var fileGroup in events.Where(item => item.Type == 45)
                     .GroupBy(item => item.FileIndex))
        {
            foreach (var frameGroup in fileGroup.GroupBy(item => (item.Key.Session, item.Key.Frame)))
            {
                uint previous = 0;
                bool first = true;
                var seen = new HashSet<uint>();
                foreach (OperationEvent item in frameGroup.OrderBy(item => item.Sequence))
                {
                    if ((!first && item.Key.SenderSlot < previous) || !seen.Add(item.Key.SenderSlot))
                        throw new AcceptanceException(
                            $"{logs[item.FileIndex].Path}:{item.Line} 的 dispatch slot 顺序或唯一性错误。");
                    first = false;
                    previous = item.Key.SenderSlot;
                }
            }
        }
    }

    private static ParsedLog Parse(string path, int fileIndex)
    {
        if (!File.Exists(path)) throw new FileNotFoundException("找不到日志文件。", path);
        var rosters = new List<RosterEvent>();
        var packets = new List<PacketEvent>();
        var operations = new List<OperationEvent>();
        long previousSequence = 0;
        int lineNumber = 0;
        foreach (string line in File.ReadLines(path))
        {
            ++lineNumber;
            if (string.IsNullOrWhiteSpace(line)) continue;
            using JsonDocument document = JsonDocument.Parse(line);
            JsonElement root = document.RootElement;
            long sequence = GetInt64(root, "sequence");
            if (previousSequence != 0 && sequence != previousSequence + 1)
                throw new AcceptanceException($"{path}:{lineNumber} 存在 event ring sequence gap。");
            previousSequence = sequence;
            uint type = GetUInt32(root, "eventType");
            uint state = GetUInt32(root, "state");
            uint error = GetUInt32(root, "error");
            if (error != 0 || state == (uint)RuntimeState.FailedFatal || type is 7 or 36 or 42 or 46)
                throw new AcceptanceException($"{path}:{lineNumber} 包含 failure/rejection event。");
            ulong session = GetUInt64(root, "sessionToken");
            uint sender = GetUInt32(root, "senderSlot");
            uint recipient = GetUInt32(root, "recipientSlot");
            if (type == 47)
            {
                rosters.Add(new RosterEvent(session, GetUInt64(root, "frameFirst"),
                    GetUInt32(root, "recordCount"), sender,
                    checked((uint)GetUInt64(root, "packetBytes")), fileIndex, lineNumber));
            }

            string message = root.TryGetProperty("message", out JsonElement messageElement)
                ? messageElement.GetString() ?? string.Empty : string.Empty;
            bool packetSent = message.Contains("packet sent", StringComparison.Ordinal);
            bool packetReceived = message.Contains("packet received", StringComparison.Ordinal);
            if (packetSent || packetReceived)
            {
                packets.Add(new PacketEvent(new PacketKey(
                    session, sender, recipient, GetUInt64(root, "messageSequence"),
                    GetUInt32(root, "messageKind"), GetUInt32(root, "crc32"),
                    GetUInt64(root, "frameFirst"),
                    checked((ushort)GetUInt32(root, "recordCount"))),
                    packetSent, fileIndex, lineNumber));
            }
            if (type is 41 or 43 or 44 or 45)
            {
                operations.Add(new OperationEvent(new OperationKey(
                    session, GetUInt32(root, "operationFrame"), sender,
                    checked((ushort)GetUInt32(root, "port")),
                    checked((ushort)GetUInt32(root, "opcode")), GetInt32(root, "payload")),
                    type, sequence, fileIndex, lineNumber));
            }
        }
        return new ParsedLog(path, rosters, packets, operations);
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

    private static long GetInt64(JsonElement root, string name)
    {
        if (!root.TryGetProperty(name, out JsonElement value) || !value.TryGetInt64(out long result))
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
        for (int peerCount = 2; peerCount <= 4; ++peerCount)
        {
            string caseDirectory = Path.Combine(directory, $"group-{peerCount}");
            Directory.CreateDirectory(caseDirectory);
            string[] paths = WritePassingGroup(caseDirectory, peerCount);
            if (Analyze(paths, TextWriter.Null) != 0) return false;
            if (Analyze(paths.Reverse().ToArray(), TextWriter.Null) != 0) return false;

            paths = WritePassingGroup(caseDirectory, peerCount);
            string[] packetLines = File.ReadAllLines(paths[1]);
            int packet = Array.FindIndex(packetLines, line => line.Contains("\"eventType\":33", StringComparison.Ordinal));
            if (packet < 0) return false;
            File.WriteAllLines(paths[1], packetLines.Where((_, index) => index != packet));
            if (Analyze(paths, TextWriter.Null) != 1) return false;

            paths = WritePassingGroup(caseDirectory, peerCount);
            string[] wrongRecipient = File.ReadAllLines(paths[1]);
            packet = Array.FindIndex(wrongRecipient, line => line.Contains("\"eventType\":33", StringComparison.Ordinal));
            wrongRecipient[packet] = wrongRecipient[packet].Replace(
                "\"recipientSlot\":1", "\"recipientSlot\":0", StringComparison.Ordinal);
            File.WriteAllLines(paths[1], wrongRecipient);
            if (Analyze(paths, TextWriter.Null) != 1) return false;

            paths = WritePassingGroup(caseDirectory, peerCount);
            string[] wrongRoster = File.ReadAllLines(paths[0]);
            wrongRoster[0] = wrongRoster[0].Replace(
                "\"frameFirst\":12345", "\"frameFirst\":12346", StringComparison.Ordinal);
            File.WriteAllLines(paths[0], wrongRoster);
            if (Analyze(paths, TextWriter.Null) != 1) return false;

            paths = WritePassingGroup(caseDirectory, peerCount);
            string[] wrongSlot = File.ReadAllLines(paths[1]);
            wrongSlot[0] = wrongSlot[0].Replace(
                "\"senderSlot\":1", "\"senderSlot\":0", StringComparison.Ordinal);
            File.WriteAllLines(paths[1], wrongSlot);
            if (Analyze(paths, TextWriter.Null) != 1) return false;

            paths = WritePassingGroup(caseDirectory, peerCount);
            string[] gap = File.ReadAllLines(paths[0]);
            if (gap.Length < 2) return false;
            gap[1] = gap[1].Replace("\"sequence\":2", "\"sequence\":3", StringComparison.Ordinal);
            File.WriteAllLines(paths[0], gap);
            if (Analyze(paths, TextWriter.Null) != 1) return false;

            paths = WritePassingGroup(caseDirectory, peerCount);
            string[] duplicate = File.ReadAllLines(paths[^1]);
            string duplicateDispatch = duplicate[^1].Replace(
                "\"sequence\":3", "\"sequence\":4", StringComparison.Ordinal);
            File.WriteAllLines(paths[^1], duplicate.Append(duplicateDispatch));
            if (Analyze(paths, TextWriter.Null) != 1) return false;

            paths = WritePassingGroup(caseDirectory, peerCount);
            string[] lines = File.ReadAllLines(paths[^1]);
            int dispatch = Array.FindLastIndex(lines, line => line.Contains("\"eventType\":45", StringComparison.Ordinal));
            if (dispatch < 0) return false;
            File.WriteAllLines(paths[^1], lines.Where((_, index) => index != dispatch));
            if (Analyze(paths, TextWriter.Null) != 1) return false;
            Directory.Delete(caseDirectory, recursive: true);
        }
        return Analyze([Path.Combine(directory, "missing-a"), Path.Combine(directory, "missing-b")],
                       TextWriter.Null) == 2;
    }

    private static string[] WritePassingGroup(string directory, int peerCount)
    {
        const ulong session = 9;
        const ulong rosterHash = 12345;
        uint mask = (1u << peerCount) - 1u;
        var lines = Enumerable.Range(0, peerCount).Select(_ => new List<string>()).ToArray();
        var sequences = new long[peerCount];
        string Event(int file, uint type, uint sender, uint recipient, ulong messageSequence = 0,
                     uint kind = 0, uint operationFrame = 0, ushort port = 0,
                     ushort opcode = 0, int payload = 0, string message = "event",
                     ulong frameFirst = 0, ulong packetBytes = 0, ushort count = 0)
        {
            return JsonSerializer.Serialize(new {
                sequence = ++sequences[file], qpc = sequences[file] * 10,
                eventType = type, state = 6u, error = 0u, onlineFrame = 100u,
                messageSequence, sessionToken = session, peerToken = 1ul,
                frameFirst, packetBytes, crc32 = kind == 0 ? 0u : 77u,
                messageKind = kind, recordCount = count, operationFrame,
                senderSlot = sender, recipientSlot = recipient,
                port, opcode, payload, message,
            });
        }
        for (int file = 0; file < peerCount; ++file)
            lines[file].Add(Event(file, 47, (uint)file, uint.MaxValue,
                frameFirst: rosterHash, packetBytes: mask, count: (ushort)peerCount,
                message: "roster"));
        for (int recipient = 1; recipient < peerCount; ++recipient)
        {
            lines[0].Add(Event(0, 32, 0, (uint)recipient, 1, 5,
                frameFirst: 200, packetBytes: 64, count: 1,
                message: "channel 0xFD packet sent"));
            lines[recipient].Add(Event(recipient, 33, 0, (uint)recipient, 1, 5,
                frameFirst: 200, packetBytes: 64, count: 1,
                message: "channel 0xFD packet received"));
        }
        lines[0].Add(Event(0, 41, 0, uint.MaxValue, operationFrame: 200,
            port: 0x1201, opcode: 1, payload: 1, message: "accepted"));
        lines[0].Add(Event(0, 43, 0, uint.MaxValue, operationFrame: 200,
            port: 0x1201, opcode: 1, payload: 1, message: "sealed"));
        for (int file = 1; file < peerCount; ++file)
            lines[file].Add(Event(file, 44, 0, uint.MaxValue, operationFrame: 200,
                port: 0x1201, opcode: 1, payload: 1, message: "received"));
        for (int file = 0; file < peerCount; ++file)
            lines[file].Add(Event(file, 45, 0, uint.MaxValue, operationFrame: 200,
                port: 0x1201, opcode: 1, payload: 1, message: "dispatch"));
        string[] paths = new string[peerCount];
        for (int file = 0; file < peerCount; ++file)
        {
            paths[file] = Path.Combine(directory, $"peer-{file}.jsonl");
            File.WriteAllLines(paths[file], lines[file]);
        }
        return paths;
    }

    private sealed class AcceptanceException(string message) : Exception(message);
}

internal static class PairLogAnalyzer
{
    public static int Analyze(string first, string second, TextWriter output) =>
        GroupLogAnalyzer.Analyze([first, second], output);
}
