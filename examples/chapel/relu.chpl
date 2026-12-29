// FP32 ReLU with an independent oracle and an uneven final chunk.
proc relu(const ref x: [?D] ?T, ref y: [D] T) where isRealType(T) {
    forall (input, output) in zip(x, y) do output = max(input, 0.0:T);
}

config param n = 1048579;
const D = {0..<n};
var x, y: [D] real(32);

forall i in D do x[i] = (i % 31 - 15):real(32);
relu(x, y);

var errors = 0;
forall (actual, i) in zip(y, D) with (+ reduce errors) {
    const sample = i % 31 - 15;
    var expected: real(32);
    if sample > 0 then expected = sample:real(32);
    if actual != expected then errors += 1;
}
writeln(errors);
