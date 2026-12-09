#pragma once

// Continue a compulsory-preferential district distribution from the holdings the
// commission has published. Candidate positions in this one roster identify
// people throughout. A party or reporting category can represent several people.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace PublishedPiles {
struct Candidate {
    int id;     // Commission candidate ID from the district ballot.
    int source; // Original preference source, possibly grouped Others.
    int feed;   // Identity used in the live indicative TCP account.
    int report; // Unique seat-level key for this person's pairings and wins.
    int party;  // Party or emerging category for aggregate seat totals.
    int votes;  // Official first-preference ballots.
    std::string name;
    std::string ballotParty{}; // Commission abbreviation, including parties grouped in forecast FP.
};
struct District {
    std::vector<Candidate> candidates;
    // Negative means excluded. An actual zero still denotes a continuing person.
    std::vector<std::vector<int>> stages;
    std::optional<std::array<int, 2>> finalists;
    std::optional<int> nextExcluded;
    std::optional<int> namedDonorFeed;
    std::map<int,double> finalistFpPercent; // Seat FP by person once the official pair is known.
    bool distributionStarted = false;
};
struct Target {
    int first, second; // positions on this roster
    double share, sd;  // projected first candidate's fraction of formal votes, and uncertainty
};
struct Result {
    std::array<int, 2> candidates; // roster positions, even if both have the same affiliation
    double firstShare;
};

// Keep the expected split of an excluded candidate's papers separately from
// each survivor's share of the whole district. A later published round can be
// compared only with draws having this same donor and surviving candidates.
struct RoundProjection {
    std::vector<int> people; // Commission IDs: donor, then surviving recipients.
    std::vector<double> transferPercent, districtPercent;
};
struct RoundAverage {
    int draws = 0;
    std::vector<double> transferSum, districtSum;
    void add(RoundProjection const& row) {
        if (!draws) {
            transferSum.resize(row.transferPercent.size());
            districtSum.resize(row.districtPercent.size());
        }
        ++draws;
        for (size_t i=0; i<transferSum.size(); ++i) {
            transferSum[i] += row.transferPercent[i];
            districtSum[i] += row.districtPercent[i];
        }
    }
};

// A seat report usually identifies a finalist by their party slot. Reserve
// that slot for its configured candidate, then the largest opening FP if
// everyone sharing it was grouped. Each additional person gets a key derived
// from their commission ID, outside the existing special-party IDs. Later
// exclusions or an announced pairing never swap these identities.
inline void identifyFinalists(std::vector<Candidate>& roster) {
    std::map<int, Candidate const*> primary;
    auto priority = [](Candidate const& c) {
        return std::tuple{c.source == c.party, c.votes, -std::int64_t(c.id)};
    };
    for (auto const& c : roster) {
        auto& first = primary[c.party];
        if (!first || priority(c) > priority(*first)) first = &c;
    }
    for (auto& c : roster) {
        c.report = c.party;
        if (primary.at(c.party) == &c) continue;
        if (c.id < 0 || c.id > std::numeric_limits<int>::max() - 100001)
            throw std::runtime_error("Cannot represent commission candidate ID for " + c.name);
        c.report = -100001 - c.id;
    }
}

using Field = std::vector<char>;
using Order = std::vector<int>;
struct Paper {
    Order order;
    double votes;
    int highest(Field const& field) const {
        return *std::find_if(order.begin(), order.end(), [&](int id) { return field[id]; });
    }
    void promote(int to, int before) {
        auto end = std::find(order.begin(), order.end(), to);
        auto start = std::find(order.begin(), end, before);
        if (start == end) throw std::logic_error("Published transfer would reverse an earlier choice.");
        std::rotate(start, end, end + 1);
    }
};
using Papers = std::vector<Paper>;
using Engine = std::mt19937_64;

inline std::vector<double> tally(Papers const& papers, Field const& field) {
    std::vector<double> totals(field.size());
    for (auto const& paper : papers) totals[paper.highest(field)] += paper.votes;
    return totals;
}

// Split a group of identically ranked papers when only part of it needs
// correcting. Keep all preferences other than the single promoted choice.
inline void redirect(Papers& papers, size_t index, double votes, int to, int before) {
    if (papers[index].votes == votes) {
        papers[index].promote(to, before);
        return;
    }
    auto corrected = papers[index];
    corrected.votes = votes;
    corrected.promote(to, before);
    papers[index].votes -= votes;
    papers.push_back(std::move(corrected));
}

// A detailed page usually removes one candidate at a time. An overview can
// skip several exclusions. In both cases only ballots held by disappearing
// candidates can move. Who owned each of those ballots originally stays known.
inline void confirm(Papers& papers, Field& field, std::vector<int> const& published, Engine& rng) {
    Field remaining(field.size());
    for (size_t i = 0; i < field.size(); ++i) remaining[i] = published[i] >= 0;
    auto excess = tally(papers, remaining);
    std::vector<int> deficits;
    for (size_t i = 0; i < field.size(); ++i)
        if (remaining[i]) {
            excess[i] -= published[i];
            if (excess[i] < -1e-8) deficits.push_back(int(i));
        }
    std::vector<size_t> moving;
    for (size_t i = 0; i < papers.size(); ++i)
        if (!remaining[papers[i].highest(field)]) moving.push_back(i);
    std::shuffle(moving.begin(), moving.end(), rng);
    std::shuffle(deficits.begin(), deficits.end(), rng);
    for (size_t i : moving) {
        int old = papers[i].highest(remaining);
        while (!deficits.empty() && excess[old] > 1e-8) {
            int to = deficits.back();
            double votes = std::min({papers[i].votes, excess[old], -excess[to]});
            bool whole = votes == papers[i].votes;
            redirect(papers, i, votes, to, old);
            excess[old] -= votes;
            excess[to] += votes;
            if (excess[to] >= -1e-8) deficits.pop_back();
            if (whole) break;
        }
    }
    if (!deficits.empty()) throw std::logic_error("Could not reproduce published candidate holdings.");
    field = std::move(remaining);
}

// Use the projected TCP for the locally counted pair once, after installing
// all known holdings. Its two current piles cannot move to the other finalist.
// Among the remaining ballots an odds penalty resists near-unanimous transfers.
// The 18 pp scale at an even split is the assumption tested in the Victorian
// round-by-round trial. A more precise local count carries more influence.
inline void guide(Papers& papers, Field const& field, Target const& target, double formal, Engine& rng) {
    int a = target.first, b = target.second;
    if (!field[a] || !field[b]) return;
    auto held = tally(papers, field);
    double free = formal - held[a] - held[b];
    if (free < 1e-7) return;
    Field pair(field.size());
    pair[a] = pair[b] = true;
    double current = tally(papers, pair)[a];
    double prior = std::clamp((current - held[a]) / free, 1e-6, 1. - 1e-6);
    double odds = std::log(prior / (1. - prior)), fraction = free / formal;
    double penalty = std::pow(std::max(.0005, target.sd) / (.18 * 2.), 2);
    double low = 0., high = 1.;
    for (int step = 0; step < 48; ++step) {
        double q = (low + high) * .5;
        double error = held[a] / formal + fraction * q - target.share;
        if (std::log(q / (1. - q)) - odds + fraction * error / penalty > 0.)
            high = q;
        else
            low = q;
    }
    double change = held[a] + free * (low + high) * .5 - current;
    int to = change > 0 ? a : b, from = change > 0 ? b : a;
    std::vector<size_t> available;
    for (size_t i = 0; i < papers.size(); ++i)
        if (!pair[papers[i].highest(field)] && papers[i].highest(pair) == from) available.push_back(i);
    std::shuffle(available.begin(), available.end(), rng);
    double left = std::abs(change);
    for (size_t i : available) {
        if (left < 1e-8) break;
        double votes = std::min(left, papers[i].votes);
        redirect(papers, i, votes, to, from);
        left -= votes;
    }
    if (left > 1e-6) throw std::logic_error("The counted TCP requires more transferable votes than remain.");
}

template <class SampleOrder>
Result count(District const& district, std::optional<Target> target, Engine& rng, SampleOrder sample,
    std::vector<RoundProjection>* projections = nullptr) {
    auto const& candidates = district.candidates;
    double formal = 0.;
    for (auto const& c : candidates) formal += c.votes;
    if (candidates.size()==2) return {{0,1},candidates[0].votes/formal};
    Papers papers;
    papers.reserve(96*candidates.size()+1600);
    // Each group represents many papers with one complete preference order.
    // Retain the trial's resolution for small donors as well as large ones.
    for (size_t i = 0; i < candidates.size(); ++i)
        if (candidates[i].votes > 0) {
            int groups = 96 + int(1600. * candidates[i].votes / formal);
            for (int j = 0; j < groups; ++j)
                papers.push_back({sample(int(i), rng), double(candidates[i].votes) / groups});
        }
    Field field(candidates.size(), true);
    std::vector<double> piles;
    for (auto const& stage : district.stages) confirm(papers, field, stage, rng);
    if (target) guide(papers, field, *target, formal, rng);
    // Compare the official integers for the first unobserved exclusion. Sums
    // of fractional groups can differ by roundoff even in a genuine tied pile.
    for (size_t i = 0; i < candidates.size(); ++i)
        piles.push_back(district.stages.empty() ? candidates[i].votes : district.stages.back()[i]);
    auto pending = district.nextExcluded;
    while (std::count(field.begin(), field.end(), char{1}) > 2) {
        std::vector<int> lowest;
        for (int i = 0; i < int(field.size()); ++i)
            if (field[i]) {
                if (district.finalists && (i == (*district.finalists)[0] || i == (*district.finalists)[1]))
                    continue;
                if (lowest.empty() || piles[i] < piles[lowest.front()] - 1e-8)
                    lowest = {i};
                else if (std::abs(piles[i] - piles[lowest.front()]) < 1e-8)
                    lowest.push_back(i);
            }
        int out = pending ? *pending : lowest[std::uniform_int_distribution<size_t>(0, lowest.size() - 1)(rng)];
        pending.reset();
        field[out] = false;
        auto next = tally(papers, field);
        if (projections && piles[out] > 1e-8) {
            RoundProjection row;
            row.people.push_back(candidates[out].id);
            for (size_t i=0; i<field.size(); ++i) if (field[i]) {
                row.people.push_back(candidates[i].id);
                row.transferPercent.push_back(100.*(next[i]-piles[i])/piles[out]);
                row.districtPercent.push_back(100.*next[i]/formal);
            }
            projections->push_back(std::move(row));
        }
        piles = std::move(next);
    }
    int first = int(std::find(field.begin(), field.end(), char{1}) - field.begin());
    int second = int(std::find(field.begin() + first + 1, field.end(), char{1}) - field.begin());
    return {{first, second}, std::clamp(piles[first] / formal, 0., 1.)};
}
} // namespace PublishedPiles
