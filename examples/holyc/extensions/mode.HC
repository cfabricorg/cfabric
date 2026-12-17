extern "c" F32 sqrtf(F32 x);

I32 Main()
{
#ifjit
    "Running in the JIT\n";
#else
    "Compiled ahead of time\n";
#endif
    auto side = sqrtf(81);
    "Side: %.1f (%s, %d bytes)\n", side, typeof(side), sizeof(side);
    return 0;
}
