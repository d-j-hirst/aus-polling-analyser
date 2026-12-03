#include "LiveV2.h"

#include "PollingProject.h"
#include "RandomGenerator.h"
#include "SimulationRun.h"

#include <chrono>
#include <cmath>
#include <map>
#include <numeric>

namespace {
bool hasRecheckedPair(LiveInputRecovery::RecordStatuses const& statuses,
    std::string const& seat, LiveV2::Booth const& booth) {
    auto role = booth.voteType != Results2::VoteType::Ordinary ? "declaration" :
        booth.boothType == Results2::Booth::Type::Ppvc ? "ppvc" : "ordinary";
    auto found = statuses.find(seat + "/" + role + "/" + booth.name);
    return found != statuses.end()
        && LiveInputRecovery::explicitlyRecheckedPair(found->second.first,found->second.second);
}
}

void LiveV2::Election::preparePreferenceCorrections(LiveInputRecovery::RecordStatuses const& countStatuses) {
    // Compare the measured pairs behind the current forecast, including an
    // original pair retained through an FP revision. Categories can be
    // compared as soon as a matched batch arrives. All peers are current
    // physical booths in the same district, counting the same finalists.
    auto const started = std::chrono::steady_clock::now();
    using json = nlohmann::json;
    auto prepared = std::make_shared<PreferenceCorrectionPreparation>();
    prepared->seats.resize(seats.size());
    prepared->countedTcp.resize(seats.size());
    json diagnostic = {{"version", "live-preference-rechecking-6"},
        {"size_response_votes", LivePreferenceCorrections::SizeResponseScale},
        {"category_log_odds_scatter", LivePreferenceCorrections::CategoryLogOddsScatter},
        {"aggregate_samples", LivePreferenceCorrections::AggregateSamples},
        {"maximum_explicit_booths_per_seat", LivePreferenceCorrections::ExplicitBooths},
        {"calibration", "Shared Federal 2025 20 May fit: size-aware background rechecks and stronger regression-directed corrections"},
        {"calibration_comparison_sha256", "fec06e0f6327b58936a248069626108c9b9166957c1d6737ce67d9ecc142a15c"},
        {"calibration_model", "size_background_200_t5_landing"},
        {"components", {"unchanged", "routine_recheck", "background_recheck", "regression_directed_correction"}},
        {"seats", json::array()}, {"exclusions", json::object()}};
    auto exclude = [&](char const* reason) {
        auto& count = diagnostic["exclusions"][reason];
        count = count.is_null() ? 1 : count.get<int>() + 1;
    };
    std::size_t comparableBooths = 0;
    for (std::size_t s = 0; s < seats.size(); ++s) {
        auto const& seat = seats[s];
        if (seat.finalResult) {
            prepared->countedTcp[s] = seat.finalResult->tcp;
            exclude("final_district_result");
            continue;
        }
        auto mapParty = [&](int party) { return party == seat.liveIndependentPartyIndex ? run.indPartyIndex : party; };
        // Keep the active TCP's counted constraints, including candidates
        // with zero votes and the guaranteed counts after a primary revision.
        // The separate Labor–Coalition account comes from turnout preparation.
        for (int b : seat.booths) {
            for (auto const& [p,v] : readBooths()[b].tcpLowerBounds()) {
                prepared->countedTcp[s][mapParty(p)] += v;
            }
        }
        bool const parallel = seat.splitCoalitionCandidates;
        if (!parallel && seat.node.tcpVotesCurrent.size() != 2) continue;
        auto& state = prepared->seats[s];
        int const rawA = parallel || seat.node.tcpVotesCurrent.contains(0) ? 0
            : (seat.node.tcpVotesCurrent.begin()->first == 1 ? std::next(seat.node.tcpVotesCurrent.begin())->first
                : seat.node.tcpVotesCurrent.begin()->first);
        int const rawB = parallel ? 1 : (seat.node.tcpVotesCurrent.begin()->first == rawA
            ? std::next(seat.node.tcpVotesCurrent.begin())->first : seat.node.tcpVotesCurrent.begin()->first);
        state.classic = rawA == 0 && (rawB == 1 || rawB == natPartyIndex);
        state.partyA = state.classic ? 0 : mapParty(rawA);
        state.partyB = state.classic ? 1 : mapParty(rawB);
        std::vector<LivePreferenceCorrections::Observation> observations;
        std::vector<LivePreferenceCorrections::Observation> categories;
        std::map<int, double> otherTotals;
        std::map<std::size_t,LivePreferenceCorrections::MatchedCounts> matchedAccounts;
        for (int b : seat.booths) {
            auto const& booth = readBooths()[b];
            auto const& n = booth.node;
            // A detected reallocation between the FP and growing TCP tallies
            // gets its own bounded draw below the turnout handoff. Do not also
            // fit an exceptional preference flow to that same booth account.
            if (booth.directionalRecheck) { exclude("directional_fp_tcp_revision"); continue; }
            bool const category = booth.voteType != Results2::VoteType::Ordinary;
            if (booth.voteType == Results2::VoteType::Invalid) { exclude("different_reporting_service"); continue; }
            if (!category && booth.boothType != Results2::Booth::Type::Normal && booth.boothType != Results2::Booth::Type::Ppvc) {
                exclude("different_reporting_service"); continue;
            }
            // For split seats the common TPP uses each booth's accepted
            // classic count, including one retained through an empty reset.
            // Its correction model must see the same votes before and after
            // that reset as well. The live TCP itself still follows its pair.
            auto const& tcpInput = parallel ? booth.tppCount(natPartyIndex) : n.tcpVotesCurrent;
            int const opponent = parallel && tcpInput.contains(natPartyIndex) ? natPartyIndex : rawB;
            if (tcpInput.size() != 2 || !tcpInput.contains(rawA) || !tcpInput.contains(opponent)) {
                exclude("missing_or_different_pair"); continue;
            }
            // Ordinary complete pairs use their current primaries. A temporary
            // revision uses the original matched primaries for every predictor,
            // including the minor-party mix. Its separately estimated changed
            // votes are not another observed flow or another outlier allowance.
            auto const* retained = parallel && booth.retainedClassic ? &booth.retainedClassic->basis : nullptr;
            auto const* original = retained ? retained : booth.hasTcpRevision() ? &*booth.tcpBasis : nullptr;
            bool const rechecked = retained ? retained->recheckedReconciledPair : hasRecheckedPair(countStatuses,seat.name,booth);
            auto measured = LivePreferenceCorrections::matchedCounts(n.fpVotesCurrent,tcpInput,original,rechecked);
            if (!measured) { exclude("no_matching_preference_account"); continue; }
            auto const& fp = measured->fp;
            auto const& tcp = measured->tcp;
            double const fpA = fp.at(rawA), fpB = fp.at(opponent);
            double const formal = LivePartialCount::total(fp), pool = formal - fpA - fpB;
            if (!(pool > 0)) { exclude("no_other_candidate_preferences"); continue; }
            double const gain = tcp.at(rawA) - fpA;
            if (gain < 0 || gain > pool) { exclude("tcp_contradicts_candidate_fp"); continue; }
            bool const earlyCentre = booth.boothType == Results2::Booth::Type::Ppvc ||
                booth.voteType == Results2::VoteType::Early || booth.voteType == Results2::VoteType::EvcEarly ||
                booth.voteType == Results2::VoteType::PrePoll;
            LivePreferenceCorrections::Observation row{std::size_t(b),formal,fpA,fpB,0,gain,earlyCentre};
            row.recheckedReconciledPair = measured->recheckedReconciledPair;
            row.revisionLimits = measured->limits(rawA,opponent,n.fpVotesCurrent);
            if (category) {
                categories.push_back(row);
            } else {
                observations.push_back(row);
                for (auto const& [p, v] : fp) if (p != rawA && p != opponent) otherTotals[p] += v;
            }
            matchedAccounts.emplace(std::size_t(b),*measured);
        }
        if (observations.empty()) continue;
        auto const largestOther = std::max_element(otherTotals.begin(), otherTotals.end(),
            [](auto const& a, auto const& b) { return a.second < b.second; })->first;
        auto setMinorMix = [&](LivePreferenceCorrections::Observation& observation) {
            auto const& fp = matchedAccounts.at(observation.booth).fp;
            if (fp.contains(largestOther)) observation.otherParty = fp.at(largestOther);
        };
        for (auto& observation : observations) setMinorMix(observation);
        auto mixtures = LivePreferenceCorrections::prepare(observations);
        // Every category uses the same independent physical-booth comparisons.
        // It cannot influence their predictions or corroborate a second category.
        for (auto& category : categories) {
            setMinorMix(category);
            if (auto mixture = LivePreferenceCorrections::prepareCategory(observations,category)) {
                mixtures.push_back(*mixture);
                auto const& batch = matchedAccounts.at(category.booth);
                auto& booth = preparationBooths()[category.booth];
                booth.categoryFlowCheck.emplace(batch.fp,batch.tcp,mixture->broadProbability);
                if (booth.retainedClassic && booth.retainedClassic->preferenceEvidence) {
                    auto& retained = *booth.retainedClassic;
                    retained.preferenceEvidence->reliability = booth.preferenceReliability(retained.basis.fp,retained.basis.tcp);
                }
            }
        }
        auto const seed = RandomGenerator::mixKey(variabilityBaseSeed ^ 0x50726566436f7272ULL, s);
        state.distribution = LivePreferenceCorrections::compress(mixtures, seed);
        comparableBooths += mixtures.size();
        json seatDiagnostic = {{"seat", seat.name}, {"party_a", state.partyA}, {"party_b", state.partyB},
            {"classic_pair", state.classic}, {"mean_revision_votes", state.distribution.expectedRevision},
            {"booths", json::array()}};
        for (auto const& mixture : mixtures) {
            bool const explicitDraw = std::any_of(state.distribution.explicitBooths.begin(), state.distribution.explicitBooths.end(),
                [&](auto const& item) { return item.booth == mixture.booth; });
            seatDiagnostic["booths"].push_back({{"booth", readBooths()[mixture.booth].name},
                {"formal_votes", LivePartialCount::total(matchedAccounts.at(mixture.booth).fp)},
                {"current_fp_votes", readBooths()[mixture.booth].node.totalFpVotesCurrent()},
                {"uses_retained_tcp_basis", matchedAccounts.at(mixture.booth).retainedBasis},
                {"revision_lower_votes", mixture.revisionLower}, {"revision_upper_votes", mixture.revisionUpper},
                {"preference_pool", mixture.pool},
                {"reported_preference_gain_a", mixture.gain}, {"predicted_preference_share", 1 / (1 + std::exp(-mixture.prediction))},
                {"comparison_peers", mixture.peers}, {"size_matched_discrepancy", mixture.discrepancy},
                {"broad_probability", mixture.broadProbability}, {"routine_probability", mixture.routineProbability},
                {"directed_correction_suppressed_rechecked_pair", mixture.directedCorrectionSuppressed},
                {"background_probability", mixture.backgroundProbability},
                {"unchanged_probability", 1 - mixture.broadProbability - mixture.backgroundProbability - mixture.routineProbability},
                {"routine_log_odds_scale", mixture.routineScale}, {"background_log_odds_scale", mixture.backgroundScale},
                {"broad_log_odds_scale", mixture.broadScale},
                {"conditional_fraction_of_gap", mixture.fraction}, {"mean_revision_votes", mixture.expectedRevision},
                {"explicit_mixture_draw", explicitDraw}});
            auto const& booth = readBooths()[mixture.booth];
            if (booth.voteType != Results2::VoteType::Ordinary)
                seatDiagnostic["booths"].back()["vote_category"] = booth.name;
        }
        diagnostic["seats"].push_back(std::move(seatDiagnostic));
    }
    diagnostic["comparable_booths"] = comparableBooths;
    for (auto const& change : directionalCountRevisions)
        diagnostic["directional_count_revisions"].push_back({{"seat",seats.at(change.seat).name},
            {"unit",readBooths().at(change.booth).name},{"first_party",change.first},{"second_party",change.second},
            {"fp_endpoint_votes_to_first",change.votesToFirst}});
    diagnostic["seconds"] = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    logger << "Preference rechecking preparation: " << diagnostic["seconds"] << " seconds\n";
    preferenceCorrectionDiagnostic = std::make_shared<json const>(std::move(diagnostic));
    // No reported comparable booth means an exact no-op, preserving the blind
    // baseline without allocating scenario accounts or consuming random draws.
    if (comparableBooths) preferenceCorrections = std::move(prepared);
}

void LiveV2::Election::applyPreferenceCorrections(int iterationIndex) {
    if (!preferenceCorrections) return;
    // The turnout account holds accepted Labor–Coalition votes, including
    // those retained after a booth switches to a different TCP. Start each
    // draw from those same counts so a recheck of the active pair cannot
    // erase them. The joint 3CP count uses this account to give measured
    // TPP priority over an estimate based on preferences.
    auto adjusted = std::make_shared<LiveTurnout::ScenarioCounts>(turnout->scenarioCounts());
    adjusted->tcp = preferenceCorrections->countedTcp;
    auto const iterationSeed = RandomGenerator::mixKey(variabilityBaseSeed ^ 0x5265636865636b31ULL,
        std::uint64_t(iterationIndex));
    for (std::size_t s = 0; s < seats.size(); ++s) {
        auto const& state = preferenceCorrections->seats[s];
        if (state.distribution.aggregateRevisions.empty()) continue;
        auto& n = seats[s].node;
        auto& counted = state.classic ? adjusted->tpp[s] : adjusted->tcp[s];
        auto& projected = state.classic ? n.tppVotesProjected : n.tcpVotesProjected;
        // A published pair can differ from the pair the simulator can
        // represent. Only transfer votes in a projection of those finalists.
        if (!projected.contains(state.partyA) || !projected.contains(state.partyB)) continue;
        double const revision = LivePreferenceCorrections::draw(state.distribution, RandomGenerator::mixKey(iterationSeed, s));
        if (state.classic) {
            // The turnout TPP account omits zero entries. A recheck may
            // still transfer votes to a finalist whose count was zero.
            counted.try_emplace(state.partyA, 0.0);
            counted.try_emplace(state.partyB, 0.0);
        }
        LivePreferenceCorrections::transfer(counted, projected, state.partyA, state.partyB, revision);
        // Non-classic TCP corrections do not establish an observed classic TPP.
        // Refresh the published pair's shares, but retain the separately inferred
        // TPP and all completion metrics: this transfer adds no ballots.
        if (!state.classic) {
            double total = 0;
            for (auto const& [p, v] : projected) total += v;
            for (auto const& [p, v] : projected)
                n.tcpShares[p] = double(25 * std::log((double(v) + .25) / (total - v + .25)));
        }
    }
    scenarioCountedVotes = std::move(adjusted);
}
