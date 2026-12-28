// Teleport a |+> state from q[0] to q[2] using classical feed-forward.
OPENQASM 2.0;
include "qelib1.inc";
qreg q[3];
creg c[2];
h q[0];          // state to teleport: (|0> + |1>)/sqrt(2)
h q[1];
cx q[1], q[2];   // Bell pair on q[1], q[2]
cx q[0], q[1];
h q[0];
measure q[0] -> c[0];
measure q[1] -> c[1];
if (c == 1) x q[2];
if (c == 2) z q[2];
if (c == 3) x q[2];
if (c == 3) z q[2];
measure q[2] -> c[1];  // reuse c[1] to report the teleported bit
