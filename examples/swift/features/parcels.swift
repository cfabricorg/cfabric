// A payload enum, pattern matching, a protocol and a generic function.
protocol Weighable {
    func grams() -> Int
}

enum Parcel: Weighable {
    case envelope
    case box(Int, Int)

    func grams() -> Int {
        switch self {
        case .envelope: return 30
        case .box(let item, let count): return 100 + item * count
        }
    }
}

struct Postcard: Weighable {
    let weight: Int
    func grams() -> Int { return self.weight }
}

func shipping<T: Weighable>(_ parcel: T) -> Int {
    let weight = parcel.grams()
    return weight <= 50 ? 1 : 2 + weight / 250
}

print("Postcard:", shipping(Postcard(weight: 10)))
print("Envelope:", shipping(Parcel.envelope))
print("Box:", shipping(Parcel.box(200, 4)))
