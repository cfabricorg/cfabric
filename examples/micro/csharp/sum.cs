using System;

namespace MicroApp {
    class Program {
        static void Main(string[] args) {
            var acc = 0;
            for (int i = 1; i <= 10; i++) {
                acc += i * i;
            }
            Console.WriteLine(acc);
            return 0;
        }
    }
}
