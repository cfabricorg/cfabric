import Security

func randomByte() -> Int {
    var byte = 0
    if SecRandomCopyBytes(kSecRandomDefault, 1, &byte) != 0 { return -1 }
    return byte
}

func roll() -> Int {
    var byte = randomByte()
    // 252 is the largest multiple of six below 256.
    while byte >= 252 { byte = randomByte() }
    if byte < 0 { return 0 }
    return byte % 6 + 1
}

let die = roll()
if die == 0 {
    print("SecRandomCopyBytes failed")
} else {
    print(die)
}
