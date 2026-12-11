#pragma once

#include "LiveTppIntegration.h"
#include "PreferenceModel.h"

#include <map>
#include <cmath>
#include <array>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <span>
#include <vector>

namespace LiveStatewidePreferences { struct Election; }
namespace LiveFpTpp { struct District; }
namespace LiveSourceSeatTcp { struct Curve; }

// Portable boundary between the core simulation and a live-results analysis
// implementation. These types deliberately have no dependency on electoral-
// commission parsers, wxWidgets, or third-party libraries.
// A "provider" here is a C++ object supplying that analysis, not an electoral
// commission or an external data service. LiveV2::Election implements it for
// automatic feeds. The simulator asks it for prepared count evidence and for
// a separate possible live outcome to combine with each pre-election draw;
// result tables and exports also read its summaries and diagnostics.
// Working shares, deviations and estimated counts use double precision across
// this boundary. Narrowing an estimate here and widening it again later creates
// apparent movement even when the count supplies no adjustment. Raw published
// integer votes and the existing saved-report representation remain separate.
namespace LiveData {

// In candidate-level live accounts, a separately identified independent has
// their ballot ID added to this offset. Registered parties use the lower IDs.
inline constexpr int IndependentPartyIdOffset = 100000;

// Election-wide reporting coverage, separate from the model's confidence in
// the count. Both numerators are accepted, published candidate counts; TCP
// includes classic TPP but excludes FP-derived estimates and retained counts
// for a withdrawn candidate pairing. The denominator is the prepared mean
// final formal turnout, held fixed across this snapshot's simulation draws.
// Sum votes before dividing, so a small district cannot outweigh a large one.
// In optional-preferential elections, exhausted ballots are not included in
// the two surviving candidates' TCP totals; this is coverage of reported votes,
// not a claim that every preference-counting operation is unfinished.
struct CountProgress {
	double fpVotes = 0;
	double tcpVotes = 0;
	double expectedFormalVotes = 0;
	double fpPercent() const { return 100.0 * fpVotes / expectedFormalVotes; }
	double tcpPercent() const { return 100.0 * tcpVotes / expectedFormalVotes; }
};

// Numeric values preserve the existing Results2::VoteType representation used
// in saved project files.
enum class VoteType : int {
	Invalid = 0,
	Ordinary = 1,
	Absent = 2,
	Provisional = 3,
	PrePoll = 4,
	Postal = 5,
	Early = 6,
	IVote = 7,
	Telephone = 8,
	SIR = 9,
	EarlyProvisional = 10,
	EVM = 11,
	TIO = 12,
	MarkedAsVoted = 13,
	EvcEarly = 14,
	MobileEarly = 15,
	OtherEarly = 16, // VEC V2 residual. Early (6) remains the historical pooled account.
};

// Numeric values preserve the existing Results2::Booth::Type representation.
enum class BoothType : int {
	Normal = 0,
	Ppvc = 1,
	Remote = 2,
	Prison = 3,
	Hospital = 4,
	Other = 5,
	Invalid = 6,
};

constexpr std::string_view voteTypeName(VoteType voteType)
{
	switch (voteType) {
	case VoteType::Ordinary: return "Ordinary";
	case VoteType::Absent: return "Absent";
	case VoteType::Provisional: return "Provisional";
	case VoteType::PrePoll: return "PrePoll";
	case VoteType::Postal: return "Postal";
	case VoteType::Early: return "Early";
	case VoteType::IVote: return "iVote";
	case VoteType::Telephone: return "Telephone";
	case VoteType::SIR: return "SIR";
	case VoteType::EarlyProvisional: return "Early Provisional";
	case VoteType::EVM: return "EVM";
	case VoteType::TIO: return "TIO";
	case VoteType::MarkedAsVoted: return "Marked as voted";
	case VoteType::EvcEarly: return "EVC early";
	case VoteType::MobileEarly: return "Mobile early";
	case VoteType::OtherEarly: return "Other early";
	case VoteType::Invalid: return "Invalid";
	}
	return "Invalid";
}

// These district accounts can receive successive batches with different
// mixes of voters. A single physical centre has its own reporting behaviour.
constexpr bool aggregatedEarly(VoteType type) {
	return type == VoteType::Early || type == VoteType::PrePoll || type == VoteType::EvcEarly ||
		type == VoteType::MobileEarly || type == VoteType::OtherEarly;
}

constexpr std::string_view boothTypeName(BoothType boothType)
{
	switch (boothType) {
	case BoothType::Normal: return "Normal";
	case BoothType::Ppvc: return "PPVC";
	case BoothType::Remote: return "Remote";
	case BoothType::Prison: return "Prison";
	case BoothType::Hospital: return "Hospital";
	case BoothType::Other: return "Other";
	case BoothType::Invalid: return "Invalid";
	}
	return "Invalid";
}

struct ValueInformation {
	double value = 0.0;
	double completion = 0.0;
	double confidence = 0.0;
};

struct BaselineInformation {
	double baseline = 0.0;
	double completion = 0.0;
	double confidence = 0.0;
	double deviation = 0.0;
};

struct TcpShareInformation {
	std::map<int, double> shares;
	double completion = 0.0;
	double confidence = 0.0;
};

// A scenario's finite vote account. References remain valid while its provider
// is alive. The main simulator may blend the estimated remainder with its
// prior, but cannot change this scenario's counted candidate allocation. It
// equals published counts except for a provider's separate simulated preference
// rechecking path; FP counts and pair totals stay fixed there. Providers without
// integrated turnout counts leave this optional boundary unavailable.
struct VoteCountAccount {
	std::map<int, double> const* counted = nullptr;
	std::map<int, double> const* projected = nullptr;
	std::optional<double> tcpSpread{}; // district TCP spread in transformed percentage points
};

// Match the actual counted pair to two people. A projected matchup alone,
// or a party account shared by two candidates, cannot identify this evidence.
inline std::optional<PublishedPiles::Target> distributionTarget(PublishedPiles::District const& district,
	std::optional<VoteCountAccount> const& account) {
	if (!account || !account->projected || !account->counted || account->projected->size()!=2) return {};
	auto const& projected=*account->projected;
	auto first=projected.begin(), second=std::next(first);
	double total=first->second+second->second, counted=0.;
	for (auto [party,votes] : *account->counted) {
		if (votes>0. && !projected.contains(party)) return {};
		counted+=votes;
	}
	if (counted<=0. || total<=0.) return {};
	std::array<int,2> indices{-1,-1};
	double formal=0.;
	for (int i=0; i<int(district.candidates.size()); ++i) {
		formal+=district.candidates[i].votes;
		int party=district.candidates[i].feed;
		if (!projected.contains(party)) continue;
		auto& index=indices[party==first->first?0:1];
		if (index>=0) return {};
		index=i;
	}
	if (indices[0]<0 || indices[1]<0 || formal<=0.) return {};
	double countedFirst=account->counted->contains(first->first)?account->counted->at(first->first):0.;
	// The distribution fixes the denominator even when turnout for the
	// indicative count is still estimated. Preserve measured ballots and
	// apply the projected mix only to the official remainder. If a recheck
	// has already overtaken the official total, use the measured split as
	// soft evidence on the smaller account.
	double uncountedShare=total>counted+1e-8 ?
		std::clamp((first->second-countedFirst)/(total-counted),0.,1.) : countedFirst/counted;
	double remaining=std::clamp(1.-counted/formal,0.,1.);
	double share=std::lerp(countedFirst/counted,uncountedShare,remaining);
	// The draw already varies the local TCP. Its prepared spread sets how
	// closely to follow it. The extra sampling allowance prevents a handful
	// of actual votes from fixing an otherwise speculative district estimate.
	// Without a prepared spread, allow four percentage points at an even
	// split when the district is uncounted, fading as actual votes replace it.
	double spread=account->tcpSpread.value_or(4.*remaining)*share*(1.-share)/25.;
	return PublishedPiles::Target{indices[0],indices[1],share,std::hypot(spread,.5*remaining/std::sqrt(counted))};
}
enum class CountKind { Fp, Tpp, Tcp };

// Authoritative final district counts, with the same party identities as the
// provider's finite account. FP can be final before the last two are known,
// and their names can be known before their totals. Empty TCP or TPP means
// that scrutiny is still modelled. Published counts themselves are fixed.
struct FinalSeatResult {
	std::map<int, double> fp, tcp, tpp;
	std::string basis;
	std::optional<int> winner;
	std::optional<std::array<int, 2>> finalists;
	std::shared_ptr<PublishedPiles::District const> distribution{};
};

// A preference sample identifies whose first-preference papers were distributed.
// Before official FP figures arrive, the live projection supplies that breakdown.
// Once they arrive, use the opening count for each person on the official ballot.
// The seat's display totals can already have folded a named independent into
// Others. Their papers still belong to that independent when interpreting the sample.
// Older results without a candidate roster retain the breakdown the provider supplied.
inline std::map<int,double> preferenceSourcePrimaries(std::map<int,double> const& projected,
	std::optional<FinalSeatResult> const& official) {
	if (!official || !official->distribution) return projected;
	std::map<int,double> votes;
	for (auto const& candidate : official->distribution->candidates)
		votes[candidate.feed] += candidate.votes;
	return votes;
}

// Final seat sizes used ONLY when aggregating already-calculated live shares.
// FP is formal ballots; TPP is continuing ballots after any exhaustion. A
// scenario returns its own drawn totals and a prepared provider returns means.
// An explicitly inactive contest returns both zeros. These are estimated final
// totals, not the currently received count or a confidence measure.
struct AggregateVoteTotals {
	double fp = 0, tpp = 0;
};

// Moments of actual FP draws, measured in natural log odds and vote fractions.
// Share covariances allow the simulator to combine ballot candidates into its
// anonymous Others group without treating their uncertainties as independent.
// These small runtime objects are rebuilt with the live baseline, not saved in
// a project or retained separately for every snapshot.
struct FpDistributionMoments {
	std::map<int, double> logOddsMean, logOddsVariance, shareMean;
	std::map<std::pair<int, int>, double> shareCovariance;
};
// One named ballot candidate's ordinary FP comparison in this district.
// Sizes count formal ballots, including those cast for other candidates.
// Centres and the observed-minus-expected movement use natural log odds.
struct FpBoothComparison {
	double ordinary = 0, matched = 0, largestMatched = 0;
	std::optional<double> priorCentre;
	double priorRemainingCentre = 0, boothRemainingCentre = 0;
	double localMovement = 0;
	// Joint booth fit for the remaining electorate, when the
	// ballot and its opening geography support that comparison.
	std::optional<double> fittedRemaining = std::nullopt;
	// Actual PPVC ballots covered by the joint fit, separate from ordinary.
	double ppvcFormal = 0;
	// PPVCs use a common degree of tightening for every named candidate.
	// Ordinary evidence retains the existing candidate-specific precision.
	double ppvcEvidenceFraction = 0, jointResponse = 0;
};
struct FpIntegrationInformation {
	FpDistributionMoments baseline, count;
	std::map<int,FpBoothComparison> boothComparisons;
	// Fractions of outstanding FP at each venue in the joint booth fit,
	// before blending paths and reconciling the published district forecast.
	std::map<int,std::map<int,double>> venueFitShares;
	double reportedFormal = 0;
	// Registered parties on this ballot whose pre-election vote was carried
	// in Others. Each receives the same fraction of a draw's available Others.
	std::vector<int> partiesFromOthers;
	int othersPoolSize = 0;
	// Relative district FP sizes used to divide the unreported grouped vote
	// between ballot identities. A party's previous local result, where
	// identifiable, supplies a better starting size than the 2% default.
	std::map<int,double> groupedStartingSize;
	// Accepted election + region movement, in the analyser's log odds times 25.
	// Freeze the prepared mean: local random count errors must not also enter
	// the conditional prior indirectly through recalculated regional summaries.
	std::map<int,double> sharedDeviation;
	double evidenceGate = 0;
	// Live account ID of the largest other independent with received FP.
	std::optional<int> secondaryIndependent;
	// With two observed independents and no matched candidate-specific prior,
	// update their combined pool with Others before allocating individual votes.
	bool poolIndependents = false;
	// The regular independent slot must identify the named candidate for
	// candidate-specific historical preference evidence to apply.
	bool namedIndependentMatches = true;
	// A confirmed change of candidate disables the incumbent's direct flows.
	bool namedIncumbentMatches = true;
	std::optional<int> groupedPreferenceDonor;
};

// Diagnostic values used by the live summary export. They remain DTOs rather
// than exposing the live analyser's internal node hierarchy.
struct Internals {
	std::map<BoothType, double> boothTypeBiases;
	std::map<VoteType, double> voteTypeBiases;
	std::map<BoothType, double> boothTypeBiasStdDev;
	std::map<VoteType, double> voteTypeBiasStdDev;
	std::map<BoothType, double> boothTypeBiasesRaw;
	std::map<VoteType, double> voteTypeBiasesRaw;
	std::map<BoothType, double> boothTypeSourceCount;
	std::map<VoteType, double> voteTypeSourceCount;
	std::map<BoothType, double> boothTypeVoteCount;
	std::map<VoteType, double> voteTypeVoteCount;
	double projected2pp = 0.0;
	double raw2ppDeviation = 0.0;
};

// A display statistic from received booth/category evidence. Counted classic
// TCP supplies the share and weight where available. Before preferences arrive,
// use the existing FP-derived booth share, weighted by its received FP count.
// With partial TCP, retain its votes and add the forecast's FP-derived allocation
// of the received votes still awaiting preferences. Never count those votes twice.
// Historical FP can likewise supply a comparison when classic TCP is absent.
// These are comparisons of the received samples: outstanding votes, vote-type
// rebalancing and redistribution discounts belong to the separate live estimate.
struct RawTppSwing {
	double weightedSwing = 0, countedVotes = 0;
	void add(std::map<int,int> const& current, std::map<int,int> const& previous, int nationals,
		double fpVotes = 0, std::optional<double> fpBasedCurrentShare = {},
		std::optional<double> fpBasedPreviousShare = {},
		std::optional<double> pendingFirstVotes = {}) {
		auto classic = [nationals](auto const& counts) {
			return counts.size() == 2 && counts.contains(0) &&
				(counts.contains(1) || (nationals > 0 && counts.contains(nationals)));
		};
		auto total = [](auto const& counts) {
			double sum = 0;
			for (auto const& [party,votes] : counts) { if (votes < 0) return -1.0; sum += votes; }
			return sum;
		};
		double const now = total(current), before = total(previous);
		auto currentShare = fpBasedCurrentShare, previousShare = fpBasedPreviousShare;
		double weight = fpVotes;
		if (classic(current) && now > 0) {
			currentShare = 100.0*current.at(0)/now;
			weight = now;
			// A normal completed booth needs no inferred addition. A partial
			// category instead keeps the same pending-preference allocation as
			// the forecast; a first small TCP batch cannot remove the other FP.
			double const pending = fpVotes-now;
			if (pending > 0 && pendingFirstVotes && std::isfinite(*pendingFirstVotes)
				&& *pendingFirstVotes >= 0 && *pendingFirstVotes <= pending) {
				weight = fpVotes;
				currentShare = 100.0*(current.at(0)+*pendingFirstVotes)/weight;
			}
		}
		if (classic(previous) && before > 0) previousShare = 100.0*previous.at(0)/before;
		auto validShare = [](auto const& share) {
			return share && std::isfinite(*share) && *share >= 0 && *share <= 100;
		};
		if (!std::isfinite(weight) || weight <= 0 || !validShare(currentShare) || !validShare(previousShare)) return;
		weightedSwing += weight * (*currentShare-*previousShare);
		countedVotes += weight;
	}
	std::optional<double> value() const {
		return countedVotes > 0 ? std::optional<double>(double(weightedSwing/countedVotes)) : std::nullopt;
	}
};

struct BoothSnapshot {
	std::string seatName;
	std::string boothName;
	BoothType boothType = BoothType::Invalid;
	VoteType voteType = VoteType::Invalid;
	bool sameSeat = false;
};

struct CoalitionTcpShare {
	double labor = 0; // Percentage of the full district TCP.
	bool hasMatchingTcp = false;
};

// Common set of requests the simulator and result views can make of the live
// analysis object described above. Its prepared form owns the count evidence;
// generateScenario creates a separate possible outcome for one iteration,
// including uncertainty about votes still outstanding. Optional responses let
// simpler implementations (including test substitutes) omit features for which
// they have no data. Missing responses must not be interpreted as zero votes.
class Provider {
public:
	virtual ~Provider() = default;
	// Unavailable for providers without an automatic accepted count account.
	virtual std::optional<CountProgress> getCountProgress() const { return {}; }
	// Frozen ballot populations and count evidence for the public flow table.
	// Older providers and elections without the relevant ranked count omit it.
	virtual LiveStatewidePreferences::Election const* statewidePreferenceInputs() const { return nullptr; }
	// Ballots already counted for the classic pair, with their primary mix.
	// The project district index also identifies a district with no local
	// count yet: its updated FP draw may still reflect results elsewhere.
	virtual LiveFpTpp::District const* classicPreferenceAccount(int) const { return nullptr; }
	// Only an exact historical Labor/opponent contest in transferred ordinary
	// booths can supply this curve. District indices are in project order.
	virtual LiveSourceSeatTcp::Curve const* sourceSeatTcp(int, int) const { return nullptr; }

	// Input/output are transformed TPP draws in project seat order. The automatic
	// live analysis combines these with count evidence jointly across seats. An
	// implementation without this joint calculation returns no result, allowing
	// the simulator to use its separate seat-by-seat integration instead.
	virtual std::optional<std::vector<double>> integrateTpp(
		std::vector<double> const&) const { return {}; }
	// An optional pair-specific Labor share for a project district and its
	// simulated Coalition finalist. The three primary shares, in percent, are
	// Labor, Liberal and National in this same simulation draw.
	virtual void updateCoalitionMatchups(int, CoalitionPreference::Scenario&, CoalitionPreference::Shares const&) const {}
	virtual std::optional<CoalitionTcpShare> getSeatCoalitionTcpShare(
		int, int, std::array<double,3>) const { return {}; }

	virtual std::unique_ptr<Provider> generateScenario(
		int iterationIndex) const = 0;

	virtual BaselineInformation getFinalSpecificTppInformation() const = 0;
	virtual std::map<int, double> getFinalSpecificFpDeviations() const = 0;
	virtual double getRegionFinalSpecificTppDeviation(int regionIndex) const = 0;
	virtual std::map<int, double> getRegionFinalSpecificFpDeviations(
		int regionIndex) const = 0;
	virtual BaselineInformation getSeatTppInformation(
		std::string const& seatName) const = 0;
	virtual std::map<int, BaselineInformation> getSeatFpInformation(
		std::string const& seatName) const = 0;
	virtual ValueInformation getSeatOthersInformation(
		std::string const& seatName,
		std::map<int, double> const& representedParties) const = 0;
	virtual TcpShareInformation getSeatTcpInformation(
		std::string const& seatName) const = 0;
	// A conditional share of votes for the first supplied finalist. Providers
	// without live preference learning use the ordinary TCP integration.
	virtual std::optional<double> getLearnedTcpShare(std::string const&, std::array<int,2>,
		std::span<PreferenceModel::FinalSource const>) const { return {}; }
	// Current-election three- or four-candidate sample selected for this snapshot.
	virtual PreferenceModel::PreparedCountObservation const* getPreferenceCountObservation(int) const { return nullptr; }
	virtual PreferenceModel::SharedThreeWay const* getSharedThreeWay() const { return nullptr; }
	// Providers without turnout integration return no account. Leave these
	// intentionally unused parameters unnamed in the default implementation.
	virtual std::optional<VoteCountAccount> getSeatVoteCountAccount(
		std::string const&, CountKind) const { return {}; }
	virtual FinalSeatResult const* getFinalSeatResult(std::string const&) const { return nullptr; }
	// The FP table can be official while the preference distribution continues.
	virtual FinalSeatResult const* getOfficialPrimaries(std::string const& seat) const { return getFinalSeatResult(seat); }
	// LiveAggregation uses these final-size estimates to weight seat vote shares
	// in election/region summaries. Automatic live analysis supplies every seat,
	// including zeros for explicitly inactive contests. Implementations without
	// a count-progress account use historical weights and do not need these totals;
	// this is about available information, not the age of a feed or saved project.
	virtual std::optional<AggregateVoteTotals> getSeatAggregateVoteTotals(
		std::string const&) const { return {}; }
	// Borrowed immutable moments for the FP precision handoff. Its lifetime is
	// the provider's; scenario copies share preparation rather than copying draws.
	virtual FpIntegrationInformation const* getSeatFpIntegrationInformation(
		std::string const&) const { return nullptr; }
	virtual std::optional<ValueInformation> getSeatNationalsProportion(
		std::string const& seatName) const = 0;

	// Prepared seat-wide TPP estimate (counted plus outstanding votes), relative
	// to the configured previous margin. Returns NaN before live evidence exists.
	virtual double getSeatEstimatedTppSwing(std::string const& seatName) const = 0;
	// Raw, count-weighted booth swing (TCP where available, otherwise FP-derived),
	// without forecast blending or outstanding-vote adjustments.
	virtual double getSeatRawTppSwing(std::string const& seatName) const = 0;
	virtual double getSeatFpCompletion(std::string const& seatName) const = 0;
	virtual double getSeatTppCompletion(std::string const& seatName) const = 0;
	virtual double getSeatTcpCompletion(std::string const& seatName) const = 0;

	virtual Internals getInternals() const = 0;
	virtual std::vector<BoothSnapshot> getBoothSnapshots() const = 0;
};

} // namespace LiveData
