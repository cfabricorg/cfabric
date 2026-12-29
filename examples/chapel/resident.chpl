// cfabric --gpu=cuda --gpu-auto-loop --gpu-run resident.chpl
config param n = 131;
config param device = 0;

on here.gpus[device] {
  const D = {0..<n};
  var x, y: [D] real(32);
  forall i in D do x[i] = i:real(32);
  @gpu.blockSize(64)
  foreach i in D do y[i] = x[i] * 2.0:real(32);
  forall i in D do x[i] += y[i];
  writeln(x[n-1]);
}
