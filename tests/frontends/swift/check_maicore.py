#!/usr/bin/env python3
"""Compare MaiCore excerpts with Apple Swift or probe the pmai REPL targets."""
import argparse
import json
from itertools import product
from collections import Counter
from pathlib import Path
import subprocess
import sys
import tempfile
from uuid import UUID

ROOT = Path(__file__).resolve().parents[3]
COMPILER = ROOT / "cfabric"
# Local Swift targets reachable from the pmai product in MaiCore/Package.swift.
# Keep this explicit so the probe can run without SwiftPM or fetching packages.
REPL_TARGETS = (
    "MaiCore", "MaiCLI", "MaiCommand", "MaiACP", "MaiACPGateway", "MaiDocuments",
    "MaiLocalProviders", "MaiMarkdown", "MaiMCP", "MaiOpenAI", "MaiPluginHost",
    "MaiPluginSDK", "MaiStandardTools", "MaiVisionOCR", "MaiVoice",
)
DRIVER = """for count in 0...5 {
    for n in -7...7 {
        print(ListIndex.resolve(String(n), count: count) ?? -1)
    }
}
"""


def compare(sources, tmp):
    main = tmp / "main.swift"
    # The CFabric subset supports integer arrays only.
    main.write_text(DRIVER + "".join(
        f'print(ListIndex.resolve("{value}", count: 3) ?? -1)\n'
        for value in ("", "+2", "02", " 1", "3x", "9223372036854775808", "-9223372036854775808")))
    inputs = [sources / "ListIndex.swift", main]
    expected = tmp / "reference"
    actual = tmp / "candidate"
    subprocess.run(["swiftc", "-swift-version", "6", "-module-cache-path", tmp / "cache", *inputs,
                    "-o", expected], check=True, timeout=120)
    subprocess.run([COMPILER, "-o", actual, *inputs], check=True, timeout=60)
    reference = subprocess.check_output([expected], timeout=10)
    result = subprocess.check_output([actual], timeout=10)
    if result != reference:
        raise SystemExit(f"ListIndex mismatch: expected {reference!r}, got {result!r}")
    print(f"ListIndex.resolve matched swiftc on {len(result.splitlines())} cases", flush=True)


def compare_output(main, tmp, label):
    outputs = []
    for compiler in ("swiftc", COMPILER):
        exe = tmp / (label + "-" + Path(compiler).name)
        flags = ["-swift-version", "6", "-package-name", "MaiCore", "-module-cache-path", tmp / "cache"] if compiler == "swiftc" else []
        subprocess.run([compiler, *flags, "-o", exe, main], check=True, timeout=120)
        outputs.append(subprocess.check_output([exe], text=True, timeout=10).splitlines())
    return outputs


def compare_archive_sections(sources, tmp):
    source = (sources / "MaiArchive.swift").read_text()
    start = source.index("public enum MaiArchiveSection")
    end = source.index("\n}", start) + 2
    main = tmp / "main.swift"
    main.write_text("import Foundation\n" + source[start:end] + """
let sections = Set(MaiArchiveSection.allCases)
var selected: Set<MaiArchiveSection> = []
for section in MaiArchiveSection.allCases {
    print(section.rawValue, sections.contains(section), selected.insert(section).inserted)
}
let copy = selected
print(selected.insert(.providers).inserted)
print(selected.remove(.chats) == .chats, selected.count, copy.count)
""")
    reference, result = compare_output(main, tmp, "archive_sections")
    if result != reference:
        raise SystemExit(f"archive_sections mismatch: expected {reference!r}, got {result!r}")
    print("MaiArchiveSection cases, set membership and copied selection matched swiftc", flush=True)


def compare_literal_parser(sources, tmp):
    source = (sources / "LFMToolCallParser.swift").read_text()
    start = source.index("  private struct LiteralParser")
    end = source.index("    mutating func expect", start)
    main = tmp / "main.swift"
    main.write_text("import Foundation\n" + source[start:end] + r"""  }
private var parser = LiteralParser(" \t\u{200B}é\u{2028}🚀\n")
print(parser.consume("a"), parser.consume("é"), parser.isAtEnd)
private var saved = parser
print(parser.consume("🚀"), parser.isAtEnd, parser.consume("a"))
print(saved.isAtEnd, saved.consume("🚀"), saved.isAtEnd)
""")
    reference, result = compare_output(main, tmp, "literal_parser")
    if result != reference:
        raise SystemExit(f"literal_parser mismatch: expected {reference!r}, got {result!r}")
    print("LFM LiteralParser whitespace, token consumption and copied state matched swiftc", flush=True)


def compare_transcript_pin(sources, tmp):
    source = (sources / "ChunkedChatStore.swift").read_text()
    start = source.index("private final class ChatTranscriptPin")
    end = source.index("\n}", start) + 2
    main = tmp / "main.swift"
    main.write_text("import Foundation\n" + source[start:end] + """
struct ChatStorageAccess {
    static func pin(_ files: Set<String>, in directory: URL, delta: Int) {
        print(delta, files.count, directory.path)
    }
}
private struct Snapshot {
    let pin: ChatTranscriptPin
    init(_ url: URL) {
        self.pin = ChatTranscriptPin(directory: url, files: ["one", "two"])
    }
}
func exercise(_ url: URL) {
    var first: Snapshot? = Snapshot(url)
    let second = first
    first = nil
    if let second { print(second.pin.files.contains("two")) }
    print("leaving")
}
exercise(URL(fileURLWithPath: "/tmp/transcript"))
print("finished")
""")
    reference, result = compare_output(main, tmp, "transcript_pin")
    if result != reference:
        raise SystemExit(f"transcript_pin mismatch: expected {reference!r}, got {result!r}")
    print("ChatTranscriptPin matched swiftc with logged storage calls across snapshot copies", flush=True)


def compare_history_changes(sources, tmp):
    source = (sources / "ChunkedChatStore.swift").read_text()
    start = source.index("public final class ChatHistoryChanges")
    end = source.index("\n}", start) + 2
    main = tmp / "main.swift"
    main.write_text("import Foundation\n" + source[start:end] + """
let changes = ChatHistoryChanges()
let path = URL(fileURLWithPath: "/tmp/sample")
let revision = UUID()
print(changes.isCommitted(count: 0))
changes.committed(to: path, revision: revision, count: 8)
let snapshot = changes.copy()
changes.changed(from: 3)
print(snapshot == changes, snapshot === changes)
print(changes.start(in: path, revision: revision), snapshot.isCommitted(count: 8))
""")
    reference, result = compare_output(main, tmp, "history_changes")
    if result != reference:
        raise SystemExit(f"history_changes mismatch: expected {reference!r}, got {result!r}")
    print("ChatHistoryChanges copy, equality and dirty range matched swiftc", flush=True)


def compare_provider_policy(sources, tmp):
    main = tmp / "main.swift"
    main.write_text((sources / "ProviderPolicyError.swift").read_text() + """
let denied = ProviderPolicyError(code: "denied", message: "No")
let quota = ProviderPolicyError(code: "insufficient_quota", message: "Limit", statusCode: 403, requestID: "123", parameter: "size")
print(denied.isBillingFailure, denied.errorDescription ?? "")
print(quota.isBillingFailure, quota.errorDescription ?? "")
""")
    reference, result = compare_output(main, tmp, "provider-policy")
    if result != reference:
        raise SystemExit(f"ProviderPolicyError mismatch: expected {reference!r}, got {result!r}")
    print("ProviderPolicyError matched swiftc for minimal and detailed errors", flush=True)


def compare_planning_prompts(sources, tmp):
    prompts = (sources / "AgentPrompts.swift").read_text()
    start = prompts.index("  private static let planningResearchInstructions")
    stop = prompts.index("  public static let defaultInstructions", start)
    main = tmp / "main.swift"
    main.write_text("import Foundation\nstruct SystemPrompt {\n" + prompts[start:stop] + """}
print(SystemPrompt.planningInstructions)
print(SystemPrompt.previousPlanningInstructions)
""")
    reference, result = compare_output(main, tmp, "planning-prompts")
    if result != reference:
        raise SystemExit("Planning prompts differ from swiftc")
    print("SystemPrompt planning instructions and previous version matched swiftc", flush=True)


def compare_bridge(sources, tmp):
    main = tmp / "main.swift"
    main.write_text("print(WebXDCPocketMaiBridge.script)\n")
    bridge = sources / "WebXDCPocketMaiBridge.swift"
    outputs = []
    for compiler in ("swiftc", COMPILER):
        exe = tmp / ("bridge-" + Path(compiler).name)
        flags = ["-swift-version", "6", "-module-cache-path", tmp / "cache"] if compiler == "swiftc" else []
        subprocess.run([compiler, *flags, "-o", exe, bridge, main], check=True, timeout=120)
        outputs.append(subprocess.check_output([exe], timeout=10))
    if not outputs[0] or outputs[0] != outputs[1]:
        raise SystemExit("WebXDCPocketMaiBridge script differs from swiftc")
    print(f"WebXDCPocketMaiBridge matched swiftc on {len(outputs[0])} output bytes", flush=True)


def compare_command_host(sources, tmp):
    commands = (sources / "AgentPmaiCommands.swift").read_text()
    start = commands.index("public actor PmaiCommandHost")
    actor = commands[start:commands.index("\n}", start) + 2]
    # The current throwing ABI carries a success flag, without a typed error payload.
    actor = actor.replace("PmaiCommandError.noRunner", "CancellationError()")
    main = tmp / "main.swift"
    main.write_text(actor + """
func echo(_ line: String) async throws -> String { return line + "!" }
let host = PmaiCommandHost.shared
await host.install(runner: echo)
print(try! await host.run("help"))
await host.install(runner: nil)
let absent = try? await host.run("ignored")
print(absent ?? "missing")
""")
    reference, result = compare_output(main, tmp, "command-host")
    if result != reference or result != ["help!", "missing"]:
        raise SystemExit(f"Command host mismatch: {reference!r} vs {result!r}")
    print("PmaiCommandHost with cancellation substituted for noRunner matched swiftc", flush=True)


def compare_redaction_rule(sources, tmp):
    source = (sources / "ContentRedactor.swift").read_text()
    start = source.index("  public struct Rule:")
    end = source.index("\n  }", start) + 4
    main = tmp / "main.swift"
    main.write_text("import Foundation\n" + source[start:end] + """
func inspect(_ value: String) {
    guard let rule = try? Rule(pattern: value) else { print("invalid"); return }
    print(rule.label, rule.expression.pattern, rule.expression.numberOfCaptureGroups)
}
inspect("a.b")
inspect("/(ab)")
inspect("/[")
""")
    reference, result = compare_output(main, tmp, "redaction-rule")
    if result != reference or result != [r"REDACTED a\.b 0", "REDACTED (ab) 1", "invalid"]:
        raise SystemExit(f"Rule mismatch: {reference!r} vs {result!r}")
    print("ContentRedactor.Rule matched swiftc", flush=True)


def compare_execution_scope(sources, tmp):
    main = tmp / "main.swift"
    main.write_text((sources / "AgentExecutionScope.swift").read_text() + """
let scope = AgentExecutionScope(sessionID: "test", workingDirectory: URL(fileURLWithPath: "/tmp", isDirectory: true))
let base = AgentExecutionScope.directory.path
print(base == FileManager.default.currentDirectoryPath)
print(AgentExecutionScope.$current.withValue(scope) { AgentExecutionScope.directory.path })
print(AgentExecutionScope.directory.path == base)
""")
    reference, result = compare_output(main, tmp, "execution-scope")
    if result != reference or result != ["true", "/tmp", "true"]:
        raise SystemExit(f"AgentExecutionScope mismatch: {reference!r} vs {result!r}")
    print("AgentExecutionScope directory binding and restoration matched swiftc", flush=True)


def compare_message_pinning(sources, tmp):
    main = tmp / "main.swift"
    main.write_text((sources / "MessagePinning.swift").read_text() + """
struct Message: PinnableMessage { let id: String; var isPinned: Bool }
struct Note: PinnableMessage { let id: Int; var isPinned: Bool }
var messages = [Message(id: "a", isPinned: false), Message(id: "b", isPinned: true)]
let original = messages
print(messages.setMessagePinned(true, id: "a"))
print(messages.setMessagePinned(false, id: "c"))
let pins = messages.pinnedMessages
print(pins.count, pins[0].id, pins[1].id, original.pinnedMessages.count)
var notes = [Note(id: 7, isPinned: true)]
print(notes.setMessagePinned(false, id: 7))
print(notes.pinnedMessages.count)
""")
    reference, result = compare_output(main, tmp, "message-pinning")
    if result != reference or result != ["true", "false", "2 a b 1", "true", "0"]:
        raise SystemExit(f"MessagePinning mismatch: {reference!r} vs {result!r}")
    print("MessagePinning String and Int IDs and array snapshots matched swiftc", flush=True)


def compare_inout_helpers(sources, tmp):
    usage = (sources / "ModelUsage.swift").read_text()
    start = usage.index("private func accumulate(_ lhs: inout Int?")
    accumulate = usage[start:usage.index("\n}", start) + 2]
    content = (sources / "MessageContentFilter.swift").read_text()
    methods = []
    for name in ("skipTagWhitespace", "isTagWhitespace"):
        start = content.index("  private static func " + name + "(")
        methods.append(content[start:content.index("\n  }", start) + 4])
    main = tmp / "main.swift"
    main.write_text(accumulate + "\nenum Filter {\n" + "\n".join(methods) + r"""
    static func check(_ text: String) {
        var index = text.startIndex
        skipTagWhitespace(in: text, from: &index)
        if index == text.endIndex { print("end") } else { print(text[index]) }
    }
}
Filter.check(" \t\n猫")
Filter.check("  ")
var count: Int? = nil
accumulate(&count, nil)
print(count == nil)
accumulate(&count, 7)
accumulate(&count, nil)
accumulate(&count, 2)
print(count!)
""")
    reference, result = compare_output(main, tmp, "inout-helpers")
    if result != reference or result != ["猫", "end", "true", "9"]:
        raise SystemExit(f"inout helper mismatch: {reference!r} vs {result!r}")
    print("MessageContentFilter and ModelUsage inout helpers matched swiftc", flush=True)


def compare_usage_sums(sources, tmp):
    usage = (sources / "ModelUsage.swift").read_text()
    start = usage.index("extension Array where Element == ModelUsageTotals")
    end = usage.index("\n}", start) + 2
    main = tmp / "main.swift"
    main.write_text("struct ModelUsageTotals { let count: Int; let extra: Int? }\n" +
                    usage[start:end] + r"""
let rows = [ModelUsageTotals(count: 3, extra: nil), ModelUsageTotals(count: 4, extra: 6)]
let empty: [ModelUsageTotals] = []
print(rows.sum(\ModelUsageTotals.count), rows.sum(\ModelUsageTotals.extra))
print(empty.sum(\ModelUsageTotals.count), empty.sum(\ModelUsageTotals.extra))
""")
    reference, result = compare_output(main, tmp, "usage-sums")
    if result != reference or result != ["7 6", "0 0"]:
        raise SystemExit(f"ModelUsage sums mismatch: {reference!r} vs {result!r}")
    print("ModelUsageTotals key-path sums matched swiftc", flush=True)


def compare_effective_window(sources, tmp):
    usage = (sources / "ContextUsage.swift").read_text()
    start = usage.index("  public static func effectiveWindow")
    end = usage.index("\n  }", start) + 4
    main = tmp / "main.swift"
    main.write_text("struct Limits {\n" + usage[start:end] + """
}
print(Limits.effectiveWindow() ?? -1)
print(Limits.effectiveWindow(0, nil, -3) ?? -1)
print(Limits.effectiveWindow(8192, nil, 1024, 4096) ?? -1)
""")
    reference, result = compare_output(main, tmp, "context-window")
    if result != reference or result != ["-1", "-1", "1024"]:
        raise SystemExit(f"ContextUsage window mismatch: {reference!r} vs {result!r}")
    print("ContextUsage.effectiveWindow matched swiftc", flush=True)


def compare_usage_merge(sources, tmp):
    models = (sources / "AgentModels.swift").read_text()
    budget = (sources / "AgentRunBudget.swift").read_text()
    start = models.index("public struct TokenUsage:")
    end = models.index("  private enum CodingKeys", start)
    ext = budget.index("extension Optional where Wrapped == TokenUsage")
    main = tmp / "main.swift"
    main.write_text(models[start:end] + "}\n" + budget[ext:budget.index("\n}", ext) + 2] + """
let a: TokenUsage? = TokenUsage(inputTokens: 5, outputTokens: 3, cachedTokens: 1)
let b: TokenUsage? = TokenUsage.estimated(inputTokens: 9, outputTokens: 2)
let missing: TokenUsage? = nil
let total = a.merging(b)!
print(total.inputTokens, total.outputTokens, total.totalTokens, total.cachedTokens ?? -1, total.reasoningTokens ?? -1, total.isEstimated)
print(missing.merging(a)!.totalTokens, b.merging(missing)!.totalTokens, missing.merging(missing) == nil)
""")
    reference, result = compare_output(main, tmp, "usage-merge")
    if result != reference or result != ["14 5 19 1 -1 true", "8 11 true"]:
        raise SystemExit(f"TokenUsage merge mismatch: {reference!r} vs {result!r}")
    print("Optional TokenUsage merging matched swiftc", flush=True)


def compare_chat_dates(sources, tmp):
    main = tmp / "main.swift"
    main.write_text((sources / "ChatDatePresentation.swift").read_text() + """
let now = Date(timeIntervalSince1970: 1700000000)
let yesterday = Calendar.current.date(byAdding: .day, value: -1, to: now)!
let before = Calendar.current.date(byAdding: .weekOfYear, value: -1, to: now)!
print(ChatDatePresentation.groupTitle(for: now, relativeTo: now))
print(ChatDatePresentation.groupTitle(for: yesterday, relativeTo: now))
print(ChatDatePresentation.groupTitle(for: before, relativeTo: now))
print(ChatDatePresentation.groupTitle(for: Date(timeIntervalSince1970: 0), relativeTo: now))
print(ChatDatePresentation.timestamp(now))
print(ChatDatePresentation.compactTimestamp(now, relativeTo: now))
print(ChatDatePresentation.compactTimestamp(before, relativeTo: now))
""")
    reference, result = compare_output(main, tmp, "chat-dates")
    if result != reference or result[:3] != ["Today", "Yesterday", "Last week"]:
        raise SystemExit(f"ChatDatePresentation mismatch: {reference!r} vs {result!r}")
    print("ChatDatePresentation groups and timestamps matched swiftc", flush=True)


def compare_chat_date_encoding(sources, tmp):
    store = (sources / "ChatFileStore.swift").read_text()
    start = store.index("  public static func encodeFractionalISODate")
    end = store.index("\n  }", start) + 4
    main = tmp / "main.swift"
    main.write_text("import Foundation\nstruct MaiJSONCoding {\n" + store[start:end] + """
}
let encoder = JSONEncoder()
encoder.dateEncodingStrategy = .custom(MaiJSONCoding.encodeFractionalISODate)
let value = Date(timeIntervalSince1970: 1700000000.125)
FileHandle.standardOutput.write(try! encoder.encode([value, value]))
""")
    reference, result = compare_output(main, tmp, "chat-date-encoding")
    if result != reference or result != ['["2023-11-14T22:13:20.125Z","2023-11-14T22:13:20.125Z"]']:
        raise SystemExit(f"MaiJSONCoding mismatch: {reference!r} vs {result!r}")
    print("MaiJSONCoding.encodeFractionalISODate matched swiftc", flush=True)


def compare_launch_gate(sources, tmp):
    tools = (sources / "AgentRuntime+Tools.swift").read_text()
    start = tools.index("private final class LaunchGate")
    end = tools.index("\n  }", start) + 4
    main = tmp / "main.swift"
    main.write_text("import Foundation\n" + tools[start:end] + """
private let gate = LaunchGate()
gate.open()
await gate.wait()
print("open")
""")
    reference, result = compare_output(main, tmp, "launch-gate")
    if result != reference or result != ["open"]:
        raise SystemExit(f"LaunchGate mismatch: {reference!r} vs {result!r}")
    print("Already-open LaunchGate matched swiftc", flush=True)


def compare_chat_records(sources, tmp):
    store = (sources / "ChatFileStore.swift").read_text()
    end = store.index("\n}", store.index("extension ChatRecord {")) + 2
    main = tmp / "main.swift"
    main.write_text(store[:end] + """
struct Chat: ChatRecord {
    let id: UUID
    let createdAt: Date
    let updatedAt: Date
    let label: String
}
let first = Date(timeIntervalSince1970: 0)
let last = Date(timeIntervalSince1970: 20)
let id = UUID()
let a = Chat(id: id, createdAt: first, updatedAt: first, label: "old")
let b = Chat(id: id, createdAt: first, updatedAt: last, label: "new")
let c = Chat(id: id, createdAt: last, updatedAt: last, label: "latest")
let d = Chat(id: UUID(), createdAt: first, updatedAt: first, label: "other")
let e = Chat(id: id, createdAt: last, updatedAt: last, label: "tie")
print(Chat.precedes(a,b), Chat.precedes(b,a), Chat.precedes(c,b))
let merged = Chat.newest(of: [a,d,b,c,e,a])
print(merged.count, merged[0].label, merged[1].label)
let empty: [Chat] = []
print(Chat.newest(of: empty).count)
""")
    reference, result = compare_output(main, tmp, "chat-records")
    if result != reference or result != ["false true true", "2 latest other", "0"]:
        raise SystemExit(f"ChatRecord mismatch: {reference!r} vs {result!r}")
    print("ChatRecord ordering and newest-wins merging matched swiftc", flush=True)


def compare_tool_names(sources, tmp):
    tools = (sources / "AgentProcessTools.swift").read_text()
    main = tmp / "main.swift"
    main.write_text(tools[:tools.index("  /// Maps a retired tool name")] + """
}
let reserved = AgentProcessTools.reservedToolNames
print(reserved.count)
print(reserved.contains("agent_start"))
print(reserved.contains(AgentProcessTools.startToolName))
print(reserved.contains(AgentProcessTools.legacyLaunchToolName))
print(reserved.contains("unrelated"))
""")
    reference, result = compare_output(main, tmp, "tool-names")
    if result != reference:
        raise SystemExit(f"Reserved tool names mismatch: {reference!r} vs {result!r}")
    print("AgentProcessTools reserved names matched swiftc", flush=True)


def compare_enums(sources, tmp):
    source = (sources / "AgentModels.swift").read_text()
    start = source.index("public enum AgentRole:")
    end = source.index("public enum BinarySource:", start)
    delegation = (sources / "AgentDelegation.swift").read_text()
    first = delegation.index("public enum AgentToolDelegation:")
    role = delegation[first:delegation.index("\n}", first) + 2]
    main = tmp / "main.swift"
    main.write_text("import Foundation\n" + source[start:end] + role + """
print(AgentToolDelegation.inline.delegatesTools)
print(AgentToolDelegation.subagent.delegatesTools)
print(AgentRole.assistant.rawValue)
print(AgentRole(rawValue: "user") == AgentRole.user)
print(AgentRole(rawValue: "invalid") == nil)
print(ImageDetail.automatic.rawValue)
let encoded = try JSONEncoder().encode(ImageDetail.automatic)
for byte in encoded { print(byte) }
""")
    reference, result = compare_output(main, tmp, "enums")
    if result != reference or json.loads(bytes(map(int, result[6:]))) != "auto":
        raise SystemExit(f"MaiCore enum mismatch: expected {reference!r}, got {result!r}")
    print("AgentToolDelegation getter, AgentRole lookup and ImageDetail encoding matched swiftc", flush=True)


def compare_group(sources, tmp):
    source = (sources / "AgentContextTools.swift").read_text()
    start = source.index("public enum MaiContextTools")
    end = source.index("  private static let previewLength", start)
    # Keep the actual initializer and supply just the fields it constructs.
    main = tmp / "main.swift"
    main.write_text(source[start:end] + """}
public struct ToolGroupDefinition: Sendable {
    let id: String
    let sourceID: String
    let displayName: String
    let description: String
    let toolNames: Set<String>
}
print(MaiContextTools.group.id)
print(MaiContextTools.group.description)
print(MaiContextTools.group.toolNames.count)
print(MaiContextTools.group.toolNames.contains(MaiContextTools.listName))
""")
    reference, result = compare_output(main, tmp, "group")
    if not reference or result != reference:
        raise SystemExit(f"MaiContextTools.group mismatch: expected {reference!r}, got {result!r}")
    print("MaiContextTools.group with a reduced field model matched swiftc", flush=True)


def compare_run_limits(sources, tmp):
    source = (sources / "AgentModels.swift").read_text()
    limits = source.index("public struct AgentRunLimits:")
    cases = source.index("public enum AgentRunInterruption:")
    methods = source.index("  public func extend(", cases)
    # Keep the original fields, cases and inout methods. Supply a fixed
    # getter to isolate write-back from the doubling calculation.
    main = tmp / "main.swift"
    main.write_text(source[limits:source.index("  public init(", limits)] + "}\n" +
                    source[cases:source.index("  /// `model turn", cases)] +
                    "  public var doubledLimit: Int { 42 }\n" +
                    source[methods:source.index("  /// A turn budget", methods)] + """}
var limits = AgentRunLimits(maxModelTurns: 1, maxToolCalls: 2, maxSubagents: 3,
    maxSubagentDepth: 4, maxTotalTokens: 5, maxSeconds: 6, runTimeoutSeconds: 7)
let caps = [AgentRunInterruption.modelTurns(limit: 21), AgentRunInterruption.toolCalls(limit: 21),
            AgentRunInterruption.totalTokens(limit: 21), AgentRunInterruption.time(limitSeconds: 21)]
for cap in caps {
    cap.extend(&limits)
    print(limits.maxModelTurns, limits.maxToolCalls, limits.maxTotalTokens ?? -1, limits.maxSeconds ?? -1)
    cap.disable(&limits)
    print(limits.maxModelTurns, limits.maxToolCalls, limits.maxTotalTokens ?? -1, limits.maxSeconds ?? -1)
}
print(limits.maxSubagents, limits.maxSubagentDepth, limits.runTimeoutSeconds ?? -1)
""")
    reference, result = compare_output(main, tmp, "run-limits")
    if result != reference or len(result) != 9:
        raise SystemExit(f"Run limit mismatch: expected {reference!r}, got {result!r}")
    print("AgentRunInterruption.extend and disable with a fixed doubledLimit matched swiftc", flush=True)


def compare_json_payloads(sources, tmp):
    source = (sources / "AgentModels.swift").read_text()
    start = source.index("  case object(", source.index("public enum JSONValue:"))
    end = source.index("\n  public init(", start)
    # Isolate the original case list from the custom encoder and decoder.
    main = tmp / "main.swift"
    main.write_text("enum JSONValue: Equatable {\n" + source[start:end] + """}
func total(_ value: JSONValue) -> Int {
    switch value {
    case .integer(let n): return n
    case .array(let items):
        var sum = 0
        for item in items { sum = sum + total(item) }
        return sum
    case .object(let map):
        var sum = 0
        for item in map.values { sum = sum + total(item) }
        return sum
    default: return 0
    }
}
let row = JSONValue.array([.integer(20), .null, .integer(1)])
let table = JSONValue.object(["row": row, "n": .integer(10)])
print(total(.array([row, table, .array([])])))
let reversed = JSONValue.object(["n": .integer(10), "row": .array([.integer(20), .null, .integer(1)])])
print(table == reversed, table != row)
print(table == .object(["n": .integer(10), "row": .array([.integer(21), .null, .integer(1)])]))
print(JSONValue.number(0.0) == JSONValue.number(-0.0))
print(JSONValue.array([table, .string("abc")]) == .array([reversed, .string("abc")]))
""")
    reference, result = compare_output(main, tmp, "json-payloads")
    if result != reference or result != ["52", "true true", "false", "true", "true"]:
        raise SystemExit(f"JSONValue traversal mismatch: expected {reference!r}, got {result!r}")
    print("JSONValue recursive traversal and equality matched swiftc", flush=True)

    encoder = source.index("  public func encode(", end)
    stop = source.index("  public static func object(", encoder)
    main.write_text("import Foundation\npublic enum JSONValue: Encodable, Equatable, Sendable {\n" +
                    source[start:end] + source[encoder:stop] + """}
let row = JSONValue.array([.integer(20), .null, .number(2.5), .bool(true), .string("test")])
let table = JSONValue.object(["row": row, "n": .array([])])
FileHandle.standardOutput.write(try JSONEncoder().encode(table))
""")
    reference, result = compare_output(main, tmp, "json-encoder")
    if json.loads("".join(result)) != json.loads("".join(reference)):
        raise SystemExit(f"JSONValue encoding mismatch: expected {reference!r}, got {result!r}")
    print("JSONValue single-value encoding matched swiftc", flush=True)


def compare_provider_models(sources, tmp):
    source = (sources / "AgentModels.swift").read_text()
    start = source.index("public struct ProviderID:")
    end = source.index("public struct ModelDescriptor:", start)
    main = tmp / "main.swift"
    main.write_text("import Foundation\n" + source[start:end] + r"""
let typed: ProviderID = "custom"
print(ProviderID.hello.rawValue, ProviderID.openAI.description)
print(typed, ProviderID("hello") == ProviderID.hello)
print("provider=\(typed)")
let data = try! JSONEncoder().encode(typed)
for byte in data { print(byte) }
var values: [ProviderID: Int] = [:]
values[ProviderID.openAI] = 4
print(values[ProviderID("openai")]!)
let ids = Set([typed, ProviderID.hello, ProviderID("hello")])
print(ids.count, ids.contains(typed))
let caps: ProviderCapabilities = [.streaming, .managedToolLoop, .audioOutput]
print(caps.rawValue)
print(caps.contains(.streaming), caps.contains(.imageInput))
print(caps.union(.imageInput).rawValue, caps.subtracting(.streaming).rawValue)
let d = ProviderDescriptor(id: "main", displayName: "Main", capabilities: [.reasoning, .fileInput])
print(d.capabilities.rawValue, d.capabilities.contains([.fileInput, .reasoning]))
let e = ProviderDescriptor(id: "default", displayName: "Default")
print(e.capabilities.isEmpty, e.capabilities == ProviderCapabilities())
let encoded = try! JSONEncoder().encode(caps)
for byte in encoded { print(byte) }
""")
    reference, result = compare_output(main, tmp, "provider-models")
    if result != reference:
        raise SystemExit(f"Provider models mismatch: expected {reference!r}, got {result!r}")
    print("ProviderID, ProviderCapabilities and ProviderDescriptor matched swiftc", flush=True)


def compare_goal_prompt(sources, tmp):
    source = (sources / "AgentGoal.swift").read_text()
    start = source.index('    return """', source.index("public enum AgentGoalPrompt"))
    end = source.index('\n    """', start) + len('\n    """')
    main = tmp / "main.swift"
    main.write_text("""struct Goal {
    let objective: String
    let iterations: Int
    let summary: String
    let evidence: String
    let nextStep: String
}
func depthGuidance(_ effort: String, reviewing: Bool) -> String { effort }
func prompt(_ goal: Goal, _ effort: String, _ delegation: String, _ checks: String) -> String {
""" + source[start:end] + """
}
let goal = Goal(objective: "Test 雪", iterations: 3, summary: "ok", evidence: "42", nextStep: "done")
print(prompt(goal, "high", "sample", "end"))
""")
    reference, result = compare_output(main, tmp, "goal")
    if result != reference or len("\n".join(reference).encode()) <= 1024:
        raise SystemExit("AgentGoalPrompt multiline interpolation mismatch or short fixture")
    print("AgentGoalPrompt coordinator template with reduced inputs matched swiftc", flush=True)


def compare_record(sources, tmp):
    source = (sources / "AgentDebugLog.swift").read_text()
    start = source.index("  public func record<Value: Encodable>")
    end = source.index("{", start) + 1
    # Keep the real signature, including the nil defaults before value.
    # Preserve the nested generic entry, substituting a fixed Date.
    entry_start = source.index("  private struct Entry<Value: Encodable>", end)
    entry_end = source.index("\n  }", entry_start) + 4
    entry = source[entry_start:entry_end]
    main = tmp / "main.swift"
    main.write_text("""import Foundation
public actor AgentDebugLog {
""" + source[start:end] + """
    let entry = Entry(timestamp: Date(timeIntervalSince1970: 1700000000.25), kind: kind, context: context,
                      provider: provider, attempt: attempt, value: value)
    let bytes = try! JSONEncoder().encode(entry)
    FileHandle.standardOutput.write(bytes)
    FileHandle.standardOutput.write(Data("\\n".utf8))
  }
""" + entry + """
}
public struct AgentEventContext: Encodable, Sendable { let id: Int }
struct Payload: Encodable { let n: Int }
let log = AgentDebugLog()
await log.record("number", value: 42)
await log.record("text", provider: "sample", attempt: 2, value: "abc")
await log.record("model", context: AgentEventContext(id: 1), value: Payload(n: 123))
""")
    reference, result = compare_output(main, tmp, "record")
    if len(reference) != 3 or list(map(json.loads, result)) != list(map(json.loads, reference)):
        raise SystemExit(f"AgentDebugLog.record mismatch: expected {reference!r}, got {result!r}")
    print("AgentDebugLog.record and nested Entry with a fixed Date matched swiftc", flush=True)


def compare_definitions(sources, tmp):
    source = (sources / "AgentContextTools.swift").read_text()
    start = source.index("public enum MaiContextTools")
    names_end = source.index("  public static let toolNames", start)
    definitions = source.index("  public static let definitions: [ToolDefinition]", names_end)
    end = source.index("\n  ]", definitions) + 4
    # Keep the array unchanged. Stand in for the recall schema and helper,
    # then declare the element types after their use as in the full build.
    main = tmp / "main.swift"
    main.write_text(source[start:names_end] + """  static func messagesParameter(required: Bool, suffix: String? = nil) -> ToolParameterDef {
    return ToolParameterDef(name: "messages", type: "string", description: suffix ?? "", required: required)
  }
  static let recallDefinition = ToolDefinition(
    name: recallName, description: "", parameters: [],
    annotations: ToolAnnotations(readOnly: true, idempotent: true, openWorld: false, approval: .automatic))
""" + source[definitions:end] + """
}
public struct ToolDefinition: Sendable {
    let name: String
    let description: String
    let parameters: [ToolParameterDef]
    let annotations: ToolAnnotations
}
public struct ToolParameterDef: Sendable {
    let name: String
    let type: String
    let description: String
    let required: Bool
}
public struct ToolAnnotations: Sendable {
    let readOnly: Bool
    var destructive: Bool = false
    let idempotent: Bool
    let openWorld: Bool
    let approval: Approval
}
public enum Approval: Sendable { case automatic, confirm }
for item in MaiContextTools.definitions {
    print(item.name)
    print(item.description)
    print(item.parameters.count)
    for parameter in item.parameters {
        print(parameter.name)
        print(parameter.required)
    }
}
""")
    reference, result = compare_output(main, tmp, "definitions")
    if not reference or result != reference:
        raise SystemExit(f"MaiContextTools.definitions mismatch: expected {reference!r}, got {result!r}")
    print("MaiContextTools.definitions with reduced models matched swiftc", flush=True)


def compare_titles(sources, tmp):
    source = (sources / "AgentChat.swift").read_text()
    constants = source.index("  public static let placeholderTitle")
    fields = source.index("  public var id:", constants)
    methods = source.index("  public static func isDisposable(")
    end = source.index("\n  }", source.index("  public static func isPlaceholderTitle(", methods))
    excerpt = "import Foundation\nstruct AgentChat {\n" + source[constants:fields] + source[methods:end+4] + "\n}\n"
    cases = []
    for title in ("", " \\t\\n", "New chat", "  New chat\\r", "New  chat", "Named"):
        for active, busy, kept in product(("true", "false"), repeat=3):
            cases.append(f'print(AgentChat.isDisposable(title: "{title}", hasConversation: {active}, '
                         f'isBusy: {busy}, isKept: {kept}))')
    main = tmp / "main.swift"
    main.write_text(excerpt + "\n".join(cases))
    outputs = compare_output(main, tmp, "titles")
    if outputs[0] != outputs[1] or len(outputs[1]) != len(cases):
        raise SystemExit(f"AgentChat.isDisposable mismatch: {outputs!r}")
    print(f"AgentChat.isDisposable matched swiftc on {len(cases)} cases", flush=True)


def compare_fragments(sources, tmp):
    # Exercise complete declarations from files whose remaining types or
    # task-group methods are still outside the frontend subset.
    chat, boundary, _ = (sources / "AgentChat.swift").read_text().partition("public struct AgentChat:")
    if not boundary:
        raise SystemExit("Cannot locate the end of the AgentChatFork excerpt")
    signal, boundary, _ = (sources / "AgentChangeSignal.swift").read_text().partition("public func wait(")
    if not boundary:
        raise SystemExit("Cannot locate the start of AgentChangeSignal.wait")
    main = tmp / "main.swift"
    main.write_text(chat + "\n" + signal + """}
let id = UUID()
print(id.uuidString)
print(ChatSession.legacyID(for: id))
print(ChatSession.newID())
print(ChatSession.newID())
let root = UUID()
let fork = AgentChatFork(parentID: id, rootID: root)
print(fork == AgentChatFork(parentID: id, rootID: root))
print(fork != AgentChatFork(parentID: root, rootID: id))
let signal = AgentChangeSignal()
print(signal.revision)
signal.notify()
print(signal.revision)
signal.notify()
print(signal.revision)
print(root)
let encoded: Data = try JSONEncoder().encode(fork)
print(encoded.count)
for byte in encoded { print(byte) }
""")
    for compiler in ("swiftc", COMPILER):
        exe = tmp / ("fragments-" + Path(compiler).name)
        flags = ["-swift-version", "6", "-module-cache-path", tmp / "cache"] if compiler == "swiftc" else []
        subprocess.run([compiler, *flags, "-o", exe, main], check=True, timeout=120)
        lines = subprocess.check_output([exe], text=True, timeout=10).splitlines()
        original, legacy, first, second, same, different, *tail = lines
        revisions = tail[:3]
        root, length, *octets = tail[3:]
        payload = bytes(map(int, octets))
        if len(payload) != int(length) or json.loads(payload) != {"parentID": original, "rootID": root}:
            raise SystemExit(f"{compiler} encoded an incorrect AgentChatFork: {payload!r}")
        if (legacy != str(UUID(original)) or first == second or
                any(str(UUID(value)) != value for value in (first, second)) or
                same != "true" or different != "true" or revisions != ["0", "1", "2"]):
            raise SystemExit(f"{compiler} failed the MaiCore excerpt check: {lines!r}")
    print("ChatSession, AgentChatFork and AgentChangeSignal.notify excerpts passed with both compilers", flush=True)


def target_files(sources, target):
    files = sorted(path.relative_to(sources) for path in (sources / target).rglob("*.swift"))
    if not files:
        raise SystemExit(f"No Swift sources in {sources / target}")
    return files


def first_error(files, tmp, sources):
    run = subprocess.run([COMPILER, "--grow-buffers", "-I", sources, "-c", "-o", tmp / "unit.o", *files],
                         cwd=sources, capture_output=True, text=True, timeout=60)
    if run.returncode < 0:
        raise SystemExit(f"{files[0]}: compiler exited with signal {-run.returncode}")
    if run.returncode:
        if not run.stderr.strip():
            raise SystemExit(f"{files[0]}: compiler failed without a diagnostic")
        return run.stderr.splitlines()[0].removeprefix("cfabric: ")
    return None


def scan(files, tmp, sources):
    errors = Counter()
    examples = {}
    accepted = []
    for path in files:
        error = first_error([path], tmp, sources)
        if error is None:
            accepted.append(str(path))
            continue
        location, _, message = error.partition(": swift: ")
        errors[message or error] += 1
        examples.setdefault(message or error, location if message else str(path))
    print(f"  {len(accepted)}/{len(files)} compiled in isolation", *accepted)
    for message, count in errors.most_common():
        print(f"  {count:3} {message}  ({examples[message]})")


def probe_repl(sources, tmp, per_file):
    total = size = compiled = 0
    for target in REPL_TARGETS:
        files = target_files(sources, target)
        total += len(files)
        size += sum((sources / path).stat().st_size for path in files)
        error = first_error(files, tmp, sources)
        compiled += error is None
        print(f"{target} [{len(files)}]  {error or 'compiled'}", flush=True)
        if per_file:
            scan(files, tmp, sources)
    print(f"{compiled}/{len(REPL_TARGETS)} local Swift targets compiled separately "
          f"({total} files, {size} bytes)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("checkout", type=Path, nargs="?", default=ROOT.parent / "pmai")
    parser.add_argument("--scan", action="store_true", help="also report first errors per file")
    parser.add_argument("--repl", action="store_true",
                        help="probe the local Swift targets of pmai with CFabric only")
    args = parser.parse_args()
    sources = args.checkout.resolve() / "MaiCore/Sources"
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        if args.repl:
            probe_repl(sources, tmp, args.scan)
            return
        core = sources / "MaiCore"
        compare(core, tmp)
        compare_provider_policy(core, tmp)
        compare_history_changes(core, tmp)
        compare_transcript_pin(core, tmp)
        compare_literal_parser(core, tmp)
        compare_archive_sections(core, tmp)
        compare_fragments(core, tmp)
        compare_titles(core, tmp)
        compare_enums(core, tmp)
        compare_group(core, tmp)
        compare_definitions(core, tmp)
        compare_record(core, tmp)
        compare_goal_prompt(core, tmp)
        compare_provider_models(core, tmp)
        compare_json_payloads(core, tmp)
        compare_run_limits(core, tmp)
        compare_planning_prompts(core, tmp)
        compare_bridge(core, tmp)
        compare_command_host(core, tmp)
        compare_tool_names(core, tmp)
        compare_chat_records(core, tmp)
        compare_usage_merge(core, tmp)
        compare_effective_window(core, tmp)
        compare_inout_helpers(core, tmp)
        compare_usage_sums(core, tmp)
        compare_message_pinning(core, tmp)
        if sys.platform == "darwin":
            compare_launch_gate(core, tmp)
            compare_chat_dates(core, tmp)
            compare_chat_date_encoding(core, tmp)
            compare_redaction_rule(core, tmp)
            compare_execution_scope(core, tmp)
        if args.scan:
            scan(target_files(sources, "MaiCore"), tmp, sources)


if __name__ == "__main__":
    main()
