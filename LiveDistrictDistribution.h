#pragma once

#include "ElectionData.h"
#include "LivePartyConversion.h"
#include <iterator>
#include <limits>

// Join the commission's district-wide distribution to the *same district's*
// feed ballot. Names can be printed surname-first on one source. Matching
// requires an unambiguous complete name and the entire FP roster, including
// candidates on zero. Booth-level votes remain available in the feed.
namespace LiveDistrictDistribution {
// The district TPP table answers a separate question in a non-classic seat:
// which major side did each voter rank higher? Check the named candidates
// against the feed ballot and return the keys used for official district TPP
// throughout the importer (1 Labor, 2 Coalition), irrespective of row order.
inline std::map<int, int> reconciledTpp(std::map<int, int> const& votes,
    Results2::Seat::FinalResult const& result, Results2::Election const& election) {
    std::map<int, int> totals;
    for (auto [id, count] : votes) {
        auto party = election.parties.find(election.candidates.at(id).party);
        if (party == election.parties.end() || count < result.fp.at(id))
            throw std::invalid_argument("unknown party or count below first preferences");
        auto const& code = party->second.shortCode;
        if (code == "ALP") totals[1] = count;
        else if (code == "LIB" || code == "LNP" || code == "NAT") totals[2] = count;
    }
    if (votes.size() != 2 || totals.size() != 2 || result.tcp.size() != 2)
        throw std::invalid_argument("expected a Labor-Coalition count and a complete final distribution");
    auto const first = result.tcp.begin();
    auto const second = std::next(first);
    if (std::int64_t(totals.at(1)) + totals.at(2) != std::int64_t(first->second) + second->second ||
        (votes.contains(first->first) && votes.contains(second->first) && votes != result.tcp))
        throw std::invalid_argument("count disagrees with the final distribution");
    return totals;
}

inline Results2::Seat::FinalResult match(nlohmann::json const& facts,
    std::set<int> const& roster, Results2::Election const& election, std::string* tppIssue = nullptr) {
    std::map<std::string, int> identities;
    for (int id : roster) {
        auto key = LivePartyConversion::candidateKey(election.candidates.at(id).name);
        if (key.empty() || !identities.emplace(key, id).second)
            throw std::invalid_argument("ambiguous candidate names in the feed");
    }
    auto candidate = [&](std::string const& name) {
        auto found = identities.find(LivePartyConversion::candidateKey(name));
        if (found == identities.end()) throw std::invalid_argument("no ballot match for " + name);
        return found->second;
    };
    auto counts = [&](nlohmann::json const& values) {
        std::map<int, int> result;
        if (!values.is_object()) throw std::invalid_argument("expected candidate vote totals");
        for (auto const& [name, value] : values.items()) {
            if (!value.is_number_integer() || value < 0 || value > std::numeric_limits<int>::max() ||
                !result.emplace(candidate(name), value.get<int>()).second)
                throw std::invalid_argument("invalid or repeated candidate count for " + name);
        }
        return result;
    };
    Results2::Seat::FinalResult result;
    result.basis = "vec-distribution";
    result.fp = counts(facts.at("fp"));
    auto sum = [](auto const& votes) {
        std::int64_t total = 0;
        for (auto const& [id, count] : votes) total += count;
        return total;
    };
    if (roster.size() < 2 || result.fp.size() != roster.size() || !sum(result.fp))
        throw std::invalid_argument("final first preferences do not cover the feed ballot");
    result.distributionStarted = facts.contains("stages");
    auto previous = result.fp;
    if (result.distributionStarted) {
        if (!facts.at("stages").is_array()) throw std::invalid_argument("expected a list of published stages");
        for (auto const& stage : facts.at("stages")) {
            auto current = counts(stage);
            if (current.size() < 3 || current.size() >= previous.size() || sum(current) != sum(previous))
                throw std::invalid_argument("intermediate stage has an invalid field or formal total");
            for (auto [id,votes] : current) if (!previous.contains(id) || votes < previous.at(id))
                throw std::invalid_argument("published stage contradicts an earlier holding");
            result.stages.push_back(current);
            previous = std::move(current);
        }
    }
    if (facts.contains("next_excluded")) {
        result.nextExcluded = candidate(facts.at("next_excluded").get<std::string>());
        if (previous.size() < 3 || !previous.contains(*result.nextExcluded))
            throw std::invalid_argument("pending exclusion outside the continuing field");
    }
    auto names = facts.at("finalists").get<std::vector<std::string>>();
    if (!names.empty()) {
        if (names.size() != 2 || candidate(names[0]) == candidate(names[1]))
            throw std::invalid_argument("expected two distinct finalists");
        result.finalists = std::array{candidate(names[0]), candidate(names[1])};
        for (int id : *result.finalists) if (!previous.contains(id) || id == result.nextExcluded)
            throw std::invalid_argument("finalist was already excluded");
    }
    result.tcp = counts(facts.at("tcp"));
    if (!result.tcp.empty()) {
        if (!result.finalists || result.tcp.size() != 2 || sum(result.tcp) != sum(result.fp))
            throw std::invalid_argument("final TCP does not account for the district's formal votes");
        for (int id : *result.finalists)
            if (!result.tcp.contains(id) || result.tcp.at(id) < previous.at(id))
                throw std::invalid_argument("final TCP is below a published holding");
        auto [first, second] = *result.finalists;
        if (result.tcp.at(first) != result.tcp.at(second))
            result.winner = result.tcp.at(first) > result.tcp.at(second) ? first : second;
        else if (facts.contains("elected")) {
            int elected = candidate(facts.at("elected").get<std::string>());
            if (!result.tcp.contains(elected)) throw std::invalid_argument("elected candidate outside the final pair");
            result.winner = elected;
        }
    }
    if (facts.contains("tpp")) {
        try {
            result.tpp = reconciledTpp(counts(facts.at("tpp")), result, election);
        } catch (std::invalid_argument const& error) {
            // A problem confined to the optional table must leave the winner,
            // final TCP and published exclusion history available.
            if (tppIssue) *tppIssue = error.what();
        }
    }
    return result;
}

// Replay cutoffs use the same election clock as separately reported 3CP
// samples. A later correction (or withdrawal) can affect only later forecasts.
inline std::vector<std::string> apply(Results2::Election& election, nlohmann::json const& document,
    std::string const& term, std::string const& cutoff, std::string const& clock) {
    if (document.at("schema") != 1 || document.at("election") != term || !document.at("districts").is_object())
        throw std::invalid_argument("unrecognised district distribution input for " + term);
    std::map<std::string, int> districts;
    for (auto& [id, seat] : election.seats) {
        districts.emplace(seat.name, id);
        // Replaying an earlier capture or a withdrawal must also work if the
        // caller reuses the feed object. Native commission results are separate.
        if (seat.finalResult && seat.finalResult->basis == "vec-distribution") seat.finalResult.reset();
        seat.distributionInProgress.reset();
    }
    std::vector<std::string> issues;
    for (auto const& [name, history] : document.at("districts").items()) {
        try {
            nlohmann::json const* latest = nullptr;
            for (auto const& revision : history)
                if (PreferenceModel::publishedBy(revision.at("available_at").get<std::string>(), cutoff, clock))
                    latest = &revision.at("result");
            if (!latest || latest->is_null()) continue;
            if (!districts.contains(name)) throw std::invalid_argument("district missing from the feed");
            int id = districts.at(name);
            auto& seat = election.seats.at(id);
            std::string tppIssue;
            auto result = match(*latest, election.liveCandidateRosters.at(id), election, &tppIssue);
            if (!tppIssue.empty()) issues.push_back(name + ": separate TPP ignored: " + tppIssue);
            if (result.tcp.empty()) seat.distributionInProgress = std::move(result);
            else seat.finalResult = std::move(result);
        } catch (std::exception const& error) {
            issues.push_back(name + ": " + error.what());
        }
    }
    return issues;
}
}
