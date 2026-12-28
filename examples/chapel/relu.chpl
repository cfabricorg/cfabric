// FP32 ReLU with a serial oracle and an uneven final chunk.
const n = 1048579;
const D = {0..<n};
var x, y: [D] real(32);

forall i in D do x[i] = (i % 31 - 15):real(32);
forall i in D do y[i] = max(x[i], 0.0:real(32));

var errors = 0;
for i in D {
    var expected: real(32);
    if i % 31 > 15 then expected = (i % 31 - 15):real(32);
    if y[i] != expected then errors += 1;
}
writeln(errors);
