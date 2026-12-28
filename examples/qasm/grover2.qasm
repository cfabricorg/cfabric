// Two-qubit Grover search for |11>: one iteration reaches it exactly.
OPENQASM 2.0;
include "qelib1.inc";
qreg q[2];
creg c[2];
h q[0];
h q[1];
cz q[0], q[1];   // oracle marks |11>
// diffusion 2|++><++| - I = H H (X X CZ X X) H H
h q[0];
h q[1];
x q[0];
x q[1];
cz q[0], q[1];
x q[0];
x q[1];
h q[0];
h q[1];
measure q[0] -> c[0];
measure q[1] -> c[1];
