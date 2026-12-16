func chat(_ x: Int) -> Int {
    print(x)
    return x
}
var s = 0
if chat(0) != 0 && chat(2) != 0 { s = s + 1 }
if chat(1) != 0 || chat(3) != 0 { s = s + 10 }
if (chat(1) != 0) && (chat(4) != 0) { s = s + 100 }
if (chat(0) != 0) || (chat(5) != 0) { s = s + 1000 }
if chat(1) != 0 && chat(1) != 0 && chat(0) != 0 { s = s + 10000 }
if chat(0) != 0 || chat(0) != 0 || chat(6) != 0 { s = s + 100000 }
print(s)
