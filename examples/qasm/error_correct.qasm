// 3-qubit bit-flip code in the OpenQASM 3 declaration subset: encode |1>,
// inject an X error on one data qubit, measure the two syndrome qubits and
// correct with classically controlled X gates. The logical bit always reads 1.
OPENQASM 3.0;
include "stdgates.inc";

qubit psi;
qubit[2] enc;
qubit[2] a;
bit m0;
bit m1;
bit out;

x psi;
cx psi, enc[0];
cx psi, enc[1];       // encode |111>

x enc[1];             // inject a bit-flip error on enc[1]

cx psi, a[0];
cx enc[0], a[0];
cx enc[0], a[1];
cx enc[1], a[1];

m0 = measure a[0];
m1 = measure a[1];
if (m0 && !m1) { x psi; }
if (m0 && m1) { x enc[0]; }
if (!m0 && m1) { x enc[1]; }

cx psi, enc[1];
cx psi, enc[0];       // decode

out = measure psi;
