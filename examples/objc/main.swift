import Foundation

@_extern(c) func decimalLength(_ value: Int) -> Int

let greeting = NSString(string: "A😀é")
print(greeting.length)
print(decimalLength(123456))
