#pragma once

// A fourth-place candidate's transfer tells us how voters rank three parties
// while all three are still standing. Learn this extra information after the
// ordinary two-party estimates have been fitted. Each forecast uses one
// official account per district, selected at its own evidence cutoff.
#include "LiveExclusionTransfers.h"
#include "PreferenceModel.h"

namespace ExclusionTransfers {
struct ThreeWayObservation {
    Split lower{}, upper{};
    double weight = 0.;
};
using ThreeWayGroups = std::map<ThreeWayField, std::map<int, ThreeWayObservation>>;

// Follow continuous, vote-conserving exclusions by candidate identity.
// Unidentified or grouped candidates can contribute inherited papers, but
// do not represent a single transferable electorate-wide preference pattern.
inline void collectFourthPlace(int seat, District const& district, ThreeWayGroups& groups,
                              PreferenceModel::SharedThreeWay const& shared) {
    if (district.stages.empty() || district.contributedSharedCount) return;
    std::vector<int> before;
    for (auto const& candidate : district.candidates) before.push_back(candidate.votes);
    for (auto const& after : district.stages) {
        if (before == after) continue;
        if (after.size() != before.size()) return;
        std::optional<size_t> excluded;
        std::vector<size_t> survivors;
        int distributed = 0;
        for (size_t i = 0; i < after.size(); ++i) {
            if (after[i] >= 0) {
                if (before[i] < 0 || before[i] > after[i]) return;
                survivors.push_back(i);
                distributed += after[i] - before[i];
            } else if (before[i] >= 0) {
                if (excluded) return; // A jump over rounds cannot identify this transfer.
                excluded = i;
            }
        }
        if (!excluded || distributed != before[*excluded]) return;
        if (survivors.size() < 3) return;
        if (survivors.size() == 3) {
            auto const& donor = district.candidates[*excluded];
            if (!donor.target || donor.votes <= 0 || distributed < donor.votes) return;
            std::map<int,int> transfers;
            for (size_t i : survivors) {
                auto const& candidate = district.candidates[i];
                if (!candidate.target || candidate.source == donor.source ||
                    !transfers.emplace(candidate.source, after[i] - before[i]).second) return;
            }
            Trio field{};
            size_t slot = 0;
            for (auto const& [party, votes] : transfers) field[slot++] = party;
            // Existing pooled counts name the two major parties first.
            // Use that order to apply their adjustment to the benchmark.
            for (auto const& [trio, movement] : shared)
                if (std::is_permutation(trio.begin(), trio.end(), field.begin())) { field = trio; break; }
            ThreeWayObservation row;
            int const inherited = distributed - donor.votes;
            for (size_t j = 0; j < field.size(); ++j) {
                int const to = transfers.at(field[j]);
                row.lower[j] = double(std::max(0, to - inherited)) / donor.votes;
                row.upper[j] = double(std::min(donor.votes, to)) / donor.votes;
            }
            row.weight = donor.votes / (1000. + donor.votes);
            groups[{donor.source, field}].emplace(seat, row);
            return;
        }
        before = after;
    }
}

// Match recurring fields only. A single district cannot show whether its
// three-way pattern is shared elsewhere. Two is the minimum used in the
// trial. Directly shared partial 3CP observations already enter the model
// separately and their districts supply no second observation here.
inline ThreeWayGroups recurringThreeWayTransfers(std::map<int,District> const& districts,
                                           PreferenceModel::SharedThreeWay const& shared) {
    ThreeWayGroups groups;
    for (auto const& [seat, district] : districts) collectFourthPlace(seat, district, groups, shared);
    std::erase_if(groups, [](auto const& group){ return group.second.size() < 2; });
    return groups;
}

inline Split tiltedSplit(Split const& first, Split const& shift) {
    Split result{};
    for (size_t i = 0; i < 3; ++i) result[i] = first[i] * std::exp(shift[i]);
    double const total = std::accumulate(result.begin(), result.end(), 0.);
    if (total > 0.) for (auto& value : result) value /= total;
    return result;
}

struct ThreeWayFitRow {
    ThreeWayObservation observation;
    Split baseline;
    double classic;
};

// Apply the already shared three-way count to the same eligible papers as
// the seat count. For each major a ballot can move ahead of the third party
// only if it already ranks that major above its major-party opponent.
inline Split withSharedCount(Split first, double classic, PreferenceModel::ThreeWayMovement const* shared) {
    if (!shared) return first;
    for (size_t m = 0; m < 2; ++m) {
        double aboveRival = m == 0 ? classic : 1. - classic;
        first[m] = first[m] * (1. - shared->towardsThird[m]) +
            std::max(0., aboveRival - first[m]) * shared->towardsMajor[m];
    }
    // In the fit a trial split may be more extreme than the head-to-head
    // rankings permit. Keep it a valid probability distribution while
    // evaluating it. The actual ballot exchanges enforce the stricter limits.
    double const majors = first[0] + first[1];
    first[2] = std::max(0., 1. - majors);
    if (majors > 1.) { first[0] /= majors; first[1] /= majors; }
    return first;
}

// Allocate the unknown inherited papers in whichever way requires the
// smallest change to the proposed original-voter split. Free destinations
// retain their relative proportions and all three shares must sum to one.
inline Split nearestAllowed(Split const& proposal, ThreeWayObservation const& bounds) {
    double low = 0., high = 1.;
    for (size_t i = 0; i < 3; ++i)
        high = std::max(high, bounds.upper[i] / std::max(1e-12, proposal[i]));
    Split result{};
    for (int step = 0; step < 52; ++step) {
        double const scale = std::midpoint(low, high);
        for (size_t i = 0; i < 3; ++i)
            result[i] = std::clamp(scale * std::max(1e-12, proposal[i]), bounds.lower[i], bounds.upper[i]);
        if (std::accumulate(result.begin(), result.end(), 0.) < 1.) low = scale;
        else high = scale;
    }
    return result;
}

inline double splitDistance(Split const& measured, Split const& predicted) {
    double loss = 0.;
    for (size_t i = 0; i < 3; ++i)
        if (measured[i] > 0.) loss += measured[i] * std::log(measured[i] / std::max(predicted[i], 1e-12));
    return loss;
}

// Fit two relative odds multipliers (the third serves as reference). The
// observed intervals contribute only where the proposed split is outside
// them. The trial gave two districts' weight to retaining the existing
// estimate, and half a district's evidence to 1,000 original first votes.
inline Split fitThreeWay(std::vector<ThreeWayFitRow> const& rows, PreferenceModel::ThreeWayMovement const* shared) {
    if (rows.empty()) return {};
    auto loss = [&](Split const& shift) {
        double sum = 0.;
        for (auto const& row : rows) {
            auto predicted = withSharedCount(tiltedSplit(row.baseline, shift), row.classic, shared);
            auto prior = withSharedCount(row.baseline, row.classic, shared);
            sum += row.observation.weight * splitDistance(nearestAllowed(predicted, row.observation), predicted)
                + (2. / rows.size()) * splitDistance(prior, predicted);
        }
        return sum;
    };
    Split best{};
    double minimum = loss(best);
    // Search both independent directions and their diagonal, halving the
    // search step when none improves the fit. The trial bounded each change
    // to four log-odds units to keep very sparse counts finite.
    for (double step = 1.; step > 1e-5;) {
        Split next = best;
        for (int a = -1; a <= 1; ++a) for (int b = -1; b <= 1; ++b) {
            if (!a && !b) continue;
            Split candidate{std::clamp(best[0]+step*a,-4.,4.), std::clamp(best[1]+step*b,-4.,4.), 0.};
            double value = loss(candidate);
            if (value < minimum - 1e-13) { minimum = value; next = candidate; }
        }
        if (next == best) step *= .5;
        best = next;
    }
    return best;
}

// Each district with the four relevant parties can receive this estimate.
// A completed district's own transfer is omitted from its new three-way
// fit. Its final count remains authoritative. Recomputing from the selected
// versions also removes any evidence withdrawn in a later correction.
inline void learnThreeWay(Estimate& fit, ThreeWayGroups const& groups,
                          ThreeWayReferences const& samples, PreferenceModel::SharedThreeWay const& shared) {
    for (auto const& [field, observations] : groups) {
        std::map<int, ThreeWayFitRow> rows;
        for (auto const& [seat, obs] : observations) {
            auto district = samples.find(seat);
            if (district == samples.end() || !district->second.contains(field)) continue;
            auto ref = district->second.at(field);
            if (!ref.draws) continue;
            for (auto& value : ref.first) value /= ref.draws;
            rows.emplace(seat, ThreeWayFitRow{obs, ref.first, ref.firstOverSecond / ref.draws});
        }
        if (rows.size() < 2) continue;
        auto movement = shared.find(field.second);
        auto const* adjustment = movement == shared.end() ? nullptr : &movement->second;
        auto excluding = [&](int omitted) {
            std::vector<ThreeWayFitRow> peers;
            for (auto const& [seat, row] : rows) if (seat != omitted) peers.push_back(row);
            return fitThreeWay(peers, adjustment);
        };
        Split common = excluding(-1);
        bool applied = false;
        for (auto const& [seat, fields] : samples) {
            if (!fields.contains(field) || !fields.at(field).draws) continue;
            auto shift = rows.contains(seat) ? excluding(seat) : common;
            if (std::ranges::all_of(shift, [](double value){ return std::abs(value) < 1e-5; })) continue;
            fit.threeWay[seat][field.first].push_back({field.second, shift});
            applied = true;
        }
        if (applied) ++fit.threeWayGroups;
    }
}
} // namespace ExclusionTransfers
