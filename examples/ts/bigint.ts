// Pack two signed or unsigned inputs as the halves of a 128-bit word.
function pack(high: bigint, low: bigint): bigint {
    return (BigInt.asUintN(64, high) << 64n) | BigInt.asUintN(64, low);
}

const word = pack(-1n, BigInt("9007199254740993"));
console.log("hex = " + word.toString(16));
console.log("signed high = " + BigInt.asIntN(64, word >> 64n));
console.log("unsigned low = " + (word & 0xffff_ffff_ffff_ffffn));
console.log("squared = " + word ** 2n);
