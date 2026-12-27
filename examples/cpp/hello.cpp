// Manual-subset C++: iostream output and control flow (docs/cpp.md).
#include <iostream>
using namespace std;

int main() {
    cout << "hello from the manual subset" << endl;
    int total = 0;
    for (int i = 1; i <= 5; i++) total += i;
    cout << "1+2+3+4+5 = " << total << endl;
    return total == 15 ? 0 : 1;
}
