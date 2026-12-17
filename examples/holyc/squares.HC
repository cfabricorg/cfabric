// The generator is compiled and run on the host. Only its output runs later.
#define COUNT 6
U0 MakeSquares(I64 n)
{
    I64 i;
    StreamPrint("I64 squares[%d] = {", n);
    for (i = 0; i < n; i++)
        StreamPrint("%d,", i * i);
    StreamPrint("};");
}
#exe { MakeSquares(COUNT); }

I64 i;
for (i = 0; i < COUNT; i++)
    "%d squared is %d\n", i, squares[i];
