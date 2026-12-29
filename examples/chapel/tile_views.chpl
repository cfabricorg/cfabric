// The same procedure consumes a contiguous row and a strided column.
proc dot(const ref x: [?D] ?T, const ref y: [D] T)
    where x.rank == 1 && isRealType(T) {
    return + reduce (x * y);
}

proc scale(ref tile: [?D] ?T, factor: T)
    where tile.rank == 2 && isNumericType(T) {
    forall (i,j) in D do tile[i,j] *= factor;
}

var a: [1..4, 1..4] real(32);
forall (i,j) in a.domain do a[i,j] = (i+j):real(32);

// Double the four center elements in the original matrix.
scale(a[2..3, 2..3], 2.0:real(32));
const ref row = a[2, ..].reindex(0..<4);
const ref column = a[.., 3].reindex(0..<4);
writeln(dot(row, column));
