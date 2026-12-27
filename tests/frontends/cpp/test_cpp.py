#!/usr/bin/env python3
"""The C++ frontend (direct IR), end to end.

Each case is compiled and run by CFabric and, when a host C++ compiler is
available, differentially against it. Unsupported constructs must fail
with a diagnostic naming the phase that will support them.
"""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
CFABRIC = ROOT / "cfabric"
HOST_CXX = shutil.which("g++") or shutil.which("clang++") or shutil.which("c++")

CASES = [
    ("hello",
     '#include <iostream>\nusing namespace std;\n'
     'int main() { cout << "hello " << 42 << endl; return 0; }\n',
     "", "hello 42\n", 0),
    ("control",
     '#include <iostream>\nint main() {\n'
     '  int s = 0;\n'
     '  for (int i = 1; i <= 4; i++) s += i;\n'
     '  int j = 0; do { j++; } while (j < 3);\n'
     '  int sw = 0; switch (s) { case 10: sw = 1; break; default: sw = 2; break; }\n'
     '  std::cout << s << " " << (j == 3 ? 7 : 9) << " " << sw << std::endl;\n'
     '  return 0; }\n',
     "", "10 7 1\n", 0),
    ("overloads",
     '#include <iostream>\n'
     'int f(int x) { return x + 1; }\n'
     'int f(int x, int d) { return x + d; }\n'
     'double f(double x) { return x * 2.0; }\n'
     'int g(int x, int d = 10) { return x + d; }\n'
     'int fact(int n) { return n <= 1 ? 1 : n * fact(n - 1); }\n'
     'int main() { std::cout << f(1) << " " << f(1, 2) << " " << f(1.5) '
     '<< " " << g(1) << " " << fact(5) << std::endl; return 0; }\n',
     "", "2 3 3 11 120\n", 0),
    ("refs-pointers",
     '#include <iostream>\n'
     'void bump(int &r) { r += 5; }\n'
     'int main() {\n'
     '  int x = 1; bump(x);\n'
     '  int a[3] = {4, 5, 6};\n'
     '  int *p = a;\n'
     '  char msg[] = "hi";\n'
     '  int *q = new int(7);\n'
     '  std::cout << x << " " << *(p + 1) << " " << msg << " " << *q << std::endl;\n'
     '  delete q;\n'
     '  return x == 6 && a[2] == 6 ? 0 : 1; }\n',
     "", "6 5 hi 7\n", 0),
    ("struct-enum-globals",
     '#include <iostream>\n'
     '#define SQ(x) ((x) * (x))\n'
     'enum E { A, B = 5 };\n'
     'struct P { int x; int y; };\n'
     'int shared = 3;\n'
     'namespace mine { int twice(int v) { return v * 2; } }\n'
     'int main() {\n'
     '  P p; p.x = SQ(2); p.y = mine::twice(B);\n'
     '  std::cout << p.x << " " << p.y << " " << shared << std::endl;\n'
     '  return p.x == 4 && p.y == 10 ? 0 : 1; }\n',
     "", "4 10 3\n", 0),
    ("cin",
     '#include <iostream>\n'
     'int main() { int a; double d; std::cin >> a >> d; '
     'std::cout << a + 1 << " " << d << std::endl; return 0; }\n',
     "41 2.5\n", "42 2.5\n", 0),
    ("c-library",
     '#include <cstdio>\n#include <cstring>\n#include <cstdlib>\n'
     'int main() {\n'
     '  char buf[16];\n'
     '  std::strcpy(buf, "abc");\n'
     '  printf("%zu %d %d\\n", std::strlen(buf), std::atoi("17") + 1, 1 ? 5 : 6);\n'
     '  return 0; }\n',
     "", "3 18 5\n", 0),
    ("floats-bool",
     '#include <iostream>\n'
     'int main() {\n'
     '  double d = 1.5 * 2.0 + 0.5;\n'
     '  bool b = d > 3.0;\n'
     '  std::cout << d << " " << b << " " << (int)d << std::endl;\n'
     '  return b ? 0 : 1; }\n',
     "", "3.5 1 3\n", 0),
    ("methods",
     '#include <iostream>\n'
     'struct Counter {\n'
     '  int v;\n'
     '  Counter(int start) : v(start) {}\n'
     '  int get() const { return v; }\n'
     '  void add(int d) { v += d; this->v += 0; }\n'
     '  int twice();\n'
     '};\n'
     'int Counter::twice() { return v * 2; }\n'
     'struct Base { int a; };\n'
     'struct Derived : Base { int c; };\n'
     'int main() {\n'
     '  Counter c(10);\n'
     '  c.add(5);\n'
     '  Derived d; d.a = 1; d.c = 2;\n'
     '  std::cout << c.get() << " " << c.twice() << " " << d.a + d.c << std::endl;\n'
     '  return c.get() == 15 && c.twice() == 30 ? 0 : 1; }\n',
     "", "15 30 3\n", 0),
    ("vector-basic",
     '#include <iostream>\n#include <vector>\nusing namespace std;\n'
     'int main() {\n'
     '  vector<int> v;\n'
     '  for (int i = 1; i <= 5; i++) v.push_back(i * i);\n'
     '  int s = 0;\n'
     '  for (size_t i = 0; i < v.size(); i++) s += v[i];\n'
     '  cout << s << " " << v.size() << " " << v[2] << endl;\n'
     '  for (auto x : v) cout << x << " ";\n'
     '  cout << endl;\n'
     '  vector<int> w = v;\n'
     '  w[0] = 100;\n'
     '  cout << w[0] << " " << v[0] << endl;\n'
     '  return s == 55 && v[0] == 1 ? 0 : 1; }\n',
     "", "55 5 9\n1 4 9 16 25 \n100 1\n", 0),
    ("vector-ops",
     '#include <iostream>\n#include <vector>\n'
     'struct P { int x; };\n'
     'int main() {\n'
     '  std::vector<int> v(3);\n'
     '  std::vector<int> u(2, 7);\n'
     '  for (auto it = v.begin(); it != v.end(); ++it) *it = 4;\n'
     '  v.insert(v.begin() + 1, 9);\n'
     '  u.erase(u.begin());\n'
     '  std::vector<P> ps;\n'
     '  P p; p.x = 3; ps.push_back(p);\n'
     '  std::vector<int> d{5, 6};\n'
     '  std::cout << v.size() << " " << v[1] << " " << u.size() << " " << ps[0].x '
     '<< " " << d[0] + d[1] << std::endl;\n'
     '  return v.size() == 4 && v[1] == 9 && ps[0].x == 3 ? 0 : 1; }\n',
     "", "4 9 1 3 11\n", 0),
    ("vector-float-loop",
     '#include <iostream>\n#include <vector>\n'
     'int main() {\n'
     '  std::vector<long long> v;\n'
     '  for (size_t i = 1; i < 5; i++) v.push_back(i);\n'
     '  long long m = 0;\n'
     '  float j = 0;\n'
     '  while (j < v.size()) {\n'
     '    long long t = v[j];\n'
     '    m += t;\n'
     '    ++j;\n'
     '    if (j > 10) break;\n'
     '  }\n'
     '  std::cout << m << " sz=" << v.size() << std::endl;\n'
     '  return m == 10 && v.size() == 4 ? 0 : 1; }\n',
     "", "10 sz=4\n", 0),
    ("namespaces",
     '#include <iostream>\n'
     'namespace a { int x = 1; int f() { return 10; } struct S { int v; }; }\n'
     'namespace a { int g() { return 20; } }\n'
     'namespace b { int x = 2; int f() { return 30; } }\n'
     'int gx = 3;\n'
     'int main() {\n'
     '  using namespace a;\n'
     '  int r = ::gx + a::x + b::x;\n'
     '  a::S s; s.v = 5;\n'
     '  std::cout << r << " " << f() << " " << g() << " " << b::f() << " " << s.v << std::endl;\n'
     '  return r == 6 && f() == 10 ? 0 : 1; }\n',
     "", "6 10 20 30 5\n", 0),
    ("anonymous-alias-inline",
     '#include <iostream>\n'
     'namespace { int hidden() { return 7; } int hv = 1; }\n'
     'inline namespace v2 { int inl() { return 8; } }\n'
     'namespace old { int val() { return 9; } }\n'
     'namespace alias = old;\n'
     'enum class Colour { Red, Green };\n'
     'int main() {\n'
     '  using old::val;\n'
     '  Colour c = Colour::Green;\n'
     '  std::cout << hidden() << " " << hv << " " << inl() << " " << alias::val() '
     '<< " " << val() << " " << (c == Colour::Green ? 1 : 0) << std::endl;\n'
     '  return hidden() == 7 && val() == 9 ? 0 : 1; }\n',
     "", "7 1 8 9 9 1\n", 0),
    ("adl",
     '#include <iostream>\n'
     'namespace mine {\n'
     '  struct Box { int v; };\n'
     '  int get(Box &b) { return b.v; }\n'
     '  int get(int x) { return x + 100; }\n'
     '}\n'
     'int main() {\n'
     '  mine::Box b; b.v = 4;\n'
     '  std::cout << get(b) << " " << mine::get(1) << std::endl;\n'
     '  return get(b) == 4 ? 0 : 1; }\n',
     "", "4 101\n", 0),
    ("inheritance",
     '#include <iostream>\n'
     'struct Base { int a; int get() { return a; } int twice() { return a * 2; } };\n'
     'struct Mid : Base { int b; };\n'
     'struct Leaf : Mid { int c; };\n'
     'struct Secret {\n'
     'private:\n'
     '  int x;\n'
     'public:\n'
     '  Secret(int v = 0) : x(v) {}\n'
     '  int get() { return x; }\n'
     '};\n'
     'int main() {\n'
     '  Leaf l; l.a = 3; l.b = 4; l.c = 5;\n'
     '  l.a += l.b;\n'
     '  Secret s(9);\n'
     '  std::cout << l.get() << " " << l.twice() << " " << l.c << " " << s.get() << std::endl;\n'
     '  return (l.get() == 7 && l.twice() == 14 && s.get() == 9) ? 0 : 1; }\n',
     "", "7 14 5 9\n", 0),
    ("struct-by-value",
     '#include <iostream>\n'
     'struct Vec {\n'
     '  int x, y;\n'
     '  Vec(int a = 0, int b = 0) : x(a), y(b) {}\n'
     '  Vec operator+(const Vec &o) { return Vec(x + o.x, y + o.y); }\n'
     '  bool operator==(const Vec &o) { return x == o.x && y == o.y; }\n'
     '};\n'
     'Vec bump(Vec v) { v.x += 10; return v; }\n'
     'int getx(Vec v) { return v.x; }\n'
     'int main() {\n'
     '  Vec a(1, 2), b(3, 4);\n'
     '  Vec c = a + b;\n'
     '  Vec d = bump(a);\n'
     '  std::cout << c.x << "," << c.y << " " << d.x << "," << a.x << " " '
     '<< getx(b) << " " << (c == Vec(4, 6)) << std::endl;\n'
     '  return (c == Vec(4, 6) && d.x == 11 && a.x == 1 && getx(b) == 3) ? 0 : 1; }\n',
     "", "4,6 11,1 3 1\n", 0),
    ("member-pointers",
     '#include <iostream>\n#include <vector>\n'
     'struct S { int x; int get() { return x; } int add(int d) { return x + d; } };\n'
     'int main() {\n'
     '  S s; s.x = 10;\n'
     '  int S::*dx = &S::x;\n'
     '  int (S::*gm)() = &S::get;\n'
     '  int (S::*am)(int) = &S::add;\n'
     '  s.*dx = 20;\n'
     '  std::vector<int> v;\n'
     '  void (std::vector<int>::*rz)(std::vector<int>::size_type, const int &) '
     '= &std::vector<int>::resize;\n'
     '  for (int i = 0; i < 6; i++) v.push_back(i);\n'
     '  (v.*rz)(3, 9);\n'
     '  std::cout << s.*dx << " " << (s.*gm)() << " " << (s.*am)(5) << " " '
     '<< v.size() << std::endl;\n'
     '  return (s.*dx == 20 && (s.*gm)() == 20 && (s.*am)(5) == 25 && v.size() == 3) ? 0 : 1; }\n',
     "", "20 20 25 3\n", 0),
    ("array-reviter",
     '#include <iostream>\n#include <array>\n'
     'int main() {\n'
     '  const int N = 4;\n'
     '  std::array<int, N> a{1, 2, 3, 4};\n'
     '  int s = 0;\n'
     '  for (auto it = a.rbegin(); it != a.rend(); ++it) s += *it;\n'
     '  std::cout << s << " " << a.size() << " " << a[2] << std::endl;\n'
     '  return (s == 10 && a.size() == 4) ? 0 : 1; }\n',
     "", "10 4 3\n", 0),
    ("string",
     '#include <iostream>\n#include <string>\n'
     'int main() {\n'
     '  std::string s = "hello";\n'
     '  s += " world";\n'
     "  s.push_back('!');\n"
     '  std::string t = s + "?";\n'
     '  std::cout << s << " " << t.size() << " " << t[0] << " " << s.substr(6, 5) '
     '<< " " << (s == t) << std::endl;\n'
     '  std::string u;\n'
     '  std::cin >> u;\n'
     '  std::cout << u.substr(1) << " " << u.find("ell") << " " << u.compare("hello") << std::endl;\n'
     '  return (s.size() == 12 && u == "hello") ? 0 : 1; }\n',
     "hello\n", "hello world! 13 h world 0\nello 1 0\n", 0),
    ("templates",
     '#include <iostream>\n'
     'template <typename T> struct Box { T v; T get() { return v; } };\n'
     'template <typename T> T twice(T x) { return x + x; }\n'
     'int main() {\n'
     '  Box<int> b; b.v = 21;\n'
     '  Box<double> d; d.v = 1.5;\n'
     '  std::cout << b.get() << " " << d.v << " " << twice<int>(5) << " " << twice(2.5) << std::endl;\n'
     '  return (b.get() == 21 && twice<int>(5) == 10) ? 0 : 1; }\n',
     "", "21 1.5 10 5\n", 0),
    ("stl-prelude",
     '#include <iostream>\n#include <algorithm>\n#include <vector>\n#include <numeric>\n'
     'int main() {\n'
     '  std::vector<int> v{5, 2, 8, 1, 9, 3};\n'
     '  std::sort(v.begin(), v.end());\n'
     '  int s = std::accumulate(v.begin(), v.end(), 0);\n'
     '  std::cout << s << " " << v[0] << " " << v[5] << " " << std::count(v.begin(), v.end(), 3) << std::endl;\n'
     '  std::vector<int> w(4);\n'
     '  std::iota(w.begin(), w.end(), 10);\n'
     '  std::cout << w[2] << " " << (std::find(w.begin(), w.end(), 12) - w.begin()) << std::endl;\n'
     '  return (s == 28 && v[0] == 1 && v[5] == 9) ? 0 : 1; }\n',
     "", "28 1 9 1\n12 2\n", 0),
    ("raii",
     '#include <iostream>\n'
     'struct T {\n'
     '  static int alive;\n'
     '  T() { ++alive; }\n'
     '  ~T() { --alive; }\n'
     '  static int get() { return alive; }\n'
     '};\n'
     'int T::alive = 0;\n'
     'struct Outer { T t; ~Outer() { std::cout << "outer " << T::get() << std::endl; } };\n'
     'int main() {\n'
     '  std::cout << T::get() << std::endl;\n'
     '  { T a; std::cout << T::get() << std::endl;\n'
     '    { T b; std::cout << T::get() << std::endl; }\n'
     '    std::cout << T::get() << std::endl; }\n'
     '  std::cout << T::get() << std::endl;\n'
     '  { Outer o; std::cout << T::get() << std::endl; }\n'
     '  std::cout << T::get() << std::endl;\n'
     '  return 0; }\n',
     "", "0\n1\n2\n1\n0\n1\nouter 1\n0\n", 0),
    ("exceptions",
     '#include <iostream>\n'
     'struct E { int code; E(int c = 0) : code(c) {} };\n'
     'struct D : E { D(int c) : E(c) {} };\n'
     'struct T { static int alive; T() { ++alive; } ~T() { --alive; } static int get() { return alive; } };\n'
     'int T::alive = 0;\n'
     'void f() { T t; throw D(7); }\n'
     'int main() {\n'
     '  try { f(); } catch (E &e) { std::cout << "caught " << e.code << " alive=" << T::get() << std::endl; }\n'
     '  try { throw 42; } catch (double d) { std::cout << "double" << std::endl; } '
     'catch (int n) { std::cout << "int " << n << std::endl; }\n'
     '  std::cout << "done " << T::get() << std::endl;\n'
     '  return 0; }\n',
     "", "caught 7 alive=0\nint 42\ndone 0\n", 0),
    ("virtual",
     '#include <iostream>\n'
     'struct Animal {\n'
     '  virtual int legs() { return 4; }\n'
     '  virtual int sound() { return 1; }\n'
     '  int describe() { return legs() * 10 + sound(); }\n'
     '};\n'
     'struct Spider : Animal { int legs() { return 8; } int sound() { return 2; } };\n'
     'struct Puppy : Animal { int legs() { return 4; } };\n'
     'int main() {\n'
     '  Animal a; Spider s; Puppy p;\n'
     '  Animal *pa = &a; Animal *ps = &s; Animal *pp = &p;\n'
     '  std::cout << pa->legs() << " " << pa->sound() << " " << pa->describe() << std::endl;\n'
     '  std::cout << ps->legs() << " " << ps->sound() << " " << ps->describe() << std::endl;\n'
     '  std::cout << pp->legs() << " " << pp->sound() << " " << pp->describe() << std::endl;\n'
     '  std::cout << s.describe() << std::endl;\n'
     '  return 0; }\n',
     "", "4 1 41\n8 2 82\n4 1 41\n82\n", 0),
    ("virtual-dtor",
     '#include <iostream>\n'
     'struct Base {\n'
     '  virtual ~Base() { std::cout << "Base dtor" << std::endl; }\n'
     '  virtual int val() = 0;\n'
     '  virtual double scale(double x) { return x * 2; }\n'
     '};\n'
     'struct Derived : Base {\n'
     '  int tag;\n'
     '  Derived(int t) : tag(t) {}\n'
     '  ~Derived() { std::cout << "Derived dtor tag=" << tag << std::endl; }\n'
     '  int val() { return tag; }\n'
     '  double scale(double x) { return x * 3; }\n'
     '};\n'
     'int main() {\n'
     '  Base *p = new Derived(9);\n'
     '  std::cout << p->val() << " " << p->scale(2.5) << std::endl;\n'
     '  delete p;\n'
     '  return 0; }\n',
     "", "9 7.5\nDerived dtor tag=9\nBase dtor\n", 0),
    ("seq-containers",
     '#include <iostream>\n'
     '#include <list>\n'
     '#include <set>\n'
     '#include <map>\n'
     '#include <string>\n'
     'int main() {\n'
     '  std::list<int> lis;\n'
     '  lis.push_back(3); lis.push_back(1); lis.push_back(2);\n'
     '  int s = 0;\n'
     '  for (auto it = lis.begin(); it != lis.end(); ++it) s = s * 10 + *it;\n'
     '  std::cout << "list " << s << " " << lis.size() << std::endl;\n'
     '  std::set<int> st;\n'
     '  st.insert(3); st.insert(1); st.insert(2); st.insert(2);\n'
     '  s = 0;\n'
     '  for (auto it = st.begin(); it != st.end(); ++it) s = s * 10 + *it;\n'
     '  std::cout << "set " << s << " " << st.size() << " " << st.count(2) << st.count(9) << std::endl;\n'
     '  std::map<int, std::string> m;\n'
     '  m.insert(std::map<int, std::string>::value_type(2, "b"));\n'
     '  m.insert(std::map<int, std::string>::value_type(1, "a"));\n'
     '  m[3] = "c";\n'
     '  s = 0;\n'
     '  for (auto it = m.begin(); it != m.end(); ++it) s = s * 10 + (*it).first;\n'
     '  std::cout << "map " << s << " " << m.size() << " " << m[1] << m[2] << m[3] << std::endl;\n'
     '  return 0; }\n',
     "", "list 312 3\nset 123 3 10\nmap 123 3 abc\n", 0),
    ("conversion-ops",
     '#include <iostream>\n'
     'struct A {\n'
     '  int v;\n'
     '  A(int x = 0) : v(x) {}\n'
     '  operator int() const;\n'
     '  explicit operator bool() const { return v != 0; }\n'
     '};\n'
     'A::operator int() const { return v * 3; }\n'
     'struct D : A { D(int x) : A(x) {} };\n'
     'int takeInt(int x) { return x + 2; }\n'
     'int main() {\n'
     '  D d(14);\n'
     '  int x = d;\n'
     '  A a(5);\n'
     '  std::cout << x << " " << takeInt(a) << " " << (a + 1) << " " << (a == 15) << std::endl;\n'
     '  if (d) std::cout << "T" << std::endl;\n'
     '  return 0; }\n',
     "", "42 17 16 1\nT\n", 0),
    ("nsmi-placement",
     '#include <iostream>\n'
     '#include <string>\n'
     'struct S {\n'
     '  int x = 5;\n'
     '  int y{7};\n'
     '  std::string s = "hi";\n'
     '  S() {}\n'
     '  S(int v) : x(v) {}\n'
     '};\n'
     'struct T { int a = 1; int b = 2; };\n'
     'int main() {\n'
     '  S s;\n'
     '  std::cout << s.x << s.y << s.s << std::endl;\n'
     '  S s2(9);\n'
     '  std::cout << s2.x << s2.y << s2.s << std::endl;\n'
     '  T t{3};\n'
     '  std::cout << t.a << t.b << std::endl;\n'
     '  char buf[64];\n'
     '  S *p = new (buf) S(11);\n'
     '  std::cout << p->x << p->s << std::endl;\n'
     '  return 0; }\n',
     "", "57hi\n97hi\n32\n11hi\n", 0),
    ("forward-list",
     '#include <iostream>\n'
     '#include <forward_list>\n'
     'int main() {\n'
     '  std::forward_list<int> l = {3, 1, 2};\n'
     '  l.push_front(0);\n'
     '  l.insert_after(l.before_begin(), 9);\n'
     '  l.erase_after(l.begin());\n'
     '  for (auto it = l.begin(); it != l.end(); ++it) std::cout << *it << " ";\n'
     '  std::cout << std::endl;\n'
     '  std::forward_list<int> a = {1, 3, 5};\n'
     '  std::forward_list<int> b = {2, 4, 6};\n'
     '  a.merge(b);\n'
     '  std::forward_list<int> c = {10, 20, 30};\n'
     '  a.splice_after(a.before_begin(), c);\n'
     '  std::forward_list<int> a2 = {10, 20, 30, 1, 2, 3, 4, 5, 6};\n'
     '  for (auto it = a.begin(); it != a.end(); ++it) std::cout << *it << " ";\n'
     '  std::cout << std::endl << (a == a2) << b.empty() << std::endl;\n'
     '  return 0; }\n',
     "", "9 3 1 2 \n10 20 30 1 2 3 4 5 6 \n11\n", 0),
    ("initializer-list",
     '#include <iostream>\n'
     '#include <algorithm>\n'
     '#include <initializer_list>\n'
     'int main() {\n'
     '  std::initializer_list<int> il = {3, 1, 4};\n'
     '  std::cout << il.size() << " ";\n'
     '  for (auto v : il) std::cout << v << " ";\n'
     '  std::cout << std::endl;\n'
     '  std::cout << std::max({2, 3, 1}) << std::min({2, 3, 1}) << std::endl;\n'
     '  auto x = {5, 6};\n'
     '  for (auto a : x) std::cout << a << " ";\n'
     '  std::cout << std::endl;\n'
     '  return 0; }\n',
     "", "3 3 1 4 \n31\n5 6 \n", 0),
    ("bitset-basic",
     '#include <iostream>\n'
     '#include <bitset>\n'
     'int main() {\n'
     '  std::bitset<10> b;\n'
     '  b.set(3); b.set(7); b[1] = true;\n'
     '  std::cout << b << std::endl;\n'
     '  int c1 = (int)b.count();\n'
     '  int c2 = (int)b.size();\n'
     '  std::cout << c1 << " " << c2 << std::endl;\n'
     '  bool t1 = b[3]; bool t2 = b[2]; bool t3 = b.test(7);\n'
     '  bool t4 = b.any(); bool t5 = b.all(); bool t6 = b.none();\n'
     '  std::cout << t1 << t2 << t3 << t4 << t5 << t6 << std::endl;\n'
     '  b.reset(3);\n'
     '  int c3 = (int)b.count();\n'
     '  std::cout << c3 << " " << b << std::endl;\n'
     '  std::bitset<10> c = b;\n'
     '  c.flip();\n'
     '  std::cout << c << std::endl;\n'
     '  return 0; }\n',
     "", "0010001010\n3 10\n101100\n2 0010000010\n1101111101\n", 0),
    ("bitset-big",
     '#include <iostream>\n'
     '#include <bitset>\n'
     'int main() {\n'
     '  std::bitset<70> big(~0ULL);\n'
     '  unsigned long long bc = big.count();\n'
     '  unsigned long long bl = big.to_string().size();\n'
     '  std::cout << bc << " " << bl << std::endl;\n'
     '  std::bitset<5> s("10110");\n'
     '  unsigned long long sv = s.to_ullong();\n'
     '  std::cout << s << " " << sv << std::endl;\n'
     '  return 0; }\n',
     "", "64 70\n10110 22\n", 0),
    ("bitset-ops",
     '#include <iostream>\n'
     '#include <bitset>\n'
     'int main() {\n'
     '  std::bitset<8> x(0x0F), y(0x33);\n'
     '  std::cout << (x & y) << std::endl;\n'
     '  std::cout << (x | y) << std::endl;\n'
     '  std::cout << (x ^ y) << std::endl;\n'
     '  std::cout << (~x) << std::endl;\n'
     '  std::cout << (x << 2) << std::endl;\n'
     '  std::cout << (y >> 4) << std::endl;\n'
     '  std::cout << (x == y) << std::endl;\n'
     '  x <<= 3;\n'
     '  std::cout << x << std::endl;\n'
     '  return 0; }\n',
     "", "00000011\n00111111\n00111100\n11110000\n00111100\n00000011\n0\n01111000\n", 0),
    ("va-list",
     '#include <iostream>\n'
     '#include <stdarg.h>\n'
     'int sumi(int n, ...) {\n'
     '  va_list ap;\n'
     '  va_start(ap, n);\n'
     '  int s = 0;\n'
     '  for (int i = 0; i < n; i++) s += va_arg(ap, int);\n'
     '  va_end(ap);\n'
     '  return s;\n'
     '}\n'
     'double sumd(int n, ...) {\n'
     '  va_list ap;\n'
     '  va_start(ap, n);\n'
     '  double s = 0;\n'
     '  for (int i = 0; i < n; i++) s += va_arg(ap, double);\n'
     '  va_end(ap);\n'
     '  return s;\n'
     '}\n'
     'struct Holder { va_list ap; };\n'
     'int firstarg(int n, ...) {\n'
     '  Holder h;\n'
     '  va_start(h.ap, n);\n'
     '  int v = va_arg(h.ap, int);\n'
     '  va_end(h.ap);\n'
     '  return v;\n'
     '}\n'
     'int main() {\n'
     '  std::cout << sumi(4, 1, 2, 3, 4) << std::endl;\n'
     '  std::cout << sumd(3, 1.5, 2.5, 3.0) << std::endl;\n'
     '  std::cout << firstarg(2, 40, 2) << std::endl;\n'
     '  return 0; }\n',
     "", "10\n7\n40\n", 0),
    ("member-templates",
     '#include <iostream>\n'
     'template <int v>\n'
     'struct op {\n'
     '  static const int value = v;\n'
     '  op() {}\n'
     '  template <int v2> op(const op<v2> other) {}\n'
     '  int get() { return value; }\n'
     '  template <typename U> U cast() { return (U)value; }\n'
     '};\n'
     'int func(op<3> s) { return s.value; }\n'
     'struct Box {\n'
     '  int v;\n'
     '  Box(int x = 0) : v(x) {}\n'
     '  template <typename U> Box(U x) : v((int)x) {}\n'
     '  template <typename U> U get() { return (U)v; }\n'
     '};\n'
     'int main() {\n'
     '  op<6> r;\n'
     '  std::cout << func(r) << " " << r.get() << std::endl;\n'
     '  op<3> s = r;\n'
     '  std::cout << s.get() << std::endl;\n'
     '  Box b(5);\n'
     '  std::cout << b.get<int>() << " " << b.get<double>() << std::endl;\n'
     '  Box c(2.5);\n'
     '  std::cout << c.v << std::endl;\n'
     '  return 0; }\n',
     "", "3 6\n3\n5 5\n2\n", 0),
    ("function-pointers",
     '#include <iostream>\n'
     'int add(int a, int b) { return a + b; }\n'
     'int mul(int a, int b) { return a * b; }\n'
     'int apply(int (*op)(int, int), int x, int y) { return op(x, y); }\n'
     'int main(){\n'
     '  int (*p)(int, int) = &add;\n'
     '  int (*arr[2])(int, int) = {&add, &mul};\n'
     '  std::cout << p(2, 3) << " " << apply(&mul, 3, 4) << " " << (*p)(10, 20) << " " << arr[1](5, 6) << std::endl;\n'
     '  int (*mat)[4] = new int[3][4];\n'
     '  mat[2][3] = 77;\n'
     '  std::cout << mat[2][3] << std::endl;\n'
     '  delete[] mat;\n'
     '  return 0; }\n',
     "", "5 12 30 30\n77\n", 0),
    ("lambdas",
     '#include <iostream>\n'
     'int main(){\n'
     '  auto x1 = []() {};\n'
     '  x1();\n'
     '  auto x3 = []() { return 1; };\n'
     '  std::cout << x3() << std::endl;\n'
     '  int y = 10;\n'
     '  auto add = [y](int z) { return y + z; };\n'
     '  std::cout << add(5) << std::endl;\n'
     '  auto addr = [&y](int z) { y += z; };\n'
     '  addr(1);\n'
     '  auto twice = [](auto v) { return v + v; };\n'
     '  std::cout << twice(21) << " " << twice(2.5) << " " << y << std::endl;\n'
     '  std::cout << [](int a){ return a * 3; }(7) << std::endl;\n'
     '  auto cap = [=](int z) { return y + z; };\n'
     '  std::cout << cap(100) << std::endl;\n'
     '  return 0; }\n',
     "", "1\n15\n42 5 11\n21\n111\n", 0),
    ("fold-expressions",
     'template<typename... T> int sum(T... xs) { return (... + xs); }\n'
     'template<typename... T> int left(T... xs) { return (... - xs); }\n'
     'template<typename... T> int right(T... xs) { return (xs - ...); }\n'
     'template<typename... T> int from(T... xs) { return (20 - ... - xs); }\n'
     'template<typename... T> int to(T... xs) { return (xs - ... - 1); }\n'
     'int main() { return left(8,3,2) != 3 || right(8,3,2) != 7 ||\n'
     '  from(8,3,2) != 7 || to(8,3,2) != 6 || from() != 20 || to() != 1 ||\n'
     '  sum(' + ','.join(['1'] * 65) + ') != 65; }\n',
     "", "", 0),
    ("variable-templates",
     '#include <iostream>\n'
     'template <class T> T vt = T(123);\n'
     'namespace outer {\n'
     'template <class T> T vt = T(456);\n'
     'namespace inner {\n'
     'template <class T> T vt = T(789);\n'
     '}\n'
     '}\n'
     'template <class T1, class T2 = int> T2 vt2 = T1(2);\n'
     'template <> int vt<int> = 999;\n'
     'struct X {\n'
     '  template <class T> static T data;\n'
     '};\n'
     'template <class T> T X::data = T(456);\n'
     'int main() {\n'
     '  std::cout << vt<int> << " " << outer::vt<int> << " " << outer::inner::vt<int>\n'
     '            << " " << vt2<int> << " " << vt2<int,double> << " " << vt<double>\n'
     '            << " " << X::data<int> << std::endl;\n'
     '  return 0; }\n',
     "", "999 456 789 2 2 123 456\n", 0),
    ("tuple-basic",
     '#include <tuple>\n'
     '#include <string>\n'
     '#include <iostream>\n'
     'int main(){\n'
     '  std::tuple<int, double, char> t(8, 2.5, \'a\');\n'
     '  std::get<0>(t) = 42;\n'
     '  std::cout << std::get<0>(t) << " " << std::get<1>(t) << " " << std::get<2>(t) << std::endl;\n'
     '  auto t2 = std::make_tuple(1, 2.5, std::string("hi"));\n'
     '  std::cout << std::get<0>(t2) << " " << std::get<std::string>(t2) << std::endl;\n'
     '  std::pair<double,int> p(1.5, 9);\n'
     '  std::tuple<int,int> t3 = p;\n'
     '  std::cout << std::get<0>(t3) << " " << std::get<1>(t3) << std::endl;\n'
     '  auto tc = std::tuple_cat(t, std::pair<int,int>(3,4));\n'
     '  std::cout << std::get<3>(tc) << " " << std::get<4>(tc) << std::endl;\n'
     '  return 0; }\n',
     "", "42 2.5 a\n1 hi\n1 9\n3 4\n", 0),
    ("stringstream-quoted",
     '#include <sstream>\n'
     '#include <iomanip>\n'
     '#include <string>\n'
     '#include <iostream>\n'
     'std::string quote(const std::string &p, char delim = \'"\', char escape = \'\\\\\')\n'
     '{\n'
     '  std::stringstream ss;\n'
     '  ss << p;\n'
     '  std::string s;\n'
     '  ss >> std::quoted(s, delim, escape);\n'
     '  return s;\n'
     '}\n'
     'int main(){\n'
     '  std::stringstream ss;\n'
     '  ss << "n=" << 42 << " d=" << 2.5;\n'
     '  std::string w;\n'
     '  int n = 0;\n'
     '  ss >> w >> n;\n'
     '  std::cout << w << " " << n << " " << quote("\\"a b\\"") << " " << quote("plain") << std::endl;\n'
     '  std::stringstream ss2;\n'
     '  std::string src = "x y";\n'
     '  ss2 << std::quoted(src);\n'
     '  std::string t;\n'
     '  ss2 >> std::quoted(t);\n'
     '  std::cout << t << std::endl;\n'
     '  return 0; }\n',
     "", "n=42 0 a b plain\nx y\n", 0),
    ("struct-by-value-args",
     '#include <iostream>\n'
     'struct P { int x; int y; };\n'
     'int f1(P s) { return s.x + s.y; }\n'
     'int f2(P s, int a) { return s.x + s.y + a; }\n'
     'int f3(int a, P s, int b) { return s.x + s.y + a + b; }\n'
     'int f4(P s, P t, int c) { return s.x + t.y + c; }\n'
     'int main() {\n'
     '  P s{1, 2};\n'
     '  P t{30, 40};\n'
     '  std::cout << f1(s) << " " << f2(s, 10) << " " << f3(10, s, 20) << " " << f4(s, t, 100) << std::endl;\n'
     '  return 0; }\n',
     "", "3 13 33 141\n", 0),
    ("deep-binop-chain",
     '#include <cstdio>\n'
     'int main() {\n'
     '  double t = 1.0;\n'
     '  double r = t * t * t * t * t * t * t * t * t * t *\n'
     '             t * t * t * t * t * t * t * t * t * t *\n'
     '             t * t * t * t * t * t * t * t * t * t;\n'
     '  int s = 1 + 2 + 3 + 4 + 5 + 6 + 7 + 8 + 9 + 10 +\n'
     '          11 + 12 + 13 + 14 + 15 + 16 + 17 + 18 + 19 + 20;\n'
     '  printf("%f %d\\n", r, s);\n'
     '  return 0; }\n',
     "", "1.000000 210\n", 0),
    ("fp-return-two-loops",
     '#include <cstdio>\n'
     'double func(void) {\n'
     '  double x = 2.0;\n'
     '  for (int i = 0; i < 10; i++) x = x * 2.0;\n'
     '  double s = 0.0;\n'
     '  for (int i = 0; i < 10; i++) s = s + x;\n'
     '  return s;\n'
     '}\n'
     'int main(void) { printf("%f\\n", func()); return 0; }\n',
     "", "20480.000000\n", 0),
    ("new-struct",
     '#include <iostream>\n'
     'struct Node { int v; Node(int x) : v(x) {} int get() { return v; } };\n'
     'int main() {\n'
     '  Node *n = new Node(9);\n'
     '  std::cout << n->get() << std::endl;\n'
     '  delete n;\n'
     '  return 0; }\n',
     "", "9\n", 0),
    ("operators",
     '#include <iostream>\n'
     'struct Vec {\n'
     '  int x, y;\n'
     '  Vec(int a = 0, int b = 0) : x(a), y(b) {}\n'
     '  Vec &operator+=(const Vec &o) { x += o.x; y += o.y; return *this; }\n'
     '  bool operator==(const Vec &o) { return x == o.x && y == o.y; }\n'
     '  Vec &operator++() { ++x; ++y; return *this; }\n'
     '  int &operator[](int i) { return i == 0 ? x : y; }\n'
     '  int operator()(int d) { return x + d; }\n'
     '};\n'
     'int operator-(const Vec &a, const Vec &b) { return a.x - b.x; }\n'
     'std::ostream &operator<<(std::ostream &os, const Vec &v) '
     '{ os << "(" << v.x << "," << v.y << ")"; return os; }\n'
     'int main() {\n'
     '  Vec a(1, 2), b(3, 4);\n'
     '  a += b;\n'
     '  ++a;\n'
     '  std::cout << a << " " << (b - a) << " " << a[1] << " " << a(10) '
     '<< " " << (a == Vec(5, 7)) << std::endl;\n'
     '  return (a == Vec(5, 7) && a(10) == 15) ? 0 : 1; }\n',
     "", "(5,7) -2 7 15 1\n", 0),
]

FAIL_CASES = [
    ("private-access",
     'struct S { private: int x; public: int get() { return x; } };\n'
     'int main() { S s; return s.x; }\n',
     "is private in 'S'"),

]


def run(cmd, inp, timeout=60):
    return subprocess.run(cmd, input=inp, capture_output=True, text=True, timeout=timeout)


def check_case(name, src, inp, expected_out, expected_exit, tmp):
    path = tmp / f"{name}.cpp"
    path.write_text(src)
    # CFabric, JIT-run.
    r = run([str(CFABRIC), str(path)], inp)
    assert r.returncode == expected_exit, (name, "cfabric rc", r.returncode, r.stdout, r.stderr)
    assert r.stdout == expected_out, (name, "cfabric stdout", r.stdout, expected_out)
    # CFabric, native executable.
    exe = tmp / f"{name}.exe"
    r = run([str(CFABRIC), "-o", str(exe), str(path)], "")
    assert r.returncode == 0, (name, "cfabric build", r.stderr)
    r = run([str(exe)], inp)
    assert r.returncode == expected_exit, (name, "exe rc", r.returncode, r.stdout)
    assert r.stdout == expected_out, (name, "exe stdout", r.stdout, expected_out)
    # Host compiler differential (when available).
    if HOST_CXX:
        hexe = tmp / f"{name}.host"
        r = run([HOST_CXX, "-std=c++17", "-o", str(hexe), str(path)], "")
        assert r.returncode == 0, (name, "host build", r.stderr)
        r = run([str(hexe)], inp)
        assert r.returncode == expected_exit, (name, "host rc", r.returncode)
        assert r.stdout == expected_out, (name, "host stdout", r.stdout, expected_out)


def main():
    assert CFABRIC.is_file(), "run `make cfabric` first"
    failures = 0
    with tempfile.TemporaryDirectory(prefix="cf-cpp-") as td:
        tmp = Path(td)
        for name, src, inp, out, code in CASES:
            try:
                check_case(name, src, inp, out, code, tmp)
                print(f"ok {name}")
            except Exception as e:  # noqa: BLE001 - report and continue
                failures += 1
                print(f"FAIL {name}: {e}")
        for name, src, needle in FAIL_CASES:
            path = tmp / f"{name}.cpp"
            path.write_text(src)
            r = run([str(CFABRIC), str(path)], "")
            try:
                assert r.returncode != 0, (name, "expected failure", r.stdout)
                assert needle in (r.stderr + r.stdout), (name, "diagnostic", r.stderr)
                print(f"ok {name} (rejected)")
            except Exception as e:  # noqa: BLE001
                failures += 1
                print(f"FAIL {name}: {e}")
    if failures:
        print(f"{failures} failure(s)")
        return 1
    print("all cpp frontend cases passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
