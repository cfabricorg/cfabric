#include <cstdio>
#include <string>
#include <vector>
#include <list>
#include <map>
#include <set>
#include <deque>
#include <algorithm>
#include <numeric>

int main() {
    std::vector<int> v;
    for (int i = 1; i <= 10; i++) v.push_back(i * i);
    v.insert(v.begin() + 2, 999);
    v.erase(v.begin());
    int sum = std::accumulate(v.begin(), v.end(), 0);
    std::sort(v.begin(), v.end());
    std::printf("vec sum=%d sz=%zu first=%d last=%d\n", sum, v.size(), v.front(), v.back());

    std::list<int> l = {5, 3, 8, 1};
    l.sort();
    l.reverse();
    int lsum = 0;
    for (int x : l) lsum += x;
    std::printf("list sum=%d front=%d\n", lsum, l.front());

    std::map<std::string, int> m;
    m["beta"] = 2;
    m["alpha"] = 1;
    m["beta"] += 10;
    std::printf("map alpha=%d beta=%d count=%zu\n", m["alpha"], m["beta"], m.size());

    std::set<int> s = {4, 1, 4, 2, 1};
    std::printf("set size=%zu has2=%d has9=%d\n", s.size(),
           (int)s.count(2), (int)s.count(9));

    std::deque<int> d;
    d.push_front(1);
    d.push_back(2);
    d.push_front(0);
    d.pop_back();
    std::printf("deque sz=%zu front=%d back=%d at1=%d\n", d.size(), d.front(), d.back(), d.at(1));

    std::string str = "hello";
    str += " world";
    str.insert(5, ",");
    std::string sub = str.substr(7, 5);
    std::printf("str=%s sub=%s len=%zu find=%zu\n", str.c_str(), sub.c_str(),
           str.size(), str.find("world"));
    return 0;
}
