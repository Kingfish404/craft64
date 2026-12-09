#include <algorithm>
#include <iostream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <typeinfo>
#include <unordered_map>
#include <vector>

struct Metric {
    virtual int scale(int x) const = 0;
    virtual ~Metric() = default;
};
struct Gain final : Metric {
    int scale(int x) const override { return x * 3; }
};
struct Loss final : Metric {
    int scale(int x) const override { return -x; }
};

[[gnu::noinline]] static int sample(const Metric &metric, int x) {
    if (x < 0)
        throw std::domain_error("negative sample");
    return metric.scale(x);
}

struct CountUnwind {
    int &count;
    ~CountUnwind() { ++count; }
};
[[gnu::noinline]] static int checked(const Metric &metric, int x, int &count) {
    CountUnwind guard{count};
    return sample(metric, x);
}

int main(int argc, char **) {
    std::unique_ptr<Metric> metric;
    if (argc == 1)
        metric = std::make_unique<Gain>();
    else
        metric = std::make_unique<Loss>();
    std::istringstream input("pear 2 plum 5 pear 7 apple 4 plum 2");
    std::unordered_map<std::string, int> totals;
    std::string name;
    int n;
    while (input >> name >> n)
        totals[name] += sample(*metric, n);
    std::vector<std::string> keys;
    for (const auto &item : totals)
        keys.push_back(item.first);
    std::sort(keys.begin(), keys.end());
    std::ostringstream out;
    for (const auto &key : keys)
        out << key << '=' << totals.at(key) << ' ';
    int unwound = 0;
    try {
        checked(*metric, -1, unwound);
        return 1;
    } catch (const std::exception &error) {
        if (!dynamic_cast<const std::domain_error *>(&error) || typeid(*metric) != typeid(Gain))
            return 2;
        std::cout << out.str() << error.what() << " unwind=" << unwound << '\n';
    }
    return unwound != 1;
}
