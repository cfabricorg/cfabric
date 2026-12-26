// Parse a round, correct a score, then total a snapshot after clearing the board.
enum Round {
    static func points(_ text: String) -> Int? {
        guard let n = Int(text), (0...100).contains(n) else { return nil }
        return n
    }
}

var scores = ["Ada": 18, "Lin": 12]
let original = scores
scores["Lin"] = Round.points("21") ?? 0
scores["Sam"] = Round.points("105") ?? 0

print("Lin before:", original["Lin"] ?? 0)
print("Lin after:", scores["Lin"] ?? 0)
let snapshot = Array(scores.values)
scores.removeAll()

var total = 0
for score in snapshot {
    total = total + score
}
print("Round total:", total)
print("Board empty:", scores.isEmpty)
