#pragma once

// Prepare non-classic TCP preference adjustments once per live snapshot.
// Each measurement compares matched FP/TCP with the ranking model's transfer
// rates for those same voters. The forecast uses the result after exclusions.
#include "LivePartialCount.h"
#include "PreferenceModel.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace LivePreferenceLearning {

using Pair = PreferenceModel::Pair;
inline constexpr int Ordinary = 0;

struct Evidence {
    double weight = 0, weightedOffset = 0, preferenceVotes = 0;
    int units = 0;

    // Each large reporting unit contributes at most one unit of information.
    // Four hundred transfers give half that weight. This first-pass scale
    // allows for variation across locations beyond ballot-counting noise.
    // A batch with a possible preference-count error keeps its raw sample
    // size in the diagnostic, but gets correspondingly less learning weight.
    void add(double offset, double votes, double reliability = 1) {
        double influence = reliability * votes / (votes + 400.0);
        weight += influence;
        weightedOffset += influence * offset;
        preferenceVotes += votes;
        ++units;
    }
    double mean() const { return weight > 0 ? weightedOffset / weight : 0; }
};

// Fit one shift in the log odds of ranking the first finalist higher. Use
// each eliminated party's own prior rate and the measured size of its FP
// group. Aggregate TCP does not identify which party's rate was different.
inline std::optional<double> observedOffset(LivePartialCount::Counts const& fp,
    LivePartialCount::Counts const& tcp, LivePartialCount::Flows const& rates, Pair pair) {
    using namespace LivePartialCount;
    auto transfer = measureTransfer(fp,tcp,pair[0],pair[1]);
    if (!transfer) return {};
    bool adjustable = false;
    for (auto const& [party,votes] : fp) {
        auto rate = rates.find(party);
        if (rate == rates.end()) return {};
        if (votes > 0 && rate->second > 0 && rate->second < 1) adjustable = true;
    }
    if (!adjustable) return {};
    double target = value(fp,pair[0]) + transfer->votes * (transfer->received + .5) / (transfer->votes + 1);
    // Bound a single booth's influence on the pooled estimate. A shift of
    // two log-odds units already moves a 50% flow to about 12% or 88%.
    double lower = -2, upper = 2;
    for (int step = 0; step < 28; ++step) {
        double middle = (lower + upper) / 2;
        if (expectedFirst(fp,rates,middle) < target) lower = middle;
        else upper = middle;
    }
    return (lower + upper) / 2;
}

using Categories = std::map<int,Evidence>;
using Districts = std::map<int,Categories>;

struct Adjustment {
    double ordinary = 0, category = 0, local = 0;
    double retainedPriorSpread = 1;
    double otherDistrictWeight = 0, categoryDistrictWeight = 0, localWeight = 0;
    bool hasEvidence() const { return otherDistrictWeight > 0 || categoryDistrictWeight > 0 || localWeight > 0; }
    double mean() const { return ordinary + category + local; }
};

// All districts share this remaining uncertainty in the difference between
// a non-ordinary category and ordinary booths. Each effective district with
// both types of evidence reduces the original 0.22 log-odds spread.
inline double sharedCategorySd(Adjustment const& adjustment) {
    return .22 / std::sqrt(1 + adjustment.categoryDistrictWeight);
}

// A shared estimate first averages the district shifts using geographic
// similarity. Its total evidence weight still comes from the number and size
// of reporting places, so reweighting the districts does not pull the result
// further back toward the ranking prior or change the remaining uncertainty.
struct SharedEvidence {
    double weight = 0, geographicWeight = 0, weightedOffset = 0;

    void add(double districtWeight, double similarity, double offset) {
        double const comparableWeight = districtWeight * similarity;
        weight += districtWeight;
        geographicWeight += comparableWeight;
        weightedOffset += comparableWeight * offset;
    }

    double adjustment() const {
        if (weight == 0) return 0;
        // Restore the original total weight before combining the evidence
        // with the ranking prior, which counts as two effective districts.
        double const rescaledOffset = weightedOffset * (weight / geographicWeight);
        return rescaledOffset / (2 + weight);
    }
};

// Estimate a shift in preference log odds for the requested vote category in
// the target district. The input contains matched FP/TCP evidence for one
// finalist pair, grouped by district and vote category. Seat types use the
// same district indices, ordered inner metro, outer metro, provincial, rural.
// The result separates the shared ordinary shift, the shared difference for
// this category and the update from the target's own count.
inline Adjustment estimate(Districts const& districts, int target, int category,
    std::span<int const> seatTypeByDistrict) {
    Adjustment result;
    SharedEvidence ordinaryEvidence, categoryEvidence;
    // Preference flows can differ across types of seat. Replay comparisons
    // supported a modest tilt toward more similar seats. Each step retains
    // 70% of the previous step's weight, so rural to outer metro is 49%.
    constexpr double stepWeight = .70;
    constexpr std::array similarityByDistance{1.0, stepWeight,
        stepWeight * stepWeight, stepWeight * stepWeight * stepWeight};
    int const targetType = seatTypeByDistrict[target];
    for (auto const& [district,types] : districts) {
        if (district == target) continue;
        auto ordinary = types.find(Ordinary);
        if (ordinary == types.end()) continue;
        int const distance = std::abs(targetType - seatTypeByDistrict[district]);
        double const similarity = similarityByDistance[distance];
        // A district supplies at most one effective observation to each
        // shared estimate. Comparing vote types within the same district
        // keeps reporting order from turning geography into a vote-type effect.
        double const ordinaryWeight = ordinary->second.weight / (ordinary->second.weight + 2);
        ordinaryEvidence.add(ordinaryWeight, similarity, ordinary->second.mean());
        auto group = types.find(category);
        if (category == Ordinary || group == types.end()) continue;
        double const pairedWeight = std::min(ordinary->second.weight,group->second.weight);
        double const contrastWeight = pairedWeight / (pairedWeight + 2);
        categoryEvidence.add(contrastWeight, similarity, group->second.mean() - ordinary->second.mean());
    }
    result.otherDistrictWeight = ordinaryEvidence.weight;
    result.categoryDistrictWeight = categoryEvidence.weight;
    result.ordinary = ordinaryEvidence.adjustment();
    result.category = categoryEvidence.adjustment();
    // Two effective districts of prior information for each shared effect.
    // A sparse count leaves most of the ranking model's uncertainty intact.
    double const sharedPrior = 2 / (2 + result.otherDistrictWeight);
    // Cross-district evidence cannot remove the target district's own
    // variation. Preserve nearly half the variance even with many peers.
    result.retainedPriorSpread = std::sqrt(.45 + .55 * sharedPrior);
    auto local = districts.find(target);
    if (local == districts.end()) return result;

    auto update = [&](int code, double reference) {
        auto found = local->second.find(code);
        if (found == local->second.end()) return 0.0;
        double const weight = found->second.weight / (found->second.weight + 2);
        result.localWeight += weight;
        result.retainedPriorSpread *= std::sqrt(1 - weight);
        return weight * (found->second.mean() - reference);
    };
    result.local = update(Ordinary,result.ordinary);
    if (category != Ordinary)
        result.local += update(category,result.mean());
    return result;
}

struct Projection {
    Adjustment adjustment;
    // Original first preferences in the two still-unallocated pools. The
    // first group is fixed by reported FP. The second is a prepared mix for
    // future voters, rescaled to the current scenario's total and party mix.
    std::map<int,double> pending, future;
};

// Prepare the primaries still awaiting a split. When the feed identifies
// the FP cohort used for its TCP, subtract those exact candidate totals.
// Otherwise the unfinished voters inherit the observed mix. A revision has
// already fixed all identifiable finalist primaries in the counted bounds,
// so its unresolved ballots belong to the preference pool alone.
inline std::map<int,double> pendingPrimaries(LivePartialCount::Counts const& fp,
    std::optional<LivePartialCount::Evidence> const& batch, Pair pair,
    double counted, bool revised) {
    double const pending = std::max(0.0,LivePartialCount::total(fp)-counted);
    if (pending == 0) return {};
    auto mix = fp;
    if (revised) {
        mix.erase(pair[0]);
        mix.erase(pair[1]);
    }
    else if (counted > 0 && batch && batch->matchingCurrentTcp &&
        ((batch->first == pair[0] && batch->second == pair[1]) ||
         (batch->first == pair[1] && batch->second == pair[0]))) {
        auto remaining = LivePartialCount::remainingCohort(fp,*batch);
        if (remaining && LivePartialCount::total(*remaining) > 0)
            mix = std::move(*remaining);
    }
    double const denominator = LivePartialCount::total(mix);
    std::map<int,double> result;
    if (pending > 0 && denominator > 0) for (auto const& [party,votes] : mix)
        if (votes > 0) result.emplace(party,pending*votes/denominator);
    return result;
}

inline double transferRate(double sampled, double reference, Adjustment const& adjustment,
    double categoryVariation) {
    if (sampled == 0 || sampled == 1) return sampled;
    if (!adjustment.hasEvidence() && categoryVariation == 0) return sampled;
    double const centre = LivePartialCount::logOdds(reference);
    double const draw = LivePartialCount::logOdds(sampled);
    return LivePartialCount::inverseLogOdds(centre + adjustment.mean() + categoryVariation +
        adjustment.retainedPriorSpread * (draw - centre));
}

// A central booth estimate keeps direct TCP and both finalists' own
// primaries fixed. Only the other voters can change sides when evidence
// from transferred territory changes the expected preference split.
struct BenchmarkCohort {
    double votes = 0., first = 0., canGain = 0., canLose = 0.;
    void add(int party, double ballots, Pair pair, double rate) {
        votes += ballots;
        first += ballots*rate;
        if (party != pair[0] && party != pair[1]) {
            canGain += ballots*(1-rate);
            canLose += ballots*rate;
        }
    }
    double adjustedFirst(double fraction) const {
        return first + fraction*(fraction > 0 ? canGain : canLose);
    }
};

struct BoothBenchmark {
    BenchmarkCohort known, future;
    double size() const { return known.votes + future.votes; }
    // Express a geographic correction in ballots as the fraction of
    // still-transferable preferences it moves in that direction. Applying
    // that fraction to each donor also defines the earlier rates to use
    // when the booth later reports a different FP mix. Withhold a local
    // comparison if the district adjustment cannot be placed here without
    // moving counted votes or a finalist's primaries.
    std::optional<double> geographicFraction(double votes) const {
        double room = votes > 0 ? known.canGain+future.canGain : known.canLose+future.canLose;
        if (!std::isfinite(votes) || std::abs(votes) > room+1e-7) return {};
        return room > 0 ? std::clamp(votes/room,-1.,1.) : 0.;
    }
};

// The live district forecast specifies how many uncounted FP voters belong
// to each party and where that party's votes are expected. Express this as
// a multiplier on each booth's prepared vote total for the party. If a
// party has no geographic pattern, its voters follow overall future turnout.
struct BenchmarkFuture {
    PreferenceModel::Shares byParty, byTurnout;
    static std::optional<BenchmarkFuture> prepare(PreferenceModel::Shares const& meanShares,
        LivePartialCount::Counts const& reported, PreferenceModel::Shares const& geography, double finalFp) {
        BenchmarkFuture result;
        double const future = std::max(0.,finalFp-LivePartialCount::total(reported));
        if (future == 0) return result;
        PreferenceModel::Shares targets;
        double targetVotes = 0, mapVotes = 0;
        for (auto const& [party,votes] : geography) mapVotes += votes;
        if (mapVotes <= 0) return {};
        for (auto const& [party,share] : meanShares) {
            double extra = std::max(0.,share*finalFp-LivePartialCount::value(reported,party));
            targets[party] = extra;
            targetVotes += extra;
        }
        if (targetVotes == 0) {
            targets = geography;
            targetVotes = mapVotes;
        }
        for (auto const& [party,votes] : targets) {
            if (votes <= 0) continue;
            double const voters = future*(votes/targetVotes);
            auto it = geography.find(party);
            if (it != geography.end() && it->second > 0) result.byParty[party] = voters/it->second;
            else result.byTurnout[party] = voters/mapVotes;
        }
        return result;
    }
};
}
