#include <iostream>
#include <sstream>
#include <iomanip>
#include <string>

int main() {
    std::stringstream ss;
    ss << "value=" << 42 << " pi=" << std::fixed << std::setprecision(3) << 3.14159
       << " hex=" << std::hex << 255 << std::dec << " word";
    std::string out = ss.str();
    std::cout << out << std::endl;

    std::stringstream in("17 2.5 hello");
    int i = 0;
    double d = 0.0;
    std::string w;
    in >> i >> d >> w;
    std::cout << (i + 1) << " " << d << " " << w << std::endl;

    std::cout << std::setw(6) << 42 << "|" << std::left << std::setw(6) << "ab"
              << "|" << std::endl;
    return 0;
}
