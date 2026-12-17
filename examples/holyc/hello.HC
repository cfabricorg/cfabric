U0 Hello(U8 *who="World")
{
    "Hello %s!\n", who;
}

if (argc)
    Hello(argv[0]);
else
    Hello;
