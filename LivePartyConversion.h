#pragma once

#include "LivePartialCount.h"
#include "LiveTppIntegration.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cctype>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// District-level candidate preference destinations inform FP-to-TPP conversion.
// These are historical priors, not current counted TPP or a final-pair forecast.
namespace LivePartyConversion {
constexpr double GreensStrengthSlope = .45;
constexpr double GreensHistoryRetention = .5;
constexpr double StrengthPriorVotes = 5000;

inline double logit(double p) {
    p = std::clamp(p, 1e-6, 1-1e-6);
    return std::log(p/(1-p));
}
inline double logistic(double z) { return 1/(1+std::exp(-z)); }

// Require the complete normalised name, never surname-only or fuzzy matches.
// Sorting accommodates the commission's surname-first display convention.
inline std::string candidateKey(std::string name) {
    for (char& c : name) c = std::isalnum(static_cast<unsigned char>(c))
        ? char(std::tolower(static_cast<unsigned char>(c))) : ' ';
    std::istringstream input(name);
    std::vector<std::string> tokens;
    for (std::string token; input >> token;) tokens.push_back(token);
    std::sort(tokens.begin(), tokens.end());
    std::string result;
    for (auto const& token : tokens) result += (result.empty() ? "" : " ") + token;
    return result;
}

struct Record {
    std::string seat, party, candidate;
    double fp = 0, formal = 0, alp = 0;
    bool classic = false;
    // Normally retain the district residual at the usual global retention.
    // An exceptional campaign can make it unsuitable for the NEXT election.
    // This weight changes forward reuse only, never the historical counts,
    // measured flow or reconstruction of the previous booth/reference account.
    double forwardResidualWeight = 1;
    double strength() const { return logit(fp/formal); }
    double flow() const { return logit((alp+.5)/(fp+1)); }
};

struct History {
    std::vector<Record> records;
    double greensLevel = 0, greensStrength = 0;
    bool hasGreens = false;

    Record const* find(std::string const& seat, std::string const& party,
        std::string const& candidate = {}) const {
        Record const* match = nullptr;
        for (auto const& row : records) {
            if (row.seat != seat || row.party != party ||
                (party == "IND" && row.candidate != candidate)) continue;
            if (match) return nullptr; // Ambiguous identity is not usable history.
            match = &row;
        }
        return match;
    }

    double greensResidual(Record const& row) const {
        return row.flow()-greensLevel-GreensStrengthSlope*(row.strength()-greensStrength);
    }

    double forwardGreensResidual(Record const& row) const {
        return row.forwardResidualWeight*greensResidual(row);
    }
};

inline void centreHistory(History& history) {
    // One classic district is one observation of the national level. Individual
    // voters do not provide independent examples of district behaviour.
    double count = 0;
    for (auto const& row : history.records) if (row.party == "GRN" && row.classic) {
        history.greensLevel += row.flow();
        history.greensStrength += row.strength();
        ++count;
    }
    history.hasGreens = count > 0;
    if (count > 0) {
        history.greensLevel /= count;
        history.greensStrength /= count;
    }
}

inline History readHistory(std::istream& input, std::string const& previousTerm,
    std::string const& currentTerm) {
    History history;
    // History must be the configured comparison election in the same electoral
    // system, strictly earlier than the current election. Never pick the newest
    // table on disk: it may contain the final result of this replay itself.
    if (previousTerm.size() < 5 || currentTerm.size() < 5 ||
        previousTerm.substr(4) != currentTerm.substr(4) ||
        previousTerm.substr(0,4) >= currentTerm.substr(0,4)) return history;
    std::string line;
    std::getline(input, line);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::string const originalHeader = "term,seat,party,candidate_key,fp,formal,alp,classic";
    bool hasResidualWeight = line == originalHeader + ",forward_residual_weight";
    if (line != originalHeader && !hasResidualWeight)
        throw std::runtime_error("Invalid historical party-flow header.");
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        std::istringstream cells(line);
        std::vector<std::string> values;
        for (std::string cell; std::getline(cells, cell, ',');) values.push_back(cell);
        if (values.size() != (hasResidualWeight ? 9u : 8u))
            throw std::runtime_error("Invalid historical party-flow row.");
        if (values[0] != previousTerm) continue;
        Record row{values[1], values[2], candidateKey(values[3]),
            std::stod(values[4]), std::stod(values[5]), std::stod(values[6]), values[7] == "1"};
        if (hasResidualWeight) {
            std::size_t parsed = 0;
            row.forwardResidualWeight = std::stod(values[8], &parsed);
            if (parsed != values[8].size() || !std::isfinite(row.forwardResidualWeight)
                || row.forwardResidualWeight < 0 || row.forwardResidualWeight > 1
                || (row.party != "GRN" && row.forwardResidualWeight != 1))
                throw std::runtime_error("Invalid historical preference residual weight.");
        }
        if ((row.party != "GRN" && row.party != "IND") || (values[7] != "0" && values[7] != "1") || row.seat.empty() ||
            row.candidate.empty() || !std::isfinite(row.fp) || !std::isfinite(row.formal) ||
            !std::isfinite(row.alp) || row.fp <= 0 || row.formal < row.fp || row.alp < 0 || row.alp > row.fp ||
            std::trunc(row.fp) != row.fp || std::trunc(row.formal) != row.formal || std::trunc(row.alp) != row.alp)
            throw std::runtime_error("Invalid historical party-flow account.");
        history.records.push_back(std::move(row));
    }
    centreHistory(history);
    return history;
}

inline double phasedStrength(double priorShare, double votes, double total) {
    // District strength is used for every booth. Start from the pre-election
    // estimate and replace it smoothly; one tiny booth cannot redefine a party's
    // preference electorate across the district. Shares and flows are bounded.
    double weight = total > 0 ? total/(total+StrengthPriorVotes) : 0;
    return (1-weight)*logit(priorShare) + weight*logit((votes+.5)/(total+1));
}

inline double greensFlow(double base, double strength, double residual, History const& history) {
    if (!history.hasGreens || base <= 0 || base >= 1) return base;
    return logistic(logit(base) + GreensStrengthSlope*(strength-history.greensStrength)
        + GreensHistoryRetention*residual);
}

// Reconstruct the PREVIOUS election using the same historical information for
// matched booths and whole-category comparisons. These are district-wide rates:
// they do not assert that each booth/category had identical preferences. Their
// purpose is a consistent estimate where actual historical TPP is unavailable;
// measured historical TPP always takes precedence in the caller.
//
// The returned fraction reaches Labor. Greens retain the existing district-
// strength/history rule; independents require the exact normalised candidate
// name. Missing or ambiguous history returns no override, leaving the usual
// configured party estimate in place. Forward-reuse discounts (for example an
// exceptional past campaign) do not alter reconstruction of that past election.
inline std::optional<double> historicalFlow(History const& history, std::string const& seat,
    std::string const& party, std::string const& candidate = {}) {
    auto row = history.find(seat,party,candidate);
    if (!row) return {};
    if (party == "GRN" && history.hasGreens)
        return greensFlow(logistic(history.greensLevel),row->strength(),history.greensResidual(*row),history);
    if (party == "IND") return logistic(row->flow());
    return {};
}

// A deliberately discounted past campaign must not return through the new
// aggregate historical residual. Usually the old party rates remain unchanged.
// For an explicitly excluded part of a Greens district residual, explain that
// part using its observed OLD flow before fitting what remains in the pooled
// preference account. Today's Greens prior still uses its existing forward
// weight. Otherwise, for example, Melbourne's exceptional 2019 campaign could
// depress current preferences again despite forwardResidualWeight being zero.
//
// All rates are fractions reaching Labor. This changes only a private set of
// rates for fitting the additional old notional account, never historical votes,
// the old comparison share, current party priors or existing classic TCP fits.
inline LivePartialCount::Flows notionalCalibrationFlows(LivePartialCount::Flows rates,
    History const& history, std::string const& seat, int greens) {
    auto row = history.find(seat,"GRN");
    if (!row || greens < 0 || row->forwardResidualWeight == 1 || !rates.contains(greens)) return rates;
    double retained = row->forwardResidualWeight;
    rates[greens] = logistic(retained*logit(rates.at(greens))+(1-retained)*row->flow());
    return rates;
}

// Form one historical category's estimated Labor TPP votes and comparison total.
// An actual historical Labor/Coalition TCP is used exactly. A separately counted
// notional TPP can supply a missing classic account after an exact raw-FP match.
// Otherwise FP supplies the population and the historical party/candidate rates
// above fill in preferences, with configured estimates for missing history.
// The caller preserves the category's real/synthetic provenance separately.
//
// Counts and returned values are votes: TCP supplies the denominator when
// measured, otherwise the existing FP comparison denominator is retained.
// historicalRates are fractions reaching
// Labor; configuredPercent and previousPercent are the existing percentage
// inputs, keyed by internal party ID (-1 is generic Others). The latter can
// explicitly override a generic estimate for the previous election. Historical
// party-specific information takes the same precedence as in matched booths.
// notional is the additional old Labor/Coalition count with the same mapped
// party IDs and FP population; it is not a current count or an estimated share.
// Both Coalition parties remain outside the non-major preference pool here,
// preserving this aggregate category comparison's existing treatment.
inline std::pair<double,double> historicalCategoryTpp(LivePartialCount::Counts const& fp,
    LivePartialCount::Counts const& tcp, LivePartialCount::Flows const& historicalRates,
    LivePartialCount::Flows const& configuredPercent, LivePartialCount::Flows const& previousPercent,
    int nationals, LivePartialCount::Counts const& notional = {}) {
    double first = 0, total = 0;
    bool classic = tcp.contains(0) && (tcp.contains(1) || tcp.contains(nationals));
    if (classic) {
        for (auto const& [party,votes] : tcp) {
            total += votes;
            if (party == 0) first += votes;
        }
    }
    if (total > 0) return {first,total};
    // An independently counted old Labor/Coalition scrutiny can fill a missing
    // classic comparison. Its raw candidate population was checked by the
    // historical loader; keep the same account here as in matched booths.
    // Otherwise a category fallback would reintroduce the old conversion error
    // into reference centering even after preference calibration removed it.
    double notionalTotal = LivePartialCount::total(notional);
    bool matchedNotional = notional.size() == 2 && notional.contains(0)
        && (notional.contains(1) || notional.contains(nationals))
        && notionalTotal > 0 && notionalTotal == LivePartialCount::total(fp);
    if (matchedNotional) return {notional.at(0),notionalTotal};
    for (auto const& [party,votes] : fp) {
        double percent = 0;
        if (party == 0) {
            percent = 100;
        }
        else if (party == 1 || party == nationals) {
            percent = 0;
        }
        else if (historicalRates.contains(party)) {
            percent = 100*historicalRates.at(party);
        }
        else if (previousPercent.contains(party)) {
            percent = previousPercent.at(party);
        }
        else if (configuredPercent.contains(party)) {
            percent = configuredPercent.at(party);
        }
        else {
            percent = configuredPercent.at(-1);
        }
        total += votes;
        first += votes*percent*.01;
    }
    return {first,total};
}

inline double returningIndependentFlow(Record const& history, double currentBase, double previousBase) {
    // Same-candidate history carries its different voter mix forward, while the
    // ordinary election-wide correction remains free to learn current movement.
    return logistic(history.flow()+logit(currentBase)-logit(previousBase));
}

// A district is one example of preference behaviour, even if it supplies many
// matched booths. These working allowances keep a large classic count from
// claiming that non-classic campaigns must have exactly the same residual.
constexpr double CalibrationDistrictFlowSd = 5; // preference percentage points
constexpr double CalibrationOtherFlowSd = 5; // unidentified other-party movement
constexpr double TransferVarianceFloor = .5; // fraction of original shared variance
// Working sample scale for learning a shared IND preference change. If IND
// transfers could be measured directly, with no other error, 10,000 matched
// IND ballots would give the count and the historical expectation equal say.
// In real districts the transfers mix several parties and campaigns differ.
constexpr double IndependentHalfWeightBallots = 10000.;

struct MatchedAccount {
    double pool = 0, expected = 0, observed = 0, mismatch = 0;
    std::array<double,3> groups{}; // Greens, independents, all other non-finalists
    int locations = 0;
    int rawIndependentBallots = 0;

    void add(LivePartialCount::Counts const& fp, LivePartialCount::Counts const& tcp,
        LivePartialCount::Flows const& flows, double offset, int coalition,
        int greens, int independentStart, double quality) {
        auto match = LivePartialCount::measureTransfer(fp,tcp,0,coalition);
        if (!match || quality <= 0) return;
        double prediction = LivePartialCount::expectedFirst(fp,flows,offset)
            - LivePartialCount::value(fp,0);
        pool += quality*match->votes;
        expected += quality*prediction;
        observed += quality*match->received;
        mismatch += quality*std::abs(LivePartialCount::total(fp)-LivePartialCount::total(tcp));
        for (auto const& [party,votes] : fp) if (party != 0 && party != coalition) {
            groups[party == greens ? 0 : (party >= independentStart ? 1 : 2)] += quality*votes;
            if (party >= independentStart && party != greens) rawIndependentBallots += votes;
        }
        ++locations;
    }

    LiveTppIntegration::Observation observation(std::array<double,3> const& scales) const {
        // Compare the SAME primary cohort against its source-specific expected
        // flow. An expected/observed 83% therefore supplies zero error, without
        // changing a strong-Greens destination's separate 88% expectation.
        double p = (expected+.5)/(pool+1), actual = (observed+.5)/(pool+1);
        double jacobian = 1/(4*p*(1-p)); // flow percentage points -> 25*log odds
        LiveTppIntegration::Observation row;
        row.value = 25*(logit(p)-logit(actual)); // positive = prediction too ALP
        row.h.resize(3);
        for (std::size_t i = 0; i < 3; ++i) row.h[i] = groups[i]/pool*scales[i]*jacobian;
        row.variance = std::pow(CalibrationDistrictFlowSd*jacobian,2)
            + 625*(1/(observed+.5)+1/(pool-observed+.5))
            + std::pow(100*mismatch/pool*jacobian,2);
        return row;
    }
};

struct Calibration {
    LiveTppIntegration::Moments factors{{0,0},{{1,0},{0,1}}};
    std::vector<MatchedAccount> districts;
    double independentBallots = 0, untaperedIndependentMean = 0;
};

// Estimate how far the historical Greens, independent and other flows miss
// the counted transfers, in units of each group's assumed flow spread. A
// district supplies one mixed observation. All three groups are estimated
// together because any of them could explain part of its difference.
inline LiveTppIntegration::Moments fitMatchedTransfers(std::vector<MatchedAccount> const& accounts,
    std::array<double,3> const& scales, double independentBallotScale) {
    using namespace LiveTppIntegration;
    Moments prior{{0,0,0},{{1-TransferVarianceFloor,0,0},{0,1-TransferVarianceFloor,0},{0,0,1}}};
    std::vector<Observation> observations;
    for (auto const& account : accounts) {
        if (account.pool <= 0) continue;
        auto row = account.observation(scales);
        double const independentBallots = account.groups[1]; // already discounted for booth and history quality
        if (independentBallots > 0 && independentBallotScale > 0) {
            // Few matched IND ballots give this campaign little say about
            // independents elsewhere. Add uncertainty to its mixed result
            // in proportion to how much a change in IND flows could move it
            // (row.h[1]). Additional IND votes strengthen this district's
            // evidence in its own direction. Other districts keep their weights.
            double const localFlowVariance = prior.covariance[1][1] * independentBallotScale / independentBallots;
            row.variance += row.h[1] * row.h[1] * localFlowVariance;
        }
        observations.push_back(std::move(row));
    }
    return prepare(std::move(prior), observations).posterior;
}

inline Calibration calibrate(std::vector<MatchedAccount> accounts, double greensSd, double independentSd) {
    Calibration result;
    result.districts = std::move(accounts);
    for (auto const& district : result.districts) result.independentBallots += district.groups[1];
    // Keep the usual Greens estimate and spread. For the shared independent
    // correction only, repeat the fit with each district's own sample allowance.
    std::array<double,3> const scales{greensSd, independentSd, CalibrationOtherFlowSd};
    auto const standard = fitMatchedTransfers(result.districts, scales, 0);
    auto const independent = result.independentBallots > 0
        ? fitMatchedTransfers(result.districts, scales, IndependentHalfWeightBallots) : standard;
    result.untaperedIndependentMean = standard.mean[1];
    result.factors.mean = {standard.mean[0], independent.mean[1]};

    // The safeguarded fit also measures how much the two errors can offset
    // one another in mixed counts. Keep that correlation when restoring the
    // usual Greens spread. Then return the separate, unlearnable allowance
    // for each party when applying these estimates to unallocated ballots.
    double const greenSpreadRatio = std::sqrt(standard.covariance[0][0] / independent.covariance[0][0]);
    double const sharedCovariance = independent.covariance[0][1] * greenSpreadRatio;
    result.factors.covariance = {
        {standard.covariance[0][0] + TransferVarianceFloor, sharedCovariance},
        {sharedCovariance, independent.covariance[1][1] + TransferVarianceFloor}};
    return result;
}

inline LiveTppIntegration::Moments applyCalibration(LiveTppIntegration::Moments prior,
    Calibration const& calibration) {
    // The final two states are independent of the seat/category prior and
    // expressed in the original flow-error units used by observation loadings.
    if (prior.mean.size() < 2) throw std::logic_error("Missing conversion calibration states.");
    auto start = prior.mean.size()-2;
    for (std::size_t i = 0; i < 2; ++i) {
        prior.mean[start+i] = calibration.factors.mean[i];
        for (std::size_t j = 0; j < 2; ++j)
            prior.covariance.at(start+i).at(start+j) = calibration.factors.covariance[i][j];
    }
    return prior;
}
} // namespace LivePartyConversion
