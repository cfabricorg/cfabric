// Try ./cfabric -std=holyc-lang examples/holyc/extensions/initials.HC holy code
extern "c" I32 toupper(I32 ch);

I32 Main(I32 argc, U8 **argv)
{
    // Hosted Main receives the program name at index zero.
    for (auto i = 1; i < argc; i++) {
        if (auto word = argv[i]; word[0])
            "%c", toupper(word[0]);
    }
    '\n';
    return 0;
}
