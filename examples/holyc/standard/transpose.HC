// Read the matrix one column at a time.
#define ROWS 2
#define COLS 3
I32 matrix[ROWS][COLS] = {
    {1, 2, 3},
    {4, 5, 6},
};

U0 Transpose()
{
    I64 row, col;
    for (col = 0; col < COLS; col++) {
        for (row = 0; row < ROWS; row++)
            "%3d", matrix[row][col];
        '\n';
    }
}

Transpose;
