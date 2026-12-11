#pragma once

// A forecast learns which of two continuing candidates an original voter
// preferred. Keep a separate change for each district, original party and
// pair. All rates are fractions. A positive change in log odds favours the
// first party. Applying a common odds multiplier preserves exact zero and one.
#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <vector>

namespace ExclusionTransfers {
using Pair = std::array<int, 2>;
using Trio = std::array<int, 3>;
using Split = std::array<double, 3>;
struct ThreeWayChange {
    Trio recipients;
    Split logMultipliers;
};
// A source's support for each of the three remaining parties, and its
// preference for the first over the second if the third is also eliminated.
struct ThreeWayReference {
    Split first{};
    double firstOverSecond = 0.;
    int draws = 0;
};
using ThreeWayField = std::pair<int, Trio>; // original donor and three survivors
using ThreeWayReferences = std::map<int, std::map<ThreeWayField, ThreeWayReference>>;
struct Contrast {
    Pair pair;
    double logOdds;
};
struct Estimate {
    int districts = 0;
    std::map<int, std::map<int, std::vector<Contrast>>> changes;
    std::map<int, int> coalitionOpponent;
    using ThreeWayBySource = std::map<int, std::vector<ThreeWayChange>>;
    std::map<int, ThreeWayBySource> threeWay;
    int threeWayGroups = 0;

    std::vector<Contrast> const& forSource(int district, int donor) const {
        static std::vector<Contrast> const empty;
        auto seat = changes.find(district);
        if (seat == changes.end()) return empty;
        auto found = seat->second.find(donor);
        return found == seat->second.end() ? empty : found->second;
    }
    static double move(double rate, double logOdds) {
        double const multiplier = std::exp(logOdds);
        return rate * multiplier / (1. - rate + rate * multiplier);
    }
    double classic(int district, int donor, Pair pair, double rate) const {
        for (auto const& change : forSource(district, donor))
            if (change.pair == pair) return move(rate, change.logOdds);
        return rate;
    }
};
} // namespace ExclusionTransfers
