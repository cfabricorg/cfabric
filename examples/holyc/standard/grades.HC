// The variadic scores arrive in the function's argc and argv slots.
U0 Grades(U8 *name, ...)
{
    I64 i, score;
    "%s", name;
    for (i = 0; i < argc; i++) {
        score = argv[i];
        if (!(0 <= score <= 100)) throw('Score');
        switch (score) {
            case 90...100: " A"; break;
            case 80...89:  " B"; break;
            case 70...79:  " C"; break;
            case 60...69:  " D"; break;
            default:       " F"; break;
        }
    }
    '\n';
}

try {
    Grades("Ada", 90, 88, 100);
    Grades("Sam", 72, 60, 58, 101);
} catch {
    " (%c out of range)\n", Fs->except_ch;
    Fs->catch_except = TRUE;
}
