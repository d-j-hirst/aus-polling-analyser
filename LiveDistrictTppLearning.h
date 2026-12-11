#pragma once

// A final Labor–Coalition count can settle preferences that the booth returns
// never measured. Compare it with the forecast for those same primary voters.
// The count identifies one difference for the whole district. Which original
// parties contributed to it remains uncertain, even in a very large district.
#include "LiveTppComposition.h"
#include <map>

namespace LiveDistrictTppLearning {
using Shares = std::map<int,double>;
struct Observation {
    double donors = 0;          // All formal FP ballots outside the two major sides.
    double missing = 0;         // Of those, ballots without a booth-level classic count.
    double expected = 0;        // Expected Labor preferences among the missing ballots.
    double surprise = 0;        // Official Labor votes minus expected Labor votes.
    Shares sensitivity;         // Missing named-party ballots times p(1-p), where p is their Labor rate.

    // A discrepancy in already-counted votes can be a recheck. If explaining
    // it would require moving more unresolved ballots than exist, it gives no
    // usable evidence about preference rates elsewhere.
    bool compatible() const {
        double const received = expected+surprise;
        return donors > 0 && missing > 0 && received >= -1e-6 && received <= missing+1e-6;
    }
};

// Estimate one change in preference odds per named donor. For example, a
// district where nearly all the unresolved voters chose One Nation tells us
// much more about an ON-heavy district than a Greens-heavy one. An aggregate
// cannot identify the preferences of an independent in a different district.
// Anonymous ballots still contribute to the prediction and its denominator.
inline Shares fit(std::vector<Observation> const& observations) {
    std::map<int,size_t> indices;
    for (auto const& row : observations)
        for (auto [party,slope] : row.sensitivity)
            if (slope > 0 && !indices.contains(party)) indices.emplace(party,indices.size());
    if (indices.empty()) return {};
    using namespace LiveTppComposition;
    Matrix information(indices.size(), Vector(indices.size()));
    Vector movement(indices.size());
    for (size_t i=0; i<indices.size(); ++i) information[i][i]=1.;
    for (auto const& row : observations) {
        if (!row.compatible()) continue;
        // The identity matrix above represents one district's worth of prior
        // evidence per party. One completed district contributes at most one
        // comparable observation. Use the same 2,000-donor small-sample scale
        // as local flow learning. Both are modelling assumptions. Divide by
        // ALL donor ballots so the last few unmeasured preferences in a mostly
        // counted district have little power to change preferences elsewhere.
        double const weight = row.donors/(row.donors + 2000.);
        double const residual = row.surprise/row.donors;
        for (auto [p,a] : row.sensitivity) {
            if (a <= 0) continue;
            auto const i = indices.at(p);
            double const x = 4*a/row.donors;
            movement[i] += weight*x*residual;
            for (auto [q,b] : row.sensitivity) if (b > 0)
                information[i][indices.at(q)] += weight*x*4*b/row.donors;
        }
    }
    Matrix root;
    if (!factor(information,root)) throw std::logic_error("Invalid final district TPP information");
    auto const fitted = covarianceSolve(root,movement);
    // Around an even split, a small change in log odds changes the fraction
    // going to Labor by one quarter as much. The fitted quantities above use
    // that fraction scale. Apply them on odds so extreme rates stay bounded.
    Shares result;
    for (auto [party,i] : indices) if (fitted[i]!=0) result[party]=4*fitted[i];
    return result;
}
}
