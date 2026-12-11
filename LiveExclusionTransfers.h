#pragma once

// Extract evidence about the original voters behind mixed exclusion piles,
// then share it across districts. This is a fresh fit to the official account
// selected for each seat at this snapshot. No state carries over from the
// previous fit, so receiving the same table twice cannot increase its weight.
#include "ExclusionTransfers.h"
#include <numeric>
#include <queue>
#include <string>
#include <tuple>

namespace ExclusionTransfers {
struct Candidate {
    int id, source, votes;
    std::string affiliation; // Independents have candidate-specific identities.
    bool target;             // A separately forecast party, identifiable across districts.
};
struct District {
    std::vector<Candidate> candidates;
    // One complete distribution, in candidate order; negative means excluded.
    std::vector<std::vector<int>> stages;
    std::map<Pair, std::map<int, double>> reference;
    int coalition = 1;
    bool contributedSharedCount = false;
};
// Among this candidate's original FP ballots, the smallest and largest
// possible fractions preferring the first member of the pair over the second.
struct Bound {
    int candidate;
    Pair pair;
    double lower, upper;
};
using Graph = std::vector<std::vector<int>>;

// Count the greatest number of this donor's original papers that could avoid
// the named finalist. Edges have exactly the capacity observed in the count.
// Other surviving candidates can retain any papers still held there. Reverse
// edges in the working graph let a later path change an earlier assignment.
inline int canAvoid(Graph graph, size_t origin, size_t finalist, std::vector<int> const& piles, int original) {
    size_t const sink = piles.size();
    for (size_t i = 0; i < sink; ++i)
        if (i != finalist && piles[i] >= 0) graph[i][sink] = original;
    int assigned = 0;
    while (assigned < original) {
        std::vector<size_t> parent(graph.size(), graph.size());
        std::queue<size_t> pending;
        pending.push(origin);
        parent[origin] = origin;
        while (!pending.empty() && parent[sink] == graph.size()) {
            size_t from = pending.front();
            pending.pop();
            for (size_t to = 0; to < graph.size(); ++to)
                if (graph[from][to] > 0 && parent[to] == graph.size()) {
                    parent[to] = from;
                    pending.push(to);
                }
        }
        if (parent[sink] == graph.size()) break;
        int amount = original - assigned;
        for (size_t v = sink; v != origin; v = parent[v])
            amount = std::min(amount, graph[parent[v]][v]);
        for (size_t v = sink; v != origin; v = parent[v]) {
            graph[parent[v]][v] -= amount;
            graph[v][parent[v]] += amount;
        }
        assigned += amount;
    }
    return assigned;
}

// Stop using a pair when either recipient leaves. A jump to an official TCP
// without its intervening rounds cannot identify which donor supplied it.
// Incomplete or non-conserving accounts never manufacture transfer evidence.
inline std::vector<Bound> bounds(District const& district) {
    auto const& ballot = district.candidates;
    std::vector<int> opening;
    for (auto const& c : ballot)
        opening.push_back(c.votes);
    size_t const n = opening.size();
    std::vector<Bound> result;
    for (size_t a = 0; a < n; ++a)
        for (size_t b = 0; b < n; ++b) {
            if (!ballot[a].target || !ballot[b].target || ballot[a].source >= ballot[b].source) continue;
            Graph edges(n + 1, std::vector<int>(n + 1));
            auto piles = opening;
            for (auto const& after : district.stages) {
                if (after == piles) continue;
                if (after.size() != n || after[a] < 0 || after[b] < 0) break;
                size_t gone = n;
                int moved = 0;
                bool valid = true;
                for (size_t i = 0; i < n; ++i) {
                    if (piles[i] >= 0 && after[i] < 0) {
                        if (gone != n) valid = false;
                        gone = i;
                    } else if (after[i] != piles[i]) {
                        if (piles[i] < 0 || after[i] < piles[i]) valid = false;
                        moved += after[i] - piles[i];
                    }
                }
                if (!valid || gone == n || moved != piles[gone]) break;
                for (size_t i = 0; i < n; ++i)
                    if (after[i] >= 0) edges[gone][i] = after[i] - piles[i];
                piles = after;
            }
            for (size_t i = 0; i < n; ++i)
                if (piles[i] < 0 && opening[i] > 0) {
                    int low = opening[i] - canAvoid(edges, i, a, piles, opening[i]);
                    int high = canAvoid(edges, i, b, piles, opening[i]);
                    if (low > 0 || high < opening[i])
                        result.push_back({ballot[i].id,
                                          {ballot[a].source, ballot[b].source},
                                          double(low) / opening[i],
                                          double(high) / opening[i]});
                }
        }
    return result;
}

inline double boundedLogOdds(double rate, double edge) {
    rate = std::clamp(rate, edge, 1. - edge);
    return std::log(rate / (1. - rate));
}
struct Observation {
    double base, weight, low, high;
};

// Find the common change in the odds that best fits the measured intervals.
// If a district is already compatible it exerts no pull until the change
// takes it outside its bounds. Working on the log-odds scale makes the same
// change smaller in percentage points for a flow already close to 0 or 100%.
// As in the private trial, 1,000 original papers carry half a district's
// weight and two district-equivalents favour retaining the starting estimate.
inline double fit(std::vector<Observation> const& observations) {
    double lower = -5., upper = 5.; // Finite search range for the common log-odds change.
    for (int step = 0; step < 48; ++step) {
        double const shift = std::midpoint(lower, upper);
        double slope = 2. * shift;
        for (auto const& obs : observations) {
            double const proposal = obs.base + shift;
            slope += obs.weight * (proposal - std::clamp(proposal, obs.low, obs.high));
        }
        if (slope > 0.)
            upper = shift;
        else
            lower = shift;
    }
    return std::midpoint(lower, upper);
}

// Unmeasured districts borrow the common change for this affiliation. In a
// measured district its own interval takes precedence. Combine named minors
// back into the actual ranking source in proportion to their FP ballots.
// The small endpoint offsets only make finite odds for unanimous counts.
inline Estimate estimate(std::map<int, District> const& districts) {
    using Group = std::pair<std::string, Pair>;
    std::map<Group, std::vector<Observation>> observations;
    std::map<std::tuple<int, int, Pair>, Observation> local;
    Estimate result;
    for (auto const& [s, d] : districts) {
        result.coalitionOpponent[s] = d.coalition;
        bool informative = false;
        for (auto const& bound : bounds(d)) {
            auto found = d.reference.find(bound.pair);
            if (found == d.reference.end()) continue;
            auto c = std::find_if(d.candidates.begin(), d.candidates.end(),
                                  [&](Candidate const& x) { return x.id == bound.candidate; });
            if (!found->second.contains(c->source)) continue;
            Observation obs{boundedLogOdds(found->second.at(c->source), .005), c->votes / (c->votes + 1000.),
                            boundedLogOdds(bound.lower, .001), boundedLogOdds(bound.upper, .001)};
            observations[{c->affiliation, bound.pair}].push_back(obs);
            local[{s, c->id, bound.pair}] = obs;
            informative = true;
        }
        if (informative) ++result.districts;
    }
    std::map<Group, double> common;
    for (auto const& [key, rows] : observations)
        common[key] = fit(rows);
    for (auto const& [s, d] : districts) {
        std::map<int, int> candidateCount;
        for (auto const& candidate : d.candidates)
            ++candidateCount[candidate.source];
        for (auto const& [pair, rates] : d.reference) {
            struct Mixture {
                double votes = 0, before = 0, after = 0;
            };
            std::map<int, Mixture> sources;
            for (auto const& c : d.candidates) {
                if (c.source == pair[0] || c.source == pair[1] || !rates.contains(c.source)) continue;
                // With one candidate in a source, its affiliation is already
                // known before local counting starts. With several in Others,
                // use their counted mix; an unreported mix supplies no weights.
                double const weight = candidateCount.at(c.source) == 1 ? 1. : c.votes;
                if (weight <= 0.) continue;
                double const base = std::clamp(rates.at(c.source), .005, .995);
                double shift = 0.;
                if (auto peer = common.find({c.affiliation, pair}); peer != common.end()) shift = peer->second;
                if (auto row = local.find({s, c.id, pair}); row != local.end()) {
                    auto const& v = row->second;
                    // The same district entered the common fit once. Its bounds
                    // restrict that estimate to what its own transfers allow.
                    // A wide interval can still accept the change seen elsewhere.
                    shift = std::clamp(v.base + shift, v.low, v.high) - v.base;
                }
                auto& mix = sources[c.source];
                mix.votes += weight;
                mix.before += weight * base;
                mix.after += weight * Estimate::move(base, shift);
            }
            for (auto const& [donor, mix] : sources) {
                double shift =
                    boundedLogOdds(mix.after / mix.votes, .001) - boundedLogOdds(mix.before / mix.votes, .001);
                if (std::abs(shift) > 1e-5) result.changes[s][donor].push_back({pair, shift});
            }
        }
    }
    return result;
}
} // namespace ExclusionTransfers
