#pragma once

#include "LivePartialCount.h"
#include "General.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

// Estimate the composition of voters whose first preferences have not arrived.
// Count sizes belong to turnout; this component changes only their composition.
// Keep these common parameters here so applying the method needs no private
// calibration files, election-specific branches or activation settings.
namespace LiveNewVotes {
using Shares = std::map<int,double>; // Fractions; eligible candidates only.
inline constexpr double HalfVote = .5;
inline constexpr double EarlyRemainingMultiplier = 4;
inline constexpr double EarlyEvidenceVotes = 300;
inline constexpr double PostalCoalitionLogOddsShift = -2.0/25;
// Independents share a modelling slot, but are separate local campaigns. A
// one-percent candidate's large proportional change says much less about a
// competitive independent elsewhere than a comparable established campaign.
// Five percent is the half-weight share, not an eligibility cutoff. Freeze the
// share at the pre-count baseline so a surprising first booth cannot promote
// itself into a strong source of movement for other districts.
inline constexpr double IndependentPoolingHalfWeightShare = .05;
enum class Category { General, AggregatedEarly };

// Spread of the remaining declaration FP share on the model's log-odds
// scale. The inherited opening allowance is larger where previous turnout
// was small. Use it throughout the count: each newly counted ballot leaves
// fewer voters exposed to that uncertainty.
inline double declarationFpLogOddsSd(int previousTurnout) {
    return (6 + 10 * std::exp(-double(previousTurnout) * .0001)) / 25;
}

// These candidates have neither their own historical booth comparison nor
// an individual pre-election forecast. The feed can still report each one's
// district FP share separately, including a genuine zero.
struct UnprofiledCandidate {
    int projectionId;
    std::optional<double> districtPercent;
    double boothVariation; // On the same transformed share scale as other booth FP errors.
};

// The seat forecast describes Others collectively. Reserve the votes already
// projected for members with booth history, then split what remains equally
// among all the other members, including those already listed in a return.
// The inherited 1% per candidate is the fallback when little or nothing is
// available to divide. The caller fits all candidates to the booth turnout.
inline void projectUnprofiledCandidates(std::map<int,double>& projectedVotes,
    std::vector<UnprofiledCandidate> const& candidates, double boothTarget,
    double othersMedianPercent, double accountedVotes, double observationWeight) {
    if (candidates.empty() || boothTarget <= 0) return;
    double const remaining = othersMedianPercent * boothTarget * .01 - accountedVotes;
    double const pool = std::max(.01 * candidates.size() * boothTarget, remaining);
    double const startingVotes = pool / candidates.size();
    for (auto const& candidate : candidates) {
        double votes = startingVotes;
        if (candidate.districtPercent && observationWeight > 0) {
            // Extrapolate the district result to this booth as evidence grows.
            // Its possible booth-to-booth variation enters with that evidence.
            // A missing entry keeps its starting allocation; a reported zero
            // can pull it lower. Bound endpoints only for the log-odds calculation.
            double const prior = transformVoteShare(std::clamp(100 * startingVotes / boothTarget, .1, 99.9));
            double const observed = transformVoteShare(std::clamp(*candidate.districtPercent, .1, 99.9));
            double const share = prior + observationWeight * (observed + candidate.boothVariation - prior);
            votes = detransformVoteShare(share) * boothTarget * .01;
        }
        projectedVotes[candidate.projectionId] = votes;
    }
}

// Physical WA early places can retain an Ordinary feed label while receiving
// FP in batches; declaration early/pre-poll services use their own vote labels.
// Both need the restrained early-batch blend. Keep calculation and exported
// diagnostics on this same rule. Ordinary federal PPVCs set neither flag.
inline Category compositionCategory(bool incrementalFp, bool earlyVoteCategory) {
    return incrementalFp || earlyVoteCategory ? Category::AggregatedEarly : Category::General;
}

inline double smoothedShare(double votes, double total, std::size_t candidates) {
    // A genuine observed zero in a tiny count is weak evidence. Half a vote
    // keeps its log odds finite and fades with count size. Integer records and
    // structurally absent candidates are never changed by this calculation.
    return (votes+HalfVote)/(total+HalfVote*double(candidates));
}

inline double observedWeight(double counted, double expected, Category category) {
    if (counted <= 0 || expected <= 0) return 0;
    if (category == Category::AggregatedEarly)
        // Early batches may come from different geographic areas. Their own
        // mix replaces the context more slowly while many voters remain.
        return counted/(counted+EarlyRemainingMultiplier*std::max(0.0,expected-counted)+EarlyEvidenceVotes);
    return std::clamp(counted/expected,0.0,1.0);
}

inline Shares normalize(Shares shares) {
    double sum = 0;
    for (auto const& [candidate,share] : shares) {
        if (!std::isfinite(share) || share < 0)
            throw std::runtime_error("Invalid future-voter primary composition.");
        sum += share;
    }
    if (!std::isfinite(sum) || sum <= 0)
        throw std::runtime_error("No positive future-voter primary composition.");
    if (sum == 1) return shares;
    for (auto& [candidate,share] : shares) share /= sum;
    return shares;
}

// The district fit names the better-known candidates and pools everyone else.
// Restore the actual ballot before interpreting a postal or early batch. Keep
// the less well-known candidates in their existing proportions within the pool.
// If their whole opening share was zero, divide the fitted pool equally among
// those actually on the ballot. An empty group has no candidate to allocate to.
inline Shares ballotContext(Shares const& original, std::map<int,size_t> const& named,
    std::vector<double> const& fitted) {
    Shares context;
    double pool = 0.;
    size_t members = 0;
    for (auto [id,p] : original) if (!named.contains(id)) {
        pool += p;
        ++members;
    }
    double allocated = 0.;
    for (auto [id,p] : original) {
        auto party = named.find(id);
        context[id] = party != named.end() ? fitted.at(party->second)
            : fitted.back() * (pool > 0. ? p/pool : 1./double(members));
        allocated += context[id];
    }
    // If all fitted mass belongs to groups missing from this particular
    // service, only its original ballot provides an identifiable allocation.
    if (allocated == 0.) return original;
    return normalize(std::move(context));
}

inline Shares composition(LivePartialCount::Counts const& counted, Shares const& context,
    double expected, Category category, Shares const& observedOffsets = {}, Shares const& variation = {}) {
    double n = LivePartialCount::total(counted);
    double weight = observedWeight(n,expected,category);
    Shares result;
    bool changed = false;
    double contextTotal = 0;
    // The prepared context carries the current ballot identities. Do not add
    // historical candidates or invented zero-count candidates to that ballot.
    for (auto const& [candidate,prior] : context) {
        if (!std::isfinite(prior) || prior < 0 || prior > 1)
            throw std::runtime_error("Invalid future-voter primary context.");
        contextTotal += prior;
        double const adjustment = variation.contains(candidate) ? variation.at(candidate) : 0;
        // With no observed movement or sampled change, retain the supplied
        // composition exactly. Going through log odds would round every share
        // and would turn a genuine zero into the transformation's small floor.
        // Observed zeros still receive the ordinary half-vote treatment below.
        if (weight == 0 && adjustment == 0) {
            result[candidate] = prior;
            continue;
        }
        double transformed = LivePartialCount::logOdds(prior);
        changed = true;
        if (weight > 0) {
            double observed = smoothedShare(LivePartialCount::value(counted,candidate),n,context.size());
            double shifted = LivePartialCount::logOdds(observed);
            if (observedOffsets.contains(candidate)) shifted += observedOffsets.at(candidate);
            transformed += weight*(shifted-transformed);
        }
        transformed += adjustment;
        result[candidate] = LivePartialCount::inverseLogOdds(transformed);
    }
    // Callers supply a normalised context. A neutral update preserves even its
    // last-bit summation error; normalising it twice would create a difference
    // between the reference projection and the otherwise unchanged live one.
    // Check that contract without silently accepting an empty or invalid account.
    double const roundoff = 8*std::numeric_limits<double>::epsilon()*(context.size()+1);
    if (!std::isfinite(contextTotal) || std::abs(contextTotal-1) > roundoff)
        throw std::runtime_error("Future-voter primary context is not normalised.");
    return changed ? normalize(std::move(result)) : context;
}

inline Shares project(LivePartialCount::Counts const& counted, Shares const& future, double expected) {
    double additions = std::max(0.0,expected-LivePartialCount::total(counted));
    Shares result;
    for (auto const& [candidate,votes] : counted) result[candidate] = votes;
    for (auto const& [candidate,share] : future) result[candidate] += additions*share;
    return result;
}

inline double firstShare(Shares const& primaries, LivePartialCount::Flows const& flows, double offset) {
    double first = 0;
    for (auto const& [candidate,share] : primaries)
        first += share*LivePartialCount::preferenceRate(candidate,flows,offset);
    return first;
}

// Return the first finalist's TCP share (a fraction from zero to one) among
// voters whose FP has not arrived. Non-classic declaration votes use their
// projected FP composition and the seat's preference assumptions, adjusted by any matched
// local FP/TCP evidence. The candidate IDs and flow fractions all refer to the
// same pair: flows give the fraction reaching `first`. A positive variation
// shifts uncertain preference rates towards that finalist on log odds, which
// keeps those rates between zero and one. It cannot move either finalist's
// own primary votes. Primary-share uncertainty is already represented when
// `primaries` is prepared.
//
// Use this same calculation whether the received FP/TCP account is unchanged
// or has been revised. Uncertainty about a revised batch belongs to that batch,
// and must not switch all outstanding voters to a wider whole-TCP-share draw.
inline double nonClassicFirstShare(Shares const& primaries, LivePartialCount::Flows const& flows,
    std::optional<LivePartialCount::Evidence> const& evidence, int first, int second,
    double preferenceLogOddsVariation) {
    double offset = LivePartialCount::evidenceOffset(0,evidence,first,second);
    return firstShare(primaries,flows,offset+preferenceLogOddsVariation);
}

// Primary-movement evidence has a different denominator from count completion.
// A complete ordinary booth normally supplies its full observed size. A tiny
// partial record must never acquire its much larger historical booth's weight.
struct FpEvidence {
    double expected = 0, counted = 0, confidence = 0, relevance = 1;
    std::map<int,double> deviations, specific;
    // Effective observed votes for cross-district pooling only. An explicit
    // zero means no evidence for that candidate, even if other parties have
    // reported. Carry these votes upward without borrowing general confidence
    // or applying the source-share discount again at each level.
    std::map<int,double> poolingVotes;
};
inline double evidenceWeight(FpEvidence const& evidence) {
    return std::min(evidence.expected*evidence.confidence,evidence.counted)*evidence.relevance;
}
inline double independentPoolingWeight(double baselineShare) {
    double share = std::clamp(baselineShare,0.0,1.0);
    double scale = IndependentPoolingHalfWeightShare;
    return share*share/(share*share+scale*scale);
}
inline void prepareIndependentPooling(FpEvidence& evidence, int independent, double baselineShare) {
    evidence.poolingVotes[independent] = evidence.deviations.contains(independent)
        ? evidenceWeight(evidence)*independentPoolingWeight(baselineShare) : 0;
}
inline double candidateEvidenceWeight(FpEvidence const& evidence, int candidate) {
    return evidence.poolingVotes.contains(candidate) ? evidence.poolingVotes.at(candidate) : evidenceWeight(evidence);
}
inline double poolingConfidence(FpEvidence const& evidence, int candidate) {
    return evidence.expected > 0 ? std::clamp(candidateEvidenceWeight(evidence,candidate)/evidence.expected,0.0,1.0) : 0;
}
inline FpEvidence aggregate(std::vector<FpEvidence> const& children, double expected) {
    FpEvidence result; result.expected = expected;
    std::map<int,double> sums,weights;
    double confidenceVotes = 0, denominator = 0;
    for (auto const& child : children) {
        double weight = evidenceWeight(child);
        denominator += child.expected;
        result.counted += child.counted;
        if (!child.deviations.empty()) confidenceVotes += weight;
        for (auto const& [candidate,deviation] : child.deviations) {
            double candidateWeight = candidateEvidenceWeight(child,candidate);
            sums[candidate] += candidateWeight*deviation;
            weights[candidate] += candidateWeight;
        }
        for (auto const& [candidate,votes] : child.poolingVotes) result.poolingVotes[candidate] = 0;
    }
    if (denominator > 0) result.confidence = confidenceVotes/denominator;
    for (auto const& [candidate,sum] : sums)
        if (weights[candidate] > 0) result.deviations[candidate] = double(sum/weights[candidate]);
    for (auto& [candidate,votes] : result.poolingVotes) votes = weights[candidate];
    return result;
}

// Collect the evidence allowed to train the background for an incremental
// service's uncounted voters. Election-day booths supply both movement and
// current candidate counts. Standalone early centres and incremental services
// inform their own categories separately. Their votes remain fully counted.
//
// movementSources retain EVERY account's expected size, so excluding a source
// cannot make the remaining sparse evidence appear to cover the whole district.
// currentVotes instead contains only the eligible observed counts, with raw
// candidate identities retained. These supply the fallback for a candidate
// missing from historical comparisons, using the same source rule as movement.
// Do not use the complete district tally for that fallback: it can contain the
// very partial batch whose remaining voters are being estimated.
struct BackgroundFpSources {
    std::vector<FpEvidence> movementSources;
    LivePartialCount::Counts currentVotes;

    void add(FpEvidence evidence, LivePartialCount::Counts const& current,
        bool excludeFromOrdinary) {
        if (excludeFromOrdinary) {
            evidence.confidence = 0;
            // Candidate-specific pooling weights, if supplied, must not bypass
            // the same exclusion. The ordinary collection usually has none.
            for (auto& [candidate,votes] : evidence.poolingVotes) votes = 0;
        } else {
            for (auto const& [candidate,votes] : current) currentVotes[candidate] += votes;
        }
        movementSources.push_back(std::move(evidence));
    }
};

inline void condition(FpEvidence& evidence, std::vector<FpEvidence const*> const& parents, double weight,
    std::map<int,double> const& candidateWeights = {}) {
    // Match the existing hierarchy: remove the accepted broad movement, then
    // shrink the local residual according to the amount of observed evidence.
    for (auto const& [candidate,deviation] : evidence.deviations) {
        double residual = deviation;
        for (auto parent : parents)
            if (parent->specific.contains(candidate)) residual -= parent->specific.at(candidate);
        double candidateWeight = candidateWeights.contains(candidate) ? candidateWeights.at(candidate) : weight;
        evidence.specific[candidate] = double(residual*candidateWeight);
    }
}
}
