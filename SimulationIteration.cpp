// Calculate one possible election, from overall support through regions and
// seats to parliamentary outcomes. runIteration coordinates the stages using
// shared inputs from SimulationPreparation; the helpers supply the calculations.
// Repeating this process with different draws builds the range of outcomes
// summarised by SimulationCompletion for the forecast report.

#include "SimulationIteration.h"

#include "CountProgress.h"
#include "LiveSimulationMath.h"
#include "LiveFpIntegration.h"
#include "IndependentCandidacy.h"
#include "CoalitionCandidacy.h"
#include "CoalitionPairing.h"
#include "LiveTurnoutMath.h"
#include "LiveAggregation.h"
#include "LiveStatewidePreferences.h"
#include "LiveFpTpp.h"
#include "MajorPartyFpMath.h"
#include "MajorPrimarySafeguard.h"
#include "MinorPartyFpMath.h"
#include "GreensFpPrior.h"
#include "SpecialPartyCodes.h"
#include "PollingProject.h"
#include "RandomGenerator.h"
#include "RegionalSwingMath.h"
#include "Simulation.h"
#include "SimulationRun.h"
#include "SourceLocation.h"

#include <cmath>
#include <limits>
#include <numeric>

using Mp = Simulation::MajorParty;

static std::mutex recordMutex;

static RandomGenerator rng;

// Threshold at which longshot-bias correction starts being applied for seats being approximated from betting odds
constexpr double LongshotOddsThreshold = 2.5;

using MinorPartyFpMath::ProminentMinorFlatBonus;
using MinorPartyFpMath::ProminentMinorFlatBonusThreshold;
using MinorPartyFpMath::ProminentMinorBonusMax;
constexpr int MaxIterationRetries = 10;
constexpr int MaxFpReconciliationCycles = 25;
constexpr double AcceptableOverallFpError = 0.3;
constexpr double MinMajorPartyFp = 0.1;
constexpr double FpReconciliationWarningThreshold = 0.6;
constexpr double MinimumLiteralOthersForReconciliationWarning = 2.0;
constexpr int MaxTerminalFpReconciliationCycles = 10;

namespace {
	struct InvalidIteration {
		explicit InvalidIteration(
			SourceLocation source = SourceLocation::current())
			: source(source) {
		}

		void addContext(std::string newContext)
		{
			if (!context.empty()) newContext += ", " + context;
			context = std::move(newContext);
		}

		std::string description() const
		{
			std::string fileName = source.file_name();
			auto const separator = fileName.find_last_of("/\\");
			if (separator != std::string::npos) {
				fileName.erase(0, separator + 1);
			}
			std::string result =
				fileName + ":" + std::to_string(source.line()) +
				" in " + source.function_name();
			if (!context.empty()) result += " (" + context + ")";
			return result;
		}

		SourceLocation source;
		std::string context;
	};

	double effectiveLiveConfidence(double completion, double confidence)
	{
		if (!std::isfinite(completion) || !std::isfinite(confidence) ||
			completion < 0.0 || completion > 1.0 ||
			confidence < 0.0 || confidence > 1.0) {
			throw InvalidIteration();
		}
		return std::max<double>(confidence, completion * completion);
	}

	double liveBlendWeight(
		double completion,
		double confidence,
		double slope = 12.0)
	{
		double const effectiveConfidence =
			effectiveLiveConfidence(completion, confidence);
		return LiveSimulationMath::evidenceWeight(
			effectiveConfidence, slope);
	}

}

// How strongly preferences align with ideology based on the "consistency" property of a party
constexpr std::array<double, 3> PreferenceConsistencyBase = { 1.2, 1.4, 1.8 };

const std::set<std::pair<std::string, std::string>> IgnoreExhaust = {
	{"2022vic", "St Albans"},
	{"2022vic", "Sydenham"},
};

enum class VariabilityTag : std::uint32_t {
	LiveManualOverrides = 1,
	TcpLiveShare = 2,
	OthGrnLibSplit = 3,
	OthAlpGrnSplit = 4,
	GrnAlpIndSplit = 5,
	PrefFlowUnknown = 6,
	PrefFlowKnown = 7,
	ExhaustKnown = 8,
	SeatPreferenceVariation = 9,
	SeatExhaustVariation = 10,
	ConfirmedIndsOddsBasedShare = 11,
	ConfirmedIndsOddsWeightCheck = 12,
	ConfirmedIndsOddsCalibration = 13,
	ConfirmedIndsContestRate = 14,
	ProminentPopulistBonus1 = 15,
	ProminentPopulistBonus2 = 16,
	ProminentMinorBonus1 = 17,
	ProminentMinorBonus2 = 18,
	MinorQuantile = 19,
	ProminentMinorPreBonus = 20,
	RecontestRateCheck = 21,
	CoalitionPartnerLeakage = 1002,
	CoalitionOpponentDifference = 1003,
	KiamaBias = 22,
	KiamaExhaust = 23,
	EmergingPartyHomeRegion = 24,
	PopulismLevel = 25,
	IndDist1 = 26,
	IndDist2 = 27,
	IndDist3 = 28,
	IndDist4 = 29,
	IndDist5 = 30,
	IndDist6 = 31,
	IndDist7 = 32,
	IntraCoalitionSwing = 33,
	SeatTpp = 34,
	RegionSwingNaive = 35,
	RegionSwing = 36,
	MinorPartySeats = 37,
	MinorPartySeatPriority = 38,
	IntraCoalitionSwingGlobal = 39,
	PopulistFp = 40,
	FedStateCorrelation = 41,
	EmergingPartyHomeRegion2 = 42,
	ConfirmedIndVariation = 43,
	IndEmergenceDecision = 44,
	IndEmergenceQuantile = 45,
	CoalitionFutureRetirement = 46,
	CoalitionCandidateParticipation = 48,
	// A separate key preserves all existing primary and preference draws.
	CoalitionIncomingPreferenceSplit = 1001,
	MajorPrimarySafeguard = 0x736f6674u,
	EmergingPartyCarrier = 1002,
	EmergingPartyEvidence = 1003,
	GroupedCandidateSize = 1004,
};

bool isMajor(int partyIndex, int natPartyIndex = -100) {
	return partyIndex == Mp::One || partyIndex == Mp::Two || partyIndex == natPartyIndex;
}

SimulationIteration::SimulationIteration(PollingProject& project, Simulation& sim, SimulationRun& run, int iterationIndex)
	: project(project), sim(sim), run(run), recordedRun(run), iterationIndex(iterationIndex)
{
}

// Keep the ordinary and live main-run paths independently observable at the
// same stages. Values here are working percentages (TPP is a margin above 50),
// not the rounded report. Candidate keys and absent entries are retained too:
// identical means can otherwise conceal a different preference-count pairing.
void SimulationIteration::capturePrecisionAudit(char const* stage)
{
	if (!run.precisionAudit) return;
	auto seats = nlohmann::json::array();
	for (std::size_t s = 0; s < seatFpVoteShare.size(); ++s) {
		nlohmann::json seat = {{"fp", seatFpVoteShare[s]}, {"tpp_margin", partyOneNewTppMargin[s]},
			{"national_fraction", nationalsShare[s]}};
		if (s < seatTcpVoteShare.size()) seat["tcp"] = seatTcpVoteShare[s];
		if (s < seatWinner.size()) seat["winner"] = seatWinner[s];
		if (s < aggregationFpWeights.size()) {
			seat["fp_weight"] = aggregationFpWeights[s];
			seat["tpp_weight"] = aggregationTppWeights[s];
		}
		seats.push_back(std::move(seat));
	}
	precisionStages[stage] = std::move(seats);
}

void SimulationIteration::reset()
{
	precisionStages = nlohmann::json();
	liveElection.reset();
	aggregationFpWeights.clear();
	aggregationTppWeights.clear();
	pastSeatResults.clear();
	regionSeatCount.clear();
	partyWins.clear();
	regionSwing.clear();
	partyOneNewTppMargin.clear();
	seatWinner.clear();
	seatFpVoteShare.clear();
	countedIndependentInEmergingSlot.clear();
	seatTcpVoteShare.clear();
	coalitionScenarios.clear();
	for (auto& rates : preferenceSourceRates) rates.clear();
	preferenceFlowCentres.clear();
	openingExhaustion.clear();
	reportOpeningRates.clear();
	liveClassicSources.clear();
	classicTppContributions.clear();
	preferenceComparisons.clear();
	distributionProjections.clear();
	preferenceElection.reset();
	preferenceDrawIssue.clear();
	iterationOverallTpp = 0.0;
	iterationOverallSwing = 0.0;
	daysToElection = 0;
	overallFpTarget.clear();
	overallFpSwing.clear();
	overallPreferenceFlow.clear();
	overallExhaustRate.clear();
	homeRegion.clear();
	seatContested.clear();
	centristPopulistFactor.clear();
	partyIdeologies.clear();
	partyConsistencies.clear();
	fpModificationAdjustment.clear();
	tempOverallFp.clear();
	nationalsShare.clear();

	postCountFpShift.clear();

	seatRegionSwing.clear();
	seatElasticitySwing.clear();
	seatLocalEffects.clear();
	seatPreviousSwingEffect.clear();
	seatFederalSwingEffect.clear();
	seatByElectionEffect.clear();
	seatThirdPartyExhaustEffect.clear();
	seatPollEffect.clear();
	seatMrpPollEffect.clear();

	prefCorrection = 0.0;
	overallFpError = 0.0;
	othersCorrectionFactor = 0.0;
	fedStateCorrelation = 0.0;
	ppvcBias = 0.0;
	intraCoalitionSwing = 0.0;
	indAlpha = 1.0;
	indBeta = 1.0;
	neededTerminalFpReconciliation = false;

	effectiveWins = std::array<int, 2>();
	partySupport = std::array<int, 2>();
}

bool SimulationIteration::hasInvalidValues(std::string const& location, bool forceDebug, bool checkTppMargins) {
	static bool alreadyLogged = false;
	auto report = [&](int seatIndex, std::string const& type, std::string const& valueType) {
		std::lock_guard<std::mutex> lock(recordMutex);
		if (alreadyLogged && !forceDebug) return;
		alreadyLogged = true;
		if (seatIndex >= 0 && seatIndex < project.seats().count()) {
			logger << "Warning: A " << type << " value for seat " <<
				run.seatLookup.seat(seatIndex).name << " was " << valueType << "!\n";
		}
		else {
			logger << "Warning: A simulation " << type << " value was " << valueType << "!\n";
		}
		logger << "At simulation location " << location << "\n";
		logger << "Simulation iteration aborted to prevent a freeze, trying to redo.\n";
		if (seatIndex >= 0 && seatIndex < int(seatFpVoteShare.size())) {
			PA_LOG_VAR(seatFpVoteShare[seatIndex]);
		}
		if (seatIndex >= 0 && seatIndex < int(partyOneNewTppMargin.size())) {
			PA_LOG_VAR(partyOneNewTppMargin[seatIndex]);
		}
		PA_LOG_VAR(iterationOverallTpp);
		PA_LOG_VAR(overallFpTarget);
		PA_LOG_VAR(overallFpSwing);
		PA_LOG_VAR(regionSwing);
		PA_LOG_VAR(partyOneNewTppMargin);
		PA_LOG_VAR(seatFpVoteShare);
		return;
	};

	if (!std::isfinite(iterationOverallTpp)) {
		report(-1, "overall TPP", "not finite");
		return true;
	}
	if (iterationOverallTpp <= 0.0 || iterationOverallTpp >= 100.0) {
		report(-1, "overall TPP", "outside the open range 0-100");
		return true;
	}
	for (auto const& [party, voteShare] : overallFpTarget) {
		if (!std::isfinite(voteShare) ||
			voteShare < 0.0 || voteShare > 100.0) {
			report(-1, "overall FP",
				"outside 0-100 for party index " + std::to_string(party));
			return true;
		}
	}
	for (auto const& [party, preferenceFlow] : overallPreferenceFlow) {
		if (!std::isfinite(preferenceFlow) ||
			preferenceFlow < 0.0 || preferenceFlow > 100.0) {
			report(-1, "preference flow",
				"outside 0-100 for party index " + std::to_string(party));
			return true;
		}
	}
	for (auto const& [party, exhaustRate] : overallExhaustRate) {
		if (!std::isfinite(exhaustRate) ||
			exhaustRate < 0.0 || exhaustRate > 1.0) {
			report(-1, "exhaust rate",
				"outside 0-1 for party index " + std::to_string(party));
			return true;
		}
	}
	if (!std::isfinite(indAlpha) || indAlpha <= 0.0 ||
		!std::isfinite(indBeta) || indBeta <= 0.0) {
		report(-1, "independent distribution parameters", "not positive and finite");
		return true;
	}
	for (int regionIndex = 0; regionIndex < int(regionSwing.size()); ++regionIndex) {
		if (!std::isfinite(regionSwing[regionIndex])) {
			report(-1, "regional swing", "not finite for region index " + std::to_string(regionIndex));
			return true;
		}
	}

	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		if (int(seatFpVoteShare.size()) > seatIndex) {
			double nonMajorTotal = 0.0;
			for (auto [party, voteShare] : seatFpVoteShare[seatIndex]) {
				if (!std::isfinite(voteShare)) {
					report(seatIndex, "FP", "not finite");
					return true;
				}
				if (voteShare < 0.0) {
					report(seatIndex, "FP", "below 0 (" + std::to_string(voteShare) + ")");
					return true;
				}
				if (voteShare > 100.0) {
					report(seatIndex, "FP", "above 100 (" + std::to_string(voteShare) + ")");
					return true;
				}
				if (party != Mp::One && party != Mp::Two && party != run.natPartyIndex) {
					nonMajorTotal += voteShare;
				}
			}
			if (checkTppMargins && nonMajorTotal >= 100.0) {
				report(seatIndex, "non-major FP share", "above 100 (" + std::to_string(nonMajorTotal) + ")");
				return true;
			}
		}
		if (int(partyOneNewTppMargin.size()) <= seatIndex) {
			report(seatIndex, "TCP", "invalid because partyOneNewTppMargin is too small");
			return true;
		}
		if (!std::isfinite(partyOneNewTppMargin[seatIndex])) {
			report(seatIndex, "TCP", "not finite");
			return true;
		}
		if (partyOneNewTppMargin[seatIndex] <= -50 && checkTppMargins) {
			report(seatIndex, "TCP", "below 0");
			return true;
		}
		if (partyOneNewTppMargin[seatIndex] >= 50 && checkTppMargins) {
			report(seatIndex, "TCP", "above 100");
			return true;
		}
	}
	return false;
}

// Construct one possible whole election and add its contribution to the run's
// result totals. The ordinary path draws overall support, distributes it across
// regions and seats, incorporates reported votes for a live forecast, and then
// determines seat winners and parliamentary support. Settings and prepared
// historical evidence stay shared across the run; the uncertain quantities drawn
// here belong to this iteration.
//
// Only a completed, valid scenario contributes vote shares and wins to the
// forecast totals. Some calculation failures can be retried with new draws;
// their number is returned to SimulationRun for its separate run-wide check.
int SimulationIteration::runIteration(LiveStatewidePreferences::DistrictAccounts* reference,
	ExclusionTransfers::ThreeWayReferences* threeWay)
{
	collectPreferenceReference = reference != nullptr;
	retryCount = 0;
	std::map<std::string, int> invalidReasons;
	// Bound repeated attempts with MaxIterationRetries so a calculation that
	// cannot produce a usable result stops with an error. A retry clears this
	// attempt's generated values and selects new draws through retryCount, while
	// keeping the prepared inputs. This handles calculation failures, not electoral
	// uncertainty, which is represented by variation among successful iterations.
	auto retryOrThrow = [&]() {
		if (retryCount >= MaxIterationRetries) {
			std::string message =
				"Simulation iteration " + std::to_string(iterationIndex) +
				" remained invalid after the initial attempt and " +
				std::to_string(MaxIterationRetries) + " retries.";
			if (!invalidReasons.empty()) {
				message += "\nInvalid states encountered:";
				for (auto const& [reason, count] : invalidReasons) {
					message +=
						"\n- " + reason + " (" +
						std::to_string(count) + " attempt" +
						(count == 1 ? ")" : "s)");
				}
			}
			throw std::runtime_error(message);
		}
		++retryCount;
		reset();
	};

	bool gotValidResult = false;
	while (!gotValidResult) {
		try {
			// For a live forecast, prepare this iteration's possible turnout and
			// voting patterns for votes still to be counted. The reported counts
			// come from the same prepared input for every iteration. This live
			// scenario will be combined with the modelled seat results below;
			// ordinary forecasts and supporting runs do not need it.
			if (run.isLive() && !run.doingBettingOddsCalibrations && !run.doingLiveBaselineSimulation) {
				liveElection = run.liveElection->generateScenario(
					randomSampleIndex());
			}

			// Start with a private copy of the historical seat results, because
			// later stages may regroup parties within them. Set up this iteration's
			// storage for seat estimates and the effects that explain those estimates.
			loadPastSeatResults();
			initialiseIterationSpecificCounts();

			// Where a federal election is supplied as evidence for local trends,
			// draw how strongly its seat swings influence the current election.
			determineFedStateCorrelation();

			// Draw overall FP and TPP shares, preference flows and exhaustion from
			// the selected projection. Different iterations sample its distribution
			// of possible results. A nowcast requests the run's fixed current date;
			// other forecasts use the projection's possible election dates. An
			// explicitly forced TPP replaces that draw's overall TPP and adjusts
			// the major-party FP shares to match the requested change.
			determineOverallTpp();

			// Establish how minor-party support will be spread across seats and
			// how their preferences may flow. Use configured party characteristics,
			// home regions and candidate lists where supplied, and draw uncertain
			// characteristics or contests where the model estimates them. Here a
			// home region means an area in which a party has concentrated support.
			decideMinorPartyPopulism();
			determineHomeRegions();
			determineMinorPartyContests();

			// Draw shared influences on the Liberal/National division of Coalition
			// support and on independent performance. These let related candidates
			// do better or worse together across seats in the same possible election.
			determineIntraCoalitionSwing();
			determineIndDistributionParameters();

			// Distribute the overall TPP swing across regions (geographic groups
			// of seats), using historical patterns, regional polling and uncertainty.
			// Adjust their average back to the overall draw, with each region's
			// influence weighted by its seats' previous-election turnout.
			determineRegionalSwings();

			// Checks between stages reject unusable calculations, such as vote
			// shares outside their allowed range, before they enter later stages.
			if (hasInvalidValues("Before seat initial results", false, false)) {
				retryOrThrow();
				continue;
			}

			// Build seat FP and TPP estimates from those shared movements, local
			// evidence and additional local uncertainty. Minor-party support and
			// preference flows help determine the major-party FPs compatible with
			// each seat's TPP; the Coalition split is prepared here as well.
			determineSeatInitialResults();

			if (hasInvalidValues("Before reconciling")) {
				retryOrThrow();
				continue;
			}

			// Bring the seat FP estimates back towards the overall shares drawn
			// above. This "reconciliation" weights seats by previous-election
			// turnout, so a seat with more votes contributes more to the comparison.
			// The correction rules limit changes to some locally established
			// candidates. These constraints can leave a mismatch, which may be
			// retained and reported as a warning.
			reconcileSeatAndOverallFp();
			// Protect the pre-count draw once. Official FP and preference
			// counts are incorporated below and can supersede this prior.
			if (!preferenceFlowCentres.empty()) reconcileLowMajorPrimaries();

			if (hasInvalidValues("After reconciling")) {
				retryOrThrow();
				continue;
			}

			// For live forecasts, update these modelled FP and TPP shares using
			// reported votes and the live scenario prepared above. The evidence can
			// change both expected support and uncertainty about uncounted votes;
			// counted votes constrain the possible final allocations. Ordinary
			// forecasts and supporting runs keep their modelled shares at this step.
			prepareCoalitionMatchups();
			capturePrecisionAudit("before_live");
			incorporateLiveResults();
			capturePrecisionAudit("after_live");

			if (hasInvalidValues("After live results",
				!run.doingLiveBaselineSimulation && !run.doingBettingOddsCalibrations)) {
				retryOrThrow();
				continue;
			}

			// A reference draw measures the district flows before exclusion
			// learning. Stop here so this draw never records a winner, a seat
			// total or an iteration in the public forecast.
			if (reference) {
				LiveStatewidePreferences::estimate(*run.liveElection->statewidePreferenceInputs(),
					*run.preferenceModel,preferenceElection.value(),overallPreferenceFlow,
					liveClassicSources,reportOpeningRates,reference,threeWay);
				return retryCount;
			}
			// Use FP shares and preference transfers to determine each seat's
			// final pair. Labor-Coalition contests use the seat's prepared TPP;
			// other pairs use estimated transfers and relevant live TCP evidence.
			// This gives a TCP result and winner. Configured live winner overrides
			// can then replace the inferred winner without changing those TCP shares.
			seatTcpVoteShare.resize(project.seats().count());
			for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
				try {
					determineSeatFinalResult(seatIndex);
				}
				catch (InvalidIteration& error) {
					error.addContext(
						"resolving seat " +
						run.seatLookup.seat(seatIndex).name);
					throw;
				}
			}

			// Count each party's seats, then apply the configured Coalition and
			// support relationships. Keep seats held by a party or its Coalition
			// separate from outside support, for later classification of majority,
			// minority or other parliamentary outcomes. These relationships are
			// supplied assumptions about support, not simulated negotiations.
			capturePrecisionAudit("after_preferences");
			assignDirectWins();
			assignSupportsPartyWins();
		}
		catch (InvalidIteration const& error) {
			++invalidReasons[error.description()];
			// Retain the reason for a rejected attempt even if its replacement
			// succeeds. SimulationRun reports these warnings to explain calculation
			// problems, including failures of its separate run-wide retry check.
			recordedRun.recordWarning(
				SimulationRun::WarningCategory::DiscardedIteration,
				iterationIndex, error.description());
			retryOrThrow();
			continue;
		}
		catch (std::bad_alloc const& err) {
			// Failure to allocate memory uses the same bounded retry route.
			PA_LOG_VAR(err.what());
			retryOrThrow();
			continue;
		}
		gotValidResult = true;
	}

	// The additional FP correction procedure flags larger mismatches for
	// reporting. Collect that warning so SimulationRun can report how often this
	// happens, even when a usable election result was produced.
	if (neededTerminalFpReconciliation) {
		recordedRun.recordWarning(
			SimulationRun::WarningCategory::
				FrequentTerminalFpReconciliation,
			iterationIndex,
			"Regular FP reconciliation left an error above 0.6 before "
			"the bounded terminal solver.");
	}

	// Seat results and parliamentary outcomes are now settled. Prepare only the
	// weights used to REPORT their aggregate vote shares, outside the result
	// mutex. No recalculation or feedback into the seat forecasts follows this.
	prepareAggregationWeights();

	// Describe a shared preference tendency only after this election draw was
	// accepted. Reuse its ranking and classic-flow samples even when a district
	// predicted different finalists. Reporting has its own bounded workload and
	// uses keyed draws, so collecting the table cannot change a seat result.
	LiveStatewidePreferences::Draw statewidePreferences;
	if (run.isLiveAutomatic() && LiveStatewidePreferences::includeDraw(iterationIndex,sim.getSettings().numIterations)) {
		auto const* inputs = run.liveElection->statewidePreferenceInputs();
		if (inputs) {
			try {
				if (!preferenceElection) throw std::runtime_error(preferenceDrawIssue);
				statewidePreferences = LiveStatewidePreferences::estimate(*inputs,
					*run.preferenceModel,*preferenceElection,overallPreferenceFlow,liveClassicSources,reportOpeningRates);
			}
			catch (std::exception const& error) {
				recordedRun.recordWarning(SimulationRun::WarningCategory::StatewidePreferenceReport,
					iterationIndex,std::string("Statewide preference table unavailable for this report: ")+error.what());
			}
		}
	}

	// Add this election once to the shared seat, regional and overall totals,
	// including its parliamentary outcome and the report's vote-share summaries.
	// Only one iteration writes these totals at a time, so concurrent iterations
	// cannot overwrite each other's contributions. SimulationCompletion turns
	// the combined results into the report used for subsequent forecast export.
	std::lock_guard<std::mutex> lock(recordMutex);
	recordIterationResults();
	for (auto const& [district, rounds] : distributionProjections)
		for (auto const& round : rounds)
			recordedRun.distributionProjections[district][round.people].add(round);
	if (run.isLiveAutomatic()) {
		for (auto const& [s,scenario] : coalitionScenarios) {
			auto& summary = recordedRun.coalitionMatchupSummaries[s];
			++summary.draws;
			summary.nationalReference = scenario.leakage.nationalReference;
			for (size_t p = 0; p < 2; ++p) {
				summary.laborSum[p] += scenario.results.labor[p];
				summary.countedDraws[p] += scenario.results.counted[p];
			}
		}
	}
	for (size_t s = 0; s < classicTppContributions.size(); ++s) {
		auto& sum = recordedRun.classicTppSummaries.at(s);
		auto const& draw = classicTppContributions[s];
		sum.eligible += draw.eligible;
		sum.used += draw.used;
		sum.primary += draw.primary;
		sum.measured += draw.measured;
		sum.learned += draw.learned;
		sum.broadPreference += draw.broadPreference;
	}
	for (auto const& [row,percent] : statewidePreferences)
		recordedRun.statewidePreferenceSamples[row].push_back(percent);
	for (std::size_t seat = 0; seat < preferenceComparisons.size(); ++seat) {
		if (!run.preferenceModel->coversDistrict(static_cast<int>(seat))) continue;
		auto& summary = recordedRun.preferenceCountSummaries[seat];
		auto const& preferenceCount = preferenceComparisons[seat];
		if (run.preferenceModel->isActive()) summary.recordCount(preferenceCount.model, iterationIndex);
		else summary.record(preferenceCount, iterationIndex);
	}
	capturePrecisionAudit("reported");
	if (run.precisionAudit) {
		run.precisionAudit->record({{"kind", "iteration"}, {"iteration", iterationIndex},
			{"retry", retryCount}, {"stages", std::move(precisionStages)}});
	}
	return retryCount;
}

void SimulationIteration::initialiseIterationSpecificCounts()
{
	partyOneNewTppMargin = std::vector<double>(project.seats().count(), 0.0);
	seatWinner = std::vector<Party::Id>(project.seats().count(), Party::InvalidId);
	seatRegionSwing = std::vector<double>(project.seats().count(), 0.0);
	seatElasticitySwing = std::vector<double>(project.seats().count(), 0.0);
	seatLocalEffects = std::vector<double>(project.seats().count(), 0.0);
	seatPreviousSwingEffect = std::vector<double>(project.seats().count(), 0.0);
	seatFederalSwingEffect = std::vector<double>(project.seats().count(), 0.0);
	seatByElectionEffect = std::vector<double>(project.seats().count(), 0.0);
	seatThirdPartyExhaustEffect = std::vector<double>(project.seats().count(), 0.0);
	seatPollEffect = std::vector<double>(project.seats().count(), 0.0);
	seatMrpPollEffect = std::vector<double>(project.seats().count(), 0.0);
	if (MajorPrimarySafeguard::enabled(run.getTermCode(), run.estimatingPairingReference)) {
		int on = project.parties().indexByShortCode("ONP");
		if (on < 0) on = project.parties().indexByShortCode("ON");
		safeguardSources = {run.grnPartyIndex,on < 0 ? InvalidPartyIndex : on,OthersIndex};
		preferenceFlowCentres.resize(project.seats().count());
		if (run.preferencesMayExhaust) openingExhaustion.resize(project.seats().count());
	}
	if (!preferenceFlowCentres.empty() || run.preferenceModel || run.isLiveAutomatic() || run.projectBothCoalitionMatchups)
		preferenceSourceRates.resize(project.seats().count());
	if (run.preferenceModel) {
		preferenceComparisons.resize(project.seats().count());
		std::uint64_t seed = RandomGenerator::mixKey(variabilityBaseSeed, static_cast<std::uint64_t>(iterationIndex));
		if (retryCount) seed = RandomGenerator::mixKey(seed, static_cast<std::uint64_t>(retryCount));
		try {
			preferenceElection = run.preferenceModel->drawElection(seed);
			// The pairwise calibration starts with no learned estimate. A
			// subsequent three-way calibration already has that pairwise fit.
			if (liveElection)
				preferenceElection->exclusions=run.exclusionTransfers();
		}
		catch (std::exception const& error) {
			// Keep the reason so the district can use the existing count if
			// the ranking model cannot construct an election-wide draw.
			preferenceDrawIssue = error.what();
		}
	}
}

void SimulationIteration::determineFedStateCorrelation()
{
	// Federal booth swings mapped onto state seats provide evidence of local
	// voting trends. Give that evidence less weight when the federal election
	// is further from the projection date; an unspecified date disables it.
	auto fedElectionDate = sim.settings.fedElectionDate;
	if (!fedElectionDate.isValid()) {
		fedStateCorrelation = 0.0;
		return;
	}
	auto projDate = project.projections().view(sim.settings.baseProjection).getSettings().endDate;
	auto dateDiff = std::abs(projDate - fedElectionDate);
	double gammaMedian = 0.7 * exp(-0.00294 * double(dateDiff)); // increased from 0.5555f
	fedStateCorrelation = gammaMedian * variabilityGamma(3.0, 0.374, 0, 0, uint32_t(VariabilityTag::FedStateCorrelation));
}

void SimulationIteration::determineOverallTpp()
{
	// A nowcast uses the selected full-election projection to infer support at the
	// run date. Other forecasts leave the date unspecified so configured election-
	// date probabilities are sampled independently in each iteration.
	auto& projection = project.projections().access(sim.settings.baseProjection);
	int const sampleIndex = randomSampleIndex();
	auto projectedSample = sim.isNowcast() ?
		projection.generateNowcastSupportSample(
			project.models(), sampleIndex, run.nowcastDate) :
		projection.generateSupportSample(
			project.models(), Date{}, sampleIndex);
	daysToElection = projectedSample.daysToElection;
	iterationOverallTpp = projectedSample.voteShare.at(TppCode);

	if (sim.settings.forceTpp.has_value()) {
		double tppChange = sim.settings.forceTpp.value() - iterationOverallTpp;
		iterationOverallTpp = sim.settings.forceTpp.value();
		projectedSample.voteShare["ALP"] = predictorCorrectorTransformedSwing<double>(projectedSample.voteShare["ALP"], tppChange);
		projectedSample.voteShare["LNP"] = predictorCorrectorTransformedSwing<double>(projectedSample.voteShare["LNP"], -tppChange);
	}
	iterationOverallSwing = iterationOverallTpp - sim.settings.prevElection2pp;

	// Translate the model's official party codes into the project-specific
	// party indices used throughout the seat simulation.
	for (auto const& [sampleKey, partySample] : projectedSample.voteShare) {
		if (sampleKey == UnnamedOthersCode) {
			overallFpTarget[OthersIndex] = partySample;
			continue;
		}
		if (sampleKey == EmergingOthersCode) {
			overallFpTarget[EmergingPartyIndex] = partySample;
			continue;
		}
		for (auto const& [id, party] : project.parties()) {
			if (contains(party.officialCodes, sampleKey)) {
				int partyIndex = project.parties().idToIndex(id);
				overallFpTarget[partyIndex] = partySample;
				break;
			}
		}
	}

	for (auto const& [sampleKey, preferenceFlow] : projectedSample.preferenceFlow) {
		if (sampleKey == UnnamedOthersCode) {
			overallPreferenceFlow[OthersIndex] = preferenceFlow;
			overallPreferenceFlow[EmergingIndIndex] = preferenceFlow;
			overallPreferenceFlow[CoalitionPartnerIndex] = 15.0;
			continue;
		}
		if (sampleKey == EmergingOthersCode) {
			overallPreferenceFlow[EmergingPartyIndex] = preferenceFlow;
			continue;
		}
		for (auto const& [id, party] : project.parties()) {
			if (contains(party.officialCodes, sampleKey)) {
				int partyIndex = project.parties().idToIndex(id);
				overallPreferenceFlow[partyIndex] = preferenceFlow;
				break;
			}
		}
	}

	for (auto const& [sampleKey, exhaustRate] : projectedSample.exhaustRate) {
		if (sampleKey == UnnamedOthersCode) {
			overallExhaustRate[OthersIndex] = exhaustRate;
			overallExhaustRate[EmergingIndIndex] = exhaustRate;
			overallExhaustRate[CoalitionPartnerIndex] = 0.25;
			continue;
		}
		if (sampleKey == EmergingOthersCode) {
			overallExhaustRate[EmergingPartyIndex] = exhaustRate;
			continue;
		}
		for (auto const& [id, party] : project.parties()) {
			if (contains(party.officialCodes, sampleKey)) {
				int partyIndex = project.parties().idToIndex(id);
				overallExhaustRate[partyIndex] = exhaustRate;
				break;
			}
		}
	}

	for (int partyIndex = 0; partyIndex < project.parties().count(); ++partyIndex) {
		if (overallPreferenceFlow.contains(partyIndex)) continue;
		// Give any party without a sampled preference flow (e.g. Independents) a preference flow relative to generic others
		if (run.previousPreferenceFlow.contains(partyIndex)) {
			overallPreferenceFlow[partyIndex] = overallPreferenceFlow[OthersIndex] +
				run.previousPreferenceFlow.at(partyIndex) - run.previousPreferenceFlow.at(OthersIndex);
		}
		// if it isn't in the file, then just assume equal to overall others.
		else {
			overallPreferenceFlow[partyIndex] = overallPreferenceFlow[OthersIndex];
		}
	}

	for (int partyIndex = 0; partyIndex < project.parties().count(); ++partyIndex) {
		if (overallExhaustRate.contains(partyIndex)) continue;
		// Give any party without a sampled exhaust rate (e.g. Independents) an exhaust rate relative to generic others
		if (run.previousExhaustRate.contains(partyIndex)) {
			overallExhaustRate[partyIndex] = overallExhaustRate[OthersIndex] +
				run.previousExhaustRate.at(partyIndex) - run.previousExhaustRate.at(OthersIndex);
		}
		// if it isn't in the file, then just assume equal to overall others.
		else {
			overallExhaustRate[partyIndex] = overallExhaustRate[OthersIndex];
		}
	}

	for (auto const& [partyIndex, partyFp] : overallFpTarget) {
		if (run.previousFpVoteShare.contains(partyIndex)) {
			overallFpSwing[partyIndex] = partyFp - run.previousFpVoteShare.at(partyIndex);
		}
		else {
			overallFpSwing[partyIndex] = 0.0;
		}
	}
}

void SimulationIteration::determineIntraCoalitionSwing()
{
	// Draw the election-wide correlated shift from aggregate historical
	// errors. Seat-level errors are added separately in determineNationalsShare.
	double const baseOverallRmse = run.nationalsParameters.overallRmse;
	double const baseOverallKurtosis =
		run.nationalsParameters.overallKurtosis;
	double const quantile = variabilityUniform(
		0.0, 1.0, 0, 0,
		uint32_t(VariabilityTag::IntraCoalitionSwingGlobal));
	intraCoalitionSwing = rng.flexibleDist(
		0.0, baseOverallRmse, baseOverallRmse,
		baseOverallKurtosis, baseOverallKurtosis, quantile);
}

void SimulationIteration::determineIndDistributionParameters()
{
	// All these are set up so that the distribution of quantiles
	// for independent candidates are correlated via a beta distribution
	// in any given single election while maintaining the original uniform
	// distribution (approximately) across many simulations
	if (variabilityUniform(0.0, 1.0, 0, 0, uint32_t(VariabilityTag::IndDist1)) < 0.1) {
		if (variabilityUniform(0.0, 1.0, 0, 0, uint32_t(VariabilityTag::IndDist2)) < 0.5) {
			indAlpha = 0.725;
			indBeta = 2.0 / std::pow(variabilityUniform(0.0, 1.0, 0, 0, uint32_t(VariabilityTag::IndDist3)), 0.6);
		}
		else {
			indAlpha = 2.0 / std::pow(variabilityUniform(0.0, 1.0, 0, 0, uint32_t(VariabilityTag::IndDist4)), 0.6);
			indBeta = 0.725;
		}
	}
	else {
		if (variabilityUniform(0.0, 1.0, 0, 0, uint32_t(VariabilityTag::IndDist5)) < 0.5) {
			indAlpha = 2.0;
			indBeta = 2.0 / std::pow(variabilityUniform(0.0, 1.0, 0, 0, uint32_t(VariabilityTag::IndDist6)), 0.84);
		}
		else {
			indAlpha = 2.0 / std::pow(variabilityUniform(0.0, 1.0, 0, 0, uint32_t(VariabilityTag::IndDist7)), 0.84);
			indBeta = 2.0;
		}
	}
}

void SimulationIteration::decideMinorPartyPopulism()
{
	for (auto partyIndex = 0; partyIndex < project.parties().count(); ++partyIndex) {
		partyIdeologies[partyIndex] = project.parties().viewByIndex(partyIndex).ideology;
		partyConsistencies[partyIndex] = project.parties().viewByIndex(partyIndex).consistency;
	}
	for (auto const& [partyIndex, voteShare] : overallFpTarget) {
		if (partyIndex == EmergingPartyIndex) {
			double populism = std::clamp<double>(variabilityUniform(-1.0, 2.0, 0, 0, uint32_t(VariabilityTag::PopulismLevel)), 0.0, 1.0);
			centristPopulistFactor[partyIndex] = populism;
			partyIdeologies[partyIndex] = (populism > 0.5 ? 4 : populism < 0.1 ? 2 : 3);
			partyConsistencies[partyIndex] = 0;
			continue;
		}
		else if (partyIndex < 0) {
			partyIdeologies[partyIndex] = 2;
			partyConsistencies[partyIndex] = 0;
			continue;
		}
		if (partyIdeologies[partyIndex] >= 3) { // center-right or strong right wing
			centristPopulistFactor[partyIndex] = 1.0;
		}
		else {
			centristPopulistFactor[partyIndex] = 0.0;
		}
	}
	partyIdeologies[EmergingIndIndex] = 2;
	partyConsistencies[EmergingIndIndex] = 0;
	partyIdeologies[CoalitionPartnerIndex] = 3;
	partyConsistencies[CoalitionPartnerIndex] = 2;
}

void SimulationIteration::determineHomeRegions()
{
	for (auto const& [id, party] : project.parties()) {
		int partyIndex = project.parties().idToIndex(id);
		if (party.homeRegion.size()) {
			auto foundRegion = project.regions().findbyName(party.homeRegion);
			if (foundRegion.second) {
				homeRegion[partyIndex] = project.regions().idToIndex(foundRegion.first);
				continue;
			}
		}
		homeRegion[partyIndex] = -1;
	}
	// 0.75f is a subjective guesstimate, too little data to calculate the
	// chance emerging parties will have a home state
	if (project.regions().count() > 0 &&
		variabilityUniform(0.0, 1.0, 0, 0, uint32_t(VariabilityTag::EmergingPartyHomeRegion)) < 0.75) {
		homeRegion[EmergingPartyIndex] = variabilityUniformInt(0, project.regions().count(), 0, 0, uint32_t(VariabilityTag::EmergingPartyHomeRegion2));
	}
	else {
		homeRegion[EmergingPartyIndex] = -1;
	}
}

void SimulationIteration::determineRegionalSwings()
{
	const int numRegions = project.regions().count();
	regionSwing.resize(numRegions);
	for (int regionIndex = 0; regionIndex < numRegions; ++regionIndex) {
		determineBaseRegionalSwing(regionIndex);
	}
	correctRegionalSwings();
}

void SimulationIteration::determineMinorPartyContests()
{
	// Candidate lists take precedence when available. Before nominations close,
	// estimate how many seats each minor party will contest and rank seats using
	// their centrist/populist and home-region modifiers.
	for (auto const& [partyIndex, voteShare] : overallFpTarget) {
		if (!(partyIndex >= 2 || partyIndex == EmergingPartyIndex)) continue;
		using Priority = std::pair<int, double>;
		std::vector<Priority> seatPriorities;
		std::vector<double> seatMods(project.seats().count());
		for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
			double seatMod = calculateEffectiveSeatModifier(seatIndex, partyIndex);
			seatMods[seatIndex] = seatMod;
			double quantile = variabilityUniform(
				0.0, 1.0, seatIndex, partyIndex,
				uint32_t(VariabilityTag::MinorPartySeatPriority));
			double priority = rng.flexibleDist(seatMod, seatMod * 0.2, seatMod * 0.6, 3.0, 6.0, quantile);
			seatPriorities.push_back({ seatIndex, priority });
			// Include parties that could stand here when iterating over candidates.
			// This zero is a placeholder in the iteration's private copy. The
			// distinction from a recorded zero is preserved during preparation.
			pastSeatResults[seatIndex].fpVotePercent.insert({ partyIndex, 0.0 });
		}

		if (seatPriorities.empty()) {
			seatContested[partyIndex] = {};
			fpModificationAdjustment[partyIndex] = 1.0;
			continue;
		}

		int seatsKnown = 0;
		seatContested[partyIndex] = std::vector<bool>(project.seats().count());
		if (partyIndex >= 0) {
			fpModificationAdjustment[partyIndex] = 0.0;
			for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
				Party const& party = project.parties().viewByIndex(partyIndex);
				if (contains(run.runningParties[seatIndex], party.abbreviation)) {
					++seatsKnown;
					seatContested[partyIndex][seatIndex] = true;
					fpModificationAdjustment[partyIndex] += seatMods[seatIndex];
				}
			}
		}

		if (!seatsKnown) {
			double estimatedSeats = 0.0;
			double totalSeats = double(project.seats().count());
			if (partyIndex >= 0) {
				Party const& party = project.parties().viewByIndex(partyIndex);
				double halfSeatsPrimary = 5.0;
				if ((party.abbreviation == "ON" || party.abbreviation == "ONP") && std::stoi(run.yearCode) >= 2024) {
					// One Nation has announced their intention to run candidates in ~all seats, so assume this will happen for now
					halfSeatsPrimary = 0.5;
				}
				double seatProp = 2.0 - 2.0 * std::pow(2.0, -voteShare / halfSeatsPrimary);
				// The seat total should adjust somewhat by the expected primary vote, but not entirely.
				// The entered seat total corresponds to expected seat contests at 5% primary vote
				estimatedSeats = std::clamp<double>(party.seatTarget * seatProp, 0.0, totalSeats);
			}
			else if (partyIndex == EmergingPartyIndex) {
				constexpr double HalfSeatsPrimary = 4.0;
				double seatProp = 1.0 - std::pow(2.0, -voteShare / HalfSeatsPrimary);
				estimatedSeats = totalSeats * seatProp;
			}
			else {
				logger << "Error: tried to determine minor party contest rate for a party category that hasn't been accounted for";
			}
			double lowerRmse = std::max<double>((0.5 - std::abs(estimatedSeats - totalSeats * 0.5) / totalSeats) * 0.6, 0.01) * totalSeats;
			double upperRmse = std::min<double>((totalSeats - estimatedSeats) * 1.0, lowerRmse);

			double quantile = variabilityUniform(0.0, 1.0, partyIndex, 0, uint32_t(VariabilityTag::MinorPartySeats));
			double minimumSeats = std::min<double>(totalSeats, std::max<double>(7.0, estimatedSeats * 0.4));
			int actualSeats = int(floor(std::clamp<double>(
				rng.flexibleDist(estimatedSeats, lowerRmse, upperRmse, 3.0, 3.0, quantile),
				minimumSeats, totalSeats) + 0.5));
			if (actualSeats < int(seatPriorities.size())) {
				std::nth_element(seatPriorities.begin(), std::next(seatPriorities.begin(), actualSeats), seatPriorities.end(),
					[](Priority const& a, Priority const& b) {return a.second > b.second; });
			}

			fpModificationAdjustment[partyIndex] = 0.0;
			for (int seatPlace = 0; seatPlace < actualSeats; ++seatPlace) {
				seatContested[partyIndex][seatPriorities[seatPlace].first] = true;
				fpModificationAdjustment[partyIndex] += seatMods[seatPriorities[seatPlace].first];
			}
			// Preserve the sampled election-wide FP target after distributing
			// the party across only its selected seats.
			if (fpModificationAdjustment[partyIndex] > 0.0) {
				fpModificationAdjustment[partyIndex] = totalSeats / fpModificationAdjustment[partyIndex];
			}
			else {
				// Missing or zero seat modifiers should not create an infinite
				// adjustment. The downstream minimum modifier remains active.
				fpModificationAdjustment[partyIndex] = 1.0;
			}
		}
		else {
			if (fpModificationAdjustment[partyIndex] > 0.0) {
				fpModificationAdjustment[partyIndex] = seatsKnown / fpModificationAdjustment[partyIndex];
			}
			else {
				fpModificationAdjustment[partyIndex] = 1.0;
			}
		}
	}
}

void SimulationIteration::loadPastSeatResults()
{
	// Make a copy of these because we'll be changing them
	// during the analysis (e.g. by converting minor parties
	// to "others" in some cases) and we need to avoid
	// conflicting with other threads
	pastSeatResults = run.pastSeatResults;
}

void SimulationIteration::determineBaseRegionalSwing(int regionIndex)
{
	Region const& thisRegion = project.regions().viewByIndex(regionIndex);
	// Normally these inputs come from regional calibration files. Missing
	// regions use the documented default behaviour and zero polling deviation.
	// Do not insert those defaults here: all workers read the same prepared maps.
	auto const baseBehaviour = getAt(run.regionBaseBehaviour, regionIndex,
		SimulationRun::RegionBaseBehaviour{});
	double const pollRawDeviation = getAt(run.regionSwingDeviations, regionIndex, 0.0);
	double overallSwingCoeff = baseBehaviour.overallSwingCoeff;
	double baseSwingDeviation = baseBehaviour.baseSwingDeviation;
	double medianNaiveSwing = overallSwingCoeff * iterationOverallSwing + baseSwingDeviation;
	double swingToTransform = 0.0;
	if (run.regionPollBehaviour.contains(regionIndex)) {
		auto const& pollBehaviour = run.regionPollBehaviour.at(regionIndex);
		auto const mixBehaviour = getAt(run.regionMixBehaviour, regionIndex,
			SimulationRun::RegionMixBehaviour{});
		// Match the excluded-election calibration's partially pooled mean.
		// National uncertainty remains in iterationOverallSwing; this estimates
		// only the state's departure from that common national movement.
		double pollMedianDeviation = double(RegionalSwingMath::pollingDeviation(
			pollBehaviour.overallSwingCoeff, pollBehaviour.baseSwingDeviation,
			run.generalPollBehaviour.overallSwingCoeff,
			run.generalPollBehaviour.baseSwingDeviation, pollRawDeviation));
		double naiveDeviation = medianNaiveSwing - iterationOverallSwing;
		double mixCoeff = run.regionMixParameters.mixFactorA;
		double mixTimeFactor = run.regionMixParameters.mixFactorB;
		double quartersToElection = double(RegionalSwingMath::quartersUntilElection(daysToElection));
		double mixFactor = double(RegionalSwingMath::pollingWeight(
			mixCoeff, mixTimeFactor, quartersToElection));
		double mixedDeviation = mix(naiveDeviation, pollMedianDeviation, mixFactor);
		mixedDeviation -= mixBehaviour.bias;
		double rmseCoeff = run.regionMixParameters.rmseA;
		double rmseTimeFactor = run.regionMixParameters.rmseB;
		double rmseAsymptote = run.regionMixParameters.rmseC;
		double generalRmse = rmseCoeff * exp(-rmseTimeFactor * quartersToElection) + rmseAsymptote;
		double regionRmseMod = mixBehaviour.rmse;
		double specificRmse = generalRmse * regionRmseMod;
		double kurtosisCoeff = run.regionMixParameters.kurtosisA;
		double kurtosisIntercept = run.regionMixParameters.kurtosisB;
		double kurtosis = kurtosisCoeff * quartersToElection + kurtosisIntercept;
		double quantile = variabilityUniform(0.0, 1.0, regionIndex, 0, uint32_t(VariabilityTag::RegionSwing));
		double randomVariation = rng.flexibleDist(0.0, specificRmse, specificRmse, kurtosis, kurtosis, quantile);
		double totalDeviation = mixedDeviation + randomVariation;
		swingToTransform = iterationOverallSwing + totalDeviation;
	}
	else {
		// Naive swing - the swing we get without any region polling history
		double rmse = baseBehaviour.rmse;
		double kurtosis = baseBehaviour.kurtosis;
		double quantile = variabilityUniform(0.0, 1.0, regionIndex, 0, uint32_t(VariabilityTag::RegionSwingNaive));
		double randomVariation = rng.flexibleDist(0.0, rmse, rmse, kurtosis, kurtosis, quantile);
		// Use polled variation assuming correlation is about the same as worst performing state
		double naiveSwing = medianNaiveSwing + pollRawDeviation * 0.3 + randomVariation;
		swingToTransform = naiveSwing;
	}

	double transformedTpp = transformVoteShare(thisRegion.lastElection2pp) + swingToTransform;
	double detransformedTpp = detransformVoteShare(transformedTpp);
	regionSwing[regionIndex] = detransformedTpp - thisRegion.lastElection2pp;
}

void SimulationIteration::correctRegionalSwings()
{
	// The preceding step draws a TPP swing for each region. Their weighted
	// average may differ from this iteration's national swing. Apply the same
	// percentage-point adjustment to every region to reconcile the two, retaining
	// the differences between regions. Historical seat turnout supplies the
	// weights here, including in live runs: this helps construct seat predictions,
	// whereas LiveAggregation changes only their reported aggregate vote shares.
	double weightedSwings = 0.0;
	double weightSums = 0.0;
	for (int regionIndex = 0; regionIndex < project.regions().count(); ++regionIndex) {
		double regionTurnout = 0.0;
		// Preparation records which seats belong to this region. Visit that list
		// in the original seat order when adding previous-election vote totals,
		// avoiding repeated searches without changing weights or rounding order.
		for (int seatIndex : run.seatLookup.regionSeats(regionIndex)) {
			double turnout = double(run.pastSeatResults[seatIndex].turnoutCount);
			regionTurnout += turnout;
		}
		weightedSwings += double(regionSwing[regionIndex]) * regionTurnout;
		weightSums += double(regionTurnout);
	}

	double tempOverallSwing = iterationOverallSwing;
	if (weightSums > 0.0) {
		tempOverallSwing = double(weightedSwings / weightSums);
	}
	else if (!regionSwing.empty()) {
		// Previous turnout should normally provide the weights. Equal region
		// weighting is a safe fallback for incomplete external data.
		tempOverallSwing = std::accumulate(regionSwing.begin(), regionSwing.end(), 0.0) /
			double(regionSwing.size());
	}
	double regionSwingAdjustment = iterationOverallSwing - tempOverallSwing;
	for (double& swing : regionSwing) {
		swing += regionSwingAdjustment;
	}
}

void SimulationIteration::determineSeatInitialResults()
{
	// Construct minor-party FPs first because special TPP adjustments can depend
	// on them. Major-party FPs are then inferred from the resulting TPP and
	// preference flows.
	seatFpVoteShare.assign(project.seats().count(), {});
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		determineSeatInitialFp(seatIndex);

		if (hasInvalidValues("After initial FPs", false, false)) {
			throw InvalidIteration();
		}
	}

	redistributeGroupedPrimaries();

	pairingShiftFraction.assign(run.softPairingShifts.size(), 0.);
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		determineSeatTpp(seatIndex);
		// Shift the pre-count centre before the existing turnout-weighted TPP
		// and statewide FP balancing. All forecasts, including the odds fit,
		// see the same change. A tail draw can only give away votes it has.
		if (!run.softPairingShifts.empty()) {
			auto const& shift = run.softPairingShifts[seatIndex];
			auto it = seatFpVoteShare[seatIndex].find(run.grnPartyIndex);
			if ((shift.greens != 0. || shift.labor != 0. || shift.tpp != 0.) &&
				it != seatFpVoteShare[seatIndex].end() && it->second > 0.) {
				double const currentTpp = partyOneNewTppMargin[seatIndex]+50.;
				double fraction = 1.;
				if (shift.greens < 0.) fraction = std::min(fraction,it->second/-shift.greens);
				if (shift.greens > 0.) fraction = std::min(fraction,(100.-it->second)/shift.greens);
				if (shift.tpp < 0.) fraction = std::min(fraction,(currentTpp-.01)/-shift.tpp);
				if (shift.tpp > 0.) fraction = std::min(fraction,(99.99-currentTpp)/shift.tpp);
				fraction = std::clamp(fraction,0.,1.);
				pairingShiftFraction[seatIndex] = fraction;
				it->second += fraction*shift.greens;
				partyOneNewTppMargin[seatIndex] += fraction*shift.tpp;
			}
		}

		if (hasInvalidValues("After initial TPPs", false, false)) {
			throw InvalidIteration();
		}
	}

	correctSeatTppSwings();

	nationalsShare.assign(project.seats().count(), 0.0);
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		determineNationalsShare(seatIndex);
		if (!run.projectBothCoalitionMatchups) continue;
		auto const& roster = run.runningParties[seatIndex];
		bool bothDeclared = contains(roster,std::string("NAT")) &&
			contains(roster,project.parties().viewByIndex(Mp::Two).abbreviation);
		if (bothDeclared || (nationalsShare[seatIndex] > 0 && nationalsShare[seatIndex] < 1)) {
			// Keep these two leakage rates through FP reconciliation, live
			// counting and candidate exclusions in this simulated election.
			auto normal = [&](int party) {
				return variabilityNormal(0.,1.,seatIndex,party,uint32_t(VariabilityTag::CoalitionPartnerLeakage));
			};
			auto& scenario = coalitionScenarios[seatIndex];
			scenario.leakage = CoalitionPreference::sample(
				run.pastSeatResults[seatIndex].nationalTppReference,normal(Mp::Two),normal(run.natPartyIndex));
			scenario.opponentDifference = variabilityNormal(0.,CoalitionPreference::OpponentDifferenceSd,
				seatIndex,0,uint32_t(VariabilityTag::CoalitionOpponentDifference));
		}
	}
	allocateMajorPartyFpsWithCompatibleTpp();
	if (hasInvalidValues("After corrections")) {
		throw InvalidIteration();
	}
}

void SimulationIteration::determineSeatTpp(int seatIndex)
{
	Seat const& seat = run.seatLookup.seat(seatIndex);
	const double tppPrev = seat.tppMargin + 50.0;
	if (!std::isfinite(tppPrev) || tppPrev <= 0.0 || tppPrev >= 100.0) {
		throw std::runtime_error(
			"Seat " + seat.name +
				" must have a previous TPP strictly between 0 and 100.");
	}
	double transformedTpp = transformVoteShare(tppPrev);
	const double elasticity = run.seatParameters[seatIndex].elasticity;
	// float trend = run.seatParameters[seatIndex].trend;
	const double volatility = run.seatParameters[seatIndex].volatility;
	// Save effects so we can record them for the display
	const int regionIndex = run.seatLookup.region(seatIndex);
	if (regionIndex == RegionCollection::InvalidIndex) {
		throw std::runtime_error(
			"Seat " + seat.name + " refers to a region that does not exist.");
	}
	const double thisRegionSwing = regionSwing.at(regionIndex);
	const double elasticitySwing = (elasticity - 1.0) * thisRegionSwing;
	const double localEffects = run.seatPartyOneTppModifier[seatIndex];
	const double previousSwingEffect = run.seatPreviousTppSwing[seatIndex] * run.tppSwingFactors.previousSwingModifier;
	const double federalSwingEffect = fedStateCorrelation * seat.transposedTppSwing * logitDeriv(tppPrev);
	const double byElectionEffect = run.tppSwingFactors.byElectionSwingModifier * seat.byElectionSwing * logitDeriv(tppPrev);

	double thirdPartyExhaustEffect = 0.0;
	// Adjust the TPP to take into account exhaustion under OPV from aligned 3rd-party candidates
	// This code should at some point be adjusted to generalise for other seats
	if (seat.name == "Kiama" && run.getTermCode() == "2023nsw") {
		const double indShare = seatFpVoteShare[seatIndex][run.indPartyIndex];
		// Assumes that this IND takes votes 80/20 from LNP/ALP and 50% then exhaust
		double bias = basicTransformedSwing(0.8, variabilityNormal(0.0, 0.15, 0, 0, uint32_t(VariabilityTag::KiamaBias)));
		double exhaustRate = basicTransformedSwing(0.5, variabilityNormal(0.0, 0.15, 0, 0, uint32_t(VariabilityTag::KiamaExhaust)));
		const double alpBase = tppPrev - indShare * ((1.0 - bias) * exhaustRate);
		const double lnpBase = (100.0 - tppPrev) - indShare * (bias * exhaustRate);
		const double exhaustedTotal = alpBase + lnpBase;
		if (exhaustedTotal > 0.0) {
			const double alpNew = alpBase / exhaustedTotal * 100.0;
			thirdPartyExhaustEffect = alpNew - tppPrev;
		}
	}
	transformedTpp += thisRegionSwing + elasticitySwing;
	// Add modifiers for known local effects
	transformedTpp += localEffects;
	// Remove the average local modifier across the region
	// Only do this for federal elections since we don't have regional swing estimates otherwise
	if (run.regionCode == "fed") {
		transformedTpp -= run.regionLocalModifierAverage.at(regionIndex);
	}
	transformedTpp += previousSwingEffect;
	transformedTpp += federalSwingEffect;
	transformedTpp += byElectionEffect;
	transformedTpp += thirdPartyExhaustEffect;
	// All non-polling factors taken into account, so now adjust towards available seat polls
	const double MrpPollWeight = 0.1;
	double mrpPollEffect = MrpPollWeight * (run.seatTppMrpPolls[seatIndex] ? run.seatTppMrpPolls[seatIndex] - detransformVoteShare(transformedTpp) : 0.0);
	transformedTpp += mrpPollEffect;
	const double PollWeight = (run.regionCode == "fed") ? 0.23 : 0.345;
	double pollEffect = PollWeight * (run.seatTppPolls[seatIndex] ? run.seatTppPolls[seatIndex] - detransformVoteShare(transformedTpp) : 0.0);
	transformedTpp += pollEffect;
	// All fixed factors taken to account, add random factors
	// Both named seats and unknown seats receive a final transformed-scale SD
	// from this election's past-only calibration. Generic padding is already
	// included there; the old 75/25 blend would count it a second time.
	double swingDeviation = volatility;
	double kurtosis = run.tppSwingFactors.swingKurtosis;
	// Add random noise to the new margin of this seat
	double quantile = variabilityUniform(0.0, 1.0, seatIndex, 0, uint32_t(VariabilityTag::SeatTpp));
	transformedTpp += rng.flexibleDist(0.0, swingDeviation, swingDeviation, kurtosis, kurtosis, quantile);
	partyOneNewTppMargin[seatIndex] = detransformVoteShare(transformedTpp) - 50.0;


	const double totalFixedEffects = thisRegionSwing + elasticitySwing + localEffects + previousSwingEffect +
		federalSwingEffect + byElectionEffect + thirdPartyExhaustEffect;
	const double fixedSwingSize = detransformVoteShare(transformVoteShare(tppPrev) + totalFixedEffects) - tppPrev;
	// These display attributions use one common conversion back to raw TPP
	// points. They are intentionally approximate: nonlinear scaling and later
	// post-processing mean exact marginal effects would depend on application
	// order. A sequential attribution could replace this if greater precision
	// becomes useful.
	// Use the limiting inverse-logit derivative when fixed effects cancel
	// exactly; dividing 0 by 0 here previously contaminated the diagnostics.
	const double transformFactor = std::abs(totalFixedEffects) > 0.000001 ?
		fixedSwingSize / totalFixedEffects :
		1.0 / logitDeriv(tppPrev);
	seatRegionSwing[seatIndex] += double(thisRegionSwing * transformFactor);
	seatElasticitySwing[seatIndex] += double(elasticitySwing * transformFactor);
	seatLocalEffects[seatIndex] += double(localEffects * transformFactor);
	seatPreviousSwingEffect[seatIndex] += double(previousSwingEffect * transformFactor);
	seatFederalSwingEffect[seatIndex] += double(federalSwingEffect * transformFactor);
	seatByElectionEffect[seatIndex] += double(byElectionEffect * transformFactor);
	seatThirdPartyExhaustEffect[seatIndex] += double(thirdPartyExhaustEffect * transformFactor);
	seatPollEffect[seatIndex] += double(pollEffect * transformFactor);
	seatMrpPollEffect[seatIndex] += double(mrpPollEffect * transformFactor);
}

void SimulationIteration::correctSeatTppSwings()
{
	if (run.regionCode == "fed") {
		for (int regionIndex = 0; regionIndex < project.regions().count(); ++regionIndex) {
			// Make sure that the sum of seat TPPs is actually equal to the samples' overall TPP.
			double totalSwing = 0.0;
			double totalTurnout = 0.0;
			double unweightedSwing = 0.0;
			int seatCount = 0;
			for (int seatIndex : run.seatLookup.regionSeats(regionIndex)) {
				Seat const& seat = run.seatLookup.seat(seatIndex);
				double const swing = double(partyOneNewTppMargin[seatIndex] - seat.tppMargin);
				double const turnout = std::max<double>(
					double(run.pastSeatResults[seatIndex].turnoutCount), 0.0);
				double turnoutScaledSwing = swing * turnout;
				totalSwing += turnoutScaledSwing;
				totalTurnout += turnout;
				unweightedSwing += swing;
				++seatCount;
			}
			if (!seatCount) continue;
			// Previous turnout normally provides the weights. Equal seat weighting
			// keeps incomplete historical input finite and internally consistent.
			double averageSwing = totalTurnout > 0.0 ?
				totalSwing / totalTurnout :
				unweightedSwing / double(seatCount);
			double swingAdjust = regionSwing[regionIndex] - double(averageSwing);
			for (int seatIndex : run.seatLookup.regionSeats(regionIndex)) {
				partyOneNewTppMargin[seatIndex] = (predictorCorrectorTransformedSwing<double>(partyOneNewTppMargin[seatIndex] + 50.0, swingAdjust) - 50.0);
			}
		}
	}
	// Now fix seats to the nation tpp as the above calculation doesn't always do this
	double totalTpp = 0.0;
	double totalTurnout = 0.0;
	double unweightedTpp = 0.0;
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		double const seatTpp = double(partyOneNewTppMargin[seatIndex] + 50.0);
		double const turnout = std::max<double>(
			double(run.pastSeatResults[seatIndex].turnoutCount), 0.0);
		double turnoutScaledTpp = seatTpp * turnout;
		totalTpp += turnoutScaledTpp;
		totalTurnout += turnout;
		unweightedTpp += seatTpp;
	}
	if (project.seats().count() == 0) return;
	double averageTpp = totalTurnout > 0.0 ?
		double(totalTpp / totalTurnout) :
		double(unweightedTpp / double(project.seats().count()));
	double swingAdjust = iterationOverallTpp - averageTpp;
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		partyOneNewTppMargin[seatIndex] = (predictorCorrectorTransformedSwing<double>(partyOneNewTppMargin[seatIndex] + 50.0, swingAdjust) - 50.0);
	}
}

void SimulationIteration::determineSeatInitialFp(int seatIndex)
{
	Seat const& seat = run.seatLookup.seat(seatIndex);
	int const incumbentPartyIndex =
		project.parties().idToIndex(seat.incumbent);
	int const challengerPartyIndex =
		project.parties().idToIndex(seat.challenger);
	if (!seat.tcpChange.empty() &&
		challengerPartyIndex == PartyCollection::InvalidIndex) {
		throw std::runtime_error(
			"Seat " + seat.name +
				" has TCP-change adjustments but no valid challenger.");
	}
	std::string const challengerCode =
		challengerPartyIndex == PartyCollection::InvalidIndex ?
		std::string() :
		project.parties().viewByIndex(challengerPartyIndex).abbreviation;

	// add any "prominent minors" to seat results so that they can be processed.
	// also keep a record of the party indices.
	for (auto const& minorParty : run.seatProminentMinors[seatIndex]) {
		if (!pastSeatResults[seatIndex].fpVotePercent.contains(minorParty)) {
			// make sure a prominent candidate clears the threshold to not be counted as
			// a generic populist if the party didn't run here before.
			pastSeatResults[seatIndex].fpVotePercent[minorParty] = detransformVoteShare(run.indEmergence.fpThreshold + 0.01);
		}
	}
	auto tempPastResults = pastSeatResults[seatIndex].fpVotePercent;
	// Ordinarily all starting primaries come from the preceding election.
	// Labor skipped Narracan's supplementary election, so that ballot is
	// a poor guide to the major/Greens mix once Labor returns. Seed these
	// three candidates with the 2018 results on the current boundaries
	// (ABC Victorian redistribution, 2021, p. 59). Keep the supplementary
	// count for other candidates, turnout and historical preference evidence.
	// These seeds are balanced later and never become reported vote counts.
	bool const use2018Primaries = seat.name == "Narracan" && run.getTermCode() == "2026vic";
	if (use2018Primaries) {
		tempPastResults[Mp::One] = 31.9;
		tempPastResults[Mp::Two] = 55.6;
		if (run.grnPartyIndex >= 0) tempPastResults[run.grnPartyIndex] = 6.0;
	}

	for (auto [partyIndex, voteShare] : tempPastResults) {
		// Carry a historical independent forward only when that campaign could
		// still be running. New named and generic independents are generated
		// separately below; unrelated IND ballot entries must not inherit the
		// previous principal candidate's support or possible-recontest tail.
		if (partyIndex == run.indPartyIndex &&
			!IndependentCandidacy::usePreviousResult(
				!run.runningParties[seatIndex].empty(),
				incumbentPartyIndex == run.indPartyIndex,
				seat.previousIndRunning)) {
			continue;
		}
		if (partyIndex != 0 && partyIndex != 1 && seat.tcpChange.size()) {
			// reduce incumbent fp by the tcp-change vs challenger (to account for redistributions)
			if (partyIndex == incumbentPartyIndex &&
				seat.tcpChange.contains(challengerCode)) {
				voteShare = predictorCorrectorTransformedSwing<double>(
					voteShare, -seat.tcpChange.at(challengerCode));
			}
			else if (partyIndex == challengerPartyIndex &&
				seat.tcpChange.contains(challengerCode)) {
				voteShare = predictorCorrectorTransformedSwing<double>(
					voteShare, seat.tcpChange.at(challengerCode));
			}
		}
		bool isNational = partyIndex >= Mp::Others && contains(project.parties().viewByIndex(partyIndex).officialCodes, std::string("NAT"));
		if (isNational) {
			// For now, count Nationals primaries as Liberal/Coalition
			// They will be reallocated at a later stage
			seatFpVoteShare[seatIndex][Mp::Two] += voteShare;
			continue;
		}
		bool effectiveGreen = partyIndex >= Mp::Others && contains(project.parties().viewByIndex(partyIndex).officialCodes, std::string("GRN"));
		if (!overallFpSwing.contains(partyIndex)) effectiveGreen = false;
		bool effectiveIndependent = partyIndex >= Mp::Others && contains(project.parties().viewByIndex(partyIndex).officialCodes, std::string("IND"));
		// A strong historical candidate whose party has no separate current
		// trend is treated as a quasi-independent. These candidates are often
		// personally established and only nominally aligned with a minor party.
		if (!overallFpSwing.contains(partyIndex)) effectiveIndependent = true;
		if (transformVoteShare(voteShare) < run.indEmergence.fpThreshold) effectiveIndependent = false;
		bool effectivePopulist = partyIndex >= Mp::Others && !effectiveGreen && !effectiveIndependent &&
			(overallFpSwing.contains(partyIndex) || contains(run.seatProminentMinors[seatIndex], partyIndex));
		if (effectiveGreen) {
			// Compare the statewide Greens primary with the same election as
			// their local starting share (10.71% statewide in Victoria in 2018).
			auto const comparisonStateFp = use2018Primaries ? std::optional<double>(10.71) : std::nullopt;
			determineSpecificPartyFp(seatIndex, partyIndex, voteShare, run.greensSeatStatistics,
				run.missingGreensFpMedian[seatIndex], comparisonStateFp);
		}
		// Independents use the continuing-candidate model when incumbent,
		// confirmed, or sampled as a possible recontest before the ballot is
		// known. Unconfirmed recontests are phased out below; the ballot check
		// above excludes them altogether once candidacy is configured.
		else if (effectiveIndependent && (
				incumbentPartyIndex == partyIndex ||
				contains(run.seatProminentMinors[seatIndex], partyIndex) ||
				partyIndex == run.indPartyIndex
			)) {
			determineSpecificPartyFp(seatIndex, partyIndex, voteShare, run.indSeatStatistics);
		}
		else if (effectivePopulist) {
			determinePopulistFp(seatIndex, partyIndex, voteShare);
		}
		else if (partyIndex >= Mp::Others) {
			continue;
		}
		if (partyIndex == OthersIndex) {
			if (run.runningParties[seatIndex].size() && !contains(run.runningParties[seatIndex], OthersCode)) continue;
		}
		// Note: this means major party vote shares get passed on as-is
		seatFpVoteShare[seatIndex][partyIndex] += voteShare;
	}

	determineSeatEmergingParties(seatIndex);

	if (seat.confirmedProminentIndependent && !seat.previousIndRunning) {
		determineSeatConfirmedInds(seatIndex);
	}

	determineSeatEmergingInds(seatIndex);

	determineSeatOthers(seatIndex);

	adjustForFpCorrelations(seatIndex);

	// Helps to effect minor party crowding, i.e. if too many minor parties
	// rise in their fp vote, then they're all reduced a bit more than if only one rose.
	prepareFpsForNormalisation(seatIndex);

	normaliseSeatFp(seatIndex);
}

void SimulationIteration::determineSpecificPartyFp(
	int seatIndex,
	int partyIndex,
	double& voteShare,
	SimulationRun::SeatStatistics const& seatStatistics,
	std::optional<double> missingGreensMedian, std::optional<double> comparisonStateFp)
{
	Seat const& seat = run.seatLookup.seat(seatIndex);
	int const incumbentPartyIndex = project.parties().idToIndex(seat.incumbent);
	bool const returningUnsuccessfulIndependent =
		partyIndex == run.indPartyIndex && seat.previousIndRunning;
	bool const unconfirmedPreviousIndependent =
		partyIndex == run.indPartyIndex &&
		incumbentPartyIndex != run.indPartyIndex &&
		!seat.confirmedProminentIndependent &&
		!returningUnsuccessfulIndependent;

	if (run.runningParties[seatIndex].size() && partyIndex >= Mp::Others &&
		!contains(run.runningParties[seatIndex], project.parties().viewByIndex(partyIndex).abbreviation)) {
		voteShare = 0.0;
		return;
	}
	if (partyIndex == run.indPartyIndex &&
		seat.confirmedProminentIndependent &&
		!returningUnsuccessfulIndependent) {
		// this case will be handled by the "confirmed independent" logic instead
		voteShare = 0.0;
		return;
	}
	// A returning candidate's observed primary already captures the profile
	// represented by minor viability; multiplying it would count that twice.
	double minorViability = returningUnsuccessfulIndependent ? 0.0 : getAt(
		run.seatMinorViability[seatIndex], partyIndex, 0.0);
	double minorVoteMod = MinorPartyFpMath::viabilityMultiplier(minorViability);
	double const modifiedVoteShare = std::clamp<double>(
		missingGreensMedian.value_or(voteShare) * minorVoteMod, 0.01, 99.0);

	double transformedFp = transformVoteShare(modifiedVoteShare);
	if (missingGreensMedian) {
		// A new local candidacy has no last-election vote from which to
		// calculate a swing or a recontest rate. The ballot or this draw's
		// contest selection determines whether anyone stands. Conditional on
		// standing, sample around the prepared current-election estimate.
		// Statewide FP reconciliation and live booth evidence still follow.
		if (!seatContested.at(partyIndex)[seatIndex]) {
			voteShare = 0.0;
			return;
		}
		double const variation = variabilityNormal(0.0, GreensFpPrior::TransformedSd,
			seatIndex, partyIndex, uint32_t(VariabilityTag::MinorQuantile));
		voteShare = specificPartyFpWithLocalEvidence(
			seatIndex, partyIndex, transformedFp, variation, minorVoteMod);
		return;
	}
	double seatStatisticsExact = (std::clamp<double>(transformedFp, seatStatistics.scaleLow, seatStatistics.scaleHigh)
		- seatStatistics.scaleLow) / seatStatistics.scaleStep;
	int seatStatisticsLower = int(std::floor(seatStatisticsExact));
	double seatStatisticsMix = seatStatisticsExact - double(seatStatisticsLower);
	using StatType = SimulationRun::SeatStatistics::TrendType;
	// At the upper scale point the mix factor is zero, so no following
	// element is needed.
	auto getMixedStat = [&](StatType statType) {
		auto const& values = seatStatistics.trend[int(statType)];
		double const lower = values[seatStatisticsLower];
		if (seatStatisticsMix == 0.0) return lower;
		return mix(
			lower,
			values[seatStatisticsLower + 1],
			seatStatisticsMix);
	};
	double recontestRateMixed = getMixedStat(StatType::RecontestRate);
	double recontestIncumbentRateMixed = getMixedStat(StatType::RecontestIncumbentRate);
	double timeToElectionFactor = std::clamp<double>(
		1.78 - 0.26 * std::log(double(std::max<double>(daysToElection, 1))),
		0.0, 1.0);

	if (incumbentPartyIndex == partyIndex) {
		recontestRateMixed += recontestIncumbentRateMixed;
		// rough, un-empirical estimate of higher recontest rates with less time before election
		recontestRateMixed += (1.0 - recontestRateMixed) * timeToElectionFactor;
		// independents who have publically confirmed they are recontesting are given a much higher chance of
		// actually running, but not 100% as unforeseen events may occur
		if (seat.incumbentRecontestConfirmed) recontestRateMixed = 0.9 + 0.1 * recontestRateMixed;
	}
	else if (returningUnsuccessfulIndependent) {
		// Match the existing treatment of an announced prominent independent.
		recontestRateMixed = 0.9 + 0.1 * recontestRateMixed;
	}
	else if (unconfirmedPreviousIndependent) {
		// A previous candidate becomes progressively less likely to return if they
		// remain unannounced as polling day approaches.
		constexpr double RecontestPhaseOutStartDays = 180.0;
		constexpr double RecontestPhaseOutEndDays = 30.0;
		constexpr double MinimumUnconfirmedRecontestShare = 0.1;
		double const phaseOut = std::clamp<double>(
			(RecontestPhaseOutStartDays - double(daysToElection)) /
				(RecontestPhaseOutStartDays - RecontestPhaseOutEndDays),
			0.0, 1.0);
		recontestRateMixed *= mix(
			1.0, MinimumUnconfirmedRecontestShare, phaseOut);
	}
	if (run.runningParties[seatIndex].size() && partyIndex >= Mp::Others &&
		contains(run.runningParties[seatIndex], project.parties().viewByIndex(partyIndex).abbreviation)) {
		// For the historical IND slot, eligibility was checked before this
		// calculation. Here ballot presence confirms an eligible campaign,
		// rather than turning a different independent into the old candidate.
		recontestRateMixed = 1.0;
	}
	if (run.runningParties[seatIndex].size() && partyIndex == OthersIndex &&
		(contains(run.runningParties[seatIndex], OthersCode) ||
			contains(run.runningParties[seatIndex], std::string("IND")))) {
		recontestRateMixed = 1.0;
	}
	recontestRateMixed = std::clamp<double>(recontestRateMixed, 0.0, 1.0);
	// also, should some day handle retirements for minor parties that would be expected to stay competitive
	double recontestRateCheck = variabilityUniform(
		0.0, 1.0, seatIndex, partyIndex,
		uint32_t(VariabilityTag::RecontestRateCheck));
	if (recontestRateCheck > recontestRateMixed ||
		(seat.retirement && partyIndex == incumbentPartyIndex &&
			!overallFpTarget.contains(partyIndex))) {
		voteShare = 0.0;
		return;
	}
	double swingMultiplierMixed = getMixedStat(StatType::SwingCoefficient);
	double sophomoreMixed = getMixedStat(StatType::SophomoreCoefficient);
	double offsetMixed = getMixedStat(StatType::Offset);
	double lowerRmseMixed = getMixedStat(StatType::LowerRmse);
	double upperRmseMixed = getMixedStat(StatType::UpperRmse);
	double lowerKurtosisMixed = getMixedStat(StatType::LowerKurtosis);
	double upperKurtosisMixed = getMixedStat(StatType::UpperKurtosis);
	if (overallFpSwing.contains(partyIndex)) {
		double const swing = comparisonStateFp
			? overallFpTarget.at(partyIndex) - *comparisonStateFp : overallFpSwing[partyIndex];
		transformedFp += swingMultiplierMixed * swing;
	}

	transformedFp += offsetMixed;

	if (seat.sophomoreCandidate && project.parties().idToIndex(seat.incumbent) == partyIndex) {
		transformedFp += sophomoreMixed;
	}
	double quantile = partyIndex == run.indPartyIndex ?
		variabilityBeta(indAlpha, indBeta, seatIndex, partyIndex, uint32_t(VariabilityTag::MinorQuantile)) :
		variabilityUniform(0.0, 1.0, seatIndex, partyIndex, uint32_t(VariabilityTag::MinorQuantile));
	double variableVote = rng.flexibleDist(0.0, lowerRmseMixed, upperRmseMixed, lowerKurtosisMixed, upperKurtosisMixed, quantile);
	double const regularVoteShare = specificPartyFpWithLocalEvidence(
		seatIndex, partyIndex, transformedFp, variableVote, minorVoteMod);

	if (partyIndex == run.indPartyIndex &&
		incumbentPartyIndex != run.indPartyIndex &&
		!returningUnsuccessfulIndependent) {
		// Add potential re-runs under "Emerging Independent" instead
		voteShare = 0.0;
		seatFpVoteShare[seatIndex][EmergingIndIndex] = regularVoteShare;
	}
	else {
		voteShare = regularVoteShare;
	}
}

// Combine the seat's initial estimate and its sampled variation (both on the
// transformed FP scale) with candidate prominence, betting odds and local polls.
// Both a returning party and a Greens candidate with an older or generic prior
// pass through this step once. The returned share is a percentage of formal
// first preferences before statewide reconciliation and live count integration.
double SimulationIteration::specificPartyFpWithLocalEvidence(int seatIndex, int partyIndex,
	double transformedFp, double localVariation, double minorVoteMod) const
{
	auto const& seat = run.seatLookup.seat(seatIndex);
	if (partyIndex >= Mp::Others && contains(run.seatProminentMinors[seatIndex], partyIndex))
	{
		transformedFp += variabilityUniform(0.0, 15.0, seatIndex, partyIndex, uint32_t(VariabilityTag::ProminentMinorPreBonus));
	}

	constexpr double OddsWeight = 0.6;
	if (run.oddsCalibrationMeans.contains({ seatIndex, partyIndex })) {
		transformedFp = run.oddsCalibrationMeans.at({seatIndex, partyIndex});
	}
	else if (run.oddsFinalMeans.contains({ seatIndex, partyIndex })) {
		transformedFp = mix(transformedFp, run.oddsFinalMeans.at({seatIndex, partyIndex}), OddsWeight);
	}
	transformedFp += localVariation;
	// Update generated local support with this named party's FP polls. Keep
	// IND's existing eligibility: confirmed new candidates are handled separately,
	// and only returning unsuccessful INDs use polls at this point. All candidate
	// and recontest checks above still apply before any poll can affect a draw.
	if (partyIndex != run.indPartyIndex || seat.previousIndRunning) {
		transformedFp = applySeatFpPolls(
			seatIndex, partyIndex, transformedFp);
	}

	// Model can't really deal with the libs not existing (=> large OTH vote) in Richmond 2018
	// so likely underestimates GRN fp support here. This is a temporary workaround to bring in line
	// with other seats expecting a small ~3% TCP swing to greens, hopefully will find a better fix for this later.
	if (partyIndex == 2 && seat.name == "Richmond" && run.getTermCode() == "2022vic") {
		transformedFp += 5.5;
	}

	double regularVoteShare = detransformVoteShare(transformedFp);

	if (partyIndex >= Mp::Others && contains(run.seatProminentMinors[seatIndex], partyIndex)) {
		regularVoteShare = predictorCorrectorTransformedSwing<double>(
			regularVoteShare,
			(1.0 - std::clamp<double>(regularVoteShare / ProminentMinorFlatBonusThreshold, 0.0, 1.0))
			* ProminentMinorFlatBonus * minorVoteMod
		);
		double uniform1 = variabilityUniform(0.0, 1.0, seatIndex, partyIndex, uint32_t(VariabilityTag::ProminentMinorBonus1));
		double uniform2 = variabilityUniform(0.0, 1.0, seatIndex, partyIndex, uint32_t(VariabilityTag::ProminentMinorBonus2));
		regularVoteShare = predictorCorrectorTransformedSwing<double>(
			regularVoteShare, uniform1 * uniform2 * ProminentMinorBonusMax * minorVoteMod * minorVoteMod
		);
	}

	constexpr double MaxSpecificPartyFpShare = 99.0;
	return std::min<double>(regularVoteShare, MaxSpecificPartyFpShare);
}

// Connect one generated seat/party share to its prepared local poll evidence.
// SeatFpPolls.h explains the common weighting and IND-only reading adjustment.
// Named parties retain ordinary statewide FP reconciliation after this update:
// local polls relocate statewide support rather than setting a new statewide
// target. Applying the blend again in reconciliation would count it repeatedly.
double SimulationIteration::applySeatFpPolls(
	int seatIndex, int partyIndex, double transformedVoteShare) const
{
	auto const& polls = run.seatFpPolls[seatIndex];
	if (polls.empty()) return transformedVoteShare;
	return SeatFpPolls::apply(
		polls, partyIndex, transformedVoteShare,
		run.oddsCalibrationMeans.contains({seatIndex, partyIndex}));
}

void SimulationIteration::determinePopulistFp(int seatIndex, int partyIndex, double& voteShare)
{
	Seat const& seat = run.seatLookup.seat(seatIndex);
	if (run.runningParties[seatIndex].size() && partyIndex >= Mp::Others &&
		!contains(run.runningParties[seatIndex], project.parties().viewByIndex(partyIndex).abbreviation)) {
		voteShare = 0.0;
		return;
	}
	bool prominent = partyIndex >= Mp::Others && contains(seat.prominentMinors, project.parties().viewByIndex(partyIndex).abbreviation);
	double partyFp = overallFpTarget[partyIndex];
	if (partyFp == 0.0 && !prominent) {
		voteShare = 0.0;
		return;
	}

	if (seatContested.contains(partyIndex)) {
		if (!seatContested[partyIndex][seatIndex] && !prominent && project.parties().idToIndex(seat.incumbent) != partyIndex) {
			voteShare = 0.0;
			return;
		}
	}

	constexpr double OddsWeight = 0.9;
	const double ProminentPopulistBaseFp = transformVoteShare(15.0);
	double effectivePartyFp = partyFp;
	if (run.oddsCalibrationMeans.contains({ seatIndex, partyIndex })) {
		effectivePartyFp = detransformVoteShare(run.oddsCalibrationMeans.at({seatIndex, partyIndex}));
	}
	else if (run.oddsFinalMeans.contains({ seatIndex, partyIndex })) {
		effectivePartyFp = detransformVoteShare(mix(ProminentPopulistBaseFp, run.oddsFinalMeans.at({seatIndex, partyIndex}), OddsWeight));
	}

	double seatModifier = partyFp ? calculateEffectiveSeatModifier(seatIndex, partyIndex) : 1.0;
	double adjustedModifier = std::max<double>(0.2, seatModifier * (fpModificationAdjustment.contains(partyIndex) ? fpModificationAdjustment[partyIndex] : 1.0));
	double incumbentFp = project.parties().idToIndex(seat.incumbent) == partyIndex ? voteShare : 0.0;
	// Add the configured candidate-profile assessment to this local baseline.
	// Greens and independent-style candidates already use the same scale in
	// determineSpecificPartyFp; the centrist/populist path previously omitted it.
	// Keep candidacy, the statewide target and its geographic modifier unchanged.
	// Polls below can then moderate this profile-based support estimate.
	// Anonymous emerging groups and any IND taking this path retain their
	// existing behaviour; IND eligibility/scaling belongs to its existing paths.
	bool const namedMinorParty =
		partyIndex >= Mp::Others && partyIndex != run.indPartyIndex;
	double const minorViability = namedMinorParty ? getAt(
		run.seatMinorViability[seatIndex], partyIndex, 0.0) : 0.0;
	double const modifiedFp = MinorPartyFpMath::populistBaseline(
		effectivePartyFp, adjustedModifier, incumbentFp, minorViability);

	double transformedFp = transformVoteShare(modifiedFp);

	int const regionIndex = run.seatLookup.region(seatIndex);
	if (run.regionFpSwingDeviations.contains(partyIndex)) {
		transformedFp += getAt(
			run.regionFpSwingDeviations.at(partyIndex), regionIndex, 0.0);
	}
	// The Victorian trial shifts the centre of the local One Nation draw using
	// federal booth evidence. The local variation and any seat poll still act
	// on this estimate. Later reconciliation uses the same statewide FP target.
	if (run.oneNationDistrictFpParty == partyIndex) {
		transformedFp += run.oneNationDistrictFpOffsets[seatIndex];
	}

	double populism = centristPopulistFactor[partyIndex];
	double lowerRmse = mix(run.centristStatistics.lowerRmse, run.populistStatistics.lowerRmse, populism);
	double upperRmse = mix(run.centristStatistics.upperRmse, run.populistStatistics.upperRmse, populism);
	double lowerKurtosis = mix(run.centristStatistics.lowerKurtosis, run.populistStatistics.lowerKurtosis, populism);
	double upperKurtosis = mix(run.centristStatistics.upperKurtosis, run.populistStatistics.upperKurtosis, populism);

	double quantile = variabilityUniform(
		0.0, 1.0, seatIndex, partyIndex,
		uint32_t(VariabilityTag::PopulistFp));
	transformedFp += rng.flexibleDist(0.0, lowerRmse, upperRmse, lowerKurtosis, upperKurtosis, quantile);
	// Named populist/centrist parties use the same local poll blend as Greens
	// and independents. This follows the presence checks and local variation,
	// before conversion back to percentages and the usual seat normalization.
	// Retain IND's existing call sites even if a weak historical independent
	// reaches this generator instead of the continuing-candidate calculation.
	if (partyIndex != run.indPartyIndex) {
		transformedFp = applySeatFpPolls(seatIndex, partyIndex, transformedFp);
	}

	double regularVoteShare = detransformVoteShare(transformedFp);

	if (prominent) {
		double uniform1 = variabilityUniform(0.0, 1.0, seatIndex, partyIndex, uint32_t(VariabilityTag::ProminentPopulistBonus1));
		double uniform2 = variabilityUniform(0.0, 1.0, seatIndex, partyIndex, uint32_t(VariabilityTag::ProminentPopulistBonus2));
		regularVoteShare = MinorPartyFpMath::prominentPopulistFp(
			regularVoteShare, minorViability, uniform1, uniform2);
	}

	voteShare = regularVoteShare;
}

void SimulationIteration::determineSeatConfirmedInds(int seatIndex)
{
	Seat const& seat = run.seatLookup.seat(seatIndex);
	bool ballotConfirmed = contains(run.runningParties[seatIndex], project.parties().viewByIndex(run.indPartyIndex).abbreviation);
	if (run.runningParties[seatIndex].size() && !ballotConfirmed) {
		return;
	}
	if (!seat.confirmedProminentIndependent) return;
	double indContestRate = run.indEmergence.baseRate;
	bool isFederal = run.regionCode == "fed";
	if (isFederal) indContestRate += run.indEmergence.fedRateMod;
	typedef SimulationRun::SeatType ST;
	bool isRural = run.seatTypes[seatIndex] == ST::Rural;
	bool isProvincial = run.seatTypes[seatIndex] == ST::Provincial;
	bool isOuterMetro = run.seatTypes[seatIndex] == ST::OuterMetro;
	if (isRural) indContestRate += run.indEmergence.ruralRateMod;
	if (isProvincial) indContestRate += run.indEmergence.provincialRateMod;
	if (isOuterMetro) indContestRate += run.indEmergence.outerMetroRateMod;
	double prevOthers = run.pastSeatResults[seatIndex].prevOthers;
	indContestRate += run.indEmergence.prevOthersRateMod * prevOthers;
	indContestRate = 0.9 + 0.1 * indContestRate;
	if (ballotConfirmed) indContestRate = 1.0;
	if (std::max<double>(0.01, indContestRate) > variabilityUniform(0.0, 1.0, seatIndex, 0, uint32_t(VariabilityTag::ConfirmedIndsContestRate))) {
		double rmse = run.indEmergence.voteRmse;
		double kurtosis = run.indEmergence.voteKurtosis;
		double interceptSize = run.indEmergence.voteIntercept - run.indEmergence.fpThreshold;
		if (std::abs(interceptSize) < 0.000001) {
			throw std::runtime_error(
				"Independent-emergence vote intercept must differ from its FP threshold.");
		}
		if (isFederal) rmse *= (1.0 + run.indEmergence.fedVoteCoeff / interceptSize);
		if (isRural) rmse *= (1.0 + run.indEmergence.ruralVoteCoeff / interceptSize);
		if (isProvincial) rmse *= (1.0 + run.indEmergence.provincialVoteCoeff / interceptSize);
		if (isOuterMetro) rmse *= (1.0 + run.indEmergence.outerMetroVoteCoeff / interceptSize);
		double prevOthersCoeff = run.indEmergence.prevOthersVoteCoeff * prevOthers;
		rmse *= (1.0 + prevOthersCoeff / interceptSize);
		rmse = (rmse * 0.5 + run.indEmergence.voteRmse * 0.5) * 1.2;
		// increased vote share prospect for inds with more viability
		if (run.seatMinorViability[seatIndex].contains(run.indPartyIndex)) {
			rmse *= MinorPartyFpMath::viabilityMultiplier(
				run.seatMinorViability[seatIndex].at(run.indPartyIndex));
		}
		if (project.parties().idToIndex(seat.incumbent) == Mp::One) {
			rmse *= 1.1;
		}
		rmse = std::max<double>(rmse, 0.0);
		double quantile = variabilityBeta(indAlpha, indBeta, seatIndex, run.indPartyIndex, uint32_t(VariabilityTag::ConfirmedIndVariation)) * 0.5 + 0.5;
		double variableVote = std::abs(
			rng.flexibleDist(
				0.0, rmse, rmse, kurtosis, kurtosis, quantile));
		double transformedVoteShare = variableVote + run.indEmergence.fpThreshold;

		constexpr double OddsWeight = 0.6;
		double adjustedWeight = seat.name == "Kiama" && run.getTermCode() == "2023nsw" ? 1.0 : OddsWeight;
		constexpr double oddsBasedVariation = 20.0;
		if (run.oddsCalibrationMeans.contains({ seatIndex, run.indPartyIndex })) {
			const double voteShareCenter = run.oddsCalibrationMeans.at({seatIndex, run.indPartyIndex});
			transformedVoteShare = variabilityNormal(
				voteShareCenter, oddsBasedVariation, seatIndex, 0, uint32_t(VariabilityTag::ConfirmedIndsOddsCalibration)
			);
		}
		// else, because if we're calibrating betting results we don't want seat polls to interfere with that 
		else {
			if (run.oddsFinalMeans.contains({ seatIndex, run.indPartyIndex })) {
				if (adjustedWeight > variabilityUniform(0.0, 1.0, seatIndex, 0, uint32_t(VariabilityTag::ConfirmedIndsOddsWeightCheck))) {
					const double voteShareCenter = run.oddsFinalMeans.at({seatIndex, run.indPartyIndex});
					double oddsBasedVoteShare = variabilityNormal(
						voteShareCenter, oddsBasedVariation, seatIndex, 0, uint32_t(VariabilityTag::ConfirmedIndsOddsBasedShare)
					);
					transformedVoteShare = oddsBasedVoteShare;
				}
			}
			transformedVoteShare = applySeatFpPolls(
				seatIndex, run.indPartyIndex, transformedVoteShare);
		}

		constexpr double MaxSpecificPartyFpShare = 99.0;
		double const independentVoteShare = std::min<double>(
			detransformVoteShare(transformedVoteShare),
			MaxSpecificPartyFpShare);
		seatFpVoteShare[seatIndex][run.indPartyIndex] = std::max<double>(
			seatFpVoteShare[seatIndex][run.indPartyIndex],
			independentVoteShare);
	}
}

void SimulationIteration::determineSeatEmergingInds(int seatIndex)
{
	// For an emerging ind to be allowed must have one of the following:
	//  -final ballot is not available yet
	//  -at least two inds in the seat
	//  -one ind that isn't confirmed
	bool ballotConfirmed = run.indCount[seatIndex] >= 2 || (run.indCount[seatIndex] >= 1 && !seatFpVoteShare[seatIndex].contains(run.indPartyIndex));
	if (run.runningParties[seatIndex].size() && !ballotConfirmed) {
		return;
	}
	// The generic slot already represents the strongest previous independent
	// when that candidate has been sampled as recontesting. Do not add a
	// separate new candidate to the same aggregate slot in that case.
	if (seatFpVoteShare[seatIndex].contains(EmergingIndIndex) &&
		seatFpVoteShare[seatIndex].at(EmergingIndIndex) > 0.0) {
		return;
	}

	double indEmergenceRate = run.indEmergence.baseRate;
	bool isFederal = run.regionCode == "fed";
	if (isFederal) indEmergenceRate += run.indEmergence.fedRateMod;
	typedef SimulationRun::SeatType ST;
	bool isRural = run.seatTypes[seatIndex] == ST::Rural;
	bool isProvincial = run.seatTypes[seatIndex] == ST::Provincial;
	bool isOuterMetro = run.seatTypes[seatIndex] == ST::OuterMetro;
	if (isRural) indEmergenceRate += run.indEmergence.ruralRateMod;
	if (isProvincial) indEmergenceRate += run.indEmergence.provincialRateMod;
	if (isOuterMetro) indEmergenceRate += run.indEmergence.outerMetroRateMod;
	double prevOthers = run.pastSeatResults[seatIndex].prevOthers;
	indEmergenceRate += run.indEmergence.prevOthersRateMod * prevOthers;
	bool existingStrongCandidate = false;
	for (auto [partyIndex, vote] : seatFpVoteShare[seatIndex]) {
		if (partyIndex < 0 || vote <= 0.0) continue;
		auto const& party = project.parties().viewByIndex(partyIndex);
		if ((
				party.ideology == 2 &&
				party.countAsParty == Party::CountAsParty::None &&
				party.supportsParty == Party::SupportsParty::None) ||
			partyIndex == run.indPartyIndex)
		{
			existingStrongCandidate = true;
			break;
		}
	}
	// Less chance of independents emerging when there's already a strong candidate
	if (existingStrongCandidate) indEmergenceRate *= std::min<double>(run.indEmergenceModifier, 0.3);
	// but in other situations we want ind running chance to be affected by the presence of other confirmed independents
	else indEmergenceRate *= run.indEmergenceModifier;
	// If a notable independent hasn't emerged by the time candidacy is confirmed, much less likely they will
	if (run.runningParties[seatIndex].size()) indEmergenceRate *= 0.1;
	// High rates can result when several favourable but individually uncertain
	// indicators coincide. Preserve rates through 25%, then smoothly compress
	// the excess toward a 50% asymptote.
	constexpr double EmergenceSoftCapStart = 0.25;
	constexpr double MaximumEmergenceRate = 0.5;
	if (indEmergenceRate > EmergenceSoftCapStart) {
		double const capRange =
			MaximumEmergenceRate - EmergenceSoftCapStart;
		double const excess = indEmergenceRate - EmergenceSoftCapStart;
		indEmergenceRate = EmergenceSoftCapStart +
			excess / (1.0 + excess / capRange);
	}
	// Beta distribution flipped because it's desired for the high rate of ind emergence
	// to match high rate of ind voting
	indEmergenceRate = std::clamp<double>(
		indEmergenceRate, 0.01, MaximumEmergenceRate);
	if (1.0 - variabilityBeta(indAlpha, indBeta, seatIndex, run.indPartyIndex, uint32_t(VariabilityTag::IndEmergenceDecision)) < indEmergenceRate) {
		double rmse = run.indEmergence.voteRmse;
		double kurtosis = run.indEmergence.voteKurtosis;
		double interceptSize = run.indEmergence.voteIntercept - run.indEmergence.fpThreshold;
		if (std::abs(interceptSize) < 0.000001) {
			throw std::runtime_error(
				"Independent-emergence vote intercept must differ from its FP threshold.");
		}
		if (isFederal) rmse *= (1.0 + run.indEmergence.fedVoteCoeff / interceptSize);
		if (isRural) rmse *= (1.0 + run.indEmergence.ruralVoteCoeff / interceptSize);
		if (isProvincial) rmse *= (1.0 + run.indEmergence.provincialVoteCoeff / interceptSize);
		if (isOuterMetro) rmse *= (1.0 + run.indEmergence.outerMetroVoteCoeff / interceptSize);
		double prevOthersCoeff = run.indEmergence.prevOthersVoteCoeff * prevOthers;
		rmse *= (1.0 + prevOthersCoeff / interceptSize);
		rmse = std::max<double>(rmse, 0.0);
		// The quantile should only fall within the upper half of the distribution
		// so that the correlation created using the beta distribution works
		// as intended
		double quantile = variabilityBeta(indAlpha, indBeta, seatIndex, run.indPartyIndex, uint32_t(VariabilityTag::IndEmergenceQuantile)) * 0.5 + 0.5;
		double variableVote = std::abs(
			rng.flexibleDist(
				0.0, rmse, rmse, kurtosis, kurtosis, quantile));
		double transformedVoteShare = variableVote + run.indEmergence.fpThreshold;
		seatFpVoteShare[seatIndex][EmergingIndIndex] += detransformVoteShare(transformedVoteShare);
	}
}

void SimulationIteration::determineSeatOthers(int seatIndex)
{
	constexpr double MinPreviousOthFp = 2.0;
	double voteShare = MinPreviousOthFp;
	voteShare = std::max<double>(voteShare, pastSeatResults[seatIndex].prevOthers);

	determineSpecificPartyFp(seatIndex, OthersIndex, voteShare, run.othSeatStatistics);

	if (run.runningParties[seatIndex].size()) {
		bool emergingPartyPresent = seatFpVoteShare[seatIndex].contains(EmergingPartyIndex) && seatFpVoteShare[seatIndex][EmergingPartyIndex] > 0;
		bool emergingIndPresent = seatFpVoteShare[seatIndex].contains(EmergingIndIndex) && seatFpVoteShare[seatIndex][EmergingIndIndex] > 0;
		bool confirmedIndPresent = seatFpVoteShare[seatIndex].contains(run.indPartyIndex) && seatFpVoteShare[seatIndex][run.indPartyIndex] > 0;
		int othersCount = run.othCount[seatIndex] - (emergingPartyPresent ? 1 : 0) +
			run.indCount[seatIndex] - (emergingIndPresent ? 1 : 0) - (confirmedIndPresent ? 1 : 0);

		if (othersCount <= 0) {
			return;
		}

		// keep total others vote capped below the amount that would mean
		// that emerging inds/parties would need to be present
		voteShare *= 1.5 - 1.5 * pow(1.5, -othersCount);
		const double voteCap = detransformVoteShare(run.indEmergence.fpThreshold) * othersCount;
		constexpr double CapLowThreshold = 0.75;
		constexpr double CapThresholdSize = 1.0 - CapLowThreshold;
		const double lowThreshold = voteCap * CapLowThreshold;
		if (voteShare > lowThreshold) {
			// smoothly cap the vote share so that it asymptotically approaches the vote cap as original vote share increases
			voteShare = lowThreshold + (voteCap - voteCap / ((voteShare - lowThreshold) / (voteCap / CapThresholdSize) + 1)) * CapThresholdSize;
		}
	}
	// Reduce others vote by the "others" parties already assigned vote share.
	double existingVoteShare = 0.0;
	if (seatFpVoteShare[seatIndex].contains(run.indPartyIndex)) existingVoteShare += seatFpVoteShare[seatIndex][run.indPartyIndex];
	if (seatFpVoteShare[seatIndex].contains(EmergingIndIndex)) existingVoteShare += seatFpVoteShare[seatIndex][EmergingIndIndex];
	if (seatFpVoteShare[seatIndex].contains(EmergingPartyIndex)) existingVoteShare += seatFpVoteShare[seatIndex][EmergingPartyIndex];
	if (run.runningParties[seatIndex].size()) existingVoteShare *= 0.5;
	// This effect shouldn't overwhelm the vote share in seats with very high IND votes
	voteShare = basicTransformedSwing(voteShare, -std::min<double>(voteShare * 0.6, existingVoteShare));

	seatFpVoteShare[seatIndex][OthersIndex] = voteShare;
}

// Each seat now has a complete preliminary primary draw. Allocate its grouped
// vote using the confirmed ballot before inferring major primaries from TPP.
// Actual FP counts enter later, after statewide reconciliation. The adjustment
// cannot move a counted ballot or take votes from the Greens or a named IND.
void SimulationIteration::redistributeGroupedPrimaries()
{
	std::vector<GroupedOthersFp::Allocation> seats;
	seats.reserve(run.groupedFpDistricts.size());
	for (auto const& district : run.groupedFpDistricts) {
		int const index = district.seatIndex;
		auto const& fp = seatFpVoteShare[index];
		double const grouped = getAt(fp, OthersIndex, 0.0);
		double const major = getAt(fp, Mp::One, 0.0) + getAt(fp, Mp::Two, 0.0);
		if (grouped <= 0.0 || major <= 0.0) continue;
		bool const emerging = getAt(fp, EmergingPartyIndex, 0.0) > 0;
		int const separateInds = int(getAt(fp, EmergingIndIndex, 0.0) > 0) + int(getAt(fp, run.indPartyIndex, 0.0) > 0);
		IndependentCandidacy::OtherCandidateRoster const roster{run.othCount[index], run.indCount[index]};
		int const remaining = roster.remaining(separateInds, emerging);
		int const partySlots = std::max(0, roster.others - int(emerging));
		if (!remaining || (!district.useFieldSize && !partySlots)) continue;
		double const proposed = GroupedOthersFp::propose(district, grouped, major, remaining, roster.others, emerging);
		seats.push_back({index, district.turnout, grouped, major, proposed});
	}
	GroupedOthersFp::preserveTotal(seats);
	for (auto const& seat : seats) {
		if (seat.proposed == seat.original) continue;
		auto& fp = seatFpVoteShare[seat.seatIndex];
		fp[OthersIndex] = seat.proposed;
		// Hold the major parties' relative split until the subsequent TPP
		// calculation. Preserve any structural zero in this district.
		double const majorFraction = (seat.major + seat.original - seat.proposed) / seat.major;
		for (int party : {Mp::One, Mp::Two}) {
			if (auto it = fp.find(party); it != fp.end()) it->second *= majorFraction;
		}
	}
}

void SimulationIteration::adjustForFpCorrelations(int seatIndex)
{
	//Seat const& seat = run.seatLookup.seat(seatIndex);

	// GRN/IND correlation, move to separate function if any other correlation is analysed.
	if (!seatFpVoteShare[seatIndex].contains(run.grnPartyIndex)) return;
	double currentInd = 0.0;
	if (seatFpVoteShare[seatIndex].contains(EmergingIndIndex)) currentInd += seatFpVoteShare[seatIndex][EmergingIndIndex];
	if (seatFpVoteShare[seatIndex].contains(run.indPartyIndex)) currentInd += seatFpVoteShare[seatIndex][run.indPartyIndex];
	double pastInd = 0.0;
	if (pastSeatResults[seatIndex].fpVotePercent.contains(run.indPartyIndex)) pastInd += pastSeatResults[seatIndex].fpVotePercent[run.indPartyIndex];
	double indSwing = currentInd - pastInd;
	// Prevent minor inds (especially past ones) from affecting the overall trend too much
	double scaling = std::clamp<double>(std::max<double>(currentInd, pastInd) / 8.0 - 0.5, 0.0, 1.0);
	double projectedGrnEffect =
		run.greensIndependentCorrelation * indSwing * scaling;
	double transformedGrnFp = transformVoteShare(seatFpVoteShare[seatIndex][run.grnPartyIndex]);
	transformedGrnFp += projectedGrnEffect;
	seatFpVoteShare[seatIndex][run.grnPartyIndex] = detransformVoteShare(transformedGrnFp);
}

void SimulationIteration::prepareFpsForNormalisation(int seatIndex)
{
	// Subsequent to this procedure, fp vote shares for this seat will
	// be normalised such that their sum equals 100. For for seats with
	// (especially large) increases in a minor party's FP vote, this would result in
	// a decrease in the size of this increase which is not desired.
	// On the other hand, if multiple minor parties are increasing
	// they will crowd each other out to some extent (which is desired)
	// The objective here is to adjust the first preferences such that
	// an increase in only one minor party would not hinder their vote,
	// and this is achieved by lowering the combined fp vote share for the
	// major parties by the same amount as the minor party increased,
	// and maintaining the crowding effect that this normalisation achieves.
	double maxPrevious = 0.0;
	for (auto& [party, voteShare] : pastSeatResults[seatIndex].fpVotePercent) {
		if (!isMajor(party, run.natPartyIndex) && voteShare > maxPrevious) {
			maxPrevious = voteShare;
		}
	}
	double maxCurrent = 0.0;
	for (auto& [party, voteShare] : seatFpVoteShare[seatIndex]) {
		if (party == CoalitionPartnerIndex) continue;
		if (!isMajor(party) && voteShare > maxCurrent) maxCurrent = voteShare;
	}
	// Adjustment to prevent high OTH vote from crowding out other minor parties
	// Crowding should only occur between defined parties
	if (pastSeatResults[seatIndex].prevOthers > 0.0 && seatFpVoteShare[seatIndex][OthersIndex] > pastSeatResults[seatIndex].prevOthers) {
		maxCurrent += seatFpVoteShare[seatIndex][OthersIndex] - pastSeatResults[seatIndex].prevOthers;
	}
	// Some sanity checks here to make sure major party votes aren't reduced below zero or actually increased
	double diffCeiling = std::min<double>(30.0, 0.8 * (seatFpVoteShare[seatIndex][0] + seatFpVoteShare[seatIndex][1]));
	double diff = std::max<double>(0.0, std::min<double>(diffCeiling, maxCurrent - maxPrevious));
	// The values for the majors (i.e. parties 0 and 1) are overwritten anyway,
	// so this only has the effect of softening effect of the normalisation.
	// This ensures that the normalisation is only punishing to minor parties
	// when more than one rises in votes (thus crowding each other out)
	double const majorPartyTotal =
		seatFpVoteShare[seatIndex][Mp::One] +
		seatFpVoteShare[seatIndex][Mp::Two];
	double partyOneProportion = majorPartyTotal > 0.0 ?
		seatFpVoteShare[seatIndex][Mp::One] / majorPartyTotal :
		0.5;
	double partyOneAdjust = diff * partyOneProportion;
	double partyTwoAdjust = diff * (1.0 - partyOneProportion);
	seatFpVoteShare[seatIndex][0] -= partyOneAdjust;
	seatFpVoteShare[seatIndex][1] -= partyTwoAdjust;
}

void SimulationIteration::determineSeatEmergingParties(int seatIndex)
{
	if (!run.othCount[seatIndex] && run.runningParties[seatIndex].size() > 0) return;
	double voteShare = 0.0;
	determinePopulistFp(seatIndex, EmergingPartyIndex, voteShare);
	seatFpVoteShare[seatIndex][EmergingPartyIndex] = voteShare;
}

void SimulationIteration::determineNationalsShare(int seatIndex)
{
	auto const& seat = run.seatLookup.seat(seatIndex);
	if (run.natPartyIndex < 0) return; // Nationals may not be relevant in some elections

	nationalsShare[seatIndex] = std::clamp<double>(
		seat.nationalsCoalitionShare.value_or(
			run.seatNationalsExpectation[seatIndex]),
		0.0, 1.0);
	auto const& runningParties = run.runningParties[seatIndex];
	int const incumbentPartyIndex = project.parties().idToIndex(seat.incumbent);
	std::string const majorCoalitionCode =
		project.parties().viewByIndex(Mp::Two).abbreviation;

	// If Nationals are not running in this seat, then their share is zero
	if (!runningParties.empty() &&
		!contains(runningParties, std::string("NAT"))) {
		nationalsShare[seatIndex] = 0.0;
		return;
	}

	// If Nationals are the only party running in this seat, then their share is 100%
	if (!runningParties.empty() &&
		!contains(
			runningParties,
			majorCoalitionCode)) {
		nationalsShare[seatIndex] = 1.0;
		return;
	}

	// Before ballot declarations are final, model explicitly configured
	// Coalition candidacy independently of the conditional vote split.
	if (runningParties.empty() && !seat.coalitionCandidates.empty()) {
		auto candidateRuns = [&](std::string const& partyCode,
			int partyIndex) {
			double const chance = CoalitionCandidacy::candidateChance(
				runningParties,seat.coalitionCandidates,partyCode);
			if (chance <= 0.0) return false;
			if (chance >= 1.0) return true;
			return variabilityUniform(
				0.0, 1.0, seatIndex, partyIndex,
				uint32_t(VariabilityTag::CoalitionCandidateParticipation)) <
					chance;
		};
		bool const majorCoalitionRuns =
			candidateRuns(majorCoalitionCode, Mp::Two);
		bool const nationalsRun =
			candidateRuns("NAT", run.natPartyIndex);
		if (!nationalsRun) {
			nationalsShare[seatIndex] = 0.0;
			return;
		}
		if (!majorCoalitionRuns) {
			nationalsShare[seatIndex] = 1.0;
			return;
		}
	}

	// If the seat has a NAT candidate, raise the expectation to a minimum of 5%
	if (!seat.nationalsCoalitionShare &&
		std::any_of(seat.candidateNames.begin(), seat.candidateNames.end(),
		[](const auto& pair) { return pair.second == "NAT"; })) {
		nationalsShare[seatIndex] = std::max<double>(nationalsShare[seatIndex], 0.05);
	}

	// If candidates aren't confirmed yet, consider the Coalition policy of not challenging each others' incumbents
	// which generally means the opposite coalition party will not run, but we must allow for the possibility of a future retirement 
	constexpr double ContinuationChance = 0.85; // TODO: make this more sophisticated based on time until the election + calibrate historically
	double futureRetirementQuantile = variabilityUniform(
		0.0, 1.0, seatIndex, 0,
		uint32_t(VariabilityTag::CoalitionFutureRetirement));
	bool waException =
		project.regions().view(seat.region).name == "WA" ||
		run.regionCode == "wa";
	if (runningParties.empty() && seat.coalitionCandidates.empty() &&
		futureRetirementQuantile < ContinuationChance && !waException) {
		if (incumbentPartyIndex == Mp::Two && !seat.retirement) {
			nationalsShare[seatIndex] = 0.0;
			return;
		}
		else if (incumbentPartyIndex == run.natPartyIndex && !seat.retirement) {
			nationalsShare[seatIndex] = 1.0;
			return;
		}
	} // A possible retirement leaves both Coalition parties available.

	if (nationalsShare[seatIndex] > 0 && nationalsShare[seatIndex] < 1) {
		double rmse = run.nationalsParameters.rmse;
		double kurtosis = run.nationalsParameters.kurtosis;
		double transformedShare = transformVoteShare(nationalsShare[seatIndex] * 100.0);
		double quantile = variabilityUniform(
			0.0, 1.0, seatIndex, 0,
			uint32_t(VariabilityTag::IntraCoalitionSwing));
		double transformedSwing = rng.flexibleDist(intraCoalitionSwing, rmse, rmse, kurtosis, kurtosis, quantile);
		transformedShare += transformedSwing;
		nationalsShare[seatIndex] = detransformVoteShare(transformedShare) * 0.01;
	}
}

bool SimulationIteration::usesSeparateCoalitionPreferenceAccounting(int seatIndex) const
{
	if (coalitionScenarios.contains(seatIndex)) return true;
	if (!run.useSeparateCoalitionPreferenceAccounting) return false;
	// Seats with a historical National candidate can have a different named
	// historical finalist. Seats with both parties running now also need a
	// separate allowance for the excluded partner in the current count.
	return run.pastSeatResults[seatIndex].hadNationalPrimary ||
		(nationalsShare[seatIndex] > 0.0 && nationalsShare[seatIndex] < 1.0);
}

// Check the modelled primaries after a fallback or statewide FP adjustment.
// Only their division changes. An empty feasible interval is left for the
// existing TPP reconciliation and comparison diagnostics. This runs before
// live integration, where counted ballots have their own constraints.
void SimulationIteration::constrainCoalitionPrimariesToTpp(int seatIndex)
{
	auto& shares = seatFpVoteShare[seatIndex];
	double const labor = shares.at(Mp::One);
	double const combinedMajor = labor + shares.at(Mp::Two);
	double const coalitionLeakageFraction = referenceLeakageFraction(seatIndex);
	double const laborTpp = 50.0 + partyOneNewTppMargin[seatIndex];
	auto const compatibleLabor = MajorPartyFpMath::compatibleClassicLaborPrimary(
		labor, combinedMajor, laborTpp, coalitionLeakageFraction, MinMajorPartyFp);
	if (compatibleLabor && *compatibleLabor != labor) {
		shares.at(Mp::One) = *compatibleLabor;
		shares.at(Mp::Two) = combinedMajor - *compatibleLabor;
	}
}

// Infer the major-party primaries from a district's simulated TPP. The minor
// primaries already exist. Historical counts can adjust their expected flows,
// and any current Coalition partner contributes its own preferences.
SimulationIteration::MajorPartyFpAllocation
SimulationIteration::allocateMajorPartyFp(
	int seatIndex, std::optional<OneNationFlowContext> const& localFlow,
	double preferenceFlowDeviation)
{
	Seat const& seat = run.seatLookup.seat(seatIndex);
	int const incumbentPartyIndex = project.parties().idToIndex(seat.incumbent);
	auto const& previous = run.pastSeatResults[seatIndex];
	bool const useSeparateCoalition = usesSeparateCoalitionPreferenceAccounting(seatIndex);
	// Use the named historical flow only when both sides of its ballot
	// account have been reconciled. A National nomination alone still
	// warrants Coalition primary accounting today. For an unmatched old
	// count retain the ordinary historical estimate, including the partner
	// transfer allowance where a National was excluded against Liberal.
	auto const& namedComparison = previous.coalitionPreferences;

	auto oldFpVotes = seatFpVoteShare[seatIndex]; // retained for invalid-value diagnostics

	// Step 0: Prepare preference flow calculation functions

	// In general the ALP TPP will correspond to the entered seat margin
	double partyOneCurrentTpp = 50.0 + partyOneNewTppMargin[seatIndex];

	auto calculateEffectivePreferenceFlow = [&](int partyIndex, double voteShare, bool isCurrent) {
		// Prominent independents and centrist candidates attract a lot
		// of tactical voting from the less-favoured major party, so it's not accurate
		// to give them the same share as the national vote
		// We allocate the first 5% of the vote at national rates, the next 10% at a sliding scale
		// up to the cap (see below), and the remained at the cap
		// The cap is defined as 80% at most, and also scales from 50% to 80% for the TPP side behind
		// by 0-5% at the previous two elections
		// Furthermore, due to subsequent research it is found that the ALP-preferencing share of IND fp
		// declines for >30%, according to formula given below for preferenceFlowCap
		double basePreferenceFlow = isCurrent ? overallPreferenceFlow[partyIndex] : getAt(run.previousPreferenceFlow, partyIndex, 0.0);
		return MajorPartyFpMath::tacticalFlow(voteShare, partyOneCurrentTpp,
			seat.tppMargin - seat.previousSwing * 0.5, basePreferenceFlow);
	};
	auto usesTacticalPreferenceFlow = [&](int partyIndex) {
		// Use the same eligibility for reconstructing last election's preferences
		// and estimating this election's transfers from the current primary votes.
		return canAttractTacticalPreferences(partyIndex, getAt(partyIdeologies, partyIndex, 0));
	};

	auto calculateEffectiveExhaustRate = [&](int partyIndex, bool isCurrent) {
		double baseExhaustRate = isCurrent ? overallExhaustRate[partyIndex] : getAt(run.previousExhaustRate, partyIndex, 0.0);
		return baseExhaustRate;
	};

	// Step 1: get an estimate of preference flows from the previous election

	double previousNonMajorFpShare = 0.0;
	double previousPartyOnePrefEstimate = 0.0;
	double previousExhaustRateEstimate = 0.0;
	double previousExhaustDenominator = 0.0;

	// A separately sorted ballot set carries its own donor shares. Ordinary
	// unmatched districts keep the original FP and partner-leakage calculation.
	auto const& historicalShares = namedComparison ? namedComparison->donorFpPercent : previous.fpVotePercent;
	for (auto [partyIndex, voteShare] : historicalShares) {
		if (isMajor(partyIndex)) continue;
		if (partyIndex == CoalitionPartnerIndex) {
			previousPartyOnePrefEstimate += MajorPartyFpMath::HistoricalPartnerToLabor * voteShare;
			continue;
		}
		double exhaustRate = namedComparison ? 0.0 : calculateEffectiveExhaustRate(partyIndex, false);
		if (partyIndex == run.natPartyIndex && previous.excludedNationalAgainstLiberal) {
			// These votes are part of the observed transfer pool. Give them the
			// partner rate in its numerator and keep their continuing votes in
			// its denominator below. Treating them as generic minors can carry a
			// spurious local preference correction into the following election.
			previousPartyOnePrefEstimate += voteShare * MajorPartyFpMath::HistoricalPartnerToLabor * (1.0 - exhaustRate);
		}
		else if (voteShare > 5.0 && usesTacticalPreferenceFlow(partyIndex)) {
			// Historical support for an independent can include tactical votes.
			double effectivePreferenceFlow = calculateEffectivePreferenceFlow(partyIndex, voteShare, false);
			double adjustedPreferenceFlow = std::clamp<double>(effectivePreferenceFlow + preferenceFlowDeviation, 1.0, 99.0);
			previousPartyOnePrefEstimate += voteShare * adjustedPreferenceFlow * 0.01 * (1.0 - exhaustRate);
		}
		else {
			double previousPreferences = getAt(run.previousPreferenceFlow, partyIndex, 0.0);
			double adjustedPreferenceFlow = std::clamp<double>(previousPreferences + preferenceFlowDeviation, 1.0, 99.0);
			previousPartyOnePrefEstimate += voteShare * adjustedPreferenceFlow * 0.01 * (1.0 - exhaustRate);
		}
		previousNonMajorFpShare += voteShare * (1.0 - exhaustRate);
		previousExhaustRateEstimate += exhaustRate * voteShare;
		previousExhaustDenominator += voteShare;
	}
	if (previousExhaustDenominator > 0.0) {
		previousExhaustRateEstimate /= previousExhaustDenominator;
	}
	else {
		previousExhaustRateEstimate = 0.0;
	}

	// Step 2: Calculate the preference bias between the estimate from last election and actual results

	// A matched count can identify Labor's preferences against either
	// Coalition party. The ordinary comparison below needs both Labor and
	// Liberal primaries. Without either comparison the district correction is zero.
	bool previousPartyOneExists = previous.fpVotePercent.contains(Mp::One);
	bool previousPartyTwoExists = previous.fpVotePercent.contains(Mp::Two);
	double preferenceBiasRate = 0.0;
	double exhaustBiasRate = 0.0;
	bool majorTcp = previous.tcpVotePercent.contains(Mp::One) && previous.tcpVotePercent.contains(Mp::Two);
	// Need to calculate:
	// (a) from estimate: % of non-exhausting vote reaching party one
	// (b) from actual results: % of non-exhausting vote reaching party one
	// For (b), difficult to calculate under OPV if TCP includes a non-major (at this stage we don't have separate TPPs)
	// so in that case, also assume standard 
	if (namedComparison) {
		// Keep the expected flow if it lies within the historical range. When
		// it lies outside, use the smallest correction supported by the count.
		// Exact source flows reduce the range to a single observed value.
		if (previousNonMajorFpShare > 0.0) {
			double const expected = previousPartyOnePrefEstimate / previousNonMajorFpShare;
			preferenceBiasRate = namedComparison->laborFlow.supportedDifference(expected);
		}
	}
	else if (previousPartyOneExists && previousPartyTwoExists && previousNonMajorFpShare && (majorTcp || previousExhaustRateEstimate < 0.01)) {
		double previousPartyOneTppPercent = 0.0;
		//float previousExhaustRate = 0.0f;
		auto const& fpCounts = run.pastSeatResults[seatIndex].fpVoteCount;
		auto const& tcpCounts = run.pastSeatResults[seatIndex].tcpVoteCount;
		auto prevTcpSum = std::accumulate(tcpCounts.begin(), tcpCounts.end(), 0, [](int acc, const auto& el) {return acc + el.second; });
		auto prevFpSum = std::accumulate(fpCounts.begin(), fpCounts.end(), 0, [](int acc, const auto& el) {return acc + el.second; });
		double prevPartyOneTcpCount = 0.0;
		auto majorFpSum =
			getAt(fpCounts, Mp::One, 0) +
			getAt(fpCounts, Mp::Two, 0);
		int const previousPreferenceFpCount = prevFpSum - majorFpSum;
		int const distributedPreferenceCount = prevTcpSum - majorFpSum;
		if (majorTcp && previousPreferenceFpCount > 0) {
			previousPartyOneTppPercent = run.pastSeatResults[seatIndex].tcpVotePercent.at(Mp::One);
			prevPartyOneTcpCount = double(getAt(tcpCounts, Mp::One, 0.0));
			// Note, this can theoretically be below 0 in intra-coalition contests
			double previousExhaustRate =
				1.0 - double(distributedPreferenceCount) /
				double(previousPreferenceFpCount);
			if (previousExhaustRate < 0.04 || IgnoreExhaust.contains({run.getTermCode(), seat.name})) previousExhaustRate = 0.0;
			exhaustBiasRate = previousExhaustRate - previousExhaustRateEstimate;
		}
		// The 2022 replay needs Prahran's 2018 TPP on the old boundaries to
		// compare with its 2018 primaries. Subsequent elections use their
		// own historical margin through the normal fallback below.
		else if (seat.name == "Prahran" && !sim.settings.prevTermCodes.empty() &&
			sim.settings.prevTermCodes.front() == "2018vic") {
			previousPartyOneTppPercent = 57.55;
		}
		else {
			previousPartyOneTppPercent = 50.0 + seat.tppMargin;
			// given the checks above, exhaust rate will be close to zero anyway
		}
		
		// If no TPP count then get it from the known TPP margin
		if (!prevPartyOneTcpCount) {
			prevPartyOneTcpCount =
				double(prevTcpSum) * previousPartyOneTppPercent * 0.01;
		}

		if (distributedPreferenceCount > 0) {
			double previousPrefRateEstimate =
				previousPartyOnePrefEstimate / previousNonMajorFpShare;
			double previousPrefRate =
				(prevPartyOneTcpCount - double(getAt(fpCounts, Mp::One, 0))) /
				double(distributedPreferenceCount);
			// Amount by which actual TPP is higher than estimated TPP,
			// per 1% of the non-exhausted vote.
			preferenceBiasRate =
				previousPrefRate - previousPrefRateEstimate;
		}
	}

	// Step 3: Get an estimate for the *current* election

	double currentPartyOnePrefs = 0.0;
	double currentNonMajorFpShare = 0.0;
	double greenRateInDraw = 0.;
	double currentExhaustRateEstimate = 0.0;
	double currentExhaustDenominator = 0.0;
	std::map<int, double> preferenceVariation; // in minor -> major preferences, after transformation
	std::map<int, double> exhaustVariation;
	bool const saveClassicRates = !preferenceFlowCentres.empty() || coalitionScenarios.contains(seatIndex) || (run.preferenceModel && run.preferenceModel->coversDistrict(seatIndex)) ||
		(run.isLiveAutomatic() && liveElection && liveElection->classicPreferenceAccount(seatIndex));
	auto* comparisonRates = saveClassicRates
		? &preferenceSourceRates[seatIndex] : nullptr;
	if (comparisonRates) comparisonRates->clear();
	auto* exhaustion = openingExhaustion.empty() ? nullptr : &openingExhaustion[seatIndex];
	if (exhaustion) exhaustion->clear();

	for (auto [partyIndex, voteShare] : seatFpVoteShare[seatIndex]) {
		if (isMajor(partyIndex)) continue;
		if (useSeparateCoalition && partyIndex == run.natPartyIndex) continue;
		if (partyIndex == CoalitionPartnerIndex) {
			if (!useSeparateCoalition) currentPartyOnePrefs += 0.15 * voteShare;
			continue;
		}
		double exhaustRate = useSeparateCoalition ? 0.0 : calculateEffectiveExhaustRate(partyIndex, true);
		if (!preferenceVariation.contains(partyIndex)) preferenceVariation[partyIndex] =
			variabilityNormal(0.0, 15.0, seatIndex, partyIndex, uint32_t(VariabilityTag::SeatPreferenceVariation));
		if (!exhaustVariation.contains(partyIndex)) {
			// Exhaust rates are stored and consumed as proportions. This small
			// swing preserves the historically calibrated percentage-point-scale
			// variation despite basicTransformedSwing's 0-100 convention.
			exhaustVariation[partyIndex] = variabilityNormal(
				0.0, 0.15, seatIndex, partyIndex,
				uint32_t(VariabilityTag::SeatExhaustVariation));
		}
		double randomisedExhaustRate = exhaustRate ? basicTransformedSwing(exhaustRate, exhaustVariation[partyIndex]) : 0.0;
		if (exhaustion) exhaustion->emplace(partyIndex,std::clamp(randomisedExhaustRate,0.,1.));
		double sourcePreferenceFlow = voteShare > 5.0 && usesTacticalPreferenceFlow(partyIndex) ?
			calculateEffectivePreferenceFlow(partyIndex, voteShare, true) : overallPreferenceFlow[partyIndex];
		if (run.preferenceModel && run.preferenceModel->isActive()) {
			auto const& priors = run.preferenceModel->districtClassicPriors(seatIndex);
			if (priors.contains(partyIndex)) sourcePreferenceFlow = 100.*priors.at(partyIndex);
		}
		// Adjust the opening rate before the usual preference uncertainty.
		// This same draw then supplies the major FP calculation and the
		// relative source rates for the ranked count and live TPP estimates.
		if (localFlow && partyIndex == localFlow->party) {
			sourcePreferenceFlow = MajorPartyFpMath::localOneNationToLabor(
				sourcePreferenceFlow, partyOneCurrentTpp, localFlow->transformedTppCentre);
		}
		double const adjustedPreferenceFlow = basicTransformedSwing(sourcePreferenceFlow, preferenceFlowDeviation);
		if (!preferenceFlowCentres.empty()) {
			for (size_t j = 0; j < safeguardSources.size(); ++j)
				if (partyIndex == safeguardSources[j]) preferenceFlowCentres[seatIndex][j] = .01*adjustedPreferenceFlow;
		}
		double const randomisedPreferenceFlow = basicTransformedSwing(adjustedPreferenceFlow, preferenceVariation[partyIndex]);
		if (partyIndex == run.grnPartyIndex) greenRateInDraw = .01*randomisedPreferenceFlow;
		currentPartyOnePrefs += voteShare * randomisedPreferenceFlow * 0.01 * (1.0 - randomisedExhaustRate);
		// Keep this draw's relative source rates. Live classic accounting fits
		// them to the accepted pre-count district before applying FP changes.
		// The exclusion count can then use the resulting source allocations.
		if (comparisonRates) comparisonRates->emplace_back(partyIndex, randomisedPreferenceFlow * 0.01);
		currentNonMajorFpShare += voteShare;
		currentExhaustRateEstimate += randomisedExhaustRate * voteShare;
		currentExhaustDenominator += voteShare;
	}
	if (currentExhaustDenominator > 0.0) {
		currentExhaustRateEstimate /= currentExhaustDenominator;
	}
	else {
		currentExhaustRateEstimate = 0.0;
	}
	currentExhaustRateEstimate = std::clamp<double>(currentExhaustRateEstimate + exhaustBiasRate, 0.0, 1.0);
	if (exhaustion) MajorPrimarySafeguard::matchDistrictExhaustion(
		*exhaustion,seatFpVoteShare[seatIndex],currentExhaustRateEstimate);

	double currentNonMajorTppShare = currentNonMajorFpShare * (1.0 - currentExhaustRateEstimate);

	static std::once_flag producedExhaustRateWarning;
	if (currentExhaustRateEstimate &&
		std::isfinite(currentExhaustRateEstimate) &&
		overallExhaustRate[OthersIndex] < 0.01) {
		std::call_once(producedExhaustRateWarning, [&]() {
			PA_LOG_VAR(overallExhaustRate);
			logger << "Warning: An exhaust rate was produced for an election "
				"that appears to use compulsory preferential voting. Seat: " +
				seat.name + ", observed exhaust rate: " +
				std::to_string(currentExhaustRateEstimate) + "\n";
		});
	}

	// Step 4: Adjust the current flow estimate according the bias the previous flow estimate had

	double biasAdjustedPartyOnePrefs = 0.0;
	double overallAdjustedPartyOnePrefs = 0.0;
	if (currentNonMajorTppShare > 0.0) {
		currentPartyOnePrefs = std::clamp<double>(
			currentPartyOnePrefs,
			0.01 * currentNonMajorTppShare,
			0.99 * currentNonMajorTppShare);
		// Scale the historical discrepancy by the current share of voters it
		// describes. One Nation stood in none of the five indicative counts.
		// Its projected votes still contribute at their own estimated rate
		// above and take part in the final preference distribution.
		double correctionPool = currentNonMajorTppShare;
		if (namedComparison && namedComparison->partyOutsideHistoricalCorrection) {
			correctionPool = std::max(0.0, correctionPool -
				getAt(seatFpVoteShare[seatIndex], *namedComparison->partyOutsideHistoricalCorrection, 0.0));
		}
		biasAdjustedPartyOnePrefs = basicTransformedSwing(
			currentPartyOnePrefs,
			preferenceBiasRate * correctionPool);

		// If the overall preference flow needs a correction, keep it well
		// within the total non-major preferences available.
		overallAdjustedPartyOnePrefs = std::clamp<double>(
			biasAdjustedPartyOnePrefs +
				prefCorrection * currentNonMajorTppShare,
			0.01 * currentNonMajorTppShare,
			0.99 * currentNonMajorTppShare);
	}
	double overallAdjustedPartyTwoPrefs = currentNonMajorTppShare - overallAdjustedPartyOnePrefs;
	if (!pairingShiftFraction.empty() && pairingShiftFraction[seatIndex]>0.) {
		// Labor FP is inferred below by subtracting incoming preferences
		// from TPP. The revised TPP and Greens FP already account for part of
		// the intended Labor FP revision. Supply only the remaining preference
		// difference, rebuilding it from the original rate on each balancing pass.
		auto const& shift = run.softPairingShifts[seatIndex];
		double const correction = shift.tpp - shift.labor - greenRateInDraw*shift.greens;
		overallAdjustedPartyOnePrefs = std::clamp(overallAdjustedPartyOnePrefs +
			pairingShiftFraction[seatIndex]*correction, 0., currentNonMajorTppShare);
		overallAdjustedPartyTwoPrefs = currentNonMajorTppShare - overallAdjustedPartyOnePrefs;
	}

	// Step 5: Actually estimate the major party fps based on these adjusted flows

	// adjust everything that's still being used to be scaled so that the total non-exhausted votes is equal to 100%
	double majorFpShare = 100.0 - currentNonMajorFpShare;
	double nonExhaustedProportion = mix(1.0, majorFpShare * 0.01, currentExhaustRateEstimate * 1.0);

	double partyTwoCurrentTpp = 100.0 - partyOneCurrentTpp;
	if (!std::isfinite(partyOneCurrentTpp) ||
		partyOneCurrentTpp <= 0.0 || partyOneCurrentTpp >= 100.0) {
		throw InvalidIteration();
	}

	// Estimate FPs by removing expected preferences from expected TPP. Direct
	// subtraction is exact when both resulting major-party votes are valid. The
	// transformed path remains a bounded fallback for temporarily incompatible
	// seat FP/TPP combinations.
	double partyOneScaledTpp = partyOneCurrentTpp * nonExhaustedProportion;
	double partyTwoScaledTpp = partyTwoCurrentTpp * nonExhaustedProportion;
	double directPartyOneFp =
		partyOneScaledTpp - overallAdjustedPartyOnePrefs;
	double directPartyTwoFp =
		partyTwoScaledTpp - overallAdjustedPartyTwoPrefs;
	double coalitionLeakageFraction = 0.0;
	if (useSeparateCoalition) {
		// Include the current partner's contribution once. Removing that
		// candidate gives zero leakage. With both running, the amount depends
		// on the Coalition primary, so solve for both sides together.
		coalitionLeakageFraction = referenceLeakageFraction(seatIndex);
		directPartyOneFp = MajorPartyFpMath::classicLaborPrimary(
			partyOneCurrentTpp, majorFpShare, overallAdjustedPartyOnePrefs, coalitionLeakageFraction);
		directPartyTwoFp = majorFpShare - directPartyOneFp;
	}
	bool const directAllocationIsValid =
		directPartyOneFp >= MinMajorPartyFp &&
		directPartyTwoFp >= MinMajorPartyFp;
	double newPartyOneFp = predictorCorrectorTransformedSwing<double>(partyOneScaledTpp, -overallAdjustedPartyOnePrefs);
	double newPartyTwoFp = predictorCorrectorTransformedSwing<double>(partyTwoScaledTpp, -overallAdjustedPartyTwoPrefs);

	double newPartyOneTpp = overallAdjustedPartyOnePrefs + newPartyOneFp;
	double newPartyTwoTpp = overallAdjustedPartyTwoPrefs + newPartyTwoFp;
	double totalTpp = newPartyOneTpp + newPartyTwoTpp;
	// Derivation of following formula (assuming ALP as first party):
	//  (alp_add + alp_sum) / (alp_add + fp_sum) = alp_tpp
	//	alp_add + alp_sum = alp_tpp * (alp_add + fp_sum)
	//	alp_add + alp_sum - alp_tpp * alp_add = alp_tpp * fp_sum
	//	alp_add(1 - alp_tpp) = alp_tpp * fp_sum - alp_sum
	//	alp_add = (alp_tpp * fp_sum - alp_sum) / (1 - alp_tpp)
	// If alp_add is below zero, then need to add LNP votes instead using equivalent formula
	double addPartyOneFp = (partyOneCurrentTpp * totalTpp * 0.01 - newPartyOneTpp) / (1.0 - partyOneCurrentTpp * 0.01);
	double addPartyTwoFp = (partyTwoCurrentTpp * totalTpp * 0.01 - newPartyTwoTpp) / (1.0 - partyTwoCurrentTpp * 0.01);
	double fallbackPartyOneFp = newPartyOneFp;
	double fallbackPartyTwoFp = newPartyTwoFp;

	double addedPartyOneFp = fallbackPartyOneFp;
	double addedPartyTwoFp = fallbackPartyTwoFp;
	if (addPartyOneFp >= 0.0) {
		addedPartyOneFp = basicTransformedSwing(fallbackPartyOneFp, addPartyOneFp);
	}
	else {
		addedPartyTwoFp = basicTransformedSwing(fallbackPartyTwoFp, addPartyTwoFp);
	}

	fallbackPartyOneFp = std::clamp<double>(
		addedPartyOneFp, MinMajorPartyFp, 99.9);
	fallbackPartyTwoFp = std::clamp<double>(
		addedPartyTwoFp, MinMajorPartyFp, 99.9);
	double finalPartyOneFp = directAllocationIsValid ?
		directPartyOneFp : fallbackPartyOneFp;
	double finalPartyTwoFp = directAllocationIsValid ?
		directPartyTwoFp : fallbackPartyTwoFp;

	if (!useSeparateCoalition && run.natPartyIndex > 0) {
		// a final adjustment for the *change* in relative leakage among coalition parties
		// which will require a correction increasing the total coalition FP at the expense of Labor FP
		// in order to achieve the same TPP
		// (The absolute level of split is already covered in the preference calculations)
		double prevNatVote = run.pastSeatResults[seatIndex].fpVotePercent.contains(run.natPartyIndex) ? run.pastSeatResults[seatIndex].fpVotePercent.at(run.natPartyIndex) : 0.0;
		double prevLibVote = run.pastSeatResults[seatIndex].fpVotePercent.contains(Mp::Two) ? run.pastSeatResults[seatIndex].fpVotePercent.at(Mp::Two) : 0.0;
		double const previousCoalitionVote = prevNatVote + prevLibVote;
		double currentSplit = std::min<double>(
			nationalsShare[seatIndex], 1.0 - nationalsShare[seatIndex]);
		// Without a previous Coalition FP split there is no baseline leakage
		// from which to calculate a change.
		if (previousCoalitionVote > 0.0) {
			double prevSplit =
				std::min<double>(prevNatVote, prevLibVote) / previousCoalitionVote;
			double splitChange = currentSplit - prevSplit;
			// Skip unnecessary calculations if there is no change, which is
			// common where only one Coalition party contests.
			if (splitChange) {
				double extraCoalitionVoteNeeded =
					splitChange * finalPartyTwoFp * MajorPartyFpMath::ClassicPartnerLeakageRate;
				// Make sure the adjustment does not overflow in either direction.
				double partyOneAdjustment = predictorCorrectorTransformedSwing<double>(
					finalPartyOneFp, -extraCoalitionVoteNeeded) -
					finalPartyOneFp;
				double partyTwoAdjustment = predictorCorrectorTransformedSwing<double>(
					finalPartyTwoFp, extraCoalitionVoteNeeded) -
					finalPartyTwoFp;
				double finalPartyOneAdjustment = partyOneAdjustment > 0 ?
					std::min<double>(partyOneAdjustment, -partyTwoAdjustment) :
					std::max<double>(partyOneAdjustment, -partyTwoAdjustment);
				finalPartyOneFp += finalPartyOneAdjustment;
				finalPartyTwoFp -= finalPartyOneAdjustment;
			}
		}
	}

	MajorPartyFpAllocation allocation;
	allocation.nonExhaustedVote = nonExhaustedProportion * 100.0;
	allocation.directPartyOneFp = directPartyOneFp;
	allocation.directPartyTwoFp = directPartyTwoFp;
	allocation.coalitionLeakageFraction = coalitionLeakageFraction;

	seatFpVoteShare[seatIndex][Mp::One] = finalPartyOneFp;
	seatFpVoteShare[seatIndex][Mp::Two] = finalPartyTwoFp;

	if (hasInvalidValues("amp1", true)) {
		PA_LOG_VAR(run.seatLookup.seat(seatIndex).name);
		PA_LOG_VAR(partyOneNewTppMargin[seatIndex]);
		PA_LOG_VAR(partyOneCurrentTpp);
		PA_LOG_VAR(partyTwoCurrentTpp);
		PA_LOG_VAR(oldFpVotes);
		PA_LOG_VAR(seatFpVoteShare[seatIndex]);
		PA_LOG_VAR(previousNonMajorFpShare);
		PA_LOG_VAR(previousPartyOnePrefEstimate);
		PA_LOG_VAR(previousExhaustRateEstimate);
		PA_LOG_VAR(previousExhaustDenominator);
		PA_LOG_VAR(preferenceBiasRate);
		PA_LOG_VAR(exhaustBiasRate);
		PA_LOG_VAR(majorTcp);
		PA_LOG_VAR(overallPreferenceFlow);
		PA_LOG_VAR(overallExhaustRate);
		PA_LOG_VAR(currentPartyOnePrefs);
		PA_LOG_VAR(currentNonMajorFpShare);
		PA_LOG_VAR(currentNonMajorTppShare);
		PA_LOG_VAR(biasAdjustedPartyOnePrefs);
		PA_LOG_VAR(preferenceVariation);
		PA_LOG_VAR(prefCorrection);
		PA_LOG_VAR(overallAdjustedPartyOnePrefs);
		PA_LOG_VAR(overallAdjustedPartyTwoPrefs);
		PA_LOG_VAR(partyOneScaledTpp);
		PA_LOG_VAR(partyTwoScaledTpp);
		PA_LOG_VAR(newPartyOneTpp);
		PA_LOG_VAR(newPartyTwoTpp);
		PA_LOG_VAR(totalTpp);
		PA_LOG_VAR(addPartyOneFp);
		PA_LOG_VAR(addPartyTwoFp);
		PA_LOG_VAR(addedPartyOneFp);
		PA_LOG_VAR(addedPartyTwoFp);
		PA_LOG_VAR(newPartyOneFp);
		PA_LOG_VAR(newPartyTwoFp);
		PA_LOG_VAR(majorFpShare);
		PA_LOG_VAR(nonExhaustedProportion);
		PA_LOG_VAR(currentExhaustRateEstimate);
		PA_LOG_VAR(currentExhaustDenominator);
		PA_LOG_VAR(exhaustBiasRate);
		PA_LOG_VAR(finalPartyOneFp);
		PA_LOG_VAR(finalPartyTwoFp);
		throw InvalidIteration();
	}

	if (incumbentPartyIndex >= Mp::Others &&
		seatFpVoteShare[seatIndex][incumbentPartyIndex]) {
		// Maintain constant fp vote for non-major incumbents
		normaliseSeatFp(
			seatIndex,
			incumbentPartyIndex,
			seatFpVoteShare[seatIndex][incumbentPartyIndex]);
	}
	else {
		normaliseSeatFp(seatIndex);
	}
	if (useSeparateCoalition && !directAllocationIsValid) {
		constrainCoalitionPrimariesToTpp(seatIndex);
	}
	if (hasInvalidValues("After normalising major-party FPs")) {
		throw InvalidIteration();
	}
	return allocation;
}

// Centre the local preference adjustment on the districts where One Nation
// is expected to receive votes. Previous formal turnout times the current ON
// primary share gives the relative number of ON voters in each district.
// A uniform movement on the transformed TPP scale cancels in the district
// comparison when the distribution of ON voters is held fixed. The weighted
// average of the resulting percentages can still differ slightly from the
// original statewide rate. Recompute when statewide FP reconciliation
// changes the primary mix, then keep that reference through the checks
// that each district TPP is possible with its simulated primaries.
std::optional<SimulationIteration::OneNationFlowContext> SimulationIteration::oneNationFlowContext() const
{
	if (!MajorPartyFpMath::usesLocalOneNationFlow(run.getTermCode())) return {};
	int party = project.parties().indexByShortCode("ONP");
	if (party < 0) party = project.parties().indexByShortCode("ON");
	if (party < 0) return {};
	double weightedTpp = 0., weight = 0.;
	for (int s = 0; s < project.seats().count(); ++s) {
		double const voters = run.pastSeatResults[s].turnoutCount * .01 * getAt(seatFpVoteShare[s], party, 0.);
		if (voters <= 0.) continue;
		double const tpp = 50. + partyOneNewTppMargin[s];
		if (!(tpp > 0. && tpp < 100.)) throw InvalidIteration();
		weightedTpp += voters * transformVoteShare(tpp);
		weight += voters;
	}
	if (weight <= 0.) return {};
	return OneNationFlowContext{party, weightedTpp / weight};
}

void SimulationIteration::allocateMajorPartyFpsWithCompatibleTpp()
{
	int const seatCount = project.seats().count();
	if (!seatCount) return;
	auto const localFlow = oneNationFlowContext();

	// Preference flows and seat TPP are generated separately. Extreme minor-
	// party draws can therefore imply a negative FP for one major party. Move
	// only those seat TPPs back into the feasible range, redistributing the
	// change across other seats so the turnout-weighted overall TPP is retained.
	constexpr int MaxCompatibilityPasses = 5;
	auto const baseSeatFp = seatFpVoteShare;
	auto const originalTppMargins = partyOneNewTppMargin;
	std::vector<MajorPartyFpAllocation> allocations(seatCount);
	auto const overallTppMatchesTarget = [&]() {
		double weightedTpp = 0.0;
		double totalWeight = 0.0;
		double unweightedTpp = 0.0;
		for (int seatIndex = 0; seatIndex < seatCount; ++seatIndex) {
			double const seatTpp =
				double(partyOneNewTppMargin[seatIndex]) + 50.0;
			double const turnout = std::max<double>(
				double(run.pastSeatResults[seatIndex].turnoutCount), 0.0);
			weightedTpp += seatTpp * turnout;
			totalWeight += turnout;
			unweightedTpp += seatTpp;
		}
		double const averageTpp = totalWeight > 0.0 ?
			weightedTpp / totalWeight : unweightedTpp / double(seatCount);
		return std::abs(averageTpp - double(iterationOverallTpp)) < 0.001;
	};
	for (int pass = 0; pass < MaxCompatibilityPasses; ++pass) {
		seatFpVoteShare = baseSeatFp;
		bool allSeatsCompatible = true;
		for (int seatIndex = 0; seatIndex < seatCount; ++seatIndex) {
			allocations[seatIndex] = allocateMajorPartyFp(seatIndex, localFlow);
			auto const& allocation = allocations[seatIndex];
			allSeatsCompatible = allSeatsCompatible &&
				allocation.directPartyOneFp >= MinMajorPartyFp &&
				allocation.directPartyTwoFp >= MinMajorPartyFp;
		}

		bool const overallTppPreserved =
			pass == 0 || overallTppMatchesTarget();
		if ((allSeatsCompatible ||
				pass + 1 == MaxCompatibilityPasses) &&
			overallTppPreserved) {
			return;
		}
		if (pass + 1 == MaxCompatibilityPasses) {
			// An infeasible aggregate set of bounds must not silently change the
			// simulation's overall TPP. Restore the original TPPs and retain the
			// established transformed fallback for affected seats.
			partyOneNewTppMargin = originalTppMargins;
			seatFpVoteShare = baseSeatFp;
			for (int seatIndex = 0; seatIndex < seatCount; ++seatIndex) {
				allocateMajorPartyFp(seatIndex, localFlow);
			}
			return;
		}

		std::vector<double> lowerTpp(seatCount);
		std::vector<double> adjustedTpp(seatCount);
		std::vector<double> upperTpp(seatCount);
		std::vector<double> turnoutWeight(seatCount);
		double totalWeight = 0.0;
		for (int seatIndex = 0; seatIndex < seatCount; ++seatIndex) {
			auto const& allocation = allocations[seatIndex];
			double const currentTpp =
				double(partyOneNewTppMargin[seatIndex]) + 50.0;
			double const nonExhaustedVote =
				double(allocation.nonExhaustedVote);
			if (!std::isfinite(nonExhaustedVote) ||
				nonExhaustedVote <= 0.0) {
				throw InvalidIteration();
			}

			// Moving one primary point between the major sides also changes
			// how many Coalition ballots reach Labor. This leaves a slightly
			// smaller TPP movement for the same change in the primary split.
			double const netPrimaryContribution = 1.0 - allocation.coalitionLeakageFraction;
			lowerTpp[seatIndex] = std::clamp<double>(
				currentTpp +
					double(MinMajorPartyFp -
						allocation.directPartyOneFp) *
					100.0 / nonExhaustedVote * netPrimaryContribution,
				0.1, 99.9);
			upperTpp[seatIndex] = std::clamp<double>(
				currentTpp +
					double(allocation.directPartyTwoFp -
						MinMajorPartyFp) *
					100.0 / nonExhaustedVote * netPrimaryContribution,
				0.1, 99.9);
			if (lowerTpp[seatIndex] > upperTpp[seatIndex]) {
				// Leave an impossible seat on the transformed fallback path.
				lowerTpp[seatIndex] = currentTpp;
				upperTpp[seatIndex] = currentTpp;
			}
			adjustedTpp[seatIndex] = std::clamp<double>(
				currentTpp, lowerTpp[seatIndex], upperTpp[seatIndex]);
			turnoutWeight[seatIndex] = std::max<double>(
				double(run.pastSeatResults[seatIndex].turnoutCount), 0.0);
			totalWeight += turnoutWeight[seatIndex];
		}
		if (totalWeight <= 0.0) {
			std::fill(turnoutWeight.begin(), turnoutWeight.end(), 1.0);
			totalWeight = double(seatCount);
		}

		double const targetWeightedTpp =
			double(iterationOverallTpp) * totalWeight;
		for (int redistribution = 0;
			redistribution <= seatCount; ++redistribution) {
			double currentWeightedTpp = 0.0;
			for (int seatIndex = 0; seatIndex < seatCount; ++seatIndex) {
				currentWeightedTpp +=
					adjustedTpp[seatIndex] * turnoutWeight[seatIndex];
			}
			double const remaining =
				targetWeightedTpp - currentWeightedTpp;
			if (std::abs(remaining) < 0.0001 * totalWeight) break;

			bool const increase = remaining > 0.0;
			double adjustableWeight = 0.0;
			for (int seatIndex = 0; seatIndex < seatCount; ++seatIndex) {
				double const headroom = increase ?
					upperTpp[seatIndex] - adjustedTpp[seatIndex] :
					adjustedTpp[seatIndex] - lowerTpp[seatIndex];
				if (headroom > 0.000001) {
					adjustableWeight += turnoutWeight[seatIndex];
				}
			}
			if (adjustableWeight <= 0.0) break;

			double const commonAdjustment =
				remaining / adjustableWeight;
			for (int seatIndex = 0; seatIndex < seatCount; ++seatIndex) {
				double const headroom = increase ?
					upperTpp[seatIndex] - adjustedTpp[seatIndex] :
					adjustedTpp[seatIndex] - lowerTpp[seatIndex];
				if (headroom <= 0.000001) continue;
				double const adjustment = increase ?
					std::min<double>(commonAdjustment, headroom) :
					std::max<double>(commonAdjustment, -headroom);
				adjustedTpp[seatIndex] += adjustment;
			}
		}

		for (int seatIndex = 0; seatIndex < seatCount; ++seatIndex) {
			partyOneNewTppMargin[seatIndex] =
				double(adjustedTpp[seatIndex] - 50.0);
		}
	}
}

void SimulationIteration::normaliseSeatFp(int seatIndex, int fixedParty, double fixedVote)
{
	// By default, preserve the largest named non-major party. Its strong local
	// support is treated as real; major-party preference estimates must
	// accommodate it rather than normalisation automatically suppressing it.
	if (fixedVote == 0.0) {
		for (auto const& [partyIndex, voteShare] :
			seatFpVoteShare[seatIndex]) {
			if (partyIndex < Mp::Others) continue;
			if (partyIndex == run.indPartyIndex) continue;
			if (voteShare > fixedVote) {
				fixedVote = voteShare;
				fixedParty = partyIndex;
			}
		}
	}

	double totalVoteShare = 0.0;
	for (auto const& [partyIndex, voteShare] :
		seatFpVoteShare[seatIndex]) {
		if (partyIndex == CoalitionPartnerIndex) continue;
		if (partyIndex == fixedParty) continue;
		totalVoteShare += voteShare;
	}
	double totalTarget = 100.0 - fixedVote;
	if (!std::isfinite(totalVoteShare) || totalVoteShare <= 0.0 ||
		!std::isfinite(totalTarget) || totalTarget < 0.0) {
		InvalidIteration error;
		error.addContext("normalising seat " +
			run.seatLookup.seat(seatIndex).name +
			": adjustable FP=" + std::to_string(totalVoteShare) +
			", target=" + std::to_string(totalTarget) +
			", fixed party=" + std::to_string(fixedParty) +
			", fixed FP=" + std::to_string(fixedVote));
		throw error;
	}
	double correctionFactor = totalTarget / totalVoteShare;

	for (auto& [partyIndex, voteShare] : seatFpVoteShare[seatIndex]) {
		if (partyIndex == CoalitionPartnerIndex) continue;
		if (partyIndex == fixedParty) continue;
		voteShare *= correctionFactor;
	}
}

void SimulationIteration::reconcileSeatAndOverallFp()
{
	for (int i = 0; i < MaxFpReconciliationCycles; ++i) {
		calculateNewFpVoteTotals();
		if (hasInvalidValues(
			"FP reconciliation totals, cycle " + std::to_string(i))) {
			throw InvalidIteration();
		}
		if (overallFpError < AcceptableOverallFpError) return;

		// The transformed minor-party corrections converge quickly but leave
		// some residual major-party bias after each seat is renormalised.
		if (i > 2) {
			correctMajorPartyFpBias();
			// The correction above mutates every seat. Refresh the aggregate so
			// preference and party corrections use the resulting FP distribution
			// rather than the totals measured at the start of the cycle.
			calculateNewFpVoteTotals();
		}
		if (hasInvalidValues(
			"major-party FP reconciliation, cycle " + std::to_string(i))) {
			throw InvalidIteration();
		}

		if (i > 1) calculatePreferenceCorrections();
		applyCorrectionsToSeatFps();
	}

	// Each full correction cycle ends by reallocating major-party FP to preserve
	// the seat TPP. Apply one terminal aggregate correction so that this final
	// reallocation does not leave a systematic major-party FP bias.
	calculateNewFpVoteTotals();
	if (hasInvalidValues("terminal FP reconciliation totals")) {
		throw InvalidIteration();
	}
	ShareByPartyIndex const preTerminalFp = tempOverallFp;
	double const preTerminalFpError = overallFpError;
	correctMajorPartyFpBias(true);
	if (hasInvalidValues("terminal major-party FP reconciliation")) {
		throw InvalidIteration();
	}
	calculateNewFpVoteTotals();
	solveTerminalFpReconciliation();

	// Refresh the aggregate after the terminal correction rather than leaving
	// tempOverallFp and overallFpError stale.
	// A larger residual is permitted here: protected incumbents and locally
	// established candidates can make the national target impossible without
	// destroying the local support the seat model is intended to preserve.
	calculateNewFpVoteTotals(
		true, &preTerminalFp, preTerminalFpError);
}

void SimulationIteration::solveTerminalFpReconciliation()
{
	if (overallFpError <= AcceptableOverallFpError) return;
	neededTerminalFpReconciliation =
		overallFpError > FpReconciliationWarningThreshold;

	ShareByPartyIndex reconciliationTargets = overallFpTarget;
	if (run.natPartyIndex >= 0 &&
		reconciliationTargets.contains(run.natPartyIndex)) {
		reconciliationTargets[Mp::Two] +=
			reconciliationTargets.at(run.natPartyIndex);
		reconciliationTargets.erase(run.natPartyIndex);
	}
	reconciliationTargets.try_emplace(OthersIndex, 0.0);

	ShareByPartyIndex cumulativeMultipliers;
	for (auto const& [partyIndex, target] : reconciliationTargets) {
		if (!isMajor(partyIndex)) {
			cumulativeMultipliers[partyIndex] = 1.0;
		}
	}
	if (cumulativeMultipliers.empty()) return;

	struct ReconciliationShares {
		ShareByPartyIndex adjustable;
		ShareByPartyIndex protectedVote;
	};

	auto const categoryForParty = [&](int partyIndex) {
		if (run.natPartyIndex >= 0 &&
			partyIndex == run.natPartyIndex) {
			return int(Mp::Two);
		}
		if (partyIndex != OthersIndex &&
			reconciliationTargets.contains(partyIndex)) {
			return partyIndex;
		}
		return OthersIndex;
	};
	auto const isAdjustable = [&](int partyIndex, int category,
		int incumbentPartyIndex) {
		if (isMajor(category)) return false;
		if (category != OthersIndex) {
			return partyIndex != incumbentPartyIndex;
		}
		if (partyIndex == run.indPartyIndex) return false;
		if (partyIndex >= Mp::Others &&
			!overallFpSwing.contains(partyIndex)) {
			return false;
		}
		if (partyIndex == incumbentPartyIndex) return false;
		return partyIndex == OthersIndex ||
			!overallFpTarget.contains(partyIndex);
	};
	auto const measureShares = [&]() {
		ReconciliationShares result;
		double totalVoteCount = 0.0;
		for (int seatIndex = 0;
			seatIndex < project.seats().count(); ++seatIndex) {
			double const turnout =
				double(run.pastSeatResults[seatIndex].turnoutCount);
			int const incumbentPartyIndex =
				project.parties().idToIndex(
					run.seatLookup.seat(seatIndex).incumbent);
			for (auto const& [partyIndex, voteShare] :
				seatFpVoteShare[seatIndex]) {
				if (partyIndex == CoalitionPartnerIndex) continue;
				double const voteCount =
					double(voteShare) * turnout * 0.01;
				totalVoteCount += voteCount;
				int const category = categoryForParty(partyIndex);
				if (!cumulativeMultipliers.contains(category)) continue;
				auto& destination = isAdjustable(
					partyIndex, category, incumbentPartyIndex) ?
					result.adjustable : result.protectedVote;
				destination[category] += double(voteCount);
			}
		}
		if (!std::isfinite(totalVoteCount) || totalVoteCount <= 0.0) {
			throw InvalidIteration();
		}
		for (auto& [partyIndex, voteCount] : result.adjustable) {
			voteCount =
				double(double(voteCount) / totalVoteCount * 100.0);
		}
		for (auto& [partyIndex, voteCount] : result.protectedVote) {
			voteCount =
				double(double(voteCount) / totalVoteCount * 100.0);
		}
		return result;
	};

	auto const baseSeatFp = seatFpVoteShare;
	auto const baseSeatTppMargins = partyOneNewTppMargin;
	auto bestSeatFp = seatFpVoteShare;
	auto bestSeatTppMargins = partyOneNewTppMargin;
	// An earlier reconciliation trial can supply the final FP and TPP.
	// Retain that trial's preference rates with its vote shares.
	auto bestPreferenceSourceRates = preferenceSourceRates;
	auto bestFlowCentres = preferenceFlowCentres;
	auto bestExhaustion = openingExhaustion;
	// The incoming aggregate correction has not yet been reconstructed against
	// seat TPPs, so compare only complete candidate solutions with one another.
	double bestError = std::numeric_limits<double>::infinity();
	int stagnantCycles = 0;

	for (int cycle = 0;
		cycle < MaxTerminalFpReconciliationCycles; ++cycle) {
		auto const shares = measureShares();
		bool adjustedAnyCategory = false;
		for (auto& [partyIndex, cumulativeMultiplier] :
			cumulativeMultipliers) {
			double const target =
				reconciliationTargets.at(partyIndex);
			double const protectedShare =
				getAt(shares.protectedVote, partyIndex, 0.0);
			double const adjustableShare =
				getAt(shares.adjustable, partyIndex, 0.0);
			if (adjustableShare <= 0.0001) continue;

			double const desiredAdjustable =
				std::max<double>(0.0, target - protectedShare);
			double const rawAdjustment =
				desiredAdjustable / adjustableShare;
			if (!std::isfinite(rawAdjustment)) {
				throw InvalidIteration();
			}
			if (std::abs(rawAdjustment - 1.0) < 0.0001) continue;

			// Damping and cumulative bounds keep coupled party corrections
			// stable when a different locally strong party is fixed by seat
			// normalisation on successive trials.
			double const boundedAdjustment =
				std::clamp<double>(rawAdjustment, 0.25, 4.0);
			double const dampedAdjustment =
				std::pow(boundedAdjustment, 0.75);
			cumulativeMultiplier = std::clamp<double>(
				cumulativeMultiplier * dampedAdjustment,
				0.05, 20.0);
			adjustedAnyCategory = true;
		}
		if (!adjustedAnyCategory) break;

		seatFpVoteShare = baseSeatFp;
		partyOneNewTppMargin = baseSeatTppMargins;
		for (int seatIndex = 0;
			seatIndex < project.seats().count(); ++seatIndex) {
			int const incumbentPartyIndex =
				project.parties().idToIndex(
					run.seatLookup.seat(seatIndex).incumbent);
			for (auto& [partyIndex, voteShare] :
				seatFpVoteShare[seatIndex]) {
				int const category = categoryForParty(partyIndex);
				if (!cumulativeMultipliers.contains(category) ||
					!isAdjustable(
						partyIndex, category, incumbentPartyIndex)) {
					continue;
				}
				voteShare *= cumulativeMultipliers.at(category);
				if (!std::isfinite(voteShare) || voteShare < 0.0) {
					throw InvalidIteration();
				}
			}

			double nonMajorFp = 0.0;
			for (auto const& [partyIndex, voteShare] :
				seatFpVoteShare[seatIndex]) {
				if (isMajor(partyIndex) ||
					(run.natPartyIndex >= 0 &&
						partyIndex == run.natPartyIndex) ||
					partyIndex == CoalitionPartnerIndex) {
					continue;
				}
				nonMajorFp += voteShare;
			}
			constexpr double MaxNonMajorFp = 95.0;
			if (nonMajorFp > MaxNonMajorFp) {
				double const factor = MaxNonMajorFp / nonMajorFp;
				for (auto& [partyIndex, voteShare] :
					seatFpVoteShare[seatIndex]) {
					if (isMajor(partyIndex) ||
						(run.natPartyIndex >= 0 &&
							partyIndex == run.natPartyIndex) ||
						partyIndex == CoalitionPartnerIndex) {
						continue;
					}
					voteShare *= factor;
				}
			}
		}

		allocateMajorPartyFpsWithCompatibleTpp();

		calculateNewFpVoteTotals();
		if (hasInvalidValues(
			"terminal bounded FP reconciliation, cycle " +
				std::to_string(cycle))) {
			throw InvalidIteration();
		}
		if (overallFpError + 0.0001 < bestError) {
			bestError = overallFpError;
			bestSeatFp = seatFpVoteShare;
			bestSeatTppMargins = partyOneNewTppMargin;
			bestPreferenceSourceRates = preferenceSourceRates;
			bestFlowCentres = preferenceFlowCentres;
			bestExhaustion = openingExhaustion;
			stagnantCycles = 0;
		}
		else {
			++stagnantCycles;
		}
		if (bestError < AcceptableOverallFpError ||
			stagnantCycles >= 3) {
			break;
		}
	}

	seatFpVoteShare = std::move(bestSeatFp);
	partyOneNewTppMargin = std::move(bestSeatTppMargins);
	preferenceSourceRates = std::move(bestPreferenceSourceRates);
	preferenceFlowCentres = std::move(bestFlowCentres);
	openingExhaustion = std::move(bestExhaustion);
	calculateNewFpVoteTotals();
}

void SimulationIteration::calculateNewFpVoteTotals(
	bool finalCheckpoint,
	ShareByPartyIndex const* preTerminalFp,
	double preTerminalFpError)
{
	// Nationals votes are held within party two until assignNationalsVotes().
	// Reconcile against the combined Coalition target when a projection happens
	// to provide separate Liberal and National primary-vote series.
	ShareByPartyIndex reconciliationTargets = overallFpTarget;
	if (run.natPartyIndex >= 0 &&
		reconciliationTargets.contains(run.natPartyIndex)) {
		reconciliationTargets[Mp::Two] +=
			reconciliationTargets.at(run.natPartyIndex);
		reconciliationTargets.erase(run.natPartyIndex);
	}
	reconciliationTargets.try_emplace(OthersIndex, 0.0);

	// Weight each seat by its previous-election turnout. This is particularly
	// important where electorate sizes differ substantially, such as Tasmania.
	std::map<int, double> partyVoteCount;
	double totalVoteCount = 0.0;
	double literalOthersVoteCount = 0.0;
	double independentVoteCount = 0.0;
	double emergingIndependentVoteCount = 0.0;
	double untargetedNamedPartyVoteCount = 0.0;
	double incumbentProtectedVoteCount = 0.0;
	double adjustableGroupedOthersVoteCount = 0.0;
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		double const seatVoteCount =
			double(run.pastSeatResults[seatIndex].turnoutCount);
		int const incumbentPartyIndex =
			project.parties().idToIndex(
				run.seatLookup.seat(seatIndex).incumbent);
		for (auto const& [partyIndex, voteShare] :
			seatFpVoteShare[seatIndex]) {
			if (partyIndex == CoalitionPartnerIndex) continue;
			double const voteCount =
				double(voteShare) * seatVoteCount * 0.01;
			totalVoteCount += voteCount;
			partyVoteCount[partyIndex] += voteCount;

			bool const groupedIntoOthers =
				partyIndex != run.natPartyIndex &&
				(partyIndex == OthersIndex ||
					!reconciliationTargets.contains(partyIndex));
			if (!groupedIntoOthers) continue;

			if (partyIndex == OthersIndex) {
				literalOthersVoteCount += voteCount;
			}

			// Match the exclusion order in applyCorrectionsToSeatFps().
			if (partyIndex == run.indPartyIndex) {
				independentVoteCount += voteCount;
			}
			else if (partyIndex == EmergingIndIndex) {
				emergingIndependentVoteCount += voteCount;
			}
			else if (partyIndex >= Mp::Others &&
				!overallFpSwing.contains(partyIndex)) {
				untargetedNamedPartyVoteCount += voteCount;
			}
			else if (partyIndex == incumbentPartyIndex) {
				incumbentProtectedVoteCount += voteCount;
			}
			else {
				adjustableGroupedOthersVoteCount += voteCount;
			}
		}
	}
	if (!std::isfinite(totalVoteCount) || totalVoteCount <= 0.0) {
		throw InvalidIteration();
	}

	tempOverallFp.clear();
	for (auto const& [partyIndex, voteCount] : partyVoteCount) {
		double const fp =
			double(voteCount / totalVoteCount * 100.0);
		if (run.natPartyIndex >= 0 &&
			partyIndex == run.natPartyIndex) {
			tempOverallFp[Mp::Two] += fp;
		}
		else if (partyIndex != OthersIndex &&
			reconciliationTargets.contains(partyIndex)) {
			tempOverallFp[partyIndex] += fp;
		}
		else {
			tempOverallFp[OthersIndex] += fp;
		}
	}

	overallFpError = 0.0;
	for (auto const& [partyIndex, target] : reconciliationTargets) {
		tempOverallFp.try_emplace(partyIndex, 0.0);
		overallFpError +=
			std::abs(target - tempOverallFp.at(partyIndex));
	}

	double const protectedOthersVoteCount =
		independentVoteCount +
		untargetedNamedPartyVoteCount +
		incumbentProtectedVoteCount;
	double const adjustableOthersVoteCount =
		emergingIndependentVoteCount +
		adjustableGroupedOthersVoteCount;
	double const protectedOthers =
		double(protectedOthersVoteCount / totalVoteCount * 100.0);
	double const adjustableOthers =
		double(adjustableOthersVoteCount / totalVoteCount * 100.0);
	double const literalOthers =
		double(literalOthersVoteCount / totalVoteCount * 100.0);
	double const targetOthers =
		reconciliationTargets.at(OthersIndex);
	constexpr double MinimumAdjustableOthersShare = 0.0001;
	if (adjustableOthers > MinimumAdjustableOthersShare) {
		// Emerging independents represent the election-wide possibility of a
		// strong new candidate, so reconcile them with generic Others. Known
		// independents, quasi-independents and incumbents remain protected.
		othersCorrectionFactor = std::max<double>(
			0.0,
			(targetOthers - protectedOthers) / adjustableOthers);
	}
	else {
		// There is no adjustable Others reservoir through which to apply a
		// correction. Preserve known local candidates and accept the residual.
		othersCorrectionFactor = 1.0;
	}
	if (!std::isfinite(overallFpError) ||
		!std::isfinite(othersCorrectionFactor)) {
		throw InvalidIteration();
	}

	// A sub-3% major-party target can conflict with seat-level TPP constraints
	// and bounded preference flows. Keep the best reconciliation available, but
	// do not report these inherently exceptional draws as general failures.
	bool const hasExtremeMajorTarget =
		getAt(reconciliationTargets, Mp::One, 0.0) < 3.0 ||
		getAt(reconciliationTargets, Mp::Two, 0.0) < 3.0;
	if (finalCheckpoint &&
		overallFpError > FpReconciliationWarningThreshold &&
		literalOthers >= MinimumLiteralOthersForReconciliationWarning &&
		!hasExtremeMajorTarget) {
		recordedRun.recordWarning(
			SimulationRun::WarningCategory::FpReconciliation,
			iterationIndex,
			"FP reconciliation retained an overall error above 0.6 "
			"percentage points.");

		auto const voteShare = [totalVoteCount](double voteCount) {
			return double(voteCount / totalVoteCount * 100.0);
		};
		double const correctionProtectedOthers =
			voteShare(
				independentVoteCount +
				untargetedNamedPartyVoteCount +
				incumbentProtectedVoteCount);
		std::lock_guard<std::mutex> lock(recordMutex);
		logger << "\n*** FP reconciliation diagnostic: iteration "
			<< iterationIndex << ", final error above "
			<< FpReconciliationWarningThreshold
			<< ", retry " << retryCount << " ***\n";
		PA_LOG_VAR(reconciliationTargets);
		PA_LOG_VAR(tempOverallFp);
		if (preTerminalFp) {
			logger << *preTerminalFp << " - preTerminalFp; "
				<< preTerminalFpError << " - preTerminalFpError\n";
		}
		logger << iterationOverallTpp << " - iterationOverallTpp; "
			<< prefCorrection << " - prefCorrection\n";
		logger << overallFpError << " - overallFpError; "
			<< targetOthers << " - targetOthers; "
			<< tempOverallFp.at(OthersIndex) << " - actualOthers; "
			<< tempOverallFp.at(OthersIndex) - targetOthers
			<< " - othersResidual; "
			<< getAt(tempOverallFp, Mp::One, 0.0) -
				getAt(reconciliationTargets, Mp::One, 0.0)
			<< " - partyOneResidual; "
			<< getAt(tempOverallFp, Mp::Two, 0.0) -
				getAt(reconciliationTargets, Mp::Two, 0.0)
			<< " - partyTwoResidual; "
			<< othersCorrectionFactor << " - othersCorrectionFactor\n";
		logger << literalOthers << " - literalOthers; "
			<< protectedOthers << " - factorProtectedOthers; "
			<< correctionProtectedOthers << " - correctionProtectedOthers; "
			<< voteShare(independentVoteCount) << " - independent; "
			<< voteShare(emergingIndependentVoteCount)
			<< " - emergingIndependent; "
			<< voteShare(untargetedNamedPartyVoteCount)
			<< " - untargetedNamedParties; "
			<< voteShare(incumbentProtectedVoteCount)
			<< " - incumbentOnly; "
			<< voteShare(adjustableGroupedOthersVoteCount)
			<< " - otherAdjustableOthers; "
			<< voteShare(adjustableOthersVoteCount)
			<< " - totalAdjustableOthers\n";
	}
}

void SimulationIteration::calculatePreferenceCorrections()
{
	double estTppSeats = 0.0;
	double totalPrefs = 0.0;
	double totalNonExhaust = 0.0;
	for (auto const& [partyIndex, fpShare] : tempOverallFp) {
		if (!overallExhaustRate.contains(partyIndex) ||
			!overallPreferenceFlow.contains(partyIndex)) {
			throw InvalidIteration();
		}
		double const voteSize =
			fpShare * (1.0 - overallExhaustRate.at(partyIndex));
		estTppSeats +=
			overallPreferenceFlow.at(partyIndex) * voteSize * 0.01;
		totalNonExhaust += voteSize;
		if (!isMajor(partyIndex)) totalPrefs += voteSize;
	}
	if (totalNonExhaust <= 0.0) throw InvalidIteration();
	if (totalPrefs <= 0.0) return;

	estTppSeats /= (totalNonExhaust * 0.01);
	double const prefError = estTppSeats - iterationOverallTpp;
	// Each cycle's seat FPs already include the previous preference correction,
	// so accumulate the remaining bias rather than replacing it.
	prefCorrection += prefError / totalPrefs;
	if (!std::isfinite(prefCorrection)) throw InvalidIteration();
}

void SimulationIteration::applyCorrectionsToSeatFps()
{
	for (auto const& [partyIndex, vote] : tempOverallFp) {
		if (partyIndex == CoalitionPartnerIndex) continue;
		if (partyIndex != OthersIndex) {
			if (isMajor(partyIndex)) continue;
			if (vote <= 0.0 ||
				!overallFpTarget.contains(partyIndex) ||
				overallFpTarget.at(partyIndex) <= 0.0) {
				// There is nothing to scale when an emerging party is absent
				// from either the target or every simulated seat.
				continue;
			}
			double const correctionFactor =
				overallFpTarget.at(partyIndex) / vote;
			if (!std::isfinite(correctionFactor) ||
				correctionFactor <= 0.0) {
				throw InvalidIteration();
			}
			for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
				Seat const& seat = run.seatLookup.seat(seatIndex);
				int const incumbentPartyIndex =
					project.parties().idToIndex(seat.incumbent);
				if (partyIndex == incumbentPartyIndex) continue;
				if (!MinorPartyFpMath::reconcilePartyPrimary(
					seatFpVoteShare[seatIndex], partyIndex, vote, correctionFactor)) {
					throw InvalidIteration();
				}
			}
		}
		else {
			for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
				Seat const& seat = run.seatLookup.seat(seatIndex);
				int const incumbentPartyIndex =
					project.parties().idToIndex(seat.incumbent);

				ShareByPartyIndex categories;
				double totalOthers = 0.0;
				for (auto const& [seatPartyIndex, seatPartyVote] :
					seatFpVoteShare[seatIndex]) {
					// Divide the Others correction among its positive components.
					// An empty slot receives no share and needs no log-odds transform.
					if (seatPartyVote == 0.0) continue;
					// Preserve known independents, quasi-independents and
					// incumbents: their local support need not follow a national
					// Others trend. Hypothetical emerging independents do.
					if (seatPartyIndex == run.indPartyIndex) continue;
					if (!overallFpSwing.contains(seatPartyIndex) && seatPartyIndex >= 2) continue;
					if (seatPartyIndex == incumbentPartyIndex) continue;
					if (seatPartyIndex == OthersIndex || !overallFpTarget.contains(seatPartyIndex)) {
						categories[seatPartyIndex] = seatPartyVote;
						totalOthers += seatPartyVote;
					}
				}
				if (!totalOthers) continue;
				double const allocation =
					totalOthers * (othersCorrectionFactor - 1.0);
				for (auto const& [seatPartyIndex, voteShare] : categories) {
					double const additionalVotes =
						allocation * voteShare / totalOthers;
					seatFpVoteShare[seatIndex][seatPartyIndex] =
						predictorCorrectorTransformedSwing<double>(
							seatFpVoteShare[seatIndex].at(seatPartyIndex),
							additionalVotes);
				}
			}
		}
	}

	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		// Leave at least 5% for the two major-party sides. This is a last-resort
		// bound for extreme correlated minor-party draws.
		double previousNonMajorFpShare = 0.0;

		for (auto const& [partyIndex, voteShare] :
			seatFpVoteShare[seatIndex]) {
			if (isMajor(partyIndex, run.natPartyIndex) ||
				partyIndex == CoalitionPartnerIndex) {
				continue;
			}
			previousNonMajorFpShare += voteShare;
		}

		constexpr double MaxNonMajorShare = 95.0;
		if (previousNonMajorFpShare > MaxNonMajorShare) {
			double const correctionFactor =
				MaxNonMajorShare / previousNonMajorFpShare;
			for (auto& [partyIndex, voteShare] :
				seatFpVoteShare[seatIndex]) {
				if (isMajor(partyIndex, run.natPartyIndex) ||
					partyIndex == CoalitionPartnerIndex) {
					continue;
				}
				voteShare *= correctionFactor;
			}
		}
	}

	if (hasInvalidValues(
		"after applying minor-party FP corrections", false, false)) {
		throw InvalidIteration();
	}
	allocateMajorPartyFpsWithCompatibleTpp();
	if (hasInvalidValues("after reallocating major-party FPs")) {
		throw InvalidIteration();
	}
}

void SimulationIteration::correctMajorPartyFpBias(
	bool accountForSeatNormalisation)
{
	double const majorFpCurrent =
		getAt(tempOverallFp, Mp::One, 0.0) +
		getAt(tempOverallFp, Mp::Two, 0.0);
	double majorFpTarget =
		getAt(overallFpTarget, Mp::One, 0.0) +
		getAt(overallFpTarget, Mp::Two, 0.0);
	if (run.natPartyIndex >= 0) {
		majorFpTarget +=
			getAt(overallFpTarget, run.natPartyIndex, 0.0);
	}
	if (majorFpCurrent <= 0.0 || majorFpCurrent >= 100.0 ||
		majorFpTarget <= 0.0 || majorFpTarget >= 100.0) {
		InvalidIteration error;
		error.addContext("combined major-party FP current=" +
			std::to_string(majorFpCurrent) + ", target=" +
			std::to_string(majorFpTarget));
		throw error;
	}
	// Start with the closed-form election-wide normalization factor. This is
	// sufficiently fast for intermediate cycles and is refined below at the
	// terminal checkpoint when seat-level normalization materially differs.
	double adjustmentFactor =
		(majorFpTarget * (majorFpCurrent - 100.0)) /
		(majorFpCurrent * (majorFpTarget - 100.0));
	double totalMinors = 0.0;
	double partyOnePrefs = 0.0;
	for (auto const& [partyIndex, vote] : tempOverallFp) {
		if (isMajor(partyIndex) || partyIndex == run.natPartyIndex) continue;
		if (!overallPreferenceFlow.contains(partyIndex)) {
			InvalidIteration error;
			error.addContext("missing preference flow for party " +
				std::to_string(partyIndex));
			throw error;
		}
		partyOnePrefs +=
			overallPreferenceFlow.at(partyIndex) * vote * 0.01;
		totalMinors += vote;
	}
	double const partyOneCurrent =
		getAt(tempOverallFp, Mp::One, 0.0);
	double const partyTwoCurrent =
		getAt(tempOverallFp, Mp::Two, 0.0);
	if (partyOneCurrent <= 0.0 || partyTwoCurrent <= 0.0) {
		InvalidIteration error;
		error.addContext("major-party FP one=" + std::to_string(partyOneCurrent) +
			", two=" + std::to_string(partyTwoCurrent));
		throw error;
	}
	double const partyOnePrefAdvantage =
		(partyOnePrefs * 2.0 - totalMinors) *
		totalMinors * 0.01;

	auto const partyAdjustments = [&](double factor) {
		double const partyOneTarget =
			partyOneCurrent * factor -
			partyOnePrefAdvantage * 0.005;
		double const partyTwoTarget =
			partyTwoCurrent * factor +
			partyOnePrefAdvantage * 0.005;
		return std::pair{
			partyOneTarget / partyOneCurrent,
			partyTwoTarget / partyTwoCurrent};
	};

	if (accountForSeatNormalisation) {
		// The closed-form factor above assumes election-wide normalisation.
		// Seats are actually normalised separately, sometimes while preserving
		// a strong local minor party, so solve the same one-dimensional problem
		// against the normalization that will really be applied.
		auto const projectedMajorFp = [&](double factor) {
			auto const [partyOneAdjust, partyTwoAdjust] =
				partyAdjustments(factor);
			if (!std::isfinite(partyOneAdjust) ||
				!std::isfinite(partyTwoAdjust) ||
				partyOneAdjust <= 0.0 || partyTwoAdjust <= 0.0) {
				return -1.0;
			}

			double weightedMajorFp = 0.0;
			double totalTurnout = 0.0;
			for (int seatIndex = 0;
				seatIndex < project.seats().count(); ++seatIndex) {
				auto const& seatFp = seatFpVoteShare[seatIndex];

				int fixedParty = -10000;
				double fixedVote = 0.0;
				for (auto const& [partyIndex, voteShare] : seatFp) {
					if (partyIndex < Mp::Others) continue;
					if (partyIndex == run.indPartyIndex) continue;
					if (voteShare > fixedVote) {
						fixedVote = voteShare;
						fixedParty = partyIndex;
					}
				}

				double const adjustedPartyOne =
					getAt(seatFp, Mp::One, 0.0) * partyOneAdjust;
				double const adjustedPartyTwo =
					getAt(seatFp, Mp::Two, 0.0) * partyTwoAdjust;
				double nonFixedTotal = 0.0;
				for (auto const& [partyIndex, voteShare] : seatFp) {
					if (partyIndex == CoalitionPartnerIndex ||
						partyIndex == fixedParty ||
						partyIndex == Mp::One ||
						partyIndex == Mp::Two) {
						continue;
					}
					nonFixedTotal += voteShare;
				}
				double const totalToNormalise =
					nonFixedTotal + adjustedPartyOne + adjustedPartyTwo;
				double const normalisationTarget = 100.0 - fixedVote;
				if (!std::isfinite(totalToNormalise) ||
					totalToNormalise <= 0.0 ||
					!std::isfinite(normalisationTarget) ||
					normalisationTarget < 0.0) {
					return -1.0;
				}

				double const normalisationFactor =
					normalisationTarget / totalToNormalise;
				double const turnout =
					double(run.pastSeatResults[seatIndex].turnoutCount);
				weightedMajorFp +=
					double(adjustedPartyOne + adjustedPartyTwo) *
					double(normalisationFactor) * turnout;
				totalTurnout += turnout;
			}
			if (!std::isfinite(weightedMajorFp) ||
				!std::isfinite(totalTurnout) ||
				totalTurnout <= 0.0) {
				return -1.0;
			}
			return double(weightedMajorFp / totalTurnout);
		};

		double minimumFactor = 0.0001;
		double const preferenceAdjustment =
			partyOnePrefAdvantage * 0.005;
		if (preferenceAdjustment > 0.0) {
			minimumFactor = std::max<double>(
				minimumFactor,
				preferenceAdjustment / partyOneCurrent + 0.0001);
		}
		else if (preferenceAdjustment < 0.0) {
			minimumFactor = std::max<double>(
				minimumFactor,
				-preferenceAdjustment / partyTwoCurrent + 0.0001);
		}

		auto const correction = MajorPartyFpMath::findNormalisedCorrection(
			majorFpTarget, minimumFactor, adjustmentFactor, projectedMajorFp);
		if (correction.status == MajorPartyFpMath::SearchStatus::Constrained) {
			// Normally this correction can match the combined target. If fixed
			// local support prevents it, leave the current valid seat accounts
			// intact for solveTerminalFpReconciliation(), which compares complete
			// solutions and permits a residual for genuinely protected votes.
			return;
		}
		if (correction.status == MajorPartyFpMath::SearchStatus::Invalid) {
			InvalidIteration error;
			error.addContext("invalid normalised major-party FP search: current=" +
				std::to_string(majorFpCurrent) + ", target=" +
				std::to_string(majorFpTarget) + ", factor=" +
				std::to_string(adjustmentFactor) + ", minimum=" +
				std::to_string(minimumFactor) + ", lower share=" +
				std::to_string(correction.lowerShare) + ", upper share=" +
				std::to_string(correction.upperShare));
			throw error;
		}
		adjustmentFactor = correction.factor;
	}

	auto const [partyOneAdjust, partyTwoAdjust] =
		partyAdjustments(adjustmentFactor);
	if (!std::isfinite(partyOneAdjust) ||
		!std::isfinite(partyTwoAdjust) ||
		partyOneAdjust <= 0.0 || partyTwoAdjust <= 0.0) {
		InvalidIteration error;
		error.addContext("invalid major-party FP multipliers: current=" +
			std::to_string(majorFpCurrent) + ", target=" +
			std::to_string(majorFpTarget) + ", factor=" +
			std::to_string(adjustmentFactor) + ", one=" +
			std::to_string(partyOneAdjust) + ", two=" +
			std::to_string(partyTwoAdjust) + ", terminal=" +
			std::to_string(accountForSeatNormalisation));
		throw error;
	}

	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		seatFpVoteShare[seatIndex][Mp::One] *= partyOneAdjust;
		seatFpVoteShare[seatIndex][Mp::Two] *= partyTwoAdjust;

		normaliseSeatFp(seatIndex);
		// Intermediate passes allocate the primaries from TPP again. The
		// terminal pass can be accepted directly, so its seat-level split
		// must still allow the TPP. This preserves the combined major total
		// used by the search above and leaves any separate FP error visible.
		if (accountForSeatNormalisation && usesSeparateCoalitionPreferenceAccounting(seatIndex)) {
			constrainCoalitionPrimariesToTpp(seatIndex);
		}
	}
}

// Fit the accepted district source rates to the opening Labor TPP, including
// votes that reach Labor from an excluded Coalition partner. The seat FP map
// still holds the combined Coalition primary here. Its separate aliases do
// not supply extra ballots. An infeasible draw offers no basis for a trade.
std::optional<LiveStatewidePreferences::Shares> SimulationIteration::fittedOpeningFlows(int s,
	double* continuingDonorVotes) const
{
	auto donors = seatFpVoteShare[s];
	donors.erase(CoalitionPartnerIndex);
	donors.erase(run.natPartyIndex);
	auto const& saved = preferenceSourceRates[s];
	LiveStatewidePreferences::Shares rates(saved.begin(),saved.end());
	for (auto const& [party,primary] : donors)
		rates.try_emplace(party,std::clamp(getAt(overallPreferenceFlow,party,50.)*.01,0.,1.));
	double const excludedPartnerVotes = referenceLeakageFraction(s)*donors.at(Mp::Two);
	double target = 50.+partyOneNewTppMargin[s];
	if (!openingExhaustion.empty()) {
		target = MajorPrimarySafeguard::continuingLaborVotes(donors,target,openingExhaustion[s]);
		if (continuingDonorVotes) {
			*continuingDonorVotes = 0.;
			for (auto const& [party,votes] : donors)
				if (!isMajor(party)) *continuingDonorVotes += votes;
		}
	}
	if (!LiveFpTpp::anchorRates(donors,target-excludedPartnerVotes,rates)) return {};
	return rates;
}

// Start from the completed statewide FP reconciliation. Keep each district's
// TPP, and balance changes across districts using the same past turnout
// weights. The ranked count and later live updates inherit both the revised
// primaries and the corresponding preference rates from this draw.
void SimulationIteration::reconcileLowMajorPrimaries()
{
	if (run.isLiveAutomatic() && (collectPreferenceReference || LiveStatewidePreferences::includeDraw(iterationIndex,sim.getSettings().numIterations)))
		reportOpeningRates.resize(seatFpVoteShare.size());
	// Federal regions represent states and territories with distinct primary
	// projections. An exchange in one state should preserve that state's total.
	// The regions of a state election share one statewide primary projection.
	if (run.regionCode == "fed") {
		for (int region = 0; region < project.regions().count(); ++region)
			reconcileLowMajorPrimaries(run.seatLookup.regionSeats(region));
	} else {
		std::vector<int> statewide(project.seats().count());
		std::iota(statewide.begin(),statewide.end(),0);
		reconcileLowMajorPrimaries(statewide);
	}
}

void SimulationIteration::reconcileLowMajorPrimaries(std::vector<int> const& balancingSeats)
{
	std::vector<MajorPrimarySafeguard::District> districts;
	std::vector<int> seatIndices;
	districts.reserve(balancingSeats.size());
	auto const& laborCode = project.parties().viewByIndex(Mp::One).abbreviation;
	auto const& liberalCode = project.parties().viewByIndex(Mp::Two).abbreviation;
	for (int s : balancingSeats) {
		auto const& fp = seatFpVoteShare[s];
		int const on = safeguardSources[1];
		if (!reportOpeningRates.empty() && fp.contains(on))
			reportOpeningRates[s][on] = preferenceFlowCentres[s][1];
		// Absence from a known ballot is a structural zero. An unknown roster
		// uses the simulated contest. A seat without a turnout weight cannot
		// participate in an exchange with the rest of the state.
		auto const& roster = run.runningParties[s];
		auto const& past = run.pastSeatResults[s];
		bool const hasCoalition = contains(roster,liberalCode) ||
			(run.natPartyIndex >= 0 && contains(roster,project.parties().viewByIndex(run.natPartyIndex).abbreviation));
		if (past.turnoutCount <= 0 || (!roster.empty() && (!contains(roster,laborCode) || !hasCoalition))) continue;
		if (!fp.contains(Mp::One) || !fp.contains(Mp::Two)) continue;
		double continuing = 0.;
		auto const fitted = fittedOpeningFlows(s,&continuing);
		if (!fitted) continue;
		seatIndices.push_back(s);
		auto& district = districts.emplace_back();
		district.turnout = past.turnoutCount;
		district.labor = fp.at(Mp::One);
		district.coalition = fp.at(Mp::Two);
		district.leakage = referenceLeakageFraction(s);
		district.laborTpp = 50.+partyOneNewTppMargin[s];
		if (!openingExhaustion.empty()) district.continuingDonorVotes = continuing;
		district.shoulder = 1.5*(4.+4.*variabilityUniform(0.,1.,s,0,uint32_t(VariabilityTag::MajorPrimarySafeguard)));
		double const independent = std::max(getAt(fp,run.indPartyIndex,0.),getAt(fp,EmergingIndIndex,0.));
		auto const& previous = past.fpVotePercent;
		district.laborNeed = MajorPrimarySafeguard::requestedIncrease(district.labor,
			getAt(previous,Mp::One,0.),independent,district.shoulder);
		district.coalitionNeed = MajorPrimarySafeguard::requestedIncrease(district.coalition,
			getAt(previous,Mp::Two,0.)+getAt(previous,run.natPartyIndex,0.),independent,district.shoulder);
		for (auto const& [party,rate] : preferenceSourceRates[s]) {
			for (size_t j = 0; j < safeguardSources.size(); ++j) {
				if (party != safeguardSources[j]) continue;
				district.sources[j] = {getAt(fp,party,0.),rate,preferenceFlowCentres[s][j],fitted->at(party)};
				if (!openingExhaustion.empty()) district.sources[j].continuing = 1.-getAt(openingExhaustion[s],party,0.);
			}
		}
	}

	MajorPrimarySafeguard::adjustPreferences(districts);
	MajorPrimarySafeguard::adjustPrimaries(districts);

	for (size_t i = 0; i < districts.size(); ++i) {
		int const s = seatIndices[i];
		auto const& district = districts[i];
		auto& fp = seatFpVoteShare[s];
		bool revised = fp.at(Mp::One) != district.labor || fp.at(Mp::Two) != district.coalition;
		fp.at(Mp::One) = district.labor;
		fp.at(Mp::Two) = district.coalition;
		for (auto& [party,rate] : preferenceSourceRates[s]) {
			for (size_t j = 0; j < safeguardSources.size(); ++j) {
				if (party != safeguardSources[j]) continue;
				auto const& source = district.sources[j];
				revised = revised || source.rate != rate || getAt(fp,party,0.) != source.primary;
				rate = source.rate;
				if (auto entry = fp.find(party); entry != fp.end()) entry->second = source.primary;
			}
		}
		// The ranked and live counts fit these relative rates to the final FP
		// mix themselves. Give the reporting fallback those same fitted rates
		// where the safeguard acted, until a live source count supersedes it.
		if (revised && !reportOpeningRates.empty()) {
			if (auto fitted = fittedOpeningFlows(s)) {
				for (int party : safeguardSources)
					if (getAt(fp,party,0.) > 0.) reportOpeningRates[s][party] = fitted->at(party);
			}
		}
	}
}

double SimulationIteration::referenceLeakageFraction(int s) const
{
	auto found = coalitionScenarios.find(s);
	double national = nationalsShare[s];
	if (found == coalitionScenarios.end()) return MajorPartyFpMath::coalitionLeakageFraction(national);
	return found->second.leakage.reference(1.-national,national);
}

CoalitionPreference::Shares SimulationIteration::splitCoalitionPrimaries(int s) const
{
	auto shares = seatFpVoteShare[s];
	shares.erase(CoalitionPartnerIndex); // An alias for votes already in the combined Coalition total.
	double coalition = shares.at(Mp::Two);
	shares[run.natPartyIndex] = coalition*nationalsShare[s];
	shares[Mp::Two] = coalition-shares.at(run.natPartyIndex);
	return shares;
}

// The seat margin describes one historical Labor–Coalition contest. After
// FP reconciliation we know which simulated voters must produce that margin.
// Fit the minor parties' relative preference rates once against the original
// opponent. The other matchup uses those same voters and excludes the other
// Coalition candidate, whose leakage can differ in this simulated election.
void SimulationIteration::prepareCoalitionMatchups()
{
	for (auto& [s,scenario] : coalitionScenarios) {
		constrainCoalitionPrimariesToTpp(s);
		scenario.priorFp = splitCoalitionPrimaries(s);
		auto donors = scenario.priorFp;
		double const referenceTpp = 50.+partyOneNewTppMargin[s];
		double const referenceLeak = scenario.leakage.reference(donors.at(Mp::Two),donors.at(run.natPartyIndex));
		donors.erase(run.natPartyIndex);
		auto& rates = scenario.rates;
		for (auto [id,rate] : overallPreferenceFlow) rates[id] = std::clamp(rate*.01,0.,1.);
		rates.try_emplace(OthersIndex,.5);
		for (auto [id,rate] : preferenceSourceRates[s]) rates[id] = rate;
		for (auto [id,votes] : donors) rates.try_emplace(id,rates.at(OthersIndex));
		if (!LiveFpTpp::anchorRates(donors,referenceTpp-referenceLeak,rates)) {
			// In an extreme tail the sampled leakage alone can exceed the
			// entire starting Labor TPP, even with zero Labor primaries. Use
			// its nearest feasible rate before fitting the remaining voters.
			double& rate = scenario.leakage.nationalReference ? scenario.leakage.liberal : scenario.leakage.national;
			double excludedFraction = scenario.leakage.nationalReference ? 1.-nationalsShare[s] : nationalsShare[s];
			auto& shares = seatFpVoteShare[s];
			double major = shares.at(Mp::One)+shares.at(Mp::Two);
			if (major*excludedFraction > 0) rate = std::min(rate,referenceTpp/(major*excludedFraction));
			auto labor = MajorPartyFpMath::compatibleClassicLaborPrimary(shares.at(Mp::One),major,
				referenceTpp,rate*excludedFraction,0.);
			if (!labor) throw InvalidIteration();
			shares[Mp::One] = *labor;
			shares[Mp::Two] = major-*labor;
			scenario.priorFp = splitCoalitionPrimaries(s);
			donors = scenario.priorFp;
			double leak = scenario.leakage.reference(donors.at(Mp::Two),donors.at(run.natPartyIndex));
			donors.erase(run.natPartyIndex);
			if (!LiveFpTpp::anchorRates(donors,referenceTpp-leak,rates)) throw InvalidIteration();
		}
		scenario.results = CoalitionPreference::projectPrimaries(scenario,scenario.priorFp,
			run.natPartyIndex,referenceTpp,OthersIndex);
	}
}

void SimulationIteration::incorporateLiveResults()
{
	if (!sim.isLive() || run.doingBettingOddsCalibrations ||
		run.doingLiveBaselineSimulation) {
		return;
	}
	if (!liveElection) {
		throw std::runtime_error(
			"Live result incorporation requires a generated live scenario.");
	}

	// First update the primary vote. A one-point shift from Labor to a party
	// giving Labor 38% of its preferences costs Labor 0.62 TPP points, whether
	// the shift came from a local booth or from districts elsewhere. The FP
	// forecast has already allowed for how representative its samples are.
	std::vector<std::optional<double>> classicMargins(project.seats().count());
	if (run.isLiveAutomatic()) classicTppContributions.resize(classicMargins.size());
	countedIndependentInEmergingSlot.resize(classicMargins.size());
	bool needsSeparateTpp = false;
	for (int s = 0; s < project.seats().count(); ++s) {
		auto account = run.isLiveAutomatic() ? liveElection->classicPreferenceAccount(s) : nullptr;
		auto split = coalitionScenarios.find(s);
		if (run.isLiveAutomatic() && split != coalitionScenarios.end() &&
			!liveElection->getFinalSeatResult(run.seatLookup.seat(s).name)) {
			auto& scenario = split->second;
			incorporateLiveSeatFp(s);
			auto const current = splitCoalitionPrimaries(s);
			scenario.results = CoalitionPreference::projectPrimaries(scenario,current,run.natPartyIndex,
				partyOneNewTppMargin[s]+50.,OthersIndex);
			liveElection->updateCoalitionMatchups(s,scenario,current);
			double const referenceChange = scenario.results.labor[scenario.leakage.nationalReference]
				- (partyOneNewTppMargin[s]+50.);
			classicMargins[s] = partyOneNewTppMargin[s]+referenceChange;
		}
		else if (account) {
			classicTppContributions[s].eligible = 1;
			auto priorFp = seatFpVoteShare[s];
			incorporateLiveSeatFp(s);
			classicMargins[s] = projectLiveClassicTpp(s,*account,std::move(priorFp));
		}
		else incorporateLiveSeatFp(s);
		if (!classicMargins[s]) needsSeparateTpp = true;
	}
	// Seats needing the separate joint calculation (including exhaustion
	// and official final results) still see the original whole-election
	// TPP draw. Then install the margins calculated from the FP accounts.
	if (needsSeparateTpp) incorporateLiveTpp();
	for (int s = 0; s < project.seats().count(); ++s)
		if (classicMargins[s]) partyOneNewTppMargin[s] = *classicMargins[s];
}

// Link this draw's reconciled pre-count FP and TPP to its accepted live FP.
// Booth preparation has identified the measured ballots and their sources.
// Turnout and count revisions belong to this scenario, so they are read here.
// The resulting source rates travel with the same draw into the ranking count.
std::optional<double> SimulationIteration::projectLiveClassicTpp(int s, LiveFpTpp::District const& account,
	std::map<int,double> priorFp)
{
	auto const& name = run.seatLookup.seat(s).name;
	auto totals = liveElection->getSeatAggregateVoteTotals(name);
	if (!totals || totals->tpp <= 0) return {};
	auto measured = liveElection->getSeatVoteCountAccount(name,LiveData::CountKind::Tpp);
	double labor = 0, coalition = 0;
	if (measured) {
		labor = getAt(*measured->counted,Mp::One,0.);
		coalition = getAt(*measured->counted,Mp::Two,0.);
	}
	auto current = seatFpVoteShare[s];
	// The legacy Coalition placeholder duplicates a share already present in
	// the combined Coalition FP. It represents no additional ballots here.
	priorFp.erase(CoalitionPartnerIndex);
	current.erase(CoalitionPartnerIndex);
	auto& saved = preferenceSourceRates[s];
	PreferenceModel::Shares rates(saved.begin(),saved.end());
	double const others = getAt(rates,OthersIndex,getAt(overallPreferenceFlow,OthersIndex,50.)*.01);
	// A donor carved from Others may first appear after the baseline was saved.
	// Use its configured starting flow until this draw has a sampled one.
	if (run.preferenceModel && run.preferenceModel->isActive())
		for (auto [party,rate] : run.preferenceModel->districtClassicPriors(s)) rates.try_emplace(party,rate);
	auto includeSources = [&](auto const& ballots) {
		for (auto const& [party,n] : ballots) rates.try_emplace(party,
			std::clamp(getAt(overallPreferenceFlow,party,100*others)*.01,0.,1.));
	};
	includeSources(priorFp);
	includeSources(current);
	includeSources(account.covered);
	// The live principal may occupy the emerging slot on this draw. Use one
	// identity for the measured count and both FP accounts, then translate its
	// rate back before the candidate exclusions consume the simulated ballot.
	auto fpAccount = liveElection->getSeatVoteCountAccount(name,LiveData::CountKind::Fp);
	bool const identifiedPrincipal = (fpAccount && fpAccount->projected->contains(run.indPartyIndex)) ||
		getAt(account.covered,run.indPartyIndex,0.) > 0;
	auto usesEmergingSlot = [&](auto const& shares) {
		return identifiedPrincipal && getAt(shares,run.indPartyIndex,0.) == 0 &&
			getAt(shares,EmergingIndIndex,0.) > 0;
	};
	bool const emergingPrincipal = usesEmergingSlot(current);
	if (usesEmergingSlot(priorFp)) {
		rates[run.indPartyIndex] = getAt(rates,EmergingIndIndex,others);
		priorFp[run.indPartyIndex] = getAt(priorFp,EmergingIndIndex,0.);
		priorFp.erase(EmergingIndIndex);
	}
	if (emergingPrincipal) {
		current[run.indPartyIndex] = current.at(EmergingIndIndex);
		current.erase(EmergingIndIndex);
	}
	double const priorTpp = partyOneNewTppMargin[s]+50.;
	auto const* exclusions = preferenceElection ? preferenceElection->exclusions : nullptr;
	auto result = LiveFpTpp::project(account,priorFp,priorTpp,current,std::move(rates),totals->tpp,labor,coalition,
		nullptr,exclusions,s);
	if (!result) return {};
	classicTppContributions[s] = {1,1,result->primaryChange,result->measuredChange,
		result->learnedChange,result->broadPreferenceChange};
	if (run.preferenceModel) {
		if (collectPreferenceReference || LiveStatewidePreferences::includeDraw(iterationIndex,sim.getSettings().numIterations))
			liveClassicSources.emplace(s,std::move(result->sources));
		// With an unchanged primary draw and no preference evidence, exclusions
		// perform their ordinary initial fit, including any small IND/OTH merge.
		bool const partyRatesChanged = std::any_of(account.rateChange.begin(),account.rateChange.end(),
			[](auto const& entry) { return entry.second != 0; });
		bool primaryChange = std::any_of(result->rates.begin(),result->rates.end(),[&](auto const& row) {
			return getAt(priorFp,row.first,0.) != getAt(current,row.first,0.);
		});
		if (primaryChange || labor+coalition > 0 || partyRatesChanged || (exclusions && exclusions->changes.contains(s)) ||
			account.transferOddsMultiplier != 1. || !account.districtFlowOdds.empty()) {
			if (emergingPrincipal) result->rates[EmergingIndIndex] = result->rates.at(run.indPartyIndex);
			saved.assign(result->rates.begin(),result->rates.end());
		}
	}
	if (result->laborPercent == priorTpp) return partyOneNewTppMargin[s];
	return result->laborPercent-50.;
}

void SimulationIteration::incorporateLiveTpp()
{
	std::vector<double> prior;
	for (double margin : partyOneNewTppMargin) prior.push_back(transformVoteShare(margin + 50.));
	auto conditioned = liveElection->integrateTpp(prior);
	if (!conditioned) {
		incorporateLegacyLiveTpp();
		return;
	}
	if (conditioned->size() != prior.size()) throw InvalidIteration();
	for (int s = 0; s < project.seats().count(); ++s) {
		if (!std::isfinite(conditioned->at(s))) throw InvalidIteration();
		// An unchanged transformed estimate means no TPP adjustment was made.
		// Reuse the original share instead of rounding it through an inverse
		// transformation. Counted bounds are still checked below, even in this case.
		double const originalShare = partyOneNewTppMargin[s] + 50;
		double share = conditioned->at(s) == prior[s]
			? originalShare : detransformVoteShare(conditioned->at(s));
		auto const& seat = run.seatLookup.seat(s);
		auto account = liveElection->getSeatVoteCountAccount(seat.name, LiveData::CountKind::Tpp);
		if (account) {
			// Conditioning already specifies the full-seat draw. Project only if
			// counted lower bounds require it; another remaining-pool blend would
			// distort the covariance and double the effect of ordinary evidence.
			auto partition = LiveTurnoutMath::partitionAccount(*account, [](int party) { return party; });
			auto shares = LiveFpIntegration::constrainToCounted(partition, {{0, share}, {1, 100 - share}});
			share = shares.at(0);
		}
		if (share != originalShare) partyOneNewTppMargin[s] = share - 50;
	}
}

void SimulationIteration::incorporateLegacyLiveTpp()
{
	// Blend the prior seat TPP toward the live baseline, then add the independent
	// election, region and seat deviations supplied by LiveV2. Deviations are
	// additive on the transformed vote-share scale.
	auto const electionTppInformation =
		liveElection->getFinalSpecificTppInformation();
	if (!std::isfinite(electionTppInformation.deviation)) {
		throw InvalidIteration();
	}
	for (int seatIndex = 0;
		seatIndex < project.seats().count(); ++seatIndex) {
		auto const& seat = run.seatLookup.seat(seatIndex);
		auto const seatInformation =
			liveElection->getSeatTppInformation(seat.name);
		int const regionIndex = run.seatLookup.region(seatIndex);
		if (regionIndex == RegionCollection::InvalidIndex) {
			throw InvalidIteration();
		}
		double const regionDeviation =
			liveElection->getRegionFinalSpecificTppDeviation(regionIndex);
		if (!std::isfinite(seatInformation.baseline) ||
			!std::isfinite(seatInformation.deviation) ||
			!std::isfinite(regionDeviation)) {
			throw InvalidIteration();
		}

		double const baselineWeight = liveBlendWeight(
			seatInformation.completion, seatInformation.confidence);
		double const totalDeviation =
			electionTppInformation.deviation +
			regionDeviation +
			seatInformation.deviation;
		if (baselineWeight > 0.0 || totalDeviation != 0) {
			double const baselineMargin =
				detransformVoteShare(seatInformation.baseline) - 50.0;
			double const mixedMargin = mix(
				partyOneNewTppMargin[seatIndex],
				baselineMargin,
				baselineWeight);
			double transformedTpp =
				transformVoteShare(mixedMargin + 50.0);
			transformedTpp += totalDeviation;
			partyOneNewTppMargin[seatIndex] =
				detransformVoteShare(transformedTpp) - 50.0;
		}
		auto account = liveElection->getSeatVoteCountAccount(seat.name, LiveData::CountKind::Tpp);
		if (account) {
			// The baseline blend can otherwise change published classic TPP votes.
			// Inferred TPP is deliberately absent from the fixed counted account.
			auto partition = LiveTurnoutMath::partitionAccount(*account, [](int party) { return party; });
			double alp = partyOneNewTppMargin[seatIndex] + 50.;
			auto shares = LiveTurnoutMath::reconcileForecast(std::move(partition), {{0, alp}, {1, 100. - alp}});
			partyOneNewTppMargin[seatIndex] = shares.at(0) - 50.;
		}
	}

}

void SimulationIteration::prepareLiveFpCandidates(int seatIndex, LiveTurnoutMath::PartyAccount const& account,
	LiveData::FpIntegrationInformation const& integration)
{
	// Usually every configured party already has a prior draw. A separately
	// identified candidate that previously belonged to generic Others takes a
	// share from that same source; creating its slot does not create new votes.
	auto& prior = seatFpVoteShare[seatIndex];
	auto const& seat = run.seatLookup.seat(seatIndex);
	auto const information = liveElection->getSeatFpInformation(seat.name);
	double reservedIndependentShare = 0;
	if (integration.poolIndependents) {
		// An anonymous independent forecast belongs to the pool when neither
		// candidate has a matched prior. Combine it before applying shared
		// election and region movements to the pre-count draw.
		auto& others = prior[OthersIndex];
		for (int party : {run.indPartyIndex, EmergingIndIndex}) {
			auto found = prior.find(party);
			if (found == prior.end()) continue;
			reservedIndependentShare += found->second;
			others += found->second;
			prior.erase(found);
		}
	}
	for (auto const& [party,votes] : account.projected) {
		if (party < 0 || party >= project.parties().count() || party == run.natPartyIndex) continue;
		if (integration.poolIndependents && party == run.indPartyIndex) continue;
		if (prior.contains(party) && prior.at(party) > LiveSimulationMath::EvidenceEpsilon) continue;
		if (party == run.indPartyIndex && getAt(prior,EmergingIndIndex,0.) > 0) continue;
		// The booth comparison uses a minimum baseline share of 1% for
		// swing calculations. Use the actual baseline draws to identify
		// parties sharing Others, then divide that pool once below.
		if (contains(integration.partiesFromOthers, party)) continue;
		auto found = information.find(party);
		if (found == information.end()) continue;
		double source = getAt(prior,OthersIndex,0.);
		double requested = detransformVoteShare(found->second.baseline);
		double share = std::min(std::max(0.0, source - reservedIndependentShare), requested);
		prior[party] = share;
		prior[OthersIndex] = source-share;
	}
	LiveFpIntegration::assignMissingPartyPriors(prior, OthersIndex, integration.partiesFromOthers,
		integration.othersPoolSize, reservedIndependentShare);
}

void SimulationIteration::conditionLiveFpPrior(int seatIndex)
{
	// Election and regional movements are supported by many locations. Apply
	// them to the correlated pre-election draw before local precision weighting,
	// so broad local uncertainty cannot erase an already supported shared shift.
	auto const& seat = run.seatLookup.seat(seatIndex);
	auto const& movement = liveElection->getSeatFpIntegrationInformation(seat.name)->sharedDeviation;
	bool changed = false;
	for (auto& [party,share] : seatFpVoteShare[seatIndex]) {
		if (party == CoalitionPartnerIndex || share <= LiveSimulationMath::EvidenceEpsilon) continue;
		int source = party == EmergingIndIndex ? run.indPartyIndex : party;
		double deviation = getAt(movement,source,0.);
		if (!std::isfinite(deviation)) throw InvalidIteration();
		if (deviation != 0) {
			share = detransformVoteShare(transformVoteShare(share)+deviation);
			changed = true;
		}
	}
	// Normalisation is needed after an adjustment, not merely because live
	// analysis exists. A second pass over unchanged shares can itself round them.
	if (changed) normaliseSeatFp(seatIndex);
}

void SimulationIteration::recombineLiveCoalition(int seatIndex)
{
	if (run.natPartyIndex < 0) return;
	auto& shares = seatFpVoteShare[seatIndex];
	double coalition = getAt(shares,Mp::Two,0.)+getAt(shares,run.natPartyIndex,0.);
	if (coalition > 0) nationalsShare[seatIndex] = getAt(shares,run.natPartyIndex,0.)/coalition;
	shares[Mp::Two] = coalition;
	shares.erase(run.natPartyIndex);
}

void SimulationIteration::incorporateLiveSeatFp(int seatIndex)
{
	auto const& seat = run.seatLookup.seat(seatIndex);
	auto final = liveElection->getOfficialPrimaries(seat.name);
	if (final) {
		// A completed official district count replaces the whole prior draw,
		// including anonymous-candidate tails. Preserve the simulator's temporary
		// combined Coalition representation until the final-result step below.
		double total = 0;
		for (auto const& [party, votes] : final->fp) {
			total += votes;
		}
		seatFpVoteShare[seatIndex].clear();
		for (auto const& [party, votes] : final->fp) {
			seatFpVoteShare[seatIndex][party] = double(100 * votes / total);
		}
		recombineLiveCoalition(seatIndex);
		return;
	}
	auto rawAccount = liveElection->getSeatVoteCountAccount(seat.name,LiveData::CountKind::Fp);
	auto const* information = liveElection->getSeatFpIntegrationInformation(seat.name);
	if (!rawAccount) return;
	if (!information) throw std::runtime_error("Missing prepared live FP precision information.");

	// Keep the flow at the simulator boundary explicit: identify the same
	// candidates, condition the prior on shared evidence, integrate local count
	// draws by precision, then restore the simulator's combined Coalition slot.
	double const originalCoalition = getAt(seatFpVoteShare[seatIndex], Mp::Two, 0.0);
	double const originalNationalsFraction = nationalsShare[seatIndex];
	if (run.natPartyIndex >= 0) assignNationalsVotes(seatIndex);
	double const originalLiberal = getAt(seatFpVoteShare[seatIndex], Mp::Two, 0.0);
	double const originalNational = getAt(seatFpVoteShare[seatIndex], run.natPartyIndex, 0.0);
	if (information->evidenceGate > 0) {
		auto raw = LiveTurnoutMath::partitionAccount(*rawAccount,[](int id) { return id; });
		prepareLiveFpCandidates(seatIndex,raw,*information);
	}
	conditionLiveFpPrior(seatIndex);
	if (information->evidenceGate > 0)
		integrateLiveFpAccount(seatIndex,*rawAccount,*information);
	// Splitting the Coalition is bookkeeping for candidate-specific evidence.
	// If neither component changed, restore its original total and ratio exactly;
	// an unnecessary sum/division would introduce a purely numerical movement.
	if (run.natPartyIndex >= 0
		&& getAt(seatFpVoteShare[seatIndex], Mp::Two, 0.0) == originalLiberal
		&& getAt(seatFpVoteShare[seatIndex], run.natPartyIndex, 0.0) == originalNational) {
		seatFpVoteShare[seatIndex][Mp::Two] = originalCoalition;
		seatFpVoteShare[seatIndex].erase(run.natPartyIndex);
		nationalsShare[seatIndex] = originalNationalsFraction;
	}
	else {
		recombineLiveCoalition(seatIndex);
	}
}

void SimulationIteration::integrateLiveFpAccount(int seatIndex,
	LiveData::VoteCountAccount const& raw, LiveData::FpIntegrationInformation const& information)
{
	auto& shares = seatFpVoteShare[seatIndex];
	// A principal independent can be stored in the existing emerging slot.
	// Ballot IDs remain distinct in the live account; only this modelling
	// boundary combines unrepresented candidates into the anonymous pool.
	int principal = run.indPartyIndex;
	if (information.poolIndependents) principal = OthersIndex;
	else if (getAt(shares,run.indPartyIndex,0.) <= LiveSimulationMath::EvidenceEpsilon &&
		getAt(shares,EmergingIndIndex,0.) > 0) principal = EmergingIndIndex;
	auto priorGroup = [&](int id) {
		if (id == CoalitionPartnerIndex || id == EmergingPartyIndex) return OthersIndex;
		if (id == run.indPartyIndex) return principal;
		if (id == EmergingIndIndex) {
			if (principal == EmergingIndIndex) return principal;
			return OthersIndex;
		}
		return id;
	};
	auto countGroup = [&](int id) {
		if (id == run.indPartyIndex) return principal;
		return id >= 0 && id < project.parties().count() ? id : OthersIndex;
	};
	auto account = LiveTurnoutMath::partitionAccount(raw,countGroup);
	if (principal == EmergingIndIndex) {
		// Use the accepted count to identify the candidate for reporting,
		// including in draws that revise some of the counted ballots.
		auto const& seatName = run.seatLookup.seat(seatIndex).name;
		auto const accepted = run.liveElection->getSeatVoteCountAccount(seatName, LiveData::CountKind::Fp);
		countedIndependentInEmergingSlot[seatIndex] =
			accepted && getAt(*accepted->counted, run.indPartyIndex, 0.0) > 0.0;
	}
	std::map<int,double> prior;
	for (auto const& [id,p] : shares) if (id != CoalitionPartnerIndex) prior[priorGroup(id)] += p;
	auto integrated = LiveFpIntegration::integrate(account,prior,information,priorGroup,countGroup);
	if (information.poolIndependents) {
		// The combined vote now reflects both the pre-count forecast and the
		// breadth of the local count. Restore the main report's IND share from
		// that pool. The ranking ballot recovers the second candidate from the
		// same pool, using exactly the same allocation of outstanding votes.
		double& pool = integrated.at(OthersIndex);
		double share = LiveFpIntegration::splitCountedCandidate(raw, pool, run.indPartyIndex,
			[&](int party) { return countGroup(party) == OthersIndex; });
		integrated[run.indPartyIndex] = share;
		pool -= share;
	}
	// The principal independent is already separate, including when their
	// share was just recovered from the pool above. Only the other ballot
	// lines can support an anonymous contender in this draw.
	LiveFpIntegration::restoreAnonymousFpShares(integrated, shares, raw,
		priorGroup(EmergingIndIndex) == OthersIndex,
		[&](int id) { return id != run.indPartyIndex && countGroup(id) == OthersIndex; }, information,
		variabilityUniform(0.,1.,seatIndex,0,uint32_t(VariabilityTag::EmergingPartyCarrier)),
		variabilityUniform(0.,1.,seatIndex,0,uint32_t(VariabilityTag::EmergingPartyEvidence)),
		[&](int id) { return variabilityNormal(0.,1.,seatIndex,id,uint32_t(VariabilityTag::GroupedCandidateSize)); });
	shares = std::move(integrated);
}

// Select the final candidates and their TCP result for one simulated seat.
// Primaries and TPP have already been generated (and integrated with live
// evidence where available). Preferences decide who survives; the final share
// then uses prepared TPP for Labor/Coalition or transfers for other pairs. The
// active ranking model returns the pair directly from its exclusions. The
// existing count has a separate Liberal/National pairing check to handle its
// combined Coalition vote. Both counts use the same live and reporting steps.
void SimulationIteration::determineSeatFinalResult(int seatIndex)
{
	Seat const& seat = run.seatLookup.seat(seatIndex);
	if (run.isLiveAutomatic()) {
		auto final = liveElection->getFinalSeatResult(seat.name);
		if (final) {
			if (run.preferenceModel && run.preferenceModel->coversDistrict(seatIndex)) {
				preferenceComparisons[seatIndex].model.status = PreferenceModel::Status::FinalOfficial;
			}
			coalitionScenarios.erase(seatIndex); // Both counterfactual estimates ended with the official result.
			// Final TCP fixes both the pairing and winner. Re-running exclusions could
			// otherwise retain an obsolete pairing or override a known result with a
			// preference assumption. Restore the final separate Liberal/National FP
			// counts at this same boundary, without another sampled allocation.
			double fpTotal = 0;
			for (auto const& [party, votes] : final->fp) {
				fpTotal += votes;
			}
			seatFpVoteShare[seatIndex].clear();
			for (auto const& [party, votes] : final->fp) {
				seatFpVoteShare[seatIndex][party] = double(100 * votes / fpTotal);
			}
			auto first = final->tcp.begin();
			auto second = std::next(first);
			double total = first->second + second->second;
			seatTcpVoteShare[seatIndex] = {{first->first, second->first}, double(100 * first->second / total)};
			if (final->tpp.contains(Mp::One) && final->tpp.contains(Mp::Two)) {
				double continuing = final->tpp.at(Mp::One) + final->tpp.at(Mp::Two);
				if (continuing > 0.) partyOneNewTppMargin[seatIndex] = 100.*final->tpp.at(Mp::One)/continuing - 50.;
			}
			bool firstWins = first->second > second->second;
			if (!final->winner && first->second == second->second) {
				// The TCP is known even if the commission has yet to resolve a tie.
				firstWins = variabilityUniform(0., 1., seatIndex, 0, uint32_t(VariabilityTag::LiveManualOverrides)) < .5;
			}
			seatWinner[seatIndex] = final->winner.value_or(firstWins ? first->first : second->first);
			return;
		}
	}
	using PartyVotes = std::pair<int, double>;
	auto const* official = run.isLiveAutomatic() ? liveElection->getOfficialPrimaries(seat.name) : nullptr;
	auto distribution = official && official->distribution && official->distribution->distributionStarted
		? official->distribution.get() : nullptr;
	auto target = distribution ? LiveData::distributionTarget(*distribution,
		liveElection->getSeatVoteCountAccount(seat.name,LiveData::CountKind::Tcp)) : std::nullopt;
	auto const officialPair = official ? official->finalists : std::nullopt;
	auto partyVoteLess = [](PartyVotes const& a, PartyVotes const& b) {
		return a.second < b.second;
	};

	// Transfer FP shares into the candidate-elimination count. Generic Others
	// is not a candidate, so its preferences are distributed from the outset.
	std::vector<PartyVotes> originalVoteShares;
	std::vector<PartyVotes> excludedVoteShares;
	std::vector<PartyVotes> accumulatedVoteShares;
	seatFpVoteShare[seatIndex].erase(CoalitionPartnerIndex);
	// Match the principal independent in the live account to the existing
	// emerging slot when this draw has no separate named-independent share.
	// This identity match is also used for live TCP integration below. It does
	// not by itself establish candidacy: an uncounted feed must not change the
	// preference calculation compared with the same pre-election draw.
	bool const separateIndependentPresent =
		getAt(seatFpVoteShare[seatIndex], run.indPartyIndex, 0.) >
		LiveSimulationMath::EvidenceEpsilon;
	bool livePrincipalProxy = false;
	bool observedEmergingCandidate = false;
	if (liveElection) {
		auto account = liveElection->getSeatVoteCountAccount(seat.name, LiveData::CountKind::Fp);
		if (account) {
			livePrincipalProxy = account->projected->contains(run.indPartyIndex)
				&& !separateIndependentPresent;
			observedEmergingCandidate = livePrincipalProxy &&
				getAt(*account->counted, run.indPartyIndex, 0.0) > 0.0;
		}
	}
	// The configured ballot is available to both ordinary and live forecasts.
	// Preserve a known emerging candidate's place in exclusions even below the
	// FP reporting threshold; it can still receive preferences. With no such
	// evidence, retain the existing treatment of small anonymous draws as Others.
	// recordSeatFpVotes resolves reporting identity and applies the threshold
	// to the remaining emerging shares after this count.
	bool const knownEmergingCandidate = IndependentCandidacy::hasKnownEmergingCandidate(
		run.indCount[seatIndex], separateIndependentPresent, observedEmergingCandidate);
	double mergedIndependent = 0.0;
	if (!knownEmergingCandidate && !official) {
		double const emergingBefore = run.preferenceModel ?
			getAt(seatFpVoteShare[seatIndex], EmergingIndIndex, 0.0) : 0.0;
		IndependentCandidacy::mergeSmallEmergingFpIntoOthers(
			seatFpVoteShare[seatIndex], detransformVoteShare(run.indEmergence.fpThreshold));
		if (run.preferenceModel) {
			mergedIndependent = emergingBefore - getAt(seatFpVoteShare[seatIndex], EmergingIndIndex, 0.0);
		}
	}
	std::optional<int> secondaryIndependent;
	if (run.preferenceModel && run.preferenceModel->coversDistrict(seatIndex)) {
		auto const* information = liveElection && run.isLiveAutomatic()
			? liveElection->getSeatFpIntegrationInformation(seat.name) : nullptr;
		if (information) secondaryIndependent = information->secondaryIndependent;
		countSeatPreferences(seatIndex, mergedIndependent, secondaryIndependent, information, distribution, target);
		if (run.preferenceModel->isActive()) {
			auto rankingPair = integrateRankingFinalPair(seatIndex, livePrincipalProxy, secondaryIndependent);
			if (rankingPair) {
				auto const& count = preferenceComparisons[seatIndex].model;
				if (!count.jointThreeCandidateFlows.empty()
					&& count.laborTpp != (partyOneNewTppMargin[seatIndex] + 50.0) * 0.01) {
					// The same three-way ballot account supplied this pair and
					// the classic TPP. Record it for the seat and election totals.
					partyOneNewTppMargin[seatIndex] = 100.0 * count.laborTpp - 50.0;
				}
				// The ranking account splits the Coalition on a private copy.
				// Restore the same Liberal and National primaries for the report.
				if (hasNationalsVotesToRestore(seatIndex)) assignNationalsVotes(seatIndex);
				recordSeatFinalPair(seatIndex, *rankingPair);
				return;
			}
			// Keep this election scenario if the ranking could not be used.
			// The original count resolves this seat and the log retains the
			// reason for the fallback. Rejecting the draw could bias results.
		}
	}
	if (distribution) {
		auto final=continueWithoutRankedPreferences(seatIndex,*distribution,target);
		if (hasNationalsVotesToRestore(seatIndex)) assignNationalsVotes(seatIndex);
		recordSeatFinalPair(seatIndex,final);
		return;
	}
	for (auto const& partyVote : seatFpVoteShare[seatIndex]) {
		if (partyVote.second == 0.0) continue;
		if (partyVote.first == OthersIndex) {
			// always exclude "Others" before considering other candidates
			excludedVoteShares.push_back(partyVote);
		}
		else {
			originalVoteShares.push_back(partyVote);
		}
	}
	if (originalVoteShares.size() < 2 && !officialPair) {
		throw InvalidIteration();
	}
	accumulatedVoteShares = originalVoteShares;

	auto softenExtremePreferenceFlow = [](double flow) {
		flow = std::clamp<double>(flow, 1.0, 99.0);
		if (flow > 85.0) {
			return basicTransformedSwing(85.0, flow - 85.0);
		}
		if (flow < 15.0) {
			return 100.0 - basicTransformedSwing(85.0, 15.0 - flow);
		}
		return flow;
	};

	// Allocate all already-excluded votes among candidates remaining in the
	// count. The function is rerun after each exclusion because destinations
	// and known non-classic preference flows depend on the surviving pair.
	// The optional source account records only the actual final allocation,
	// never the earlier rounds or the private Coalition pairing check. This
	// observes existing arithmetic; it must not redraw or reorder preferences.
	bool recordFinalTransfers = false;
	std::vector<PreferenceModel::FinalSource> legacySources;
	int legacyFirstRecipient = -1;
	// The legacy count, including its use as a fallback or for calibrating
	// odds, distributes the same grouped pile before the first exclusion.
	// Base the safeguard on original FP throughout. Inherited votes cannot
	// qualify a candidate to receive more of the same pile on the next pass.
	auto const& primaries = seatFpVoteShare[seatIndex];
	IndependentCandidacy::OtherCandidateRoster const roster{run.othCount[seatIndex], run.indCount[seatIndex]};
	int const separateIndependents = int(getAt(primaries, run.indPartyIndex, 0.0) > 0.0) +
		int(getAt(primaries, EmergingIndIndex, 0.0) > 0.0);
	int const groupedCandidates = roster.remaining(separateIndependents, getAt(primaries, EmergingPartyIndex, 0.0) > 0.0);
	std::map<int, double> reducedOthersWeights;
	for (int party : {run.indPartyIndex, EmergingIndIndex}) {
		double const primary = getAt(primaries, party, 0.0);
		if (primary <= 0.0) continue;
		double const factor = IndependentCandidacy::othersPreferenceWeight(primary,
			getAt(primaries, OthersIndex, 0.0), groupedCandidates);
		if (factor < 1.0) reducedOthersWeights.emplace(party, factor);
	}
	auto allocateVotes = [&](std::vector<PartyVotes>& accumulatedVoteShares, std::vector<PartyVotes> const& excludedVoteShares) {
		if (accumulatedVoteShares.empty()) {
			throw InvalidIteration();
		}
		for (auto [sourceParty, sourceVoteShare] : excludedVoteShares) {
			// This is a fallback estimate for parties without a specified within-party exhaust rate
			// Typically non-classic exhaust rates are a bit higher than classic ones
			double const sourceExhaustRate =
				getAt(overallExhaustRate, sourceParty, 0.0);
			double survivalRate = sourceExhaustRate ?
				(1.0 - sourceExhaustRate) * 0.85 : 1.0;
			// Fallback figure for major parties when OPV is in force. Past observations suggest a somewhat lower
			// exhaust rate for ALP votes than other parties
			if (sourceParty == Mp::One &&
				getAt(overallExhaustRate, OthersIndex, 0.0) > 0.01) {
				survivalRate = 0.5;
			}
			else if (sourceParty == Mp::Two &&
				getAt(overallExhaustRate, OthersIndex, 0.0) > 0.01) {
				survivalRate = 0.4;
			}

			// if it's a final-two situation, check if we have known preference flows
			if (accumulatedVoteShares.size() == 2) {
				if (run.ncPreferenceFlow.contains(sourceParty)) {
					auto const& item = run.ncPreferenceFlow.at(sourceParty);
					std::pair<int, int> targetParties = { accumulatedVoteShares[0].first, accumulatedVoteShares[1].first };
					if (item.contains(targetParties)) {
						double flow = item.at(targetParties);
						// Based on previous elections Mirani ONP member got better flows than expected for an ONP candidate, expect this to continue as KAP to some extent
						if (seat.name == "Mirani" && run.getTermCode() == "2024qld" && isMajor(sourceParty) && targetParties.first == 3) flow += 5.0;
						if (seat.name == "Mirani" && run.getTermCode() == "2024qld" && isMajor(sourceParty) && targetParties.second == 3) flow -= 5.0;

						// higher flow for ON in regional areas, as suggested by results from 2017/2020 in Qld
						if (targetParties.first >= 0 && targetParties.second >= 0) {
							double regionalBoost = 5.0 - (10.0 * run.regionalProportion);
							if (run.seatTypes.at(seatIndex) == SimulationRun::SeatType::Provincial || run.seatTypes.at(seatIndex) == SimulationRun::SeatType::Rural) {
								if (sourceParty == Mp::Two && project.parties().viewByIndex(targetParties.first).abbreviation == "ON" && targetParties.second == Mp::One) flow += 5.0 + regionalBoost;
								if (sourceParty == Mp::Two && project.parties().viewByIndex(targetParties.second).abbreviation == "ON" && targetParties.first == Mp::One) flow -= 5.0 + regionalBoost;
							}
							else {
								if (sourceParty == Mp::Two && project.parties().viewByIndex(targetParties.first).abbreviation == "ON" && targetParties.second == Mp::One) flow -= 5.0 + regionalBoost;
								if (sourceParty == Mp::Two && project.parties().viewByIndex(targetParties.second).abbreviation == "ON" && targetParties.first == Mp::One) flow += 5.0 + regionalBoost;
							}
						}

						double transformedFlow = transformVoteShare(flow);
						// Higher variation in preference flow under OPV
						double randomFactorFlow = variabilityNormal(
							0.0, 12.0 + 10.0 * (1.0 - survivalRate), seatIndex,
							RandomGenerator::combinePartyIds(sourceParty, RandomGenerator::combinePartyIds(targetParties.first, targetParties.second)),
							uint32_t(VariabilityTag::PrefFlowKnown)
						);
						transformedFlow += randomFactorFlow;
						flow = detransformVoteShare(transformedFlow);
						flow = softenExtremePreferenceFlow(flow);
						if (survivalRate && survivalRate < 1.0) {
							double transformedSurvival = transformVoteShare(survivalRate * 100.0);
							double randomFactorSurvival = variabilityNormal(
								0.0, 15.0, seatIndex,
								RandomGenerator::combinePartyIds(sourceParty, RandomGenerator::combinePartyIds(targetParties.first, targetParties.second)),
								uint32_t(VariabilityTag::ExhaustKnown)
							);
							transformedSurvival += randomFactorSurvival;
							survivalRate = detransformVoteShare(transformedSurvival) * 0.01;
						}
						if (seat.name == "Kiama" && run.getTermCode() == "2023nsw" && sourceParty == Mp::One) {
							flow = 50.0;
							survivalRate = 0.2;
						}
						if ((seat.name == "Narungga" || seat.name == "MacKillop") && run.getTermCode() == "2026sa" && sourceParty == Mp::One) {
							flow = 50.0;
						}
						// later, include custom exhaust rate for known nc preference flows
						accumulatedVoteShares[0].second += sourceVoteShare * 0.01 * flow * survivalRate;
						accumulatedVoteShares[1].second += sourceVoteShare * 0.01 * (100.0 - flow) * survivalRate;
						if (recordFinalTransfers) {
							legacySources.push_back({sourceParty, sourceVoteShare * 0.01, flow * 0.01 * survivalRate});
						}
						continue;
					}
				}
			}
			std::vector<double> weights(accumulatedVoteShares.size());
			int alpIndex = -1;
			int lnpIndex = -1;
			int grnIndex = -1;
			int indIndex = -1;
			// Ideally this calculation should also estimate exhaustion rates
			// replacing the above fallback values
			for (int targetIndex = 0; targetIndex < int(accumulatedVoteShares.size()); ++targetIndex) {
				auto [targetParty, targetVoteShare] = accumulatedVoteShares[targetIndex];
				if (targetParty == Mp::One) alpIndex = targetIndex;
				if (targetParty == Mp::Two ||
					targetParty == CoalitionPartnerIndex) {
					lnpIndex = targetIndex;
				}
				if (targetParty == run.grnPartyIndex) grnIndex = targetIndex;
				if (!partyIdeologies.contains(sourceParty) ||
					!partyIdeologies.contains(targetParty) ||
					!partyConsistencies.contains(sourceParty)) {
					throw InvalidIteration();
				}
				if (targetParty == run.indPartyIndex ||
					contains(run.seatIndependentLikePreferences[seatIndex], targetParty) ||
					partyIdeologies.at(targetParty) == 2) {
					indIndex = targetIndex;
				}
				int ideologyDistance = std::abs(
					partyIdeologies.at(sourceParty) -
					partyIdeologies.at(targetParty));
				if (isMajor(targetParty)) ++ideologyDistance;
				int const consistency = partyConsistencies.at(sourceParty);
				if (consistency < 0 ||
					consistency >= int(PreferenceConsistencyBase.size())) {
					throw InvalidIteration();
				}
				double consistencyBase = PreferenceConsistencyBase[consistency];
				double thisWeight = std::pow(consistencyBase, -ideologyDistance);
				double randomFactor = variabilityUniform(
					0.5, 1.5, seatIndex,
					RandomGenerator::combinePartyIds(sourceParty, targetParty),
					uint32_t(VariabilityTag::PrefFlowUnknown)
				);
				thisWeight *= randomFactor;
				thisWeight *= std::sqrt(targetVoteShare);
				weights[targetIndex] = thisWeight;
			}

			// The general preference weights above already reserve an allocation
			// for every surviving candidate. Here we change only how the combined
			// Labor and centrist/independent allocation divides between those two;
			// other candidates' weights and the source's exhaustion stay fixed.
			// For example, if those two receive 80% of the continuing Greens vote,
			// a 60% split sends 48% of that vote to the minor candidate, not 60%.
			//
			// Ordinary centrist parties use a uniform 40–75% share of that combined
			// allocation. This is a deliberately broad modelling assumption, not a
			// fitted interval: it moderates the inherited 50–90% independent rule
			// that let NXT overtake Labor too readily in the 2016 diagnostic replay.
			// Genuine/emerging independents and explicitly named local exceptions
			// retain 50–90%; e.g. Mayo's CA candidate from 2019 remains party-labelled
			// but uses the independent-like preference assumption. Primary estimates
			// and configured final-two flows are unchanged by this classification.
			//
			// Retain the existing eligibility condition: use this special split in
			// historically Coalition-leaning seats (Labor TPP margin below -5 points)
			// or seats held by a non-major candidate. Elsewhere the general weights
			// apply. Explicit final-two flows were handled above and take precedence.
			if (alpIndex >= 0 && indIndex >= 0 && sourceParty == run.grnPartyIndex &&
				(seat.tppMargin < -5.0 || !isMajor(seat.incumbent))) {
				int const candidateParty = accumulatedVoteShares[indIndex].first;
				bool const independentLike = candidateParty == run.indPartyIndex ||
					candidateParty == EmergingIndIndex ||
					contains(run.seatIndependentLikePreferences[seatIndex], candidateParty);
				double combinedWeights = weights[alpIndex] + weights[indIndex];
				double indShare = variabilityUniform(
					independentLike ? 0.5 : 0.4, independentLike ? 0.9 : 0.75,
					seatIndex, 0, uint32_t(VariabilityTag::GrnAlpIndSplit));
				weights[indIndex] = combinedWeights * indShare;
				weights[alpIndex] = combinedWeights * (1.0 - indShare);
			}

			// Same deal with OTH -> ALP/GRN
			if (alpIndex >= 0 && grnIndex >= 0 &&
				sourceParty == OthersIndex) {
				double combinedWeights = weights[alpIndex] + weights[grnIndex];
				double grnShare = variabilityUniform(0.55, 0.75, seatIndex, 0, uint32_t(VariabilityTag::OthAlpGrnSplit));
				weights[grnIndex] = combinedWeights * grnShare;
				weights[alpIndex] = combinedWeights * (1.0 - grnShare);
			}

			// and OTH -> GRN/LIB
			if (lnpIndex >= 0 && grnIndex >= 0 &&
				sourceParty == OthersIndex) {
				double combinedWeights = weights[lnpIndex] + weights[grnIndex];
				double grnShare = variabilityUniform(0.35, 0.65, seatIndex, 0, uint32_t(VariabilityTag::OthGrnLibSplit));
				weights[grnIndex] = combinedWeights * grnShare;
				weights[lnpIndex] = combinedWeights * (1.0 - grnShare);
			}

			if ((seat.name == "Narungga" || seat.name == "MacKillop") &&
				run.getTermCode() == "2026sa" &&
				sourceParty == Mp::One && indIndex >= 0) {
				// Prevent ALP votes from heavily favouring these specific INDs and pushing them into TCP
				weights[indIndex] *= 0.2;
			}

			constexpr double WeightEpsilon = 0.0000001;
			double totalWeight =
				std::accumulate(
					weights.begin(), weights.end(), WeightEpsilon);
			if (!std::isfinite(totalWeight) ||
				totalWeight <= WeightEpsilon) {
				throw InvalidIteration();
			}
			if ((sourceParty == CoalitionPartnerIndex ||
				sourceParty == Mp::Two) && lnpIndex != -1) {
				double totalWeightWithoutLnp = totalWeight - weights[lnpIndex];
				weights[lnpIndex] = totalWeightWithoutLnp * 4.0;
				totalWeight =
					std::accumulate(
						weights.begin(), weights.end(), WeightEpsilon);
			}
			if (!std::isfinite(totalWeight) ||
				totalWeight <= WeightEpsilon) {
				throw InvalidIteration();
			}
			if (accumulatedVoteShares.size() == 2) {
				double flow = 100.0 * weights[0] / totalWeight;
				flow = softenExtremePreferenceFlow(flow);
				weights[0] = flow;
				weights[1] = 100.0 - flow;
				totalWeight = 100.0;
			}
			// Explicit final-pair flows above take precedence. For generic
			// Others, redistribute the continuing ballots among survivors in
			// proportion to their revised weights, retaining any exhaustion.
			if (sourceParty == OthersIndex && !reducedOthersWeights.empty()) {
				totalWeight = IndependentCandidacy::adjustLegacyOthersWeights(
					accumulatedVoteShares, weights, reducedOthersWeights, totalWeight);
			}
			for (int targetIndex = 0; targetIndex < int(accumulatedVoteShares.size()); ++targetIndex) {
				accumulatedVoteShares[targetIndex].second += sourceVoteShare * weights[targetIndex] / totalWeight * survivalRate;
			}
			if (recordFinalTransfers) {
				legacySources.push_back({sourceParty, sourceVoteShare * 0.01, weights[0] / totalWeight * survivalRate});
			}
		}
	};

	// Elections without a usable ranked count use their usual two-candidate
	// transfer rates for the official pair. Start from the published primaries,
	// then incorporate any matching booth evidence while the final TCP is open.
	if (officialPair) {
		if (hasNationalsVotesToRestore(seatIndex)) assignNationalsVotes(seatIndex);
		int const a = (*officialPair)[0], b = (*officialPair)[1];
		std::vector<PartyVotes> pair{{a,getAt(primaries,a,0.)},{b,getAt(primaries,b,0.)}};
		std::vector<PartyVotes> other;
		for (auto const& entry : primaries)
			if (entry.first != a && entry.first != b && entry.second > 0.) other.push_back(entry);
		allocateVotes(pair, other);
		double const total = pair[0].second + pair[1].second;
		if (!(total > 0)) throw InvalidIteration();
		double share = 100. * pair[0].second / total;
		if (a == Mp::One && (b == Mp::Two || b == run.natPartyIndex)) share = partyOneNewTppMargin[seatIndex] + 50.;
		TcpPair topTwo{{a,share},{b,100.-share}};
		if (topTwo.first.second > topTwo.second.second) std::swap(topTwo.first,topTwo.second);
		integrateLiveTcpPair(seatIndex,topTwo,livePrincipalProxy);
		applyTransferredNonClassicTcp(seatIndex,topTwo);
		if (!validSeatFinalPair(topTwo)) throw InvalidIteration();
		recordSeatFinalPair(seatIndex,topTwo);
		return;
	}

	// Check the actual Liberal/National candidates before any shortcut based on
	// a combined Coalition pile can confirm the wrong pair. This uses private
	// copies and the same allocator/draws, leaving the ordinary combined count
	// below to supply its existing final-share calculation. In single-candidate
	// seats the helper returns immediately without drawing or copying.
	auto const coalitionPairing = CoalitionPairing::determine(
		originalVoteShares, excludedVoteShares, Mp::Two, run.natPartyIndex,
		nationalsShare[seatIndex],
		[&]() {
			// One fraction of incoming Coalition preferences for this seat and
			// iteration, retained through all exclusions. Own FP shares stay fixed.
			double const logOddsDraw = variabilityNormal(
				0.0, CoalitionPairing::IncomingSplitLogOddsSd, seatIndex, 0,
				uint32_t(VariabilityTag::CoalitionIncomingPreferenceSplit));
			return CoalitionPairing::nationalIncomingFraction(logOddsDraw);
		}, allocateVotes);
	if (coalitionPairing.status == CoalitionPairing::Status::Invalid) {
		throw InvalidIteration();
	}

	// Exclude the lowest candidate each round until the combined-group pair is
	// fixed. The candidate-level Coalition decision above is applied afterwards.
	// Each non-final pass removes one candidate, so the loop is bounded by the
	// original number of candidates.
	while (true) {
		bool finalTwoConfirmed = (accumulatedVoteShares.size() <= 2);
		if (!finalTwoConfirmed) {
			std::nth_element(accumulatedVoteShares.begin(), std::next(accumulatedVoteShares.begin()), accumulatedVoteShares.end(),
				[](PartyVotes a, PartyVotes b) {return b.second < a.second; });
			double firstTwo = accumulatedVoteShares[0].second + accumulatedVoteShares[1].second;
			double secondVoteShare = std::min<double>(accumulatedVoteShares[0].second, accumulatedVoteShares[1].second);
			if (100.0 - firstTwo < secondVoteShare) finalTwoConfirmed = true;
		}
		if (finalTwoConfirmed) {
			// Just use classic 2pp winner if labor/lib are the final two
			if (accumulatedVoteShares[0].first == Mp::One && (accumulatedVoteShares[1].first == Mp::Two || accumulatedVoteShares[1].first == CoalitionPartnerIndex)) {
				accumulatedVoteShares[0].second = partyOneNewTppMargin[seatIndex] + 50.0;
				accumulatedVoteShares[1].second = 50.0 - partyOneNewTppMargin[seatIndex];
				accumulatedVoteShares[1].first = Mp::Two;
				// The leading pair can be mathematically confirmed before every
				// trailing candidate has been formally excluded.
				accumulatedVoteShares.resize(2);
				break;
			}
			else if ((accumulatedVoteShares[0].first == Mp::Two || accumulatedVoteShares[0].first == CoalitionPartnerIndex) && accumulatedVoteShares[1].first == Mp::One) {
				accumulatedVoteShares[0].second = 50.0 - partyOneNewTppMargin[seatIndex];
				accumulatedVoteShares[1].second = partyOneNewTppMargin[seatIndex] + 50.0;
				accumulatedVoteShares[0].first = Mp::Two;
				// The leading pair can be mathematically confirmed before every
				// trailing candidate has been formally excluded.
				accumulatedVoteShares.resize(2);
				break;
			}
			// otherwise exclude any remaining votes and allocate 
			while (accumulatedVoteShares.size() > 2) {
				auto excludedCandidate = *std::min_element(accumulatedVoteShares.begin(), accumulatedVoteShares.end(), partyVoteLess);
				auto originalCandidate = *std::find_if(originalVoteShares.begin(), originalVoteShares.end(), [=](PartyVotes a) {return a.first == excludedCandidate.first; });
				excludedVoteShares.push_back(originalCandidate);
				std::erase(accumulatedVoteShares, excludedCandidate);
				std::erase(originalVoteShares, originalCandidate);
			}
			accumulatedVoteShares = originalVoteShares;
			if (run.preferenceModel && preferenceComparisons[seatIndex].reportSources) {
				recordFinalTransfers = true;
				legacyFirstRecipient = accumulatedVoteShares[0].first;
				legacySources = {{accumulatedVoteShares[0].first, accumulatedVoteShares[0].second * 0.01, 1.0},
					{accumulatedVoteShares[1].first, accumulatedVoteShares[1].second * 0.01, 0.0}};
			}
			allocateVotes(accumulatedVoteShares, excludedVoteShares);
			recordFinalTransfers = false;
			double const finalVoteTotal =
				accumulatedVoteShares[0].second +
				accumulatedVoteShares[1].second;
			if (!std::isfinite(finalVoteTotal) || finalVoteTotal <= 0.0) {
				throw InvalidIteration();
			}
			double adjustmentFactor = 100.0 / finalVoteTotal;
			accumulatedVoteShares[0].second *= adjustmentFactor;
			accumulatedVoteShares[1].second *= adjustmentFactor;
			break;
		}

		// Allocate preferences from excluded groups, then exclude the lowest and allocate those too
		accumulatedVoteShares = originalVoteShares;
		allocateVotes(accumulatedVoteShares, excludedVoteShares);
		auto excludedCandidate = *std::min_element(accumulatedVoteShares.begin(), accumulatedVoteShares.end(), partyVoteLess);
		auto originalCandidate = *std::find_if(originalVoteShares.begin(), originalVoteShares.end(), [=](PartyVotes a) {return a.first == excludedCandidate.first; });
		excludedVoteShares.push_back(originalCandidate);
		std::erase(accumulatedVoteShares, excludedCandidate);
		std::erase(originalVoteShares, originalCandidate);
		accumulatedVoteShares = originalVoteShares;
		allocateVotes(accumulatedVoteShares, excludedVoteShares);
	}

	if (accumulatedVoteShares.size() != 2) {
		throw InvalidIteration();
	}
	std::pair<PartyVotes, PartyVotes> topTwo =
		std::minmax(
			accumulatedVoteShares[0],
			accumulatedVoteShares[1],
			partyVoteLess);
	if (topTwo.first.first == CoalitionPartnerIndex) {
		topTwo.first.first = Mp::Two;
	}
	if (topTwo.second.first == CoalitionPartnerIndex) {
		topTwo.second.first = Mp::Two;
	}

	if (hasNationalsVotesToRestore(seatIndex)) {
		// Restore the stored split. Live FP integration has already validated
		// Liberal and National allocations separately; another blend here would
		// undo that precision handoff. Ordinary runs use their prior split.
		assignNationalsVotes(seatIndex);
		double natShare = seatFpVoteShare[seatIndex][run.natPartyIndex];
		double libShare = seatFpVoteShare[seatIndex][Mp::Two];
		double const coalitionShare = natShare + libShare;
		if (!std::isfinite(coalitionShare) || coalitionShare <= 0.0) {
			throw InvalidIteration();
		}
		if (coalitionPairing.status == CoalitionPairing::Status::BothFinalists) {
			// The pairing draw answers who survives, not their final TCP share.
			// Retain the inherited LIB/NAT final-share prior: own primaries plus
			// half the other primaries each. Matching live TCP then refines this
			// below. No Labor-versus-Coalition TPP shortcut applies to LIB/NAT.
			double const halfOtherPrimaries = (100.0 - libShare - natShare) * 0.5;
			topTwo = {{Mp::Two, libShare + halfOtherPrimaries},
				{run.natPartyIndex, natShare + halfOtherPrimaries}};
			if (topTwo.first.second > topTwo.second.second) {
				std::swap(topTwo.first, topTwo.second);
			}
		}
		else {
			// Keep preference allocations expressed against the combined party
			// until this boundary. Changing its target identity earlier would
			// change explicit flows and outsider preferences as a second effect.
			// The fallback is for an unsplit, normally National-only account.
			int const survivingParty =
				coalitionPairing.status == CoalitionPairing::Status::OnePartnerRemains
				? coalitionPairing.survivingParty
				: natShare > libShare ? run.natPartyIndex : Mp::Two;
			if (topTwo.first.first == Mp::Two) topTwo.first.first = survivingParty;
			if (topTwo.second.first == Mp::Two) topTwo.second.first = survivingParty;
			if (legacyFirstRecipient == Mp::Two) legacyFirstRecipient = survivingParty;
		}
	}

	std::optional<TcpPair> beforeLive;
	if (run.preferenceModel &&
		preferenceComparisons[seatIndex].model.status == PreferenceModel::Status::Compared) {
		beforeLive = topTwo;
		// Align the recorded source rates with the first finalist in party-ID
		// order, as used by the ranking model. A LIB/NAT-only final has its own
		// inherited shortcut, so the combined-count source account cannot explain it.
		if (!legacySources.empty() && coalitionPairing.status != CoalitionPairing::Status::BothFinalists) {
			int const firstParty = std::min(topTwo.first.first, topTwo.second.first);
			if (legacyFirstRecipient != firstParty) {
				for (auto& source : legacySources) source.firstRate = 1.0 - source.firstRate;
			}
			preferenceComparisons[seatIndex].legacySources = std::move(legacySources);
		}
	}
	integrateLiveTcpPair(seatIndex, topTwo, livePrincipalProxy);
	applyTransferredNonClassicTcp(seatIndex,topTwo);
	if (!validSeatFinalPair(topTwo)) throw InvalidIteration();
	if (beforeLive) compareFinalPair(seatIndex, *beforeLive, topTwo, livePrincipalProxy, secondaryIndependent);
	recordSeatFinalPair(seatIndex, topTwo);
}

// Use the first 2,048 iterations for reporting transfer expectations. This
// bounds work under the shared reporting lock and does not change any draw.
// Only the path actually used to count the district contributes projections.
std::vector<PublishedPiles::RoundProjection>* SimulationIteration::reportDistributionRounds(int seatIndex)
{
	if (iterationIndex >= 2048) return nullptr;
	auto& rounds = distributionProjections[seatIndex];
	rounds.clear();
	return &rounds;
}

SimulationIteration::TcpPair SimulationIteration::continueWithoutRankedPreferences(int seatIndex,
	PublishedPiles::District const& distribution, std::optional<PublishedPiles::Target> target)
{
	// In a project without active ranked preferences (or an unusable
	// source draw), keep every published holding. Estimate lower choices
	// by FP strength and proximity, with the same local TCP constraint.
	// The operator sees when these less informative rankings were needed.
	recordedRun.recordWarning(SimulationRun::WarningCategory::DistrictDistribution,iterationIndex,
		run.seatLookup.seat(seatIndex).name + ": using FP and ideological proximity for remaining transfers because ranked preferences are unavailable.");
	PublishedPiles::Engine engine(RandomGenerator::mixKey(variabilityBaseSeed,
		RandomGenerator::mixKey(iterationIndex,seatIndex)));
	auto const& people=distribution.candidates;
	auto sample=[&](int origin, PublishedPiles::Engine& stream) {
		PublishedPiles::Order order(people.size());
		std::iota(order.begin(),order.end(),0);
		std::vector<double> arrival(people.size());
		for (size_t i=0; i<people.size(); ++i) {
			// As a fallback assumption each step of ideological separation halves
			// the attraction of an otherwise equally popular continuing candidate.
			int distance=std::abs(getAt(partyIdeologies,people[i].source,2)-getAt(partyIdeologies,people[origin].source,2));
			double weight=std::max(.5,double(people[i].votes))*std::exp2(-distance);
			arrival[i]=std::exponential_distribution<double>(weight)(stream);
		}
		arrival[origin]=-1.;
		std::sort(order.begin(),order.end(),[&](int a,int b){return arrival[a]<arrival[b];});
		return order;
	};
	auto projected=PublishedPiles::count(distribution,target,engine,sample,reportDistributionRounds(seatIndex));
	auto [a,b]=projected.candidates;
	TcpPair final{{people[a].report,100.*projected.firstShare},{people[b].report,100.*(1.-projected.firstShare)}};
	if (final.first.second>final.second.second) std::swap(final.first,final.second);
	return final;
}

// A usable final pair names two distinct forecast candidates, with both
// shares expressed as percentages. The two counting paths share this check.
bool SimulationIteration::validSeatFinalPair(TcpPair const& pair) const
{
	auto validContestParty = [&](int partyIndex) {
		return partyIndex == EmergingIndIndex ||
			partyIndex == EmergingPartyIndex ||
			(partyIndex >= 0 && partyIndex < project.parties().count());
	};
	return validContestParty(pair.first.first) && validContestParty(pair.second.first) &&
		pair.first.first != pair.second.first &&
		std::isfinite(pair.first.second) && pair.first.second >= 0.0 && pair.first.second <= 100.0 &&
		std::isfinite(pair.second.second) && pair.second.second >= 0.0 && pair.second.second <= 100.0;
}

// The pair is ordered by vote share for identifying the winner. Store the
// TCP share by party ID for the report, then apply any configured override to
// the winner. This winner feeds both calibration and statewide seat totals.
void SimulationIteration::recordSeatFinalPair(int seatIndex, TcpPair const& pair)
{
	seatWinner[seatIndex] = pair.second.first;
	auto byParty = std::minmax(pair.first, pair.second);
	seatTcpVoteShare[seatIndex] = {{byParty.first.first, byParty.second.first}, byParty.first.second};

	if (run.isLive()) {
		auto const* official = run.isLiveAutomatic() ? liveElection->getOfficialPrimaries(run.seatLookup.seat(seatIndex).name) : nullptr;
		if (official && official->distribution && official->distribution->distributionStarted) {
			// If the continuing count actually ends in the reference classic
			// matchup, its TCP is also this draw's district TPP. In a three-way
			// Coalition seat the other partner's matchup is a separate quantity.
			bool laborFirst=pair.first.first==Mp::One;
			int opponent=laborFirst?pair.second.first:pair.first.first;
			auto split=coalitionScenarios.find(seatIndex);
			if ((laborFirst || pair.second.first==Mp::One) &&
				(opponent==Mp::Two || (run.natPartyIndex>1 && opponent==run.natPartyIndex))) {
				double labor=laborFirst?pair.first.second:pair.second.second;
				if (split==coalitionScenarios.end() || split->second.leakage.nationalReference==(opponent==run.natPartyIndex))
					partyOneNewTppMargin[seatIndex]=labor-50.;
				if (split!=coalitionScenarios.end()) split->second.results.labor[opponent==run.natPartyIndex]=labor;
			}
			return;
		}
		if (!official || !official->finalists) applyLiveManualOverrides(seatIndex);
	}
}

// Classic transfers are already allocated by source inside projectLiveClassicTpp.
// For the tested non-classic matchup the ranking or legacy count first chooses
// the finalists and integrates live TCP. Apply the geographic comparison once
// to that result, within the remaining transferable ballots in this draw.
void SimulationIteration::applyTransferredNonClassicTcp(int seatIndex,TcpPair& pair) const
{
	if (!run.isLiveAutomatic() || !liveElection || run.grnPartyIndex<0) return;
	bool const laborFirst = pair.first.first==Mp::One;
	if ((laborFirst ? pair.second.first : pair.first.first)!=run.grnPartyIndex ||
		(!laborFirst && pair.second.first!=Mp::One)) return;
	auto curve = liveElection->sourceSeatTcp(seatIndex,run.grnPartyIndex);
	if (!curve) return;
	auto const& name = run.seatLookup.seat(seatIndex).name;
	auto account = liveElection->getSeatVoteCountAccount(name,LiveData::CountKind::Tcp);
	if (!account || account->projected->size()!=2 || !account->projected->contains(Mp::One) ||
		!account->projected->contains(run.grnPartyIndex)) return;
	double const turnout = LiveFpTpp::total(*account->projected);
	if (turnout<=0) return;
	double const labor = laborFirst ? pair.first.second : pair.second.second;
	auto floor = [&](int id) {
		return std::max(getAt(seatFpVoteShare.at(seatIndex),id,0.),
			100*getAt(*account->counted,id,0.)/turnout);
	};
	double const move = std::clamp(curve->change(labor),-std::max(0.,labor-floor(Mp::One)),
		std::max(0.,100.-labor-floor(run.grnPartyIndex)));
	if (move==0) return;
	pair = {{Mp::One,labor+move},{run.grnPartyIndex,100.-(labor+move)}};
	if (pair.first.second>pair.second.second) std::swap(pair.first,pair.second);
}

bool SimulationIteration::integrateLiveTcpPair(int seatIndex, TcpPair& topTwo, bool livePrincipalProxy,
	std::optional<int> secondaryIndependent, bool observedThreeCandidateCount) const
{
	// Both preference counts have now chosen their finalists. Labor versus
	// Coalition normally uses the prepared TPP. When Liberal and National both
	// stand, a private estimate can account for swapping which one survives.
	// Other pairs, including Liberal–National itself, use their own live TCP.
	bool const classicTppPair =
		(topTwo.first.first == Mp::One || topTwo.second.first == Mp::One) &&
		isMajor(topTwo.first.first, run.natPartyIndex) &&
		isMajor(topTwo.second.first, run.natPartyIndex);
	auto split = coalitionScenarios.find(seatIndex);
	if (classicTppPair && split != coalitionScenarios.end() && !run.isLiveManual()) {
		bool const laborFirst = topTwo.first.first == Mp::One;
		int const opponent = laborFirst ? topTwo.second.first : topTwo.first.first;
		auto const& results = split->second.results;
		auto pair = size_t(opponent == run.natPartyIndex);
		if (observedThreeCandidateCount && !results.counted[pair]) return false;
		double labor = results.labor[pair];
		topTwo = {{Mp::One,labor},{opponent,100.-labor}};
		if (topTwo.first.second > topTwo.second.second) std::swap(topTwo.first,topTwo.second);
		return results.counted[pair];
	}
	if (run.isLiveAutomatic() && classicTppPair && run.natPartyIndex > 1) {
		bool const laborFirst = topTwo.first.first == Mp::One;
		int const opponent = laborFirst ? topTwo.second.first : topTwo.first.first;
		auto const& primaries = seatFpVoteShare[seatIndex];
		double liberal = getAt(primaries, Mp::Two, 0.0);
		double national = getAt(primaries, run.natPartyIndex, 0.0);
		// The ranking count reaches here before the Coalition's stored FP split
		// is restored. The original count has already restored it.
		if (!primaries.contains(run.natPartyIndex)) {
			national = liberal*nationalsShare[seatIndex];
			liberal -= national;
		}
		auto estimate = liveElection->getSeatCoalitionTcpShare(seatIndex, opponent,
			{getAt(primaries, Mp::One, 0.0),liberal,national});
		// A compatible counted three-way sample already informs the ranking
		// allocation. Only a direct count for these finalists takes priority
		// over it in a split Coalition seat.
		if (!estimate || (observedThreeCandidateCount && !estimate->hasMatchingTcp)) return false;
		topTwo.first.second = laborFirst ? estimate->labor : 100.0-estimate->labor;
		topTwo.second.second = laborFirst ? 100.0-estimate->labor : estimate->labor;
		if (topTwo.first.second > topTwo.second.second) std::swap(topTwo.first,topTwo.second);
		return estimate->hasMatchingTcp;
	}
	bool evidenceApplied = false;
	if (run.isLiveAutomatic() && !classicTppPair) {
		auto const& seatName = run.seatLookup.seat(seatIndex).name;
		auto tcpInfo = liveElection->getSeatTcpInformation(seatName);
		// Match the emerging report slot to the candidate who used it in
		// this count. With two observed independents the principal uses the
		// regular IND slot and the second uses the emerging slot.
		std::optional<int> emergingCandidate = secondaryIndependent;
		if (!emergingCandidate && livePrincipalProxy) emergingCandidate = run.indPartyIndex;
		if (emergingCandidate && tcpInfo.shares.contains(*emergingCandidate)) {
			tcpInfo.shares[EmergingIndIndex] = tcpInfo.shares.at(*emergingCandidate);
			tcpInfo.shares.erase(*emergingCandidate);
		}
		if (tcpInfo.shares.contains(topTwo.first.first) && tcpInfo.shares.contains(topTwo.second.first)) {
			double liveShare = tcpInfo.shares.at(topTwo.first.first);
			if (!std::isfinite(liveShare)) {
				throw InvalidIteration();
			}
			// TODO: Tune this
			// "tcpInfo.confidence" = how much confidence there is in the vote projection in uncounted areas
			// (~zero if there is no previous result to compare to)
			// "tcpInfo.completion" = how much is counted (from 0-1)
			// Use results cautiously until a lot of the vote is in by squaring the completion
			// But override this if there can be more confidence in the results as a result of swing matching
			double effectiveConfidence = effectiveLiveConfidence(
				tcpInfo.completion, tcpInfo.confidence);
			// Strongly favour use of live TCP results once there's a decent amount in
			// sigmoid function, very ad hoc but smooths out the transition from prior to baseline+results
			double baselineWeight = LiveSimulationMath::evidenceWeight(
				effectiveConfidence, 14.0);
			if (baselineWeight > 0.0) {
				evidenceApplied = true;
				double const priorShare =
					transformVoteShare(topTwo.first.second);
				double const mixedShare =
					mix(priorShare, liveShare, baselineWeight);
				topTwo.first.second = detransformVoteShare(mixedShare);
				topTwo.second.second = 100.0 - topTwo.first.second;
				if (topTwo.first.second > topTwo.second.second) {
					std::swap(topTwo.first, topTwo.second);
				}
			}
		}
		auto account = liveElection->getSeatVoteCountAccount(seatName, LiveData::CountKind::Tcp);
		if (account) {
			auto partition = LiveTurnoutMath::partitionAccount(*account, [&](int party) {
				return party == emergingCandidate ? EmergingIndIndex : party;
			});
			// The measured account constrains this published pair only. Do not
			// fabricate counted preference totals for a different finalist pair.
			if (partition.projected.size() == 2 && partition.projected.contains(topTwo.first.first)
				&& partition.projected.contains(topTwo.second.first)) {
				if (run.preferenceModel && !evidenceApplied) {
					evidenceApplied = std::any_of(partition.counted.begin(), partition.counted.end(),
						[](auto const& candidate) { return candidate.second > 0.0; });
				}
				auto shares = LiveTurnoutMath::reconcileForecast(std::move(partition),
					{{topTwo.first.first, topTwo.first.second}, {topTwo.second.first, topTwo.second.second}});
				topTwo.first.second = shares.at(topTwo.first.first);
				topTwo.second.second = shares.at(topTwo.second.first);
				if (topTwo.first.second > topTwo.second.second) std::swap(topTwo.first, topTwo.second);
			}
		}
	}
	return evidenceApplied;
}

// The live FP update works with grouped vote shares. On the private ranking
// ballot, restore the second independent from that group using their own
// counted votes and projected share of outstanding Others votes. Keep the
// same total FP in the group and leave the public FP account unchanged.
bool SimulationIteration::splitRankingIndependent(std::string const& seatName, int secondary,
	std::map<int,double>& shares, bool poolIndependents) const
{
	auto account = liveElection->getSeatVoteCountAccount(seatName, LiveData::CountKind::Fp);
	if (!account) return false;
	int const partyCount = project.parties().count();
	auto isGrouped = [&](int party) {
		return party < 0 || party >= partyCount || (poolIndependents && party == run.indPartyIndex);
	};

	// With a principal independent, the pre-election emerging slot and Others
	// both belong to the live pool. Once there is a distinct second candidate,
	// use their votes and give any residual anonymous independent share to
	// Others, so the same campaign cannot have two places in the count.
	bool const namedPrincipal = getAt(shares, run.indPartyIndex, 0.0) > LiveSimulationMath::EvidenceEpsilon;
	double others = getAt(shares, OthersIndex, 0.0);
	if (namedPrincipal) others += getAt(shares, EmergingIndIndex, 0.0);
	double const emergingParty = getAt(shares, EmergingPartyIndex, 0.0);
	double const groupShare = others + emergingParty;
	// Include the first independent again when recovering the original pool.
	// Its share stays in the IND slot. The second share comes out of Others.
	double const wholePool = groupShare + (poolIndependents ? getAt(shares, run.indPartyIndex, 0.0) : 0.0);
	double const split = std::min(others,
		LiveFpIntegration::splitCountedCandidate(*account, wholePool, secondary, isGrouped));
	if (split <= 0) return false;
	shares[OthersIndex] = others - split;
	if (namedPrincipal) shares.erase(EmergingIndIndex);
	shares[secondary] = split;
	return true;
}

// Count the district's projected ballot under the ranking model. Observed
// three-way totals inform this count in both active and comparison modes.
// Only an active ranking result can replace the forecast's reported TPP and
// winners. Selected pre-election comparisons also test specific assumptions.
void SimulationIteration::countSeatPreferences(int seatIndex, double mergedIndependent,
	std::optional<int>& secondaryIndependent, LiveData::FpIntegrationInformation const* information,
	PublishedPiles::District const* distribution, std::optional<PublishedPiles::Target> target)
{
	auto& comparison = preferenceComparisons[seatIndex];
	auto const& model = *run.preferenceModel;
	comparison.reportSources = !model.isActive() && !run.isLive();
	if (model.partyRoles().national) {
		comparison.combinedCoalitionSources = PreferenceModel::Pair{model.partyRoles().liberal, *model.partyRoles().national};
	}
	bool const namedIndependentMatches = !information || information->namedIndependentMatches;
	bool const poolIndependents = information && information->poolIndependents;
	auto const* observation = run.isLiveAutomatic()
		? liveElection->getPreferenceCountObservation(seatIndex) : nullptr;
	auto split = coalitionScenarios.find(seatIndex);
	std::optional<CoalitionPreference::Leakage> leakage;
	if (split != coalitionScenarios.end()) leakage = split->second.leakage;
	std::optional<PreferenceModel::ThreeCandidateCountContext> countContext;
	if (observation && !observation->candidateTotals.empty()) {
		auto const& name = run.seatLookup.seat(seatIndex).name;
		auto totals = liveElection->getSeatAggregateVoteTotals(name);
		auto tpp = liveElection->getSeatVoteCountAccount(name, LiveData::CountKind::Tpp);
		// The TPP account contains only accepted measured votes in its counted
		// half. TPP inferred from FP cannot overrule a three-way observation.
		bool const hasCountedTpp = tpp && std::any_of(tpp->counted->begin(), tpp->counted->end(),
			[](auto const& row) { return row.second > 0.0; });
		if (totals) {
			countContext = PreferenceModel::ThreeCandidateCountContext{totals->fp, hasCountedTpp};
			if (leakage) {
				auto const& results = split->second.results;
				bool national = observation->candidateTotals.contains(run.natPartyIndex) &&
					!observation->candidateTotals.contains(Mp::Two);
				countContext->sampledPairTpp = results.labor[national]*.01;
				countContext->hasCountedTpp = results.counted[national];
				countContext->hasCountedReference = results.counted[leakage->nationalReference];
			}
		}
	}
	double const laborTpp = (partyOneNewTppMargin[seatIndex] + 50.0) * 0.01;
	comparison.model.laborTpp = laborTpp;
	if (!preferenceElection) {
		comparison.model.issue = preferenceDrawIssue;
		return;
	}
	try {
		// Use the same original FP shares as the rest of the simulation.
		// Where the project models a separate Nationals candidate, divide
		// the Coalition vote using the split already drawn for this seat.
		// A single Liberal account needs no split.
		auto shares = seatFpVoteShare[seatIndex];
		auto const* official = run.isLiveAutomatic() ? liveElection->getOfficialPrimaries(run.seatLookup.seat(seatIndex).name) : nullptr;
		// The official summary has already assigned the actual finalists to
		// report identities. Reconstructing another IND from estimated booth
		// shares here could give those same ballots to a second candidate.
		if (distribution || (official && official->finalists)) secondaryIndependent.reset();
		double const originalOthers = getAt(shares, OthersIndex, 0.0);
		if (secondaryIndependent && !splitRankingIndependent(run.seatLookup.seat(seatIndex).name,
			*secondaryIndependent, shares, poolIndependents)) secondaryIndependent.reset();
		auto const& roles = model.partyRoles();
		// Give the identified candidate only their portion of residual Others.
		// The counted votes identify the portion already known. The district
		// draw scales the candidate's share of the group's outstanding votes.
		// Independents already separated above have their own ballot accounts.
		double namedGroupedPercent = 0.;
		if (information && information->groupedPreferenceDonor) {
			auto account = liveElection->getSeatVoteCountAccount(run.seatLookup.seat(seatIndex).name, LiveData::CountKind::Fp);
			if (account) {
				auto grouped = [&](int id) {
					return id != secondaryIndependent && (id < 0 || id >= project.parties().count());
				};
				double const residual = getAt(shares,OthersIndex,0.);
				double const separateParty = getAt(shares,EmergingPartyIndex,0.);
				// The emerging slot can contain this same party in a sparse early
				// draw. Attribute only votes definitely left in Others in that case.
				namedGroupedPercent = std::max(0.,LiveFpIntegration::splitCountedCandidate(
					*account,residual+separateParty,*information->groupedPreferenceDonor,grouped)-separateParty);
			}
		}
		double nationalIncoming = 0.5;
		if (roles.national) {
			double const coalition = getAt(shares, Mp::Two, 0.0);
			double const national = coalition * nationalsShare[seatIndex];
			shares[*roles.national] = national;
			shares[Mp::Two] = coalition - national;
			if (national > 0.0 && national < coalition) {
				double const logOdds = variabilityNormal(0.0, CoalitionPairing::IncomingSplitLogOddsSd,
					seatIndex, 0, uint32_t(VariabilityTag::CoalitionIncomingPreferenceSplit));
				nationalIncoming = CoalitionPairing::nationalIncomingFraction(logOdds);
			}
		}

		if (distribution) {
			// Build ranked donors from the official ballot. Its individual FP
			// includes both Coalition partners and every otherwise grouped minor.
			// Becoming a finalist changes the report label, not the source votes.
			shares.clear();
			double formal=0.;
			double namedVotes=0.;
			for (auto const& c : distribution->candidates) {
				shares[c.source]+=c.votes;
				formal+=c.votes;
				if (c.source==OthersIndex && c.feed==distribution->namedDonorFeed) namedVotes+=c.votes;
			}
			for (auto& [party,votes] : shares) votes=100.*votes/formal;
			namedGroupedPercent=100.*namedVotes/formal;
		}
		auto const& acceptedRates = preferenceSourceRates[seatIndex];
		auto savedRate = [&](int party) -> std::optional<double> {
			auto const found = std::find_if(acceptedRates.begin(), acceptedRates.end(),
				[&](auto const& rate) { return rate.first == party; });
			if (found == acceptedRates.end()) return std::nullopt;
			return found->second;
		};
		double const othersRate = savedRate(OthersIndex).value_or(getAt(overallPreferenceFlow, OthersIndex, 50.0) * 0.01);
		auto const liveIndependentRate = savedRate(EmergingIndIndex).value_or(othersRate);
		double const groupedOthersRate = mergedIndependent > 0.0 && originalOthers > 0.0
			? std::lerp(othersRate, liveIndependentRate, mergedIndependent / originalOthers) : othersRate;
		int const principal = getAt(shares, run.indPartyIndex, 0.0) > LiveSimulationMath::EvidenceEpsilon
			? run.indPartyIndex : EmergingIndIndex;
		bool const twoConfiguredIndependents = run.indCount[seatIndex] >= 2;
		std::vector<PreferenceModel::Source> sources;
		sources.reserve(shares.size() + 3);
		// Zero-primary core roles can still define a fitted ranking, even
		// when the actual ballot only contains a subset of those recipients.
		for (int const party : {roles.labor, roles.greens}) shares.try_emplace(party, 0.0);
		if (roles.oneNation) shares.try_emplace(*roles.oneNation, 0.0);
		for (auto const& [party, primary] : shares) {
			bool const secondary = party == secondaryIndependent;
			double rate = savedRate(party).value_or(party == run.indPartyIndex ? liveIndependentRate : othersRate);
			if (party == OthersIndex || secondary) rate = groupedOthersRate;
			// Where the FP/TPP account supplied rates it has already used this
			// evidence. For other districts update the starting source rates here.
			if (preferenceElection->exclusions &&
				(seatIndex>=int(classicTppContributions.size()) || !classicTppContributions[seatIndex].used)) {
				int opponent=getAt(shares,roles.liberal,0.)>0 ? roles.liberal : roles.national.value_or(roles.liberal);
				rate=preferenceElection->exclusions->classic(seatIndex,party,{roles.labor,opponent},rate);
			}
			bool const confirmedIndependent = (secondaryIndependent && party == principal) ||
				(twoConfiguredIndependents && (party == run.indPartyIndex || party == EmergingIndIndex));
			int const consistency = secondary ? 0 : getAt(partyConsistencies, party, 1);
			double const proximity = PreferenceModel::proximityForConsistency(consistency);
			sources.push_back({party, primary * 0.01, getAt(partyIdeologies, party, 2), proximity, rate,
				secondary, confirmedIndependent, !information || information->namedIncumbentMatches});
			if (party == OthersIndex) sources.back().groupedDonorPrimary = std::min(primary,namedGroupedPercent)*.01;
		}
		auto count = [&](PreferenceModel::Sensitivity sensitivity) {
			try {
				return model.count(seatIndex, sources, laborTpp, nationalIncoming, *preferenceElection,
					sensitivity, (run.isLiveAutomatic() && model.isActive()) ||
						(comparison.reportSources && sensitivity == PreferenceModel::Sensitivity::None),
					namedIndependentMatches, observation, countContext, leakage,
					run.isLiveAutomatic() ? liveElection->getSharedThreeWay() : nullptr,
					official ? official->finalists : std::nullopt, distribution, target,
					distribution && model.isActive() && sensitivity == PreferenceModel::Sensitivity::None
						? reportDistributionRounds(seatIndex) : nullptr);
			}
			catch (std::exception const& error) {
				PreferenceModel::CountResult failed;
				failed.laborTpp = laborTpp;
				failed.issue = error.what();
				return failed;
			}
		};
		comparison.model = count(PreferenceModel::Sensitivity::None);
		if (secondaryIndependent && comparison.model.status == PreferenceModel::Status::Compared) {
			// The private ballot can distinguish the second independent by ID.
			// If that candidate survives, use the existing Emerging Independent
			// report slot, with the same live-count identity as on the ballot.
			auto& final = comparison.model.final;
			for (int& party : final.candidates) {
				if (party == secondaryIndependent) party = EmergingIndIndex;
				else if (party == EmergingIndIndex) party = run.indPartyIndex;
			}
			if (final.candidates[0] > final.candidates[1]) {
				std::swap(final.candidates[0], final.candidates[1]);
				final.firstShare = 1.0 - final.firstShare;
			}
		}
		if (model.isActive() || run.isLive() ||
			comparison.model.status != PreferenceModel::Status::Compared) return;

		// Share the FP, TPP, Coalition split and keyed preference draw with
		// both tests. Calibration and the ordinary result recording use the
		// same inputs for the whole run.
		auto const& tests = model.sensitivityTests(seatIndex);
		if (tests.withoutClassicTppMatching) {
			comparison.withoutClassicTppMatching = count(PreferenceModel::Sensitivity::WithoutClassicTppMatching);
		}
		if (tests.laborToGreensReduction > 0.0) {
			comparison.reducedLaborToGreens = count(PreferenceModel::Sensitivity::ReducedLaborToGreens);
		}
	}
	catch (std::exception const& error) {
		comparison.model.status = PreferenceModel::Status::InvalidAccount;
		comparison.model.issue = error.what();
	}
}

// Convert ranking fractions to the simulation's percentage shares and apply
// the live TCP information for these finalists. Return an empty result and
// keep the reason for the run log if the ranking cannot supply a usable pair.
std::optional<SimulationIteration::TcpPair> SimulationIteration::integrateRankingFinalPair(
	int seatIndex, bool livePrincipalProxy, std::optional<int> secondaryIndependent)
{
	auto& comparison = preferenceComparisons[seatIndex];
	if (comparison.model.status != PreferenceModel::Status::Compared) return std::nullopt;
	auto const& result = comparison.model.final;
	TcpPair modelPair{
		{result.candidates[0], result.firstShare * 100.0},
		{result.candidates[1], (1.0 - result.firstShare) * 100.0}};
	if (modelPair.first.second > modelPair.second.second) std::swap(modelPair.first, modelPair.second);
	// Candidate identity and the counted pair were resolved on these same
	// ballots before the remaining exclusions. A second live TCP adjustment
	// could move votes already fixed by the published holdings.
	if (comparison.model.usedPublishedPiles) return modelPair;
	try {
		if (!validSeatFinalPair(modelPair)) throw std::runtime_error("Invalid ranking TCP pair or shares.");
		// Use one finite vote account when this pair has live preference
		// evidence. The learner already combines its local and shared counts,
		// so the older local-TCP blend must not update these same votes again.
		bool const splitClassic = coalitionScenarios.contains(seatIndex) &&
			(result.candidates[0] == Mp::One || result.candidates[1] == Mp::One) &&
			isMajor(result.candidates[0],run.natPartyIndex) && isMajor(result.candidates[1],run.natPartyIndex);
		if (run.isLiveAutomatic() && !splitClassic && !comparison.model.finalSources.empty()) {
			auto const& name = run.seatLookup.seat(seatIndex).name;
			auto learned = liveElection->getLearnedTcpShare(name,result.candidates,comparison.model.finalSources);
			if (learned) {
				modelPair = {{result.candidates[0],100.0 * *learned},
					{result.candidates[1],100.0 * (1 - *learned)}};
				if (modelPair.first.second > modelPair.second.second) std::swap(modelPair.first, modelPair.second);
				comparison.modelLivePairMatched = true;
				return modelPair;
			}
		}
		comparison.modelLivePairMatched = integrateLiveTcpPair(seatIndex, modelPair, livePrincipalProxy,
			secondaryIndependent, !comparison.model.jointThreeCandidateFlows.empty());
		applyTransferredNonClassicTcp(seatIndex,modelPair);
		if (!validSeatFinalPair(modelPair)) throw std::runtime_error("Invalid ranking TCP after live integration.");
		return modelPair;
	}
	catch (InvalidIteration const& error) {
		comparison.model.status = PreferenceModel::Status::InvalidAccount;
		comparison.model.issue = error.description();
	}
	catch (std::exception const& error) {
		comparison.model.status = PreferenceModel::Status::InvalidAccount;
		comparison.model.issue = error.what();
	}
	return std::nullopt;
}

void SimulationIteration::compareFinalPair(int seatIndex, TcpPair const& beforeLive,
	TcpPair const& afterLive, bool livePrincipalProxy, std::optional<int> secondaryIndependent)
{
	// Store both counts before and after the common live evidence step.
	auto toResult = [](TcpPair const& pair) -> PreferenceModel::PairResult {
		auto const byParty = std::minmax(pair.first, pair.second);
		return {{byParty.first.first, byParty.second.first}, byParty.first.second * 0.01, pair.second.first};
	};
	auto& comparison = preferenceComparisons[seatIndex];
	comparison.legacy = toResult(beforeLive);
	comparison.legacyWithLiveEvidence = toResult(afterLive);
	auto rankingPair = integrateRankingFinalPair(seatIndex, livePrincipalProxy, secondaryIndependent);
	if (rankingPair) comparison.modelWithLiveEvidence = toResult(*rankingPair);
}

// A positive National share normally triggers the split for reporting.
// Also restore an explicit National entry when the live account has already
// counted such votes, including at a boundary of the simulated share.
bool SimulationIteration::hasNationalsVotesToRestore(int seatIndex) const
{
	if (run.natPartyIndex < 0) return false;
	if (nationalsShare[seatIndex] > 0) return true;
	if (!liveElection) return false;
	auto account = liveElection->getSeatVoteCountAccount(run.seatLookup.seat(seatIndex).name, LiveData::CountKind::Fp);
	return account && getAt(*account->counted, run.natPartyIndex, 0.0) > 0.0;
}

void SimulationIteration::assignNationalsVotes(int seatIndex) {
	if (run.natPartyIndex < 0) return;
	if (!seatFpVoteShare[seatIndex].contains(Mp::Two) ||
		!std::isfinite(nationalsShare[seatIndex]) ||
		nationalsShare[seatIndex] < 0.0 || nationalsShare[seatIndex] > 1.0)
		throw InvalidIteration();

	// The ordinary simulator carries a combined Coalition share until the
	// finalist calculation. Live integration temporarily splits that same
	// account, saves its updated ratio, and restores it here without introducing
	// another uncertainty draw or moving any validated counted votes.
	double coalition = seatFpVoteShare[seatIndex].at(Mp::Two);
	double nationals = coalition*nationalsShare[seatIndex];
	seatFpVoteShare[seatIndex][run.natPartyIndex] = nationals;
	seatFpVoteShare[seatIndex][Mp::Two] = coalition-nationals;
}

void SimulationIteration::applyLiveManualOverrides(int seatIndex)
{
	Seat const& seat = run.seatLookup.seat(seatIndex);
	if (seat.livePartyOne != Party::InvalidId) {
		double prob = variabilityUniform(0.0, 1.0, seatIndex, 0, uint32_t(VariabilityTag::LiveManualOverrides));
		double firstThreshold = seat.partyOneProb();
		double secondThreshold = firstThreshold + seat.partyTwoProb;
		double thirdThreshold = secondThreshold + seat.partyThreeProb;
		if (prob < firstThreshold) {
			seatWinner[seatIndex] = project.parties().idToIndex(seat.livePartyOne);
		}
		else if (prob < secondThreshold) {
			seatWinner[seatIndex] = project.parties().idToIndex(seat.livePartyTwo);
		}
		else if (prob < thirdThreshold) {
			seatWinner[seatIndex] = project.parties().idToIndex(seat.livePartyThree);
		}
	}
	bool tppOverride = seat.liveUseTpp == Seat::UseTpp::Yes && isMajor(seatWinner[seatIndex]);
	tppOverride = tppOverride || seat.liveUseTpp == Seat::UseTpp::Always;
	if (tppOverride) {
		seatWinner[seatIndex] = partyOneNewTppMargin[seatIndex] > 0.0 ? 0 : 1;
	}
}

void SimulationIteration::recordSeatResult(int seatIndex)
{
	recordedRun.seatPartyOneMarginSum[seatIndex] += partyOneNewTppMargin[seatIndex];
	if (seatWinner[seatIndex] == Mp::One) ++recordedRun.partyOneWinPercent[seatIndex];
	else if (seatWinner[seatIndex] == Mp::Two || seatWinner[seatIndex] == run.natPartyIndex) ++recordedRun.partyTwoWinPercent[seatIndex];
	else ++recordedRun.othersWinPercent[seatIndex];
}

void SimulationIteration::assignDirectWins()
{
	// Create entries for every reportable party even when it wins no seats.
	for (int partyIndex = 0; partyIndex < project.parties().count(); ++partyIndex) {
		partyWins[partyIndex] = 0;
		regionSeatCount[partyIndex] =
			std::vector<int>(project.regions().count());
	}
	partyWins[EmergingPartyIndex] = 0;
	regionSeatCount[EmergingPartyIndex] =
		std::vector<int>(project.regions().count());

	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		int partyIndex = seatWinner[seatIndex];
		if (partyIndex < CoalitionPartnerIndex && run.isLiveAutomatic()) {
			auto const* official=liveElection->getOfficialPrimaries(run.seatLookup.seat(seatIndex).name);
			if (official && official->distribution) for (auto const& c : official->distribution->candidates)
				if (c.report==partyIndex) { partyIndex=c.party; break; }
		}
		if (partyIndex == EmergingIndIndex) partyIndex = run.indPartyIndex;
		if (!partyWins.contains(partyIndex)) {
			throw InvalidIteration();
		}
		int const regionIndex = run.seatLookup.region(seatIndex);
		if (regionIndex == RegionCollection::InvalidIndex) {
			throw InvalidIteration();
		}
		++partyWins.at(partyIndex);
		++regionSeatCount.at(partyIndex)[regionIndex];
	}
}

void SimulationIteration::assignSupportsPartyWins()
{
	effectiveWins = { partyWins[Mp::One], partyWins[Mp::Two] };
	partySupport = { partyWins[Mp::One], partyWins[Mp::Two] };
	for (int partyNum = Mp::Others; partyNum < project.parties().count(); ++partyNum) {
		Party const& thisParty = project.parties().viewByIndex(partyNum);
		int const target = thisParty.relationTarget;
		// Parliamentary relationships are currently only modelled against one
		// of the two major parties.
		if (target < Mp::One || target > Mp::Two) continue;
		switch (thisParty.relationType) {
		case Party::RelationType::IsPartOf:
		case Party::RelationType::Coalition:
			effectiveWins[target] += partyWins.at(partyNum);
			partySupport[target] += partyWins.at(partyNum);
			break;
		case Party::RelationType::Supports:
			partySupport[target] += partyWins.at(partyNum);
			break;
		default:
			break;
		}
	}
}

void SimulationIteration::recordMajorityResult()
{
	int minimumForMajority = project.seats().count() / 2 + 1;

	std::array<int, 2> mpWins = { effectiveWins[Mp::One], effectiveWins[Mp::Two] };

	// Look at the overall result and classify it
	// Note for "supports" wins there is some logic to make sure a supporting party doesn't actually outnumber the larger party
	if (mpWins[Mp::One] >= minimumForMajority) ++recordedRun.partyMajority[Mp::One];
	else if (mpWins[Mp::Two] >= minimumForMajority) ++recordedRun.partyMajority[Mp::Two];
	else if (partySupport[Mp::One] >= minimumForMajority && mpWins[Mp::One] > partySupport[Mp::One] / 2) ++recordedRun.partyMinority[Mp::One];
	else if (partySupport[Mp::Two] >= minimumForMajority && mpWins[Mp::Two] > partySupport[Mp::Two] / 2) ++recordedRun.partyMinority[Mp::Two];
	else {
		std::vector<std::pair<int, int>> sortedPartyWins(partyWins.begin(), partyWins.end());
		for (auto& el : sortedPartyWins) {
			if (el.first == Mp::One) el.second = mpWins[Mp::One];
			if (el.first == Mp::Two) el.second = mpWins[Mp::Two];
		}
		// Nats and Inds should never be considered for "most seats"
		// These are separate loops because otherwise the "erase" will interfere with the look operation
		for (auto a = sortedPartyWins.begin(); a != sortedPartyWins.end(); ++a) {
			if (a->first == run.indPartyIndex) {
				sortedPartyWins.erase(a);
				break;
			}
		}
		for (auto a = sortedPartyWins.begin(); a != sortedPartyWins.end(); ++a) {
			if (a->first == run.natPartyIndex) {
				sortedPartyWins.erase(a);
				break;
			}
		}
		std::sort(sortedPartyWins.begin(), sortedPartyWins.end(),
			[](std::pair<int, int> lhs, std::pair<int, int> rhs) {return lhs.second > rhs.second; });
		if (sortedPartyWins[0].second >= minimumForMajority) {
			++recordedRun.partyMajority[sortedPartyWins[0].first];
		}
		else if (sortedPartyWins[0].second > sortedPartyWins[1].second) {
			++recordedRun.partyMostSeats[sortedPartyWins[0].first];
		}
		else {
			++recordedRun.tiedParliament;
		}
	}
}

void SimulationIteration::recordPartySeatWinCounts()
{
	int othersWins = 0;
	int coalitionWins = 0;
	for (auto [partyIndex, wins] : partyWins) {
		if (!sim.latestReport.partySeatWinFrequency.contains(partyIndex)) {
			sim.latestReport.partySeatWinFrequency[partyIndex] = std::vector<int>(project.seats().count() + 1);
		}
		++sim.latestReport.partySeatWinFrequency[partyIndex][wins];
		if (!isMajor(partyIndex, run.natPartyIndex)) {
			othersWins += wins;
		}
		if (partyIndex == Mp::Two ||
			partyIndex == run.natPartyIndex) {
			coalitionWins += wins;
		}
		for (int regionIndex = 0; regionIndex < project.regions().count(); ++regionIndex) {
			if (!recordedRun.regionPartyWins[regionIndex].contains(partyIndex)) {
				recordedRun.regionPartyWins[regionIndex][partyIndex] = std::vector<int>(recordedRun.regionPartyWins[regionIndex][Mp::One].size());
			}
			int const thisRegionSeatCount =
				regionSeatCount.at(partyIndex)[regionIndex];
			++recordedRun.regionPartyWins[regionIndex][partyIndex][thisRegionSeatCount];
		}
	}
	++sim.latestReport.othersSeatWinFrequency[othersWins];
	if (run.natPartyIndex >= 0) ++sim.latestReport.coalitionSeatWinFrequency[coalitionWins];
}

void SimulationIteration::recordSeatPartyWinner(int seatIndex)
{
	int winner = seatWinner[seatIndex];
	if (!recordedRun.seatPartyWins[seatIndex].count(winner)) {
		recordedRun.seatPartyWins[seatIndex][winner] = 1;
	}
	else {
		++recordedRun.seatPartyWins[seatIndex][winner];
	}
	if ((winner == Mp::Two || winner == run.natPartyIndex) && run.natPartyIndex >= 0) {
		++recordedRun.seatCoalitionWins[seatIndex];
	}
}

void SimulationIteration::recordSeatFpVotes(int seatIndex)
{
	auto& shares = seatFpVoteShare[seatIndex];
	// Preferences and winners have already been resolved. Under the recording
	// mutex, first measure the baseline candidate shares used for later live FP
	// integration. A known candidate's below-threshold draw is still a real share
	// here; replacing it with zero would give that candidate an artificial prior
	// mean and variance. Genuinely absent candidates still contribute zeros.
	if (recordedRun.doingLiveBaselineSimulation) {
		recordedRun.liveBaselineFpMoments.at(seatIndex).add(shares);
	}
	// Classify FP once for the seat histogram and the later regional and
	// election FP totals. The slot used for counting preferences has already
	// served its purpose. An observed principal independent always reports as IND.
	std::optional<int> observedIndependentFromEmerging;
	if (!countedIndependentInEmergingSlot.empty() && countedIndependentInEmergingSlot[seatIndex])
		observedIndependentFromEmerging = run.indPartyIndex;
	auto const* official = run.isLiveAutomatic() && liveElection ?
		liveElection->getOfficialPrimaries(run.seatLookup.seat(seatIndex).name) : nullptr;
	if (official) {
		double total = 0.;
		for (auto const& [party,votes] : official->fp) total += votes;
		shares.clear();
		for (auto const& [party,votes] : official->fp) shares[party] = 100.*votes/total;
	} else IndependentCandidacy::classifyFpForReport(shares,
		detransformVoteShare(run.indEmergence.fpThreshold), observedIndependentFromEmerging);
	// A seat can distinguish finalists sharing a party. The later regional and
	// statewide aggregation still reads its normal grouped FP totals from shares.
	auto const& displayShares=official && official->distribution && !official->distribution->finalistFpPercent.empty()
		? official->distribution->finalistFpPercent : shares;
	for (auto [partyIndex, fpPercent] : displayShares) {
		recordedRun.cumulativeSeatPartyFpShare[seatIndex][partyIndex] += fpPercent;
		int bucket = std::clamp(int(std::floor(fpPercent * 0.01 * double(SimulationRun::BucketCount))), 0, SimulationRun::BucketCount - 1);
		++recordedRun.seatPartyFpDistribution[seatIndex][partyIndex][bucket];
		if (!fpPercent) ++recordedRun.seatPartyFpZeros[seatIndex][partyIndex];
	}
}

void SimulationIteration::recordSeatTcpVotes(int seatIndex)
{

	auto parties = seatTcpVoteShare[seatIndex].first;
	double tcpPercent = seatTcpVoteShare[seatIndex].second;
	int bucket = std::clamp(int(std::floor(tcpPercent * 0.01 * double(SimulationRun::BucketCount))), 0, SimulationRun::BucketCount - 1);
	++recordedRun.seatTcpDistribution[seatIndex][parties][bucket];
}

void SimulationIteration::recordSeatTppVotes(int seatIndex)
{
	double tppPercent = partyOneNewTppMargin[seatIndex] + 50.0;
	int bucket = std::clamp(int(std::floor(tppPercent * 0.01 * double(SimulationRun::BucketCount))), 0, SimulationRun::BucketCount - 1);
	++recordedRun.seatTppDistribution[seatIndex][bucket];
}

void SimulationIteration::recordRegionFpVotes(int regionIndex)
{
	// A region uses a subset of the SAME election-wide weights as the national
	// report. Giving each region its own fade/normalisation would make its seats
	// contribute inconsistently when those regions are combined nationally.
	// Region membership is fixed for the run. Its prepared seat list retains
	// project order, so skipping other regions changes no addition or rounding.
	std::map<int, double> weightedVoteShare;
	double turnoutSum = 0.0;
	for (int seatIndex : run.seatLookup.regionSeats(regionIndex)) {
		double const turnout = aggregationFpWeights[seatIndex];
		for (auto [partyIndex, fpPercent] : seatFpVoteShare[seatIndex]) {
			weightedVoteShare[partyIndex] += fpPercent * turnout;
		}
		turnoutSum += turnout;
	}
	if (turnoutSum <= 0.0) return;
	for (auto [partyIndex, voteShare] : weightedVoteShare) {
		double meanVoteShare = double(voteShare / turnoutSum);
		int bucket = std::clamp(int(std::floor(meanVoteShare * 0.01 * double(SimulationRun::BucketCount))), 0, SimulationRun::BucketCount - 1);
		++recordedRun.regionPartyFpDistribution[regionIndex][partyIndex][bucket];
	}
}

void SimulationIteration::recordRegionTppVotes(int regionIndex)
{
	// Use the same ordered membership as FP, while reading this scenario's
	// TPP shares and turnout weights rather than storing them in the lookup.
	double weightedTpp = 0.0;
	double turnoutSum = 0.0;
	for (int seatIndex : run.seatLookup.regionSeats(regionIndex)) {
		double const turnout = aggregationTppWeights[seatIndex];
		weightedTpp +=
			double(partyOneNewTppMargin[seatIndex] + 50.0) *
			turnout;
		turnoutSum += turnout;
	}
	if (turnoutSum <= 0.0) return;
	double meanTpp = double(weightedTpp / turnoutSum);
	int bucket = std::clamp(int(std::floor(meanTpp * 0.01 * double(SimulationRun::BucketCount))), 0, SimulationRun::BucketCount - 1);
	++recordedRun.regionTppDistribution[regionIndex][bucket];
}

void SimulationIteration::recordElectionFpVotes()
{
	// Ordinary/supporting runs retain their reconciliation weights. Only main
	// live output phases towards current seat sizes; see LiveAggregation.h.
	std::map<int, double> weightedVoteShare;
	double turnoutSum = 0.0;
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		double const turnout = aggregationFpWeights[seatIndex];
		for (auto [partyIndex, fpPercent] : seatFpVoteShare[seatIndex]) {
			weightedVoteShare[partyIndex] += fpPercent * turnout;
		}
		turnoutSum += turnout;
	}
	if (turnoutSum <= 0.0) return;
	for (auto [partyIndex, voteShare] : weightedVoteShare) {
		double meanVoteShare = double(voteShare / turnoutSum);
		int bucket = std::clamp(int(std::floor(meanVoteShare * 0.01 * double(SimulationRun::BucketCount))), 0, SimulationRun::BucketCount - 1);
		++recordedRun.electionPartyFpDistribution[partyIndex][bucket];
	}
}

void SimulationIteration::recordElectionTppVotes()
{
	double weightedTpp = 0.0;
	double turnoutSum = 0.0;
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		double const turnout = aggregationTppWeights[seatIndex];
		weightedTpp +=
			double(partyOneNewTppMargin[seatIndex] + 50.0) *
			turnout;
		turnoutSum += turnout;
	}
	if (turnoutSum <= 0.0) return;
	double meanTpp = double(weightedTpp / turnoutSum);
	int bucket = std::clamp(int(std::floor(meanTpp * 0.01 * double(SimulationRun::BucketCount))), 0, SimulationRun::BucketCount - 1);
	++recordedRun.electionTppDistribution[bucket];
}

void SimulationIteration::prepareAggregationWeights()
{
	// These two inputs were fixed during preparation. Final seat sizes must
	// still be read from this iteration's provider, never the prepared mean.
	auto weights = LiveAggregation::prepare(run.aggregationHistoricalWeights,
		run.aggregationTurnoutFraction,[&](std::size_t s) {
		auto const& name = run.seatLookup.seat(int(s)).name;
		auto totals = liveElection->getSeatAggregateVoteTotals(name);
		if (!totals) throw std::runtime_error("Missing live aggregation totals for " + name);
		return *totals;
	});
	aggregationFpWeights = std::move(weights.fp);
	aggregationTppWeights = std::move(weights.tpp);
}

void SimulationIteration::recordIterationResults()
{
	recordLiveTppBaseline();
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		recordSeatResult(seatIndex);
		recordSeatPartyWinner(seatIndex);
		recordSeatFpVotes(seatIndex);
		recordSeatTcpVotes(seatIndex);
		recordSeatTppVotes(seatIndex);
	}
	for (int regionIndex = 0; regionIndex < project.regions().count(); ++regionIndex) {
		recordRegionFpVotes(regionIndex);
		recordRegionTppVotes(regionIndex);
	}
	recordElectionFpVotes();
	recordElectionTppVotes();
	recordVoteTotals();
	recordSwings();
	recordSwingFactors();
	recordMajorityResult();
	recordPartySeatWinCounts();
}

void SimulationIteration::recordLiveTppBaseline()
{
	if (!recordedRun.doingLiveBaselineSimulation) return;
	// Record one joint draw under the result mutex, never independent seat
	// marginals. These are the same TPP draws reaching the live handoff, before
	// observations; winner resolution does not change them.
	std::vector<double> draw;
	for (auto margin : partyOneNewTppMargin)
		draw.push_back(transformVoteShare(margin + 50.));
	recordedRun.liveBaselineTppMoments.add(draw);
}

void SimulationIteration::recordVoteTotals()
{
	double totalCoalitionFp = 0.0;
	double totalTpp = 0.0;
	std::map<int, double> totalFp;
	double totalTurnout = 0.0;
	double totalTppWeight = 0.0;
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		double turnout = aggregationFpWeights[seatIndex];
		double tppWeight = aggregationTppWeights[seatIndex];
		double turnoutScaledTpp = double(partyOneNewTppMargin[seatIndex] + 50.0) * tppWeight;
		for (auto [party, vote] : seatFpVoteShare[seatIndex]) {
			if (tempOverallFp.contains(party) || party == run.natPartyIndex) {
				totalFp[party] += vote * turnout;
			}
			else {
				totalFp[-1] += vote * turnout;
			}
			if (run.natPartyIndex >= 0 && (party == Mp::Two || party == run.natPartyIndex)) {
				totalCoalitionFp += vote * turnout;
			}
		}
		totalTpp += turnoutScaledTpp;
		totalTurnout += turnout;
		totalTppWeight += tppWeight;
	}
	totalTpp /= totalTppWeight;
	for (auto& [party, vote] : totalFp) vote /= totalTurnout;
	short tppBucket = short(floor(totalTpp * 10.0));
	++sim.latestReport.tppFrequency[tppBucket];

	if (run.natPartyIndex >= 0) {
		totalCoalitionFp /= totalTurnout;
		short coalitionFpBucket = short(floor(totalCoalitionFp * 10.0));
		++sim.latestReport.coalitionFpFrequency[coalitionFpBucket];
	}

	double othersFp = 0.0;
	for (auto const& [partyIndex, fp]: totalFp) {
		if (partyIndex >= 0) {
			short bucket = short(floor(fp * 10.0));
			++sim.latestReport.partyPrimaryFrequency[partyIndex][bucket];
		}
		else {
			othersFp += fp;
		}
	}
	short bucket = short(floor(othersFp * 10.0));
	++sim.latestReport.partyPrimaryFrequency[OthersIndex][bucket];
}

void SimulationIteration::recordSwings()
{
	// this will be used to determine the estimated 2pp swing (for live results) later
	sim.latestReport.partyOneSwing += double(iterationOverallSwing);
}

void SimulationIteration::recordSwingFactors()
{
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		recordedRun.seatRegionSwingSums[seatIndex] += seatRegionSwing[seatIndex];
		recordedRun.seatElasticitySwingSums[seatIndex] += seatElasticitySwing[seatIndex];
		recordedRun.seatLocalEffectsSums[seatIndex] += seatLocalEffects[seatIndex];
		recordedRun.seatPreviousSwingEffectSums[seatIndex] += seatPreviousSwingEffect[seatIndex];
		recordedRun.seatFederalSwingEffectSums[seatIndex] += seatFederalSwingEffect[seatIndex];
		recordedRun.seatByElectionEffectSums[seatIndex] += seatByElectionEffect[seatIndex];
		recordedRun.seatThirdPartyExhaustEffectSums[seatIndex] += seatThirdPartyExhaustEffect[seatIndex];
		recordedRun.seatPollEffectSums[seatIndex] += seatPollEffect[seatIndex];
		recordedRun.seatMrpPollEffectSums[seatIndex] += seatMrpPollEffect[seatIndex];
	}
}

double SimulationIteration::calculateEffectiveSeatModifier(int seatIndex, int partyIndex) const
{
	double populism = centristPopulistFactor.at(partyIndex);
	double seatModifier = mix(run.seatCentristModifiers[seatIndex], run.seatPopulistModifiers[seatIndex], populism);
	int regionIndex = run.seatLookup.region(seatIndex);
	double homeStateCoefficient = mix(run.centristStatistics.homeStateCoefficient, run.populistStatistics.homeStateCoefficient, populism);
	if (
		homeRegion.contains(partyIndex)
		&& homeRegion.at(partyIndex) == regionIndex
		&& !run.regionFpSwingDeviations.contains(partyIndex) /* don't do a home state modified if there are actual polled deviations */
	) seatModifier += homeStateCoefficient;
	double highVoteModifier = std::clamp<double>(std::pow(2.0, (15.0 - overallFpTarget.at(partyIndex)) * 0.05), 0.2, 1.0);
	seatModifier = (seatModifier - 1.0) * highVoteModifier + 1.0;
	return seatModifier;
}

double SimulationIteration::variabilityNormal(double mean, double sd, int itemIndex, std::uint64_t partyId, std::uint32_t tag) const {
	std::uint64_t key = variabilityBaseSeed;
	key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(iterationIndex));
	if (retryCount) key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(retryCount));
	key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(itemIndex));
	key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(partyId));
	key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(tag));
	return RandomGenerator::normal_from_key(key, mean, sd);
}

double SimulationIteration::variabilityUniform(double low, double high, int itemIndex, std::uint64_t partyId, std::uint32_t tag) const {
	std::uint64_t key = variabilityBaseSeed;
	key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(iterationIndex));
	if (retryCount) key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(retryCount));
	key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(itemIndex));
	key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(partyId));
	key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(tag));
	return RandomGenerator::uniform01_from_key(key) * (high - low) + low;
}

int SimulationIteration::variabilityUniformInt(int low, int high, int itemIndex, std::uint64_t partyId, std::uint32_t tag) const
{
	int span = high - low;
	if (span <= 0) return low;
	return low + std::min(
		int(variabilityUniform(0.0, 1.0, itemIndex, partyId, tag) * span),
		span - 1);
}

double SimulationIteration::variabilityGamma(double alpha, double beta, int itemIndex, std::uint64_t partyId, std::uint32_t tag) const
{
	std::uint64_t key = variabilityBaseSeed;
	key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(iterationIndex));
	if (retryCount) key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(retryCount));
	key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(itemIndex));
	key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(partyId));
	key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(tag));
	std::mt19937_64 engine(RandomGenerator::splitmix64(key));
	std::gamma_distribution<double> dist(alpha, beta);
	return dist(engine);
}

double SimulationIteration::variabilityBeta(double alpha, double beta, int itemIndex, std::uint64_t partyId, std::uint32_t tag) const
{
	std::uint64_t key = variabilityBaseSeed;
	key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(iterationIndex));
	if (retryCount) key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(retryCount));
	key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(itemIndex));
	key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(partyId));
	key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(tag));
	std::mt19937_64 engine(RandomGenerator::splitmix64(key));
	return RandomGenerator::betaFromEngine(alpha, beta, engine);
}

int SimulationIteration::randomSampleIndex() const
{
	if (!retryCount) return iterationIndex;

	std::uint64_t key = RandomGenerator::mixKey(
		static_cast<std::uint64_t>(iterationIndex),
		static_cast<std::uint64_t>(retryCount));
	return static_cast<int>(key & 0x7fffffff);
}
