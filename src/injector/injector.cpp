#define _CRT_RAND_S
#include "probe_shared.hpp"

#include <TlHelp32.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

using namespace isaac_probe;

namespace {

constexpr std::uint32_t kInvalidObservation = 0xFFFFFFFFu;

enum class Action {
    Run,
    Unload,
    Status,
    Arm,
    Disarm,
    MarkStage,
    NewSession,
    AnalyzePair,
    AnalyzeM5FixedMapping,
    AnalyzeM5FixedPrereqs,
    SelfTest,
};

struct Options {
    Action action = Action::Run;
    bool action_explicit = false;
    DWORD pid = 0;
    ProbeMode mode = ProbeMode::Passive;
    std::filesystem::path dll_path;
    std::filesystem::path log_path;
    std::string peer;
    std::array<std::uint8_t, 16> session{};
    bool has_session = false;
    std::uint32_t ping_count = kDefaultActivePingCount;
    std::filesystem::path analyze_a;
    std::filesystem::path analyze_b;
    std::vector<std::filesystem::path> analyze_paths;
    DiagnosticStage diagnostic_stage = DiagnosticStage::Unspecified;
    unsigned duration_seconds = 30;
    bool keep_loaded = false;
};

std::wstring Widen(const std::string& text) {
    if (text.empty()) return {};
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size);
    return result;
}

std::string JsonEscape(const char* text) {
    std::ostringstream output;
    if (!text) return {};
    for (const unsigned char ch : std::string(text)) {
        switch (ch) {
        case '"': output << "\\\""; break;
        case '\\': output << "\\\\"; break;
        case '\b': output << "\\b"; break;
        case '\f': output << "\\f"; break;
        case '\n': output << "\\n"; break;
        case '\r': output << "\\r"; break;
        case '\t': output << "\\t"; break;
        default:
            if (ch < 0x20) {
                output << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                       << static_cast<unsigned>(ch) << std::dec;
            } else {
                output << static_cast<char>(ch);
            }
        }
    }
    return output.str();
}

std::string PrefixHex(const ProbeEvent& event) {
    std::ostringstream output;
    const auto length = (std::min)(static_cast<std::size_t>(event.data_length), sizeof(event.prefix));
    output << std::hex << std::setfill('0');
    for (std::size_t i = 0; i < length; ++i) output << std::setw(2) << static_cast<unsigned>(event.prefix[i]);
    return output.str();
}

void WriteEvent(std::ostream& output, const ProbeEvent& event) {
    output << "{\"sequence\":" << event.sequence
           << ",\"qpc\":" << event.qpc
           << ",\"relatedSequence\":" << event.related_sequence
           << ",\"type\":\"" << EventTypeName(static_cast<EventType>(event.type)) << "\""
           << ",\"thread\":" << event.thread_id
           << ",\"rva\":\"0x" << std::hex << std::uppercase << event.rva << std::dec << "\""
           << ",\"onlineFrame\":" << event.online_frame
           << ",\"result\":" << event.result
           << ",\"channel\":" << event.channel
           << ",\"reliability\":" << event.reliability
           << ",\"length\":" << event.data_length
           << ",\"crc32\":\"0x" << std::hex << std::uppercase << event.crc32 << std::dec << "\""
           << ",\"relatedCrc32\":\"0x" << std::hex << std::uppercase << event.related_crc32 << std::dec << "\""
           << ",\"relatedChannel\":" << event.related_channel
           << ",\"relatedLength\":" << event.related_length
           << ",\"value0\":" << event.value0
           << ",\"value1\":" << event.value1
           << ",\"value2\":" << event.value2
           << ",\"value3\":" << event.value3
           << ",\"pointer0\":\"0x" << std::hex << std::uppercase << event.pointer0 << "\""
           << ",\"pointer1\":\"0x" << event.pointer1 << "\""
           << ",\"pointer2\":\"0x" << event.pointer2 << std::dec << "\""
           << ",\"peerA\":\"" << JsonEscape(event.peer_a) << "\""
           << ",\"peerB\":\"" << JsonEscape(event.peer_b) << "\""
           << ",\"socket\":\"" << JsonEscape(event.socket_name) << "\""
           << ",\"prefix\":\"" << PrefixHex(event) << "\"}\n";
}

bool ParseUnsigned(const std::wstring& text, DWORD& value) {
    wchar_t* end = nullptr;
    const unsigned long parsed = wcstoul(text.c_str(), &end, 10);
    if (!end || *end != L'\0' || parsed == 0) return false;
    value = static_cast<DWORD>(parsed);
    return true;
}

bool ParseSession(const std::wstring& text, std::array<std::uint8_t, 16>& session) {
    if (text.size() != 32) return false;
    auto nibble = [](wchar_t value) -> int {
        if (value >= L'0' && value <= L'9') return value - L'0';
        if (value >= L'a' && value <= L'f') return value - L'a' + 10;
        if (value >= L'A' && value <= L'F') return value - L'A' + 10;
        return -1;
    };
    for (std::size_t index = 0; index < session.size(); ++index) {
        const int high = nibble(text[index * 2]);
        const int low = nibble(text[index * 2 + 1]);
        if (high < 0 || low < 0) return false;
        session[index] = static_cast<std::uint8_t>((high << 4) | low);
    }
    return true;
}

std::string SessionHex(const std::uint8_t* session) {
    std::ostringstream output;
    output << std::hex << std::setfill('0');
    for (std::size_t index = 0; index < 16; ++index) {
        output << std::setw(2) << static_cast<unsigned>(session[index]);
    }
    return output.str();
}

bool SetAction(Options& options, Action action) {
    if (options.action_explicit && options.action != action) return false;
    options.action = action;
    options.action_explicit = true;
    return true;
}

bool ParseOptions(int argc, wchar_t** argv, Options& options) {
    if (argc == 2 && std::wstring(argv[1]) == L"--self-test") {
        options.action = Action::SelfTest;
        options.action_explicit = true;
        return true;
    }
    for (int i = 1; i < argc; ++i) {
        const std::wstring argument = argv[i];
        auto require_value = [&](const wchar_t* name) -> const wchar_t* {
            if (i + 1 >= argc) {
                std::wcerr << L"missing value for " << name << L"\n";
                return nullptr;
            }
            return argv[++i];
        };
        if (argument == L"--pid") {
            const wchar_t* value = require_value(L"--pid");
            if (!value || !ParseUnsigned(value, options.pid)) return false;
        } else if (argument == L"--unload") {
            const wchar_t* value = require_value(L"--unload");
            if (!value || !ParseUnsigned(value, options.pid)) return false;
            if (!SetAction(options, Action::Unload)) return false;
        } else if (argument == L"--status") {
            const wchar_t* value = require_value(L"--status");
            if (!value || !ParseUnsigned(value, options.pid) ||
                !SetAction(options, Action::Status)) return false;
        } else if (argument == L"--arm") {
            const wchar_t* value = require_value(L"--arm");
            if (!value || !ParseUnsigned(value, options.pid) ||
                !SetAction(options, Action::Arm)) return false;
        } else if (argument == L"--disarm") {
            const wchar_t* value = require_value(L"--disarm");
            if (!value || !ParseUnsigned(value, options.pid) ||
                !SetAction(options, Action::Disarm)) return false;
        } else if (argument == L"--mark-stage") {
            const wchar_t* pid = require_value(L"--mark-stage");
            const wchar_t* stage = require_value(L"--mark-stage");
            DWORD parsed_stage = 0;
            if (!pid || !stage || !ParseUnsigned(pid, options.pid) ||
                !ParseUnsigned(stage, parsed_stage) || parsed_stage > 7 ||
                !SetAction(options, Action::MarkStage)) return false;
            options.diagnostic_stage = static_cast<DiagnosticStage>(parsed_stage);
        } else if (argument == L"--new-session") {
            if (!SetAction(options, Action::NewSession)) return false;
        } else if (argument == L"--analyze-pair") {
            const wchar_t* first = require_value(L"--analyze-pair");
            if (!first) return false;
            const wchar_t* second = require_value(L"--analyze-pair");
            if (!second || !SetAction(options, Action::AnalyzePair)) return false;
            options.analyze_a = first;
            options.analyze_b = second;
        } else if (argument == L"--analyze-m5-fixed-prereqs") {
            if (!SetAction(options, Action::AnalyzeM5FixedPrereqs)) return false;
            while (i + 1 < argc && options.analyze_paths.size() < 4) {
                const std::wstring candidate = argv[i + 1];
                if (candidate.rfind(L"--", 0) == 0) break;
                options.analyze_paths.emplace_back(argv[++i]);
            }
        } else if (argument == L"--analyze-m5-fixed-mapping") {
            if (!SetAction(options, Action::AnalyzeM5FixedMapping)) return false;
            while (i + 1 < argc && options.analyze_paths.size() < 4) {
                const std::wstring candidate = argv[i + 1];
                if (candidate.rfind(L"--", 0) == 0) break;
                options.analyze_paths.emplace_back(argv[++i]);
            }
        } else if (argument == L"--dll") {
            const wchar_t* value = require_value(L"--dll");
            if (!value) return false;
            options.dll_path = value;
        } else if (argument == L"--log") {
            const wchar_t* value = require_value(L"--log");
            if (!value) return false;
            options.log_path = value;
        } else if (argument == L"--mode") {
            const wchar_t* value = require_value(L"--mode");
            if (!value) return false;
            if (std::wstring(value) == L"passive") options.mode = ProbeMode::Passive;
            else if (std::wstring(value) == L"active") options.mode = ProbeMode::Active;
            else if (std::wstring(value) == L"mapping") options.mode = ProbeMode::Mapping;
            else return false;
        } else if (argument == L"--peer") {
            const wchar_t* value = require_value(L"--peer");
            if (!value) return false;
            const std::wstring wide = value;
            const int size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                                 nullptr, 0, nullptr, nullptr);
            options.peer.resize(static_cast<std::size_t>(size));
            WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                options.peer.data(), size, nullptr, nullptr);
        } else if (argument == L"--session") {
            const wchar_t* value = require_value(L"--session");
            if (!value || !ParseSession(value, options.session)) return false;
            options.has_session = true;
        } else if (argument == L"--count") {
            const wchar_t* value = require_value(L"--count");
            DWORD parsed = 0;
            if (!value || !ParseUnsigned(value, parsed) || parsed > kMaxActivePingCount) return false;
            options.ping_count = parsed;
        } else if (argument == L"--duration") {
            const wchar_t* value = require_value(L"--duration");
            DWORD parsed = 0;
            if (!value || !ParseUnsigned(value, parsed)) return false;
            options.duration_seconds = parsed;
        } else if (argument == L"--keep-loaded") {
            options.keep_loaded = true;
        } else {
            std::wcerr << L"unknown argument: " << argument << L"\n";
            return false;
        }
    }
    if (options.action == Action::NewSession || options.action == Action::SelfTest) return true;
    if (options.action == Action::AnalyzePair) return options.has_session &&
        !options.analyze_a.empty() && !options.analyze_b.empty();
    if (options.action == Action::AnalyzeM5FixedMapping ||
        options.action == Action::AnalyzeM5FixedPrereqs) {
        return options.analyze_paths.size() >= 2 && options.analyze_paths.size() <= 4;
    }
    if (!options.pid) return false;
    if ((options.action == Action::Arm || options.action == Action::Disarm) &&
        !options.has_session) return false;
    if (options.action == Action::Run && options.mode == ProbeMode::Active) {
        if (options.peer != "auto" || !options.has_session || options.keep_loaded) {
            std::wcerr << L"active mode requires --peer auto, --session <32hex>, and automatic unload\n";
            return false;
        }
    }
    return true;
}

std::filesystem::path ExecutableDirectory() {
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    return std::filesystem::path(std::wstring(path, length)).parent_path();
}

bool IsTargetIsaac(HANDLE process) {
    wchar_t path[MAX_PATH]{};
    DWORD size = static_cast<DWORD>(std::size(path));
    if (!QueryFullProcessImageNameW(process, 0, path, &size)) return false;
    std::filesystem::path image(std::wstring(path, size));
    return _wcsicmp(image.filename().c_str(), L"isaac-ng.exe") == 0;
}

HMODULE FindRemoteModule(DWORD pid, const wchar_t* filename) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snapshot == INVALID_HANDLE_VALUE) return nullptr;
    MODULEENTRY32W entry{sizeof(entry)};
    HMODULE result = nullptr;
    if (Module32FirstW(snapshot, &entry)) {
        do {
            if (_wcsicmp(entry.szModule, filename) == 0) {
                result = entry.hModule;
                break;
            }
        } while (Module32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return result;
}

bool InjectDll(HANDLE process, const std::filesystem::path& dll_path) {
    const std::wstring absolute = std::filesystem::absolute(dll_path).wstring();
    const SIZE_T bytes = (absolute.size() + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote) return false;
    bool success = false;
    if (WriteProcessMemory(process, remote, absolute.c_str(), bytes, nullptr)) {
        const auto load_library = reinterpret_cast<LPTHREAD_START_ROUTINE>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
        HANDLE thread = CreateRemoteThread(process, nullptr, 0, load_library, remote, 0, nullptr);
        if (thread) {
            if (WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0) {
                DWORD result = 0;
                success = GetExitCodeThread(thread, &result) && result != 0;
            }
            CloseHandle(thread);
        }
    }
    VirtualFreeEx(process, remote, 0, MEM_RELEASE);
    return success;
}

std::uint8_t* FindShutdownExport(HMODULE module) {
    auto* address = reinterpret_cast<std::uint8_t*>(GetProcAddress(module, "ProbeShutdown"));
    if (!address) {
        address = reinterpret_cast<std::uint8_t*>(GetProcAddress(module, "_ProbeShutdown@4"));
    }
    return address;
}

bool InvokeShutdown(HANDLE process, DWORD pid, const std::filesystem::path& dll_path) {
    HMODULE remote_module = FindRemoteModule(pid, L"isaac-sync-probe.dll");
    if (!remote_module) {
        std::wcerr << L"probe DLL is not loaded in target\n";
        return false;
    }
    HMODULE local_module = LoadLibraryExW(dll_path.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!local_module) return false;
    const auto local_export = FindShutdownExport(local_module);
    if (!local_export) {
        FreeLibrary(local_module);
        return false;
    }
    const auto delta = local_export - reinterpret_cast<std::uint8_t*>(local_module);
    const auto remote_export = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        reinterpret_cast<std::uint8_t*>(remote_module) + delta);
    HANDLE thread = CreateRemoteThread(process, nullptr, 0, remote_export, nullptr, 0, nullptr);
    bool success = false;
    if (thread) {
        if (WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0) {
            DWORD exit_code = 1;
            success = GetExitCodeThread(thread, &exit_code) && exit_code == 0;
        }
        CloseHandle(thread);
    }
    FreeLibrary(local_module);
    return success;
}

const char* ActivePhaseName(ActivePhase phase) {
    switch (phase) {
    case ActivePhase::Disabled: return "DISABLED";
    case ActivePhase::Discovering: return "DISCOVERING";
    case ActivePhase::ReadyDisarmed: return "READY-DISARMED";
    case ActivePhase::Handshaking: return "HANDSHAKING";
    case ActivePhase::Running: return "RUNNING";
    case ActivePhase::Finishing: return "FINISHING";
    case ActivePhase::PostObserve: return "POST-OBSERVE";
    case ActivePhase::Passed: return "PASSED";
    case ActivePhase::Failed: return "FAILED";
    default: return "UNKNOWN";
    }
}

const char* ActiveFailureName(ActiveFailure failure) {
    switch (failure) {
    case ActiveFailure::None: return "none";
    case ActiveFailure::BackendMismatch: return "backend_mismatch";
    case ActiveFailure::InterfaceUnavailable: return "interface_unavailable";
    case ActiveFailure::VtableOwnerMismatch: return "vtable_owner_mismatch";
    case ActiveFailure::PeerConflict: return "peer_conflict";
    case ActiveFailure::OriginalChannelConflict: return "original_channel_conflict";
    case ActiveFailure::OriginalSendFailure: return "original_send_failure";
    case ActiveFailure::SidecarSendFailure: return "sidecar_send_failure";
    case ActiveFailure::SidecarReadFailure: return "sidecar_read_failure";
    case ActiveFailure::PacketSize: return "packet_size";
    case ActiveFailure::PacketHeader: return "packet_header";
    case ActiveFailure::PacketPeer: return "packet_peer";
    case ActiveFailure::PacketInstance: return "packet_instance";
    case ActiveFailure::PacketSequence: return "packet_sequence";
    case ActiveFailure::PacketState: return "packet_state";
    case ActiveFailure::PacketCorrelation: return "packet_correlation";
    case ActiveFailure::ManualStop: return "manual_stop";
    case ActiveFailure::ControllerTimeout: return "controller_timeout";
    default: return "unknown";
    }
}

bool OpenExistingShared(DWORD pid, HANDLE& mapping, SharedProbeBuffer*& shared) {
    wchar_t mapping_name[64]{};
    BuildMappingName(pid, mapping_name);
    mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mapping_name);
    if (!mapping) return false;
    shared = static_cast<SharedProbeBuffer*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                                           sizeof(SharedProbeBuffer)));
    if (!shared || shared->magic != kSharedMagic || shared->version != kSharedVersion ||
        shared->event_size != sizeof(ProbeEvent) || shared->capacity != kEventCapacity) {
        if (shared) UnmapViewOfFile(shared);
        CloseHandle(mapping);
        mapping = nullptr;
        shared = nullptr;
        return false;
    }
    return true;
}

void CloseExistingShared(HANDLE mapping, SharedProbeBuffer* shared) {
    if (shared) UnmapViewOfFile(shared);
    if (mapping) CloseHandle(mapping);
}

void PrintActiveStatus(const SharedProbeBuffer& shared) {
    const auto phase = static_cast<ActivePhase>(shared.active.phase);
    const auto failure = static_cast<ActiveFailure>(shared.active.failure);
    const std::uint64_t peer = static_cast<std::uint64_t>(shared.active.remote_peer_low) |
                               (static_cast<std::uint64_t>(shared.active.remote_peer_high) << 32);
    std::cout << "probe=" << shared.status << "\n"
              << "phase=" << ActivePhaseName(phase)
              << " failure=" << ActiveFailureName(failure)
              << " status=" << shared.active.status << "\n"
              << "session=" << SessionHex(shared.active.session_id)
              << " instance=" << shared.active.instance_id
              << " peer=" << (peer ? std::to_string(peer) : std::string("none")) << "\n"
              << "baseline frames/send/recv=" << shared.active.baseline_success_frames << "/"
              << shared.active.baseline_channel0_sends << "/"
              << shared.active.baseline_channel0_receives << "\n"
              << "active frames/send/recv=" << shared.active.active_success_frames << "/"
              << shared.active.active_channel0_sends << "/"
              << shared.active.active_channel0_receives
              << " ping sent/recv=" << shared.active.pings_sent << "/"
              << shared.active.pings_received << " pong sent/recv=" << shared.active.pongs_sent
              << "/" << shared.active.pongs_received << " tx/rx="
              << shared.active.last_tx_sequence << "/" << shared.active.last_rx_sequence << "\n"
              << "post frames/send/recv=" << shared.active.post_success_frames << "/"
              << shared.active.post_channel0_sends << "/"
              << shared.active.post_channel0_receives << " rejects="
              << shared.active.sidecar_rejects << "\n";
}

int ControlExisting(const Options& options) {
    HANDLE mapping = nullptr;
    SharedProbeBuffer* shared = nullptr;
    if (!OpenExistingShared(options.pid, mapping, shared)) {
        std::wcerr << L"probe shared mapping was not found or has an incompatible version\n";
        return 13;
    }
    int result = 0;
    if (options.action == Action::Status) {
        if (shared->mode == static_cast<std::uint32_t>(ProbeMode::Active)) {
            PrintActiveStatus(*shared);
        } else {
            const auto stage = static_cast<DiagnosticStage>(
                InterlockedCompareExchange(&shared->diagnostic_stage, 0, 0));
            std::cout << "probe=" << shared->status << " mode=" << shared->mode
                      << " stage=" << DiagnosticStageName(stage) << "\n";
        }
    } else if (options.action == Action::MarkStage) {
        if (shared->mode != static_cast<std::uint32_t>(ProbeMode::Mapping)) {
            std::wcerr << L"stage markers require a mapping diagnostics probe\n";
            result = 14;
        } else {
            InterlockedExchange(&shared->diagnostic_stage,
                                static_cast<LONG>(options.diagnostic_stage));
            std::cout << "diagnostic stage="
                      << DiagnosticStageName(options.diagnostic_stage) << "\n";
        }
    } else {
        if (shared->mode != static_cast<std::uint32_t>(ProbeMode::Active) ||
            !options.has_session ||
            std::memcmp(shared->active.session_id, options.session.data(), options.session.size()) != 0) {
            std::wcerr << L"active session code does not match the loaded probe\n";
            result = 14;
        } else if (options.action == Action::Arm) {
            const ActivePhase phase = static_cast<ActivePhase>(
                InterlockedCompareExchange(&shared->active.phase, 0, 0));
            if (phase != ActivePhase::ReadyDisarmed) {
                std::wcerr << L"probe is not READY-DISARMED\n";
                result = 15;
            } else {
                InterlockedExchange(&shared->active.command, static_cast<LONG>(ActiveCommand::Arm));
                std::wcout << L"arm accepted; the DLL will start on the next frame update\n";
            }
        } else if (options.action == Action::Disarm) {
            InterlockedExchange(&shared->active.command, static_cast<LONG>(ActiveCommand::Stop));
            std::wcout << L"disarm requested; wait for phase FAILED/manual_stop before unloading\n";
        }
    }
    CloseExistingShared(mapping, shared);
    return result;
}

std::uint64_t Random64() {
    unsigned int low = 0;
    unsigned int high = 0;
    if (rand_s(&low) != 0 || rand_s(&high) != 0) return 0;
    return static_cast<std::uint64_t>(low) | (static_cast<std::uint64_t>(high) << 32);
}

std::array<std::uint8_t, 16> NewSession() {
    std::array<std::uint8_t, 16> session{};
    for (std::size_t offset = 0; offset < session.size(); offset += sizeof(unsigned int)) {
        unsigned int value = 0;
        if (rand_s(&value) != 0) return {};
        std::memcpy(session.data() + offset, &value, sizeof(value));
    }
    return session;
}

struct ParsedEvent {
    std::uint64_t sequence = 0;
    std::uint64_t related_sequence = 0;
    std::uint32_t type_value = 0;
    std::string type;
    std::uint32_t online_frame = 0;
    std::uint32_t result = 0;
    std::uint32_t channel = 0;
    std::uint32_t reliability = 0;
    std::uint32_t length = 0;
    std::uint32_t crc32 = 0;
    std::uint32_t related_crc32 = 0;
    std::uint32_t related_channel = 0;
    std::uint32_t related_length = 0;
    std::uint32_t value0 = 0;
    std::uint32_t value1 = 0;
    std::uint32_t value2 = 0;
    std::uint32_t value3 = 0;
    std::uint32_t pointer0 = 0;
    std::uint32_t pointer1 = 0;
    std::uint32_t pointer2 = 0;
    std::string peer_a;
    std::string peer_b;
    std::string socket_name;
    std::string prefix;
};

bool JsonStringField(const std::string& line, const char* name, std::string& value) {
    const std::string marker = std::string("\"") + name + "\":\"";
    const std::size_t begin = line.find(marker);
    if (begin == std::string::npos) return false;
    const std::size_t value_begin = begin + marker.size();
    const std::size_t end = line.find('"', value_begin);
    if (end == std::string::npos) return false;
    value = line.substr(value_begin, end - value_begin);
    return true;
}

bool JsonUnsignedField(const std::string& line, const char* name, std::uint64_t& value) {
    const std::string marker = std::string("\"") + name + "\":";
    const std::size_t begin = line.find(marker);
    if (begin == std::string::npos) return false;
    std::size_t value_begin = begin + marker.size();
    bool quoted = value_begin < line.size() && line[value_begin] == '"';
    if (quoted) ++value_begin;
    std::size_t end = value_begin;
    while (end < line.size() && line[end] != ',' && line[end] != '}' &&
           (!quoted || line[end] != '"')) ++end;
    if (end == value_begin) return false;
    try {
        std::size_t consumed = 0;
        value = std::stoull(line.substr(value_begin, end - value_begin), &consumed, 0);
        return consumed == end - value_begin;
    } catch (...) {
        return false;
    }
}

bool ParseLogEvent(const std::string& line, ParsedEvent& event) {
    std::uint64_t value = 0;
    if (!JsonUnsignedField(line, "sequence", event.sequence) ||
        !JsonUnsignedField(line, "relatedSequence", event.related_sequence) ||
        !JsonStringField(line, "type", event.type) ||
        !JsonUnsignedField(line, "onlineFrame", value)) return false;
    event.online_frame = static_cast<std::uint32_t>(value);
    if (!JsonUnsignedField(line, "result", value)) return false;
    event.result = static_cast<std::uint32_t>(value);
    if (!JsonUnsignedField(line, "channel", value)) return false;
    event.channel = static_cast<std::uint32_t>(value);
    if (!JsonUnsignedField(line, "reliability", value)) return false;
    event.reliability = static_cast<std::uint32_t>(value);
    if (!JsonUnsignedField(line, "length", value)) return false;
    event.length = static_cast<std::uint32_t>(value);
    if (!JsonUnsignedField(line, "crc32", value)) return false;
    event.crc32 = static_cast<std::uint32_t>(value);
    if (!JsonUnsignedField(line, "relatedCrc32", value)) return false;
    event.related_crc32 = static_cast<std::uint32_t>(value);
    if (!JsonUnsignedField(line, "relatedChannel", value)) return false;
    event.related_channel = static_cast<std::uint32_t>(value);
    if (!JsonUnsignedField(line, "relatedLength", value)) return false;
    event.related_length = static_cast<std::uint32_t>(value);
    if (!JsonUnsignedField(line, "value0", value)) return false;
    event.value0 = static_cast<std::uint32_t>(value);
    if (!JsonUnsignedField(line, "value1", value)) return false;
    event.value1 = static_cast<std::uint32_t>(value);
    if (!JsonUnsignedField(line, "value2", value)) return false;
    event.value2 = static_cast<std::uint32_t>(value);
    if (!JsonUnsignedField(line, "value3", value)) return false;
    event.value3 = static_cast<std::uint32_t>(value);
    if (!JsonUnsignedField(line, "pointer0", value)) return false;
    event.pointer0 = static_cast<std::uint32_t>(value);
    if (!JsonUnsignedField(line, "pointer1", value)) return false;
    event.pointer1 = static_cast<std::uint32_t>(value);
    if (!JsonUnsignedField(line, "pointer2", value)) return false;
    event.pointer2 = static_cast<std::uint32_t>(value);
    return JsonStringField(line, "peerA", event.peer_a) &&
           JsonStringField(line, "peerB", event.peer_b) &&
           JsonStringField(line, "socket", event.socket_name) &&
           JsonStringField(line, "prefix", event.prefix);
}

bool DecodeHex(const std::string& text, std::vector<std::uint8_t>& bytes) {
    if (text.size() % 2 != 0) return false;
    bytes.clear();
    bytes.reserve(text.size() / 2);
    auto nibble = [](char value) -> int {
        if (value >= '0' && value <= '9') return value - '0';
        if (value >= 'a' && value <= 'f') return value - 'a' + 10;
        if (value >= 'A' && value <= 'F') return value - 'A' + 10;
        return -1;
    };
    for (std::size_t index = 0; index < text.size(); index += 2) {
        const int high = nibble(text[index]);
        const int low = nibble(text[index + 1]);
        if (high < 0 || low < 0) return false;
        bytes.push_back(static_cast<std::uint8_t>((high << 4) | low));
    }
    return true;
}

bool LoadEvents(const std::filesystem::path& path, std::vector<ParsedEvent>& events,
                std::string& error) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        error = "cannot open " + path.string();
        return false;
    }
    std::string line;
    std::uint64_t expected = 1;
    while (std::getline(input, line)) {
        if (line.empty()) continue;
        ParsedEvent event{};
        if (!ParseLogEvent(line, event)) {
            error = "invalid JSONL event in " + path.string();
            return false;
        }
        if (event.sequence != expected) {
            error = "event sequence gap in " + path.string() + " at " + std::to_string(expected);
            return false;
        }
        ++expected;
        events.push_back(std::move(event));
    }
    if (events.empty()) {
        error = "empty log " + path.string();
        return false;
    }
    return true;
}

using PacketKey = std::tuple<std::uint64_t, std::uint64_t, std::uint32_t, std::uint32_t>;

struct HostAnalysis {
    std::uint64_t instance = 0;
    std::uint32_t target = 0;
    std::map<PacketKey, unsigned> sends;
    std::map<PacketKey, unsigned> receives;
    std::array<std::uint32_t, 7> sent_kinds{};
    std::array<std::uint32_t, 7> received_kinds{};
    std::uint32_t original_sends = 0;
    std::uint32_t original_receives = 0;
    std::uint32_t successful_frames = 0;
};

bool ParseSidecarIdentity(const ParsedEvent& event,
                          const std::array<std::uint8_t, 16>& session,
                          std::uint64_t& instance, std::string& error) {
    std::vector<std::uint8_t> prefix;
    if (!DecodeHex(event.prefix, prefix) || prefix.size() != 32 ||
        std::memcmp(prefix.data(), kActiveMagic, sizeof(kActiveMagic)) != 0 ||
        prefix[4] != 1 || prefix[5] != 0 || prefix[6] != event.value0 ||
        prefix[7] != kActivePacketSize ||
        std::memcmp(prefix.data() + 8, session.data(), session.size()) != 0) {
        error = "sidecar prefix/session/protocol mismatch at event " +
                std::to_string(event.sequence);
        return false;
    }
    instance = 0;
    for (std::size_t index = 0; index < sizeof(instance); ++index) {
        instance |= static_cast<std::uint64_t>(prefix[24 + index]) << (index * 8);
    }
    return instance != 0;
}

bool AnalyzeHost(const std::vector<ParsedEvent>& events,
                 const std::array<std::uint8_t, 16>& session,
                 HostAnalysis& analysis, std::string& error) {
    std::size_t arm_index = events.size();
    std::size_t summary_index = events.size();
    for (std::size_t index = 0; index < events.size(); ++index) {
        if (events[index].type == "sidecar_reject") {
            error = "sidecar reject event " + std::to_string(events[index].sequence);
            return false;
        }
        if (events[index].type == "active_armed" && arm_index == events.size()) arm_index = index;
        if (events[index].type == "active_summary" && events[index].result == 0) summary_index = index;
    }
    if (arm_index == events.size() || summary_index == events.size() || summary_index <= arm_index) {
        error = "missing successful armed-to-summary window";
        return false;
    }

    std::uint64_t expected_send_sequence = 1;
    std::uint64_t expected_receive_sequence = 1;
    bool frame_open = false;
    std::uint32_t frame_enter = 0;
    std::uint32_t candidates = 0;
    for (std::size_t index = arm_index; index <= summary_index; ++index) {
        const ParsedEvent& event = events[index];
        if (event.type == "sidecar_send" || event.type == "sidecar_receive") {
            if (event.channel != kCustomChannel || event.reliability != 2 || event.length != 60 ||
                event.result != 1 || event.value0 < 1 || event.value0 > 6) {
                error = "invalid sidecar transport fields at event " + std::to_string(event.sequence);
                return false;
            }
            std::uint64_t instance = 0;
            if (!ParseSidecarIdentity(event, session, instance, error)) return false;
            if (!analysis.target) analysis.target = event.value3;
            if (analysis.target != event.value3 || analysis.target == 0 ||
                analysis.target > kMaxActivePingCount) {
                error = "inconsistent target ping count";
                return false;
            }
            const bool send = event.type == "sidecar_send";
            std::uint64_t& expected = send ? expected_send_sequence : expected_receive_sequence;
            if (event.related_sequence != expected++) {
                error = std::string(send ? "send" : "receive") +
                        " txSequence gap at event " + std::to_string(event.sequence);
                return false;
            }
            if (send) {
                if (!analysis.instance) analysis.instance = instance;
                if (analysis.instance != instance) {
                    error = "local sender instance changed";
                    return false;
                }
            }
            PacketKey key{instance, event.related_sequence, event.value0, event.crc32};
            auto& collection = send ? analysis.sends : analysis.receives;
            if (++collection[key] != 1) {
                error = "duplicate sidecar packet key";
                return false;
            }
            auto& counts = send ? analysis.sent_kinds : analysis.received_kinds;
            ++counts[event.value0];
        } else if (event.type == "steam_send") {
            if (event.channel != 0 || event.result != 1 || event.prefix.rfind("49534350", 0) == 0) {
                error = "original Steam send invariant failed at event " +
                        std::to_string(event.sequence);
                return false;
            }
            ++analysis.original_sends;
        } else if (event.type == "steam_packet_available") {
            if (event.channel != 0) {
                error = "original Steam available polled a nonzero channel";
                return false;
            }
        } else if (event.type == "steam_receive") {
            if (event.channel != 0 || event.result != 1 || event.prefix.rfind("49534350", 0) == 0) {
                error = "original Steam receive invariant failed at event " +
                        std::to_string(event.sequence);
                return false;
            }
            ++analysis.original_receives;
        } else if (event.type == "frame_update_enter") {
            if (frame_open) {
                error = "nested frame_update_enter";
                return false;
            }
            frame_open = true;
            frame_enter = event.online_frame;
            candidates = 0;
        } else if (event.type == "dispatch_candidate_pre" && frame_open) {
            ++candidates;
            if (event.online_frame != frame_enter) {
                error = "candidate onlineFrame differs from frame entry";
                return false;
            }
        } else if (event.type == "frame_update_exit") {
            if (!frame_open) {
                error = "frame_update_exit without entry";
                return false;
            }
            if (event.result != 0) {
                if (candidates != 1 || event.online_frame != frame_enter + 1) {
                    error = "successful frame did not have one candidate and F+1 exit";
                    return false;
                }
                ++analysis.successful_frames;
            } else if (candidates != 0 || event.online_frame != frame_enter) {
                error = "stalled frame changed state or reached candidate";
                return false;
            }
            frame_open = false;
        }
    }
    if (frame_open) {
        error = "truncated frame at end of active window";
        return false;
    }
    if (analysis.instance == 0 || analysis.target == 0) {
        error = "no sidecar packets found";
        return false;
    }
    const std::uint32_t target = analysis.target;
    const std::array<std::uint32_t, 7> expected{{0, 1, 1, target, target, 1, 1}};
    if (analysis.sent_kinds != expected || analysis.received_kinds != expected) {
        error = "HELLO/PING/PONG/FIN kind counts were not exact";
        return false;
    }
    if (analysis.original_sends < 300 || analysis.original_receives < 300 ||
        analysis.successful_frames < target) {
        error = "insufficient original channel 0 or frame activity in active window";
        return false;
    }
    return true;
}

bool PairCorresponds(const HostAnalysis& a, const HostAnalysis& b) {
    return a.instance != 0 && b.instance != 0 && a.instance != b.instance &&
           a.target == kDefaultActivePingCount && b.target == a.target &&
           a.sends == b.receives && b.sends == a.receives;
}

int AnalyzePair(const Options& options) {
    std::vector<ParsedEvent> first;
    std::vector<ParsedEvent> second;
    std::string error;
    if (!LoadEvents(options.analyze_a, first, error) || !LoadEvents(options.analyze_b, second, error)) {
        std::cerr << "pair analysis failed: " << error << "\n";
        return 20;
    }
    HostAnalysis a{};
    HostAnalysis b{};
    if (!AnalyzeHost(first, options.session, a, error) ||
        !AnalyzeHost(second, options.session, b, error)) {
        std::cerr << "pair analysis failed: " << error << "\n";
        return 21;
    }
    if (!PairCorresponds(a, b)) {
        std::cerr << "pair analysis failed: cross-host packet correspondence mismatch\n";
        return 22;
    }
    std::cout << "pair analysis passed: target=" << a.target
              << " A(instance=" << a.instance << ", channel0=" << a.original_sends << "/"
              << a.original_receives << ", frames=" << a.successful_frames << ")"
              << " B(instance=" << b.instance << ", channel0=" << b.original_sends << "/"
              << b.original_receives << ", frames=" << b.successful_frames << ")\n";
    return 0;
}

struct PrereqHostAnalysis {
    std::uint32_t peer_count = 0;
    std::uint32_t local_slot = kInvalidObservation;
    std::uint32_t roster_token = 0;
    std::array<std::uint32_t, 4> candidate_player_by_slot{{
        kInvalidObservation, kInvalidObservation, kInvalidObservation, kInvalidObservation,
    }};
    std::array<std::uint32_t, 4> observed_player_by_slot{{
        kInvalidObservation, kInvalidObservation, kInvalidObservation, kInvalidObservation,
    }};
    std::array<std::uint32_t, 4> new_game_player_by_slot{{
        kInvalidObservation, kInvalidObservation, kInvalidObservation, kInvalidObservation,
    }};
    std::array<std::uint32_t, 4> correlation_votes{};
    std::uint32_t stable_first_frame = kInvalidObservation;
    std::uint32_t stable_last_frame = 0;
    std::uint32_t clear_signal_mask = 0;
};

using DeviceFrameMap = std::map<std::uint32_t, std::map<std::uint32_t, std::uint32_t>>;
using PlayerFrameMap = std::map<std::uint32_t,
                                std::map<std::uint32_t, std::pair<std::int32_t, std::int32_t>>>;

bool IsMovementZero(const std::pair<std::int32_t, std::int32_t>& movement) {
    return movement.first == 0 && movement.second == 0;
}

bool IsPrereqStage(std::uint32_t value) {
    return value >= static_cast<std::uint32_t>(DiagnosticStage::SinglePlayer) &&
           value <= static_cast<std::uint32_t>(DiagnosticStage::NewOnlineGame);
}

bool AnalyzePrereqHost(const std::vector<ParsedEvent>& events,
                       PrereqHostAnalysis& analysis, std::string& error,
                       bool require_lifecycle) {
    DeviceFrameMap device_frames;
    PlayerFrameMap player_frames;
    std::array<bool, 4> player_identity_seen{};
    std::array<bool, 4> new_game_player_identity_seen{};
    std::array<bool, 8> stage_seen{};
    std::array<std::uint64_t, 8> first_stage_sequence{};
    first_stage_sequence.fill((std::numeric_limits<std::uint64_t>::max)());
    std::array<std::vector<const ParsedEvent*>, 8> lifecycle_by_stage;
    bool new_game_roster_seen = false;
    bool new_game_started_seen = false;
    bool game_exit_seen = false;
    std::uint64_t new_game_roster_sequence = 0;
    std::uint64_t new_game_started_sequence = 0;
    std::uint64_t game_exit_sequence = 0;

    for (const ParsedEvent& event : events) {
        if (event.pointer0 || event.pointer1 || event.pointer2 ||
            !event.peer_a.empty() || !event.peer_b.empty() ||
            !event.socket_name.empty() || !event.prefix.empty()) {
            error = "mapping diagnostics exposed an identity, address, or packet prefix at sequence " +
                    std::to_string(event.sequence);
            return false;
        }
        if (event.channel == kCustomChannel) {
            error = "mapping diagnostics used reserved channel 0xFD at sequence " +
                    std::to_string(event.sequence);
            return false;
        }
        if (event.type == "steam_send" || event.type == "steam_receive" ||
            event.type == "steam_packet_available" || event.type == "eos_send" ||
            event.type == "eos_receive" || event.type == "sidecar_send" ||
            event.type == "sidecar_receive" || event.type == "sidecar_reject") {
            error = "mapping diagnostics emitted a network event at sequence " +
                    std::to_string(event.sequence);
            return false;
        }
        if (event.type == "lifecycle_signal") {
            if (!IsPrereqStage(event.related_length)) continue;
            stage_seen[event.related_length] = true;
            first_stage_sequence[event.related_length] = (std::min)(
                first_stage_sequence[event.related_length], event.sequence);
            lifecycle_by_stage[event.related_length].push_back(&event);
            continue;
        }
        if (event.type == "mapping_roster") {
            const bool stable = event.related_length ==
                static_cast<std::uint32_t>(DiagnosticStage::OnlineRosterStable);
            const bool new_game = event.related_length ==
                static_cast<std::uint32_t>(DiagnosticStage::NewOnlineGame);
            if ((!stable && !new_game) || event.result != 0 || event.value3 != 1) {
                continue;
            }
            if (event.value0 < 2 || event.value0 > 4 || event.value1 >= event.value0 ||
                event.crc32 == 0) {
                error = "invalid stable mapping roster at sequence " +
                        std::to_string(event.sequence);
                return false;
            }
            if (stable && !analysis.peer_count) {
                analysis.peer_count = event.value0;
                analysis.local_slot = event.value1;
                analysis.roster_token = event.crc32;
            } else if (!analysis.peer_count || analysis.peer_count != event.value0 ||
                       analysis.local_slot != event.value1 ||
                       analysis.roster_token != event.crc32) {
                error = "stable/new-game roster or local slot was inconsistent";
                return false;
            }
            if (stable) {
                analysis.stable_first_frame = (std::min)(analysis.stable_first_frame,
                                                          event.online_frame);
                analysis.stable_last_frame = (std::max)(analysis.stable_last_frame,
                                                         event.online_frame);
            } else {
                new_game_roster_seen = true;
                new_game_roster_sequence = (std::max)(new_game_roster_sequence,
                                                       event.sequence);
            }
            continue;
        }
        if (event.type == "mapping_device") {
            const bool stable = event.related_length ==
                static_cast<std::uint32_t>(DiagnosticStage::OnlineRosterStable);
            const bool new_game = event.related_length ==
                static_cast<std::uint32_t>(DiagnosticStage::NewOnlineGame);
            if ((!stable && !new_game) || event.result != 1 ||
                event.value0 >= 4 || event.value1 >= 4) {
                continue;
            }
            auto& mapping = stable ? analysis.candidate_player_by_slot
                                   : analysis.new_game_player_by_slot;
            std::uint32_t& candidate = mapping[event.value1];
            if (candidate == kInvalidObservation) candidate = event.value0;
            else if (candidate != event.value0) {
                error = "candidate device order changed within one game for slot " +
                        std::to_string(event.value1);
                return false;
            }
            if (stable) device_frames[event.online_frame][event.value1] = event.crc32;
            continue;
        }
        if (event.type == "mapping_lua_player") {
            const bool stable = event.related_length ==
                static_cast<std::uint32_t>(DiagnosticStage::OnlineRosterStable);
            const bool return_menu = event.related_length ==
                static_cast<std::uint32_t>(DiagnosticStage::ReturnMenu);
            const bool new_game = event.related_length ==
                static_cast<std::uint32_t>(DiagnosticStage::NewOnlineGame);
            if ((!stable && !return_menu && !new_game) ||
                (event.result & 0xF0000000u) != 0) {
                continue;
            }
            const std::uint32_t kind = event.result & 0xFFu;
            const std::uint32_t player_index = event.value0;
            if (player_index >= 4) {
                error = "Lua marker reported player index outside 0..3";
                return false;
            }
            if (kind == 3 && return_menu && player_index == 2) {
                game_exit_seen = true;
                game_exit_sequence = event.sequence;
            } else if (kind == 1 && (stable || new_game)) {
                (stable ? player_identity_seen : new_game_player_identity_seen)[player_index] = true;
            } else if (kind == 2 && stable) {
                player_frames[event.online_frame][player_index] = {
                    static_cast<std::int32_t>(event.value1),
                    static_cast<std::int32_t>(event.value2),
                };
            } else if (kind == 3 && new_game && player_index == 1) {
                new_game_started_seen = true;
                new_game_started_sequence = event.sequence;
            }
        }
    }

    if (analysis.peer_count < 2 || analysis.peer_count > 4 ||
        analysis.stable_first_frame == kInvalidObservation ||
        analysis.stable_last_frame - analysis.stable_first_frame < 3000) {
        error = "stable mapping window did not cover at least 3000 online frames";
        return false;
    }
    if (require_lifecycle) {
        for (std::uint32_t stage = 1; stage <= 7; ++stage) {
            if (!stage_seen[stage]) {
                error = "missing lifecycle stage " + std::to_string(stage);
                return false;
            }
            if (stage > 1 && first_stage_sequence[stage] <= first_stage_sequence[stage - 1]) {
                error = "lifecycle stages were not observed in strict order";
                return false;
            }
        }
        if (!new_game_roster_seen || !new_game_started_seen ||
            new_game_roster_sequence <= new_game_started_sequence) {
            error = "new game did not publish a fresh mapping after MC_POST_GAME_STARTED";
            return false;
        }
    }
    std::set<std::uint32_t> new_game_players;
    for (std::uint32_t slot = 0; slot < analysis.peer_count; ++slot) {
        if (analysis.candidate_player_by_slot[slot] >= analysis.peer_count ||
            !player_identity_seen[slot]) {
            error = "incomplete candidate mapping or Lua player identity samples";
            return false;
        }
        if (require_lifecycle &&
            (analysis.new_game_player_by_slot[slot] >= analysis.peer_count ||
             !new_game_player_identity_seen[slot] ||
             !new_game_players.insert(analysis.new_game_player_by_slot[slot]).second)) {
            error = "new-game mapping was not rediscovered as a complete bijection";
            return false;
        }
    }

    std::array<std::vector<std::pair<std::uint32_t, std::uint32_t>>, 4> device_changes;
    std::array<std::uint32_t, 4> previous_crc{};
    std::array<bool, 4> has_previous_crc{};
    for (const auto& [frame, slots] : device_frames) {
        for (const auto& [slot, crc] : slots) {
            if (slot >= analysis.peer_count) continue;
            if (has_previous_crc[slot] && previous_crc[slot] != crc) {
                device_changes[slot].push_back({frame, crc});
            }
            previous_crc[slot] = crc;
            has_previous_crc[slot] = true;
        }
    }

    auto correlate_pulse = [&](std::uint32_t player, std::uint32_t onset_frame) {
        std::set<std::uint32_t> changed_slots;
        for (std::uint32_t slot = 0; slot < analysis.peer_count; ++slot) {
            for (const auto& [change_frame, ignored] : device_changes[slot]) {
                (void)ignored;
                const std::uint32_t distance = change_frame > onset_frame
                    ? change_frame - onset_frame : onset_frame - change_frame;
                if (distance <= 2) changed_slots.insert(slot);
            }
        }
        if (changed_slots.size() != 1) {
            error = "a 120-frame input pulse did not correlate to exactly one device slot";
            return false;
        }
        const std::uint32_t slot = *changed_slots.begin();
        std::uint32_t& observed = analysis.observed_player_by_slot[slot];
        if (observed == kInvalidObservation) observed = player;
        else if (observed != player) {
            error = "input correlation assigned one slot to multiple players";
            return false;
        }
        ++analysis.correlation_votes[slot];
        return true;
    };

    for (std::uint32_t player = 0; player < analysis.peer_count; ++player) {
        bool has_previous = false;
        bool previous_zero = false;
        std::uint32_t previous_frame = 0;
        bool in_pulse = false;
        std::uint32_t onset_frame = 0;
        std::uint32_t last_pulse_frame = 0;
        std::uint32_t pulse_samples = 0;
        for (const auto& [frame, players] : player_frames) {
            const auto current = players.find(player);
            if (current == players.end()) {
                in_pulse = false;
                has_previous = false;
                continue;
            }
            const bool current_zero = IsMovementZero(current->second);
            bool exclusive = !current_zero;
            for (std::uint32_t other = 0; other < analysis.peer_count && exclusive; ++other) {
                if (other == player) continue;
                const auto other_sample = players.find(other);
                exclusive = other_sample != players.end() &&
                            IsMovementZero(other_sample->second);
            }

            if (!in_pulse && has_previous && previous_zero && exclusive &&
                frame == previous_frame + 1) {
                in_pulse = true;
                onset_frame = frame;
                last_pulse_frame = frame;
                pulse_samples = 1;
            } else if (in_pulse) {
                if (exclusive && frame == last_pulse_frame + 1) {
                    last_pulse_frame = frame;
                    ++pulse_samples;
                } else {
                    const bool clean_release = current_zero &&
                                               frame == last_pulse_frame + 1;
                    if (clean_release && pulse_samples >= 120 &&
                        !correlate_pulse(player, onset_frame)) {
                        return false;
                    }
                    in_pulse = false;
                }
            }
            previous_zero = current_zero;
            previous_frame = frame;
            has_previous = true;
        }
    }

    std::set<std::uint32_t> observed_players;
    for (std::uint32_t slot = 0; slot < analysis.peer_count; ++slot) {
        if (analysis.correlation_votes[slot] < 2 ||
            analysis.observed_player_by_slot[slot] >= analysis.peer_count ||
            analysis.observed_player_by_slot[slot] !=
                analysis.candidate_player_by_slot[slot]) {
            error = "slot " + std::to_string(slot) +
                    " lacks two exclusive 120-frame pulses matching the candidate player index";
            return false;
        }
        if (!observed_players.insert(analysis.observed_player_by_slot[slot]).second) {
            error = "observed slot-to-player mapping is not a bijection";
            return false;
        }
    }

    if (!require_lifecycle) return true;

    const auto is_online_source = [](const ParsedEvent& event,
                                     std::uint32_t maximum_devices) {
        return event.related_channel == 3 && event.value0 == 2 &&
               (event.result & (1u << 0)) != 0 &&
               (event.result & (1u << 2)) != 0 &&
               event.value2 <= maximum_devices;
    };
    const auto has_online_source = [&is_online_source](
        const std::vector<const ParsedEvent*>& values, std::uint32_t maximum_devices) {
        return std::any_of(values.begin(), values.end(),
            [&is_online_source, maximum_devices](const ParsedEvent* event) {
                return is_online_source(*event, maximum_devices);
            });
    };
    if (has_online_source(lifecycle_by_stage[1], 4) ||
        !has_online_source(lifecycle_by_stage[2], 1) ||
        !has_online_source(lifecycle_by_stage[3], 4) ||
        !has_online_source(lifecycle_by_stage[5], 4) ||
        !has_online_source(lifecycle_by_stage[7], 4)) {
        error = "Steam manager/frame start signal did not separate single-player and online stages";
        return false;
    }

    const auto first_lua_signal = [](const std::vector<const ParsedEvent*>& values)
        -> const ParsedEvent* {
        const auto found = std::find_if(values.begin(), values.end(), [](const ParsedEvent* event) {
            return event->related_channel == 3;
        });
        return found == values.end() ? nullptr : *found;
    };
    const ParsedEvent* single = first_lua_signal(lifecycle_by_stage[1]);
    const auto menu_found = std::find_if(
        lifecycle_by_stage[6].begin(), lifecycle_by_stage[6].end(),
        [game_exit_sequence](const ParsedEvent* event) {
            return event->related_channel == 3 && event->sequence > game_exit_sequence;
        });
    const ParsedEvent* menu = menu_found == lifecycle_by_stage[6].end()
        ? nullptr : *menu_found;
    const ParsedEvent* disconnected = first_lua_signal(lifecycle_by_stage[4]);
    if (!single || !disconnected || !game_exit_seen || !menu) {
        error = "single-player/disconnect samples or the first post-exit Lua callback are missing";
        return false;
    }
    if (is_online_source(*single, 4) || is_online_source(*menu, 4)) {
        error = "online start signal remained true in single-player or at the first menu callback";
        return false;
    }
    const auto signal_present = [](const ParsedEvent& event, std::uint32_t signal) {
        switch (signal) {
        case 1u << 0: return (event.result & (1u << 0)) == 0; // manager absent
        case 1u << 1: return event.value0 != 2;                // backend not Steam
        case 1u << 2: return (event.result & (1u << 1)) != 0; // manager changed
        case 1u << 3: return (event.result & (1u << 3)) != 0; // frame rollback
        default: return false;
        }
    };
    for (std::uint32_t signal = 1; signal <= (1u << 3); signal <<= 1) {
        if (!signal_present(*menu, signal)) continue;
        bool seen_while_sticky = false;
        for (std::uint32_t stage = 2; stage <= 5 && !seen_while_sticky; ++stage) {
            seen_while_sticky = std::any_of(
                lifecycle_by_stage[stage].begin(), lifecycle_by_stage[stage].end(),
                [signal, &signal_present](const ParsedEvent* event) {
                    return event->related_channel == 3 && signal_present(*event, signal);
                });
        }
        if (!seen_while_sticky) analysis.clear_signal_mask |= signal;
    }
    if (!analysis.clear_signal_mask) {
        error = "no native clear signal is unique to the first return-menu Lua callback";
        return false;
    }
    return true;
}

bool PrereqGroupCorresponds(const std::vector<PrereqHostAnalysis>& hosts,
                            std::string& error, std::uint32_t& clear_signal_mask,
                            bool require_lifecycle) {
    if (hosts.size() < 2 || hosts.size() > 4) {
        error = "prerequisite analysis requires 2..4 logs";
        return false;
    }
    const std::uint32_t peer_count = hosts.front().peer_count;
    if (peer_count != hosts.size()) {
        error = "log count does not match the observed stable peer count";
        return false;
    }
    std::set<std::uint32_t> local_slots;
    clear_signal_mask = require_lifecycle ? 0xFu : 0u;
    for (const PrereqHostAnalysis& host : hosts) {
        if (host.peer_count != peer_count || host.roster_token != hosts.front().roster_token ||
            host.observed_player_by_slot != hosts.front().observed_player_by_slot ||
            (require_lifecycle &&
             host.new_game_player_by_slot != hosts.front().new_game_player_by_slot)) {
            error = "cross-endpoint roster token or stable/new-game slot-to-player mapping mismatch";
            return false;
        }
        if (!local_slots.insert(host.local_slot).second) {
            error = "duplicate local slot across diagnostic logs";
            return false;
        }
        if (require_lifecycle) clear_signal_mask &= host.clear_signal_mask;
    }
    for (std::uint32_t slot = 0; slot < peer_count; ++slot) {
        if (local_slots.count(slot) != 1) {
            error = "diagnostic logs do not cover every canonical local slot";
            return false;
        }
    }
    if (require_lifecycle && !clear_signal_mask) {
        error = "endpoints did not share one reliable native return-menu clear signal";
        return false;
    }
    return true;
}

int AnalyzeM5FixedEvidence(const Options& options, bool require_lifecycle) {
    std::vector<PrereqHostAnalysis> hosts;
    std::string error;
    for (const auto& path : options.analyze_paths) {
        std::vector<ParsedEvent> events;
        if (!LoadEvents(path, events, error)) {
            std::cerr << "M5-fixed prerequisite analysis IO/JSON failure: " << error << "\n";
            return 2;
        }
        PrereqHostAnalysis host{};
        if (!AnalyzePrereqHost(events, host, error, require_lifecycle)) {
            std::cerr << "M5-fixed "
                      << (require_lifecycle ? "prerequisite" : "mapping")
                      << " gate failed for " << path.string()
                      << ": " << error << "\n";
            return 1;
        }
        hosts.push_back(host);
    }
    std::uint32_t clear_signals = 0;
    if (!PrereqGroupCorresponds(hosts, error, clear_signals, require_lifecycle)) {
        std::cerr << "M5-fixed "
                  << (require_lifecycle ? "prerequisite" : "mapping")
                  << " group gate failed: " << error << "\n";
        return 1;
    }
    std::cout << "PASS: M5-fixed "
              << (require_lifecycle ? "prerequisite" : "mapping")
              << " evidence; peers=" << hosts.size()
              << " mapping=";
    for (std::uint32_t slot = 0; slot < hosts.front().peer_count; ++slot) {
        if (slot) std::cout << ",";
        std::cout << "slot" << slot << "->player"
                  << hosts.front().observed_player_by_slot[slot]
                  << "(" << hosts.front().correlation_votes[slot] << " votes)";
    }
    if (require_lifecycle) {
        std::cout << " newGameMapping=";
        for (std::uint32_t slot = 0; slot < hosts.front().peer_count; ++slot) {
            if (slot) std::cout << ",";
            std::cout << "slot" << slot << "->player"
                      << hosts.front().new_game_player_by_slot[slot];
        }
        std::cout << " clearSignals=";
        if (clear_signals & (1u << 0)) std::cout << "manager_absent ";
        if (clear_signals & (1u << 1)) std::cout << "backend_not_steam ";
        if (clear_signals & (1u << 2)) std::cout << "manager_changed ";
        if (clear_signals & (1u << 3)) std::cout << "frame_rollback ";
    }
    std::cout << "\n";
    return 0;
}

std::vector<ParsedEvent> BuildSyntheticPrereqEvents(std::uint32_t local_slot) {
    std::vector<ParsedEvent> events;
    std::uint64_t sequence = 1;
    auto lifecycle = [&](DiagnosticStage stage, std::uint32_t backend,
                         std::uint32_t flags, std::uint32_t device_count,
                         std::uint32_t frame) {
        ParsedEvent event{};
        event.sequence = sequence++;
        event.type = "lifecycle_signal";
        event.online_frame = frame;
        event.result = flags;
        event.related_channel = 3;
        event.related_length = static_cast<std::uint32_t>(stage);
        event.value0 = backend;
        event.value1 = stage == DiagnosticStage::NewOnlineGame ? 2u : 1u;
        event.value2 = device_count;
        event.value3 = 1;
        events.push_back(event);
    };
    auto roster = [&](DiagnosticStage stage, std::uint32_t frame) {
        ParsedEvent event{};
        event.sequence = sequence++;
        event.type = "mapping_roster";
        event.online_frame = frame;
        event.result = 0;
        event.related_length = static_cast<std::uint32_t>(stage);
        event.crc32 = 0x10203040u;
        event.value0 = 2;
        event.value1 = local_slot;
        event.value2 = stage == DiagnosticStage::NewOnlineGame ? 2u : 1u;
        event.value3 = 1;
        events.push_back(event);
    };
    auto device = [&](DiagnosticStage stage, std::uint32_t frame,
                      std::uint32_t slot, std::uint32_t crc) {
        ParsedEvent event{};
        event.sequence = sequence++;
        event.type = "mapping_device";
        event.online_frame = frame;
        event.result = 1;
        event.related_length = static_cast<std::uint32_t>(stage);
        event.crc32 = crc;
        event.value0 = slot == 0 ? 1u : 0u;
        event.value1 = slot;
        event.value3 = stage == DiagnosticStage::NewOnlineGame ? 2u : 1u;
        events.push_back(event);
    };
    auto lua = [&](DiagnosticStage stage, std::uint32_t frame, std::uint32_t kind,
                   std::uint32_t player, std::int32_t a, std::int32_t b) {
        ParsedEvent event{};
        event.sequence = sequence++;
        event.type = "mapping_lua_player";
        event.online_frame = frame;
        event.result = kind;
        event.related_length = static_cast<std::uint32_t>(stage);
        event.value0 = player;
        event.value1 = static_cast<std::uint32_t>(a);
        event.value2 = static_cast<std::uint32_t>(b);
        event.value3 = 1;
        events.push_back(event);
    };

    lifecycle(DiagnosticStage::SinglePlayer, 0, 0, 1, 0);
    lifecycle(DiagnosticStage::OnlineLobbySolo, 2, (1u << 0) | (1u << 2), 1, 10);
    lifecycle(DiagnosticStage::OnlineRosterStable, 2, (1u << 0) | (1u << 2), 2, 100);
    roster(DiagnosticStage::OnlineRosterStable, 100);

    for (std::uint32_t player = 0; player < 2; ++player) {
        lua(DiagnosticStage::OnlineRosterStable, 100, 1, player,
            static_cast<std::int32_t>(player + 10),
            static_cast<std::int32_t>(1000 + player));
    }

    for (std::uint32_t frame = 100; frame <= 1160; ++frame) {
        const bool player1_moving = (frame >= 200 && frame < 320) ||
                                    (frame >= 440 && frame < 560);
        const bool player0_moving = (frame >= 680 && frame < 800) ||
                                    (frame >= 920 && frame < 1040);
        const std::uint32_t crc0 = 10u + (frame >= 200) + (frame >= 320) +
                                   (frame >= 440) + (frame >= 560);
        const std::uint32_t crc1 = 20u + (frame >= 680) + (frame >= 800) +
                                   (frame >= 920) + (frame >= 1040);
        for (std::uint32_t slot = 0; slot < 2; ++slot) {
            device(DiagnosticStage::OnlineRosterStable, frame, slot,
                   slot == 0 ? crc0 : crc1);
        }
        lua(DiagnosticStage::OnlineRosterStable, frame, 2, 0,
            0, player0_moving ? 1000 : 0);
        lua(DiagnosticStage::OnlineRosterStable, frame, 2, 1,
            player1_moving ? 1000 : 0, 0);
    }
    roster(DiagnosticStage::OnlineRosterStable, 3101);

    lifecycle(DiagnosticStage::TemporaryDisconnect, 2,
              (1u << 0) | (1u << 2), 1, 3200);
    lifecycle(DiagnosticStage::Recovered, 2, (1u << 0) | (1u << 2), 2, 3300);
    lua(DiagnosticStage::ReturnMenu, 3400, 3, 2, 1, 3400);
    lifecycle(DiagnosticStage::ReturnMenu, 0, (1u << 1), 0, kInvalidObservation);
    lifecycle(DiagnosticStage::NewOnlineGame, 2,
              (1u << 0) | (1u << 1) | (1u << 2), 2, 0);
    lua(DiagnosticStage::NewOnlineGame, 0, 3, 1, 0, 0);
    roster(DiagnosticStage::NewOnlineGame, 1);
    for (std::uint32_t slot = 0; slot < 2; ++slot) {
        device(DiagnosticStage::NewOnlineGame, 1, slot, slot == 0 ? 10u : 20u);
    }
    for (std::uint32_t player = 0; player < 2; ++player) {
        lua(DiagnosticStage::NewOnlineGame, 1, 1, player,
            static_cast<std::int32_t>(player + 10),
            static_cast<std::int32_t>(2000 + player));
    }
    return events;
}

void PrintUsage() {
    std::wcerr
        << L"usage:\n"
        << L"  isaac-sync-probe-injector --pid <pid> --mode passive --log <path> [--dll <path>] [--duration <sec>] [--keep-loaded]\n"
        << L"  isaac-sync-probe-injector --pid <pid> --mode mapping --log <path> [--duration <sec>]\n"
        << L"  isaac-sync-probe-injector --new-session\n"
        << L"  isaac-sync-probe-injector --pid <pid> --mode active --peer auto --session <32hex> --count 512 --log <path>\n"
        << L"  isaac-sync-probe-injector --status <pid>\n"
        << L"  isaac-sync-probe-injector --arm <pid> --session <32hex>\n"
        << L"  isaac-sync-probe-injector --disarm <pid> --session <32hex>\n"
        << L"  isaac-sync-probe-injector --mark-stage <pid> <1..7>\n"
        << L"  isaac-sync-probe-injector --unload <pid> [--dll <path>]\n"
        << L"  isaac-sync-probe-injector --analyze-pair <host-a.jsonl> <host-b.jsonl> --session <32hex>\n"
        << L"  isaac-sync-probe-injector --analyze-m5-fixed-mapping <log1> <log2> [log3] [log4]\n"
        << L"  isaac-sync-probe-injector --analyze-m5-fixed-prereqs <log1> <log2> [log3] [log4]\n"
        << L"  isaac-sync-probe-injector --self-test\n";
}

struct ProtocolModel {
    std::array<std::uint8_t, 16> session{};
    std::uint64_t instance = 0;
    std::uint64_t expected_peer = 0;
    std::uint64_t remote_instance = 0;
    std::uint64_t tx = 0;
    std::uint64_t rx = 0;
    std::uint32_t target = 0;
    bool armed = false;
    bool failed = false;

    bool Send(ActivePacketKind kind, std::uint64_t correlation, ActivePacket& packet) {
        if (!armed || failed) return false;
        packet = BuildActivePacket(kind, session.data(), instance, ++tx, correlation, target, 1234);
        return true;
    }

    bool Receive(const ActivePacket& packet, std::uint64_t peer) {
        if (!armed || failed || peer != expected_peer ||
            !ValidateActivePacket(packet, session.data(), target) || packet.tx_sequence != rx + 1) {
            failed = true;
            return false;
        }
        if (!remote_instance) {
            if (packet.kind != static_cast<std::uint8_t>(ActivePacketKind::Hello) ||
                packet.sender_instance_id == instance) {
                failed = true;
                return false;
            }
            remote_instance = packet.sender_instance_id;
        } else if (remote_instance != packet.sender_instance_id) {
            failed = true;
            return false;
        }
        rx = packet.tx_sequence;
        return true;
    }
};

int SelfTest() {
    wchar_t name[64]{};
    BuildMappingName(1234, name);
    if (std::wstring(name) != L"Local\\IsaacSyncProbe.1234") return 1;
    if (JsonEscape("a\n\"b") != "a\\n\\\"b") return 2;
    ProbeEvent json_event{};
    json_event.sequence = 1;
    json_event.related_sequence = 7;
    json_event.type = static_cast<std::uint32_t>(EventType::SidecarSend);
    json_event.channel = kCustomChannel;
    json_event.reliability = 2;
    json_event.data_length = 60;
    json_event.crc32 = 0x12345678u;
    std::ostringstream json_line;
    WriteEvent(json_line, json_event);
    ParsedEvent parsed_json{};
    if (!ParseLogEvent(json_line.str(), parsed_json) || parsed_json.sequence != 1 ||
        parsed_json.related_sequence != 7 || parsed_json.type != "sidecar_send" ||
        parsed_json.channel != kCustomChannel || parsed_json.crc32 != 0x12345678u) return 20;
    std::array<std::uint8_t, 16> session{};
    for (std::size_t index = 0; index < session.size(); ++index) {
        session[index] = static_cast<std::uint8_t>(index + 1);
    }
    ActivePacket layout = BuildActivePacket(ActivePacketKind::Ping, session.data(),
                                            0x1122334455667788ull, 3, 9, 4, 0xAABBCCDDu);
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&layout);
    if (sizeof(layout) != 60 || offsetof(ActivePacket, crc32) != 56 ||
        std::memcmp(bytes, "ISCP", 4) != 0 || bytes[4] != 1 || bytes[5] != 0 ||
        bytes[6] != 3 || bytes[7] != 60 || bytes[24] != 0x88 || bytes[31] != 0x11 ||
        !ValidateActivePacket(layout, session.data(), 4)) return 3;

    ActivePacket corrupt = layout;
    corrupt.crc32 ^= 1;
    if (ValidateActivePacket(corrupt, session.data(), 4)) return 4;
    corrupt = layout;
    corrupt.protocol_version = 2;
    if (ValidateActivePacket(corrupt, session.data(), 4)) return 5;
    corrupt = layout;
    corrupt.packet_size = 59;
    if (ValidateActivePacket(corrupt, session.data(), 4)) return 6;
    auto wrong_session = session;
    wrong_session[0] ^= 1;
    if (ValidateActivePacket(layout, wrong_session.data(), 4)) return 7;
    corrupt = layout;
    corrupt.kind = 0xFF;
    corrupt.crc32 = Crc32Bytes(&corrupt, offsetof(ActivePacket, crc32));
    if (ValidateActivePacket(corrupt, session.data(), 4) ||
        ValidateActivePacket(layout, session.data(), 5)) return 18;

    ProtocolModel a{session, 0xAAA1, 0xB001, 0, 0, 0, 4, false, false};
    ProtocolModel b{session, 0xBBB2, 0xA001, 0, 0, 0, 4, false, false};
    ActivePacket packet{};
    if (a.Send(ActivePacketKind::Hello, 0, packet)) return 8; // disarmed is zero-send.
    a.armed = b.armed = true;
    ActivePacket a_hello{};
    ActivePacket b_hello{};
    if (!a.Send(ActivePacketKind::Hello, 0, a_hello) ||
        !b.Send(ActivePacketKind::Hello, 0, b_hello) ||
        !b.Receive(a_hello, 0xA001) || !a.Receive(b_hello, 0xB001)) return 9;
    ActivePacket a_ack{};
    ActivePacket b_ack{};
    if (!a.Send(ActivePacketKind::HelloAck, b.instance, a_ack) ||
        !b.Send(ActivePacketKind::HelloAck, a.instance, b_ack) ||
        !b.Receive(a_ack, 0xA001) || !a.Receive(b_ack, 0xB001)) return 10;
    for (std::uint64_t nonce = 1; nonce <= 4; ++nonce) {
        ActivePacket a_ping{}, b_pong{}, b_ping{}, a_pong{};
        if (!a.Send(ActivePacketKind::Ping, nonce, a_ping) || !b.Receive(a_ping, 0xA001) ||
            !b.Send(ActivePacketKind::Pong, nonce, b_pong) || !a.Receive(b_pong, 0xB001) ||
            !b.Send(ActivePacketKind::Ping, nonce, b_ping) || !a.Receive(b_ping, 0xB001) ||
            !a.Send(ActivePacketKind::Pong, nonce, a_pong) || !b.Receive(a_pong, 0xA001)) return 11;
    }
    ActivePacket a_fin{}, b_fin{}, a_fin_ack{}, b_fin_ack{};
    if (!a.Send(ActivePacketKind::Fin, 4, a_fin) || !b.Receive(a_fin, 0xA001) ||
        !b.Send(ActivePacketKind::Fin, 4, b_fin) || !a.Receive(b_fin, 0xB001) ||
        !a.Send(ActivePacketKind::FinAck, 4, a_fin_ack) || !b.Receive(a_fin_ack, 0xA001) ||
        !b.Send(ActivePacketKind::FinAck, 4, b_fin_ack) || !a.Receive(b_fin_ack, 0xB001)) return 12;

    ProtocolModel duplicate{session, 0xCCC3, 0xD001, 0, 0, 0, 4, true, false};
    if (!duplicate.Receive(a_hello, 0xD001) || duplicate.Receive(a_hello, 0xD001) ||
        !duplicate.failed || duplicate.Send(ActivePacketKind::Ping, 1, packet)) return 13;
    ProtocolModel gap{session, 0xDDD4, 0xE001, 0, 0, 0, 4, true, false};
    ActivePacket gap_packet = BuildActivePacket(ActivePacketKind::Hello, session.data(),
                                                0xEEE5, 2, 0, 4, 0);
    if (gap.Receive(gap_packet, 0xE001)) return 14;
    ProtocolModel bad_peer{session, 0xFFF6, 0xF001, 0, 0, 0, 4, true, false};
    if (bad_peer.Receive(a_hello, 0xF002)) return 15;
    ProtocolModel timed_out{session, 0x1234, 0x5678, 0, 0, 0, 4, true, true};
    if (timed_out.Send(ActivePacketKind::Ping, 1, packet)) return 19;
    HostAnalysis first{};
    HostAnalysis second{};
    first.instance = 1;
    second.instance = 2;
    first.target = second.target = kDefaultActivePingCount;
    first.sends[PacketKey{1, 1, 1, 2}] = 1;
    second.receives = first.sends;
    second.sends[PacketKey{2, 1, 1, 3}] = 1;
    first.receives = second.sends;
    if (!PairCorresponds(first, second)) return 16;
    second.receives[PacketKey{1, 2, 1, 2}] = 1;
    if (PairCorresponds(first, second)) return 17;
    std::vector<PrereqHostAnalysis> prereq_hosts;
    std::string prereq_error;
    for (std::uint32_t local_slot = 0; local_slot < 2; ++local_slot) {
        PrereqHostAnalysis host{};
        if (!AnalyzePrereqHost(BuildSyntheticPrereqEvents(local_slot), host,
                               prereq_error, true)) {
            std::cerr << "synthetic prerequisite host failed: " << prereq_error << "\n";
            return 21;
        }
        prereq_hosts.push_back(host);
    }
    std::uint32_t prereq_clear_signals = 0;
    if (!PrereqGroupCorresponds(prereq_hosts, prereq_error,
                                prereq_clear_signals, true) ||
        prereq_clear_signals == 0 ||
        prereq_hosts.front().observed_player_by_slot[0] != 1 ||
        prereq_hosts.front().observed_player_by_slot[1] != 0) {
        std::cerr << "synthetic prerequisite group failed: " << prereq_error << "\n";
        return 22;
    }
    std::vector<PrereqHostAnalysis> mapping_only_hosts;
    for (std::uint32_t local_slot = 0; local_slot < 2; ++local_slot) {
        std::vector<ParsedEvent> mapping_events;
        for (const ParsedEvent& event : BuildSyntheticPrereqEvents(local_slot)) {
            if (event.related_length == static_cast<std::uint32_t>(
                    DiagnosticStage::OnlineRosterStable)) {
                mapping_events.push_back(event);
            }
        }
        PrereqHostAnalysis host{};
        prereq_error.clear();
        if (!AnalyzePrereqHost(mapping_events, host, prereq_error, false)) {
            std::cerr << "synthetic mapping-only host failed: " << prereq_error << "\n";
            return 25;
        }
        mapping_only_hosts.push_back(host);
    }
    std::uint32_t ignored_clear_signals = 0;
    if (!PrereqGroupCorresponds(mapping_only_hosts, prereq_error,
                                ignored_clear_signals, false)) {
        std::cerr << "synthetic mapping-only group failed: " << prereq_error << "\n";
        return 26;
    }
    auto short_pulse_events = BuildSyntheticPrereqEvents(0);
    for (ParsedEvent& event : short_pulse_events) {
        if (event.type == "mapping_lua_player" && event.result == 2 &&
            event.value0 == 1 && event.online_frame == 319) {
            event.value1 = 0;
        }
    }
    PrereqHostAnalysis rejected_host{};
    prereq_error.clear();
    if (AnalyzePrereqHost(short_pulse_events, rejected_host, prereq_error, false)) {
        std::cerr << "synthetic prerequisite accepted a sub-120-frame pulse\n";
        return 23;
    }
    auto privacy_leak_events = BuildSyntheticPrereqEvents(0);
    privacy_leak_events.front().pointer0 = 1;
    prereq_error.clear();
    if (AnalyzePrereqHost(privacy_leak_events, rejected_host, prereq_error, false)) {
        std::cerr << "synthetic prerequisite accepted an address-bearing log\n";
        return 24;
    }
    std::cout << "self-test passed: shared event size=" << sizeof(ProbeEvent)
              << ", shared buffer size=" << sizeof(SharedProbeBuffer)
              << ", active packet size=" << sizeof(ActivePacket)
              << ", protocol simulation tx=" << a.tx << "/" << b.tx << "\n";
    return 0;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    Options options;
    if (!ParseOptions(argc, argv, options)) {
        PrintUsage();
        return 2;
    }
    if (options.action == Action::SelfTest) return SelfTest();
    if (options.action == Action::NewSession) {
        const auto session = NewSession();
        bool nonzero = false;
        for (const auto byte : session) nonzero |= byte != 0;
        if (!nonzero) {
            std::wcerr << L"secure session generation failed\n";
            return 18;
        }
        std::cout << SessionHex(session.data()) << "\n";
        return 0;
    }
    if (options.action == Action::AnalyzePair) return AnalyzePair(options);
    if (options.action == Action::AnalyzeM5FixedMapping) {
        return AnalyzeM5FixedEvidence(options, false);
    }
    if (options.action == Action::AnalyzeM5FixedPrereqs) {
        return AnalyzeM5FixedEvidence(options, true);
    }
    if (options.action == Action::Status || options.action == Action::Arm ||
        options.action == Action::Disarm || options.action == Action::MarkStage) {
        return ControlExisting(options);
    }

    if (options.dll_path.empty()) options.dll_path = ExecutableDirectory() / L"isaac-sync-probe.dll";
    options.dll_path = std::filesystem::absolute(options.dll_path);
    if (!std::filesystem::exists(options.dll_path)) {
        std::wcerr << L"DLL does not exist: " << options.dll_path << L"\n";
        return 3;
    }

    HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION |
                                 PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, options.pid);
    if (!process) {
        std::wcerr << L"OpenProcess failed: " << GetLastError() << L"\n";
        return 4;
    }
    if (!IsTargetIsaac(process)) {
        std::wcerr << L"PID does not refer to isaac-ng.exe\n";
        CloseHandle(process);
        return 5;
    }

    if (options.action == Action::Unload) {
        const bool success = InvokeShutdown(process, options.pid, options.dll_path);
        CloseHandle(process);
        std::wcout << (success ? L"probe unloaded\n" : L"probe unload failed\n");
        return success ? 0 : 6;
    }

    if (FindRemoteModule(options.pid, L"isaac-sync-probe.dll")) {
        std::wcerr << L"probe DLL is already loaded; unload it first\n";
        CloseHandle(process);
        return 7;
    }

    wchar_t mapping_name[64]{};
    BuildMappingName(options.pid, mapping_name);
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        sizeof(SharedProbeBuffer), mapping_name);
    if (!mapping) {
        CloseHandle(process);
        return 8;
    }
    auto* shared = static_cast<SharedProbeBuffer*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                                                 sizeof(SharedProbeBuffer)));
    if (!shared) {
        CloseHandle(mapping);
        CloseHandle(process);
        return 9;
    }
    std::memset(shared, 0, sizeof(*shared));
    shared->magic = kSharedMagic;
    shared->version = kSharedVersion;
    shared->event_size = sizeof(ProbeEvent);
    shared->capacity = kEventCapacity;
    shared->process_id = options.pid;
    shared->mode = static_cast<std::uint32_t>(options.mode);
    shared->diagnostic_stage = static_cast<LONG>(DiagnosticStage::Unspecified);
    strncpy_s(shared->active_peer, options.peer.c_str(), _TRUNCATE);
    if (options.mode == ProbeMode::Active) {
        std::memcpy(shared->active.session_id, options.session.data(), options.session.size());
        do {
            shared->active.instance_id = Random64();
        } while (shared->active.instance_id == 0);
        shared->active.target_ping_count = options.ping_count;
        shared->active.command = static_cast<LONG>(ActiveCommand::Disarmed);
        shared->active.phase = static_cast<LONG>(ActivePhase::Disabled);
        shared->active.failure = static_cast<LONG>(ActiveFailure::None);
    }

    if (!InjectDll(process, options.dll_path)) {
        std::wcerr << L"LoadLibraryW injection failed\n";
        UnmapViewOfFile(shared);
        CloseHandle(mapping);
        CloseHandle(process);
        return 10;
    }

    const auto init_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < init_deadline) {
        const auto state = static_cast<ProbeState>(InterlockedCompareExchange(&shared->state, 0, 0));
        if (state == ProbeState::Running || state == ProbeState::VersionMismatch ||
            state == ProbeState::HookFailure || state == ProbeState::ActiveUnavailable) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const auto state = static_cast<ProbeState>(InterlockedCompareExchange(&shared->state, 0, 0));
    if (state != ProbeState::Running) {
        std::cerr << "probe initialization failed: " << shared->status << "\n";
        InvokeShutdown(process, options.pid, options.dll_path);
        UnmapViewOfFile(shared);
        CloseHandle(mapping);
        CloseHandle(process);
        return 11;
    }

    if (options.log_path.empty()) {
        options.log_path = std::filesystem::current_path() / L"artifacts" /
                           (L"probe-" + std::to_wstring(options.pid) + L".jsonl");
    }
    options.log_path = std::filesystem::absolute(options.log_path);
    std::filesystem::create_directories(options.log_path.parent_path());
    std::ofstream log(options.log_path, std::ios::binary | std::ios::trunc);
    if (!log) {
        std::wcerr << L"cannot open log: " << options.log_path << L"\n";
        InvokeShutdown(process, options.pid, options.dll_path);
        UnmapViewOfFile(shared);
        CloseHandle(mapping);
        CloseHandle(process);
        return 12;
    }

    std::map<std::uint32_t, std::uint64_t> counts;
    LONG64 next_sequence = 1;
    auto drain_available = [&] {
        const LONG64 last = InterlockedCompareExchange64(&shared->write_sequence, 0, 0);
        if (last - next_sequence >= static_cast<LONG64>(shared->capacity)) {
            next_sequence = last - shared->capacity + 1;
        }
        while (next_sequence <= last) {
            const auto& event = shared->events[static_cast<std::size_t>((next_sequence - 1) % shared->capacity)];
            const LONG64 published = InterlockedCompareExchange64(
                const_cast<volatile LONG64*>(&event.sequence), 0, 0);
            if (published != next_sequence) break;
            ProbeEvent copy{};
            std::memcpy(&copy, &event, sizeof(copy));
            MemoryBarrier();
            if (event.sequence != published) break;
            WriteEvent(log, copy);
            ++counts[copy.type];
            ++next_sequence;
        }
    };
    bool active_passed = false;
    bool active_failed = false;
    bool timeout_requested = false;
    auto timeout_request_deadline = std::chrono::steady_clock::time_point::max();
    const auto passive_deadline = std::chrono::steady_clock::now() +
                                  std::chrono::seconds(options.duration_seconds);
    const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    auto active_deadline = std::chrono::steady_clock::time_point::max();
    ActivePhase last_phase = ActivePhase::Disabled;
    while (true) {
        drain_available();
        log.flush();
        const auto now = std::chrono::steady_clock::now();
        if (options.mode != ProbeMode::Active) {
            if (now >= passive_deadline) break;
        } else {
            const ActivePhase phase = static_cast<ActivePhase>(
                InterlockedCompareExchange(&shared->active.phase, 0, 0));
            if (phase != last_phase) {
                std::cout << "phase=" << ActivePhaseName(phase)
                          << " status=" << shared->active.status << "\n";
                last_phase = phase;
            }
            if (active_deadline == std::chrono::steady_clock::time_point::max() &&
                (phase == ActivePhase::Handshaking || phase == ActivePhase::Running ||
                 phase == ActivePhase::Finishing || phase == ActivePhase::PostObserve)) {
                active_deadline = now + std::chrono::seconds(90);
            }
            if (phase == ActivePhase::Passed) {
                active_passed = true;
                break;
            }
            if (phase == ActivePhase::Failed) {
                active_failed = true;
                break;
            }
            const bool preparation_timed_out = active_deadline ==
                std::chrono::steady_clock::time_point::max() && now >= ready_deadline;
            const bool exchange_timed_out = active_deadline !=
                std::chrono::steady_clock::time_point::max() && now >= active_deadline;
            if (!timeout_requested && (preparation_timed_out || exchange_timed_out)) {
                InterlockedExchange(&shared->active.command,
                                    static_cast<LONG>(ActiveCommand::Timeout));
                timeout_requested = true;
                timeout_request_deadline = now + std::chrono::seconds(3);
                std::cerr << "active timeout requested; waiting for the frame hook to disarm\n";
            }
            if (timeout_requested && now >= timeout_request_deadline) {
                std::cerr << "active timeout was not acknowledged; DLL remains loaded for safety\n";
                active_failed = true;
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    bool unload_success = true;
    const bool safe_active_unload = options.mode != ProbeMode::Active || active_passed ||
                                    static_cast<ActivePhase>(shared->active.phase) == ActivePhase::Failed;
    if (!options.keep_loaded && safe_active_unload) {
        if (!InvokeShutdown(process, options.pid, options.dll_path)) {
            std::wcerr << L"warning: automatic probe unload failed\n";
            unload_success = false;
        }
        drain_available();
        log.flush();
    }

    std::wcout << L"log: " << options.log_path << L"\n";
    for (const auto& [type, count] : counts) {
        std::cout << EventTypeName(static_cast<EventType>(type)) << ": " << count << "\n";
    }
    std::cout << "overwritten_events: " << shared->overwritten_events << "\n";
    if (options.mode == ProbeMode::Active) PrintActiveStatus(*shared);

    UnmapViewOfFile(shared);
    CloseHandle(mapping);
    CloseHandle(process);
    if (options.mode == ProbeMode::Active && (!active_passed || active_failed)) return 23;
    return unload_success ? 0 : 24;
}
