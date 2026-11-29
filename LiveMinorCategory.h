#pragma once

// Estimate a newly separated minor party's share of outstanding early and
// postal votes from this election's actual FP counts. A district with many
// supporters can report earlier than one with few. Compare day and category
// votes within each district before borrowing that difference across districts.
#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <optional>
#include <vector>

namespace LiveMinorCategory {
enum Category { Day, Early, Postal };
struct Count {
	double party = 0, formal = 0;
	double logOdds() const { return std::log((party+.5)/(formal-party+.5)); }
};
using District = std::array<Count,3>;
inline constexpr double PriorVotes=1500.;

// Measure category support relative to election-day support in each other
// district. The difference in log odds describes a proportional change that
// can transfer between districts with different levels of support. The four
// counts (party and other voters on the day and in the category) determine
// how precisely that district measures the change.
struct Contrast { double value, variance; };
inline std::vector<Contrast> contrasts(std::vector<District> const& districts, size_t seat, Category category) {
    std::vector<Contrast> result;
    for (size_t i = 0; i < districts.size(); ++i) {
        auto const& day = districts[i][Day];
        auto const& other = districts[i][category];
        if (i == seat || day.formal < 500 || other.formal < 200) continue;
        double const variance = 1/(day.party+.5) + 1/(day.formal-day.party+.5)
            + 1/(other.party+.5) + 1/(other.formal-other.party+.5);
        result.push_back({other.logOdds()-day.logOdds(),variance});
    }
    return result;
}

// The early and postal contrast comes from other districts with at least
// 500 day and 200 category ballots. These trial minima avoid fitting to a
// handful of votes. The half-ballot allows locations reporting zero support.
// The reciprocal sampling variance gives larger, better-measured districts
// more say. A district's own category tally displaces this starting estimate
// with half influence at 1,500 formal ballots. These are tuning assumptions.
inline std::optional<double> estimate(std::vector<District> const& districts, size_t seat, Category category) {
	auto const& local = districts.at(seat);
	if (local[Day].formal < 500 || category == Day) return {};
	double weighted = 0., weight = 0.;
	for (auto const& peer : contrasts(districts,seat,category)) {
		weighted += peer.value/peer.variance;
		weight += 1/peer.variance;
	}
	if (weight==0) return {};
	double const prior = 1/(1+std::exp(-local[Day].logOdds()-weighted/weight));
    return (PriorVotes*prior+local[category].party)/(PriorVotes+local[category].formal);
}

struct Target { int party; double share; double original = 0.; };

// Return the multiplier for the old spread. One precise district contributes
// at most one observation. Twelve effective districts give the old and new
// variances equal influence (a replay tuning assumption). Estimate the common
// mean and allow for its uncertainty as well as genuine district differences.
inline double spreadRatio(std::vector<Contrast> const& peers, double originalSd) {
    if (peers.size() < 3 || originalSd <= 0.) return 1.;
    double const priorVariance = originalSd*originalSd;
    // Estimating the common contrast itself uses one district's worth of information.
    double effectiveDistricts = -1.;
    double smallest = peers.front().value, largest = smallest;
    for (auto const& peer : peers) {
        effectiveDistricts += priorVariance/(priorVariance+peer.variance);
        smallest = std::min(smallest,peer.value);
        largest = std::max(largest,peer.value);
    }
    if (effectiveDistricts <= 0.) return 1.;
    double low = 0., high = std::max(1.,(largest-smallest)*(largest-smallest));
    double sumWeight = 0.;
    // Find the extra between-district variance needed for the observed squared
    // discrepancies to agree with the expected count and district uncertainty.
    for (int step=0; step<32; ++step) {
        double const variance = (low+high)*.5;
        double weighted = 0.;
        sumWeight = 0.;
        for (auto const& peer : peers) {
            double const weight = 1/(variance+peer.variance);
            sumWeight += weight;
            weighted += weight*peer.value;
        }
        double const mean=weighted/sumWeight;
        double discrepancy=0.;
        for (auto const& peer : peers)
            discrepancy += (peer.value-mean)*(peer.value-mean)/(variance+peer.variance);
        if (discrepancy>double(peers.size()-1)) low=variance;
        else high=variance;
    }
    double const weight = effectiveDistricts/(effectiveDistricts+12.);
    double const peerVariance = (low+high)*.5 + 1/sumWeight;
    return std::sqrt(1.+weight*(peerVariance/priorVariance-1.));
}

inline double shiftedShare(double p, double shift) {
    if (p<=0 || p>=1) return p;
    if (shift>=0) return p/(p+(1-p)*std::exp(-shift));
    double scaled=p*std::exp(shift);
    return scaled/(1-p+scaled);
}

// Each borrowed group is a fraction of the district's uncounted FP pool.
// Its party share is the peer estimate before blending in the local tally.
// All other uncounted voters, including the locally estimated fraction of a
// postal batch, retain their original variation. Reusing the draw's direction
// preserves its relationship to turnout, other parties and other centres.
struct BorrowedGroup { double fraction, share, ratio; };
struct RemainingSpread {
    int party=0;
    std::vector<BorrowedGroup> groups;
    double otherFraction=0., otherShare=0.;
    void adjust(std::map<int,double>& varied, std::map<int,double> const& mean,
        std::map<int,double> const& counted) const {
        if (groups.empty()) return;
        double const fixed = counted.contains(party) ? counted.at(party) : 0.;
        double pool = 0.;
        for (auto [id,votes] : mean)
            pool += votes-(counted.contains(id) ? counted.at(id) : 0.);
        if (pool <= 0.) return;
        double const centralShare = (mean.at(party)-fixed)/pool;
        double const drawnShare = (varied.at(party)-fixed)/pool;
        if (centralShare <= 0. || centralShare >= 1. || drawnShare <= 0. || drawnShare >= 1.
            || centralShare == drawnShare) return;
        double const shift = std::log(drawnShare/(1-drawnShare))-std::log(centralShare/(1-centralShare));
        double original = otherFraction*shiftedShare(otherShare,shift);
        double revised = original;
        for (auto const& group : groups) {
            original += group.fraction*shiftedShare(group.share,shift);
            revised += group.fraction*shiftedShare(group.share,shift*group.ratio);
        }
        if (original <= 0. || original >= 1. || revised <= 0. || revised >= 1. || original == revised) return;
        // Apply just the relative correction, even if rounding or seat
        // reconciliation gave the turnout account a slightly different centre.
        double const correction = std::log(revised/(1-revised))-std::log(original/(1-original));
        double const result = shiftedShare(drawnShare,correction);
        for (auto& [id,votes] : varied) {
            double const reported = counted.contains(id) ? counted.at(id) : 0.;
            votes = id == party ? fixed+pool*result : reported+(votes-reported)*(1-result)/(1-drawnShare);
        }
    }
};

// Only the still-uncounted ballots are passed here. Keep their total and the
// relative support of the other candidates. Variability draws preserve the
// model's movement around its original centre on the log-odds scale. Without
// another candidate to receive votes there is no supported redistribution.
inline void apply(std::map<int,double>& future, Target const& target, bool varied) {
	double sum = 0;
	for (auto [party,n] : future) sum += n;
	if (sum<=0) return;
	auto found = future.try_emplace(target.party,0.).first;
	if (found->second>=sum) return;
	double share = target.share;
	if (varied && target.original>0 && target.original<1) {
		double const factor = (share/(1-share))*((1-target.original)/target.original);
		share = found->second*factor / (sum-found->second+found->second*factor);
	}
	double const remainingRatio = (1-share)*sum/(sum-found->second);
	for (auto& [party,n] : future) n = party==target.party ? share*sum : n*remainingRatio;
}
}
