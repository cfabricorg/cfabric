// macOS. Register a reply, then deliver it by ID before the closure returns.
import Foundation

let answer = try? await withCheckedThrowingContinuation {
    (reply: CheckedContinuation<Int, any Error>) in
    let id = UUID()
    var waiting: [UUID: CheckedContinuation<Int, any Error>] = [:]
    waiting[id] = reply

    // Taking the handle out of the dictionary makes a second delivery a no-op.
    let first = waiting.removeValue(forKey: id)
    first?.resume(returning: 42)
    let duplicate = waiting.removeValue(forKey: id)
    duplicate?.resume(returning: 99)
}
print("Reply:", answer ?? -1)

let cancelled = try? await withCheckedThrowingContinuation {
    (reply: CheckedContinuation<Int, any Error>) in
    reply.resume(throwing: CancellationError())
}
print("Cancelled:", cancelled == nil)
