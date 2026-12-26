func valid(_ input: String) -> Bool {
    let token = /(?i)(ab|cd)+\d+/
    return input.wholeMatch(of: token) != nil
}
print(valid("ABcd7"), valid("cd"), valid("ab3\n"), valid("7cd8"))
let path = "src/foo42.swift"
let word = /[a-z]+\d+/
print(path.contains(word), path.starts(with: word), path.firstMatch(of: word) == nil)
print(path.contains(#/src/foo/#), path.contains(/foo\d+\.swift$/))
print(path.contains(/^src/), path.contains(/swift$/), path.contains(/^foo$/))
print("aa".wholeMatch(of: /a|aa/) != nil, "ab".wholeMatch(of: /a|b/) == nil)
print("".contains(/a*/), "".contains(/^$/), "aaa".contains(/^a+$/))
print("a\0b".contains(/^a.b$/), "\r".contains(/./), "a\n".contains(/a$/))
print("a/b".contains(/a\/b/), "x$".contains(/x\$/), 24 / 3 / 2)
