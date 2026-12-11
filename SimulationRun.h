#pragma once

#include "SimulationAudit.h"

#include "Date.h"
#include "LiveData.h"
#include "LiveFpIntegration.h"
#include "LiveResultsInput.h"
#include "LiveInputRecovery.h"
#include "MajorPartyFpMath.h"
#include "SoftPairing.h"
#include "GroupedOthersFp.h"
#include <optional>
#include "Party.h"
#include "PreferenceModel.h"
#include "SimulationSeatLookup.h"
#include "SeatFpPolls.h"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace LiveV2 {
	class Election;
}
class PollingProject;
class RegionCollection;
class Seat;
class SeatCollection;
class Simulation;
class SimulationInputs;
class Outcome;

constexpr float BoothTransformCap = 4.0f;

// Working information for one attempt to calculate an election forecast.
// The supplied project and Simulation provide configuration; the completed
// report is written to Simulation. This object holds prepared historical/live
// inputs and totals accumulated across possible elections, and coordinates preparation,
// iterations and completion. Separate instances also support betting-odds
// calibration and the baseline forecast used before incorporating live counts.
// A completed main instance can be retained by Simulation for live inspection.
class SimulationRun {
public:
	friend class SimulationPreparation;
	friend class SimulationIteration;
	friend class SimulationCompletion;
	friend class LivePreparation;
	friend class LiveV2::Election;

	// The measured Labor share of minor-party transfers and the primary votes
	// which supplied that measurement must describe the same ballots. Each
	// donor's primary is a percentage of all formal ballots in that count.
	struct HistoricalCoalitionPreferences {
		MajorPartyFpMath::MinorPreferenceRange laborFlow;
		std::map<int, double> donorFpPercent;
		std::optional<int> partyOutsideHistoricalCorrection;
	};

	struct PastSeatResult {
		std::map<int, double> fpVotePercent; // map from party index -> percentage
		std::map<int, int> fpVoteCount; // map from party index -> number
		std::map<int, double> tcpVotePercent; // map from party index -> percentage
		std::map<int, double> tcpVoteCount; // map from party index -> number
		int turnoutCount = 0;
		double prevOthers = 0.0f; // Special variable for calculating emergence of independents
		std::optional<int> groupedCandidateCount; // Unknown until original FP candidate rows are read.
		bool excludedNationalAgainstLiberal = false;
		bool nationalTppReference = false; // Fixed before counting, including when the feed realigns.
		bool hadNationalPrimary = false; // Current primary accounting can use this even without a matched historical TPP.
		std::optional<HistoricalCoalitionPreferences> coalitionPreferences;
	};

	struct SeatStatistics {
		enum class TrendType {
			SwingCoefficient,
			SophomoreCoefficient,
			Offset,
			LowerRmse,
			UpperRmse,
			LowerKurtosis,
			UpperKurtosis,
			RecontestRate,
			RecontestIncumbentRate,
			Num
		};

		float scaleLow = 0.0f;
		float scaleStep = 10.0f;
		float scaleHigh = 0.0f;
		std::array<std::vector<float>, int(TrendType::Num)> trend;
	};

	struct PopulistStatistics {
		float lowerRmse = 1.0f;
		float upperRmse = 1.0f;
		float lowerKurtosis = 1.0f;
		float upperKurtosis = 1.0f;
		float homeStateCoefficient = 0.0f;
	};

	struct IndEmergence {
		float fpThreshold = 1.0f;
		float baseRate = 1.0f;
		float fedRateMod = 1.0f;
		float ruralRateMod = 1.0f;
		float provincialRateMod = 1.0f;
		float outerMetroRateMod = 1.0f;
		float prevOthersRateMod = 1.0f;
		float voteRmse = 1.0f;
		float voteKurtosis = 1.0f;
		float fedVoteCoeff = 1.0f;
		float ruralVoteCoeff = 1.0f;
		float provincialVoteCoeff = 1.0f;
		float outerMetroVoteCoeff = 1.0f;
		float prevOthersVoteCoeff = 1.0f;
		float voteIntercept = 1.0f;
	};

	// Default values for any region not found in a file
	struct RegionBaseBehaviour {
		float overallSwingCoeff = 1.0f;
		float baseSwingDeviation = 0.0f;
		float rmse = 2.0f;
		float kurtosis = 4.0f;
	};

	struct RegionPollBehaviour {
		float overallSwingCoeff = 1.0f;
		float baseSwingDeviation = 0.0f;
	};

	struct RegionMixBehaviour {
		float bias = 1.0f;
		float rmse = 2.0f;
	};

	struct RegionMixParameters {
		float mixFactorA = 1.0f;
		float mixFactorB = 0.015f;
		float rmseA = -0.5f;
		float rmseB = 2.7f;
		float rmseC = 2.0f;
		float kurtosisA = -0.5f;
		float kurtosisB = 2.7f;
	};

	struct TppSwingFactors {
		float meanSwingDeviation = 0.0f;
		float swingKurtosis = 0.0f;
		float federalModifier = 0.0f;
		float retirementUrban = 0.0f;
		float retirementRegional = 0.0f;
		float sophomoreCandidateUrban = 0.0f;
		float sophomoreCandidateRegional = 0.0f;
		float sophomorePartyUrban = 0.0f;
		float sophomorePartyRegional = 0.0f;
		float previousSwingModifier = 0.0f;
		float byElectionSwingModifier = 0.0f;
	};

	struct IndividualSeatParameters {
		bool loaded = false; // True for matched history; false for this election's generic fallback.
		float elasticity = 1.0f;
		float trend = 0.0f;
		float volatility = 2.5f;
	};

	struct NationalsParameters {
		float rmse = 15.0f;
		float kurtosis = 3.0f;
		float overallRmse = 10.0f;
		float overallKurtosis = 3.0f;
	};

	enum class SeatType {
		InnerMetro,
		OuterMetro,
		Provincial,
		Rural
	};

	using FeedbackFunc = std::function<void(std::string)>;
	using ActionRequiredFunc = std::function<void(std::string)>;

	enum class WarningCategory : std::uint8_t {
		FpReconciliation,
		FrequentTerminalFpReconciliation,
		DiagnosticTest,
		StatewidePreferenceReport,
		// Internal retry evidence; reported in the phase log rather than the
		// successful forecast's operator-warning list.
		DiscardedIteration,
		MissingRankedPreferenceSettings,
		DistrictDistribution
	};

	// Select the project and configured simulation to use. The two flags identify
	// supporting calculations, which exclude current live counts; both are false
	// for the main run. snapshot optionally selects a saved results feed from a
	// particular time during counting, allowing this run to replay that count stage.
	// Construction only records these choices; it does not calculate a forecast.
	SimulationRun(PollingProject& project, Simulation& simulation, bool doingBettingOddsCalibrations = false, bool doingLiveBaselineSimulation = false,
		std::optional<LiveResultsInput::CurrentFile> snapshot = {}) :
		snapshotInput(std::move(snapshot)), project(project), sim(simulation), doingBettingOddsCalibrations(doingBettingOddsCalibrations), doingLiveBaselineSimulation(doingLiveBaselineSimulation) {}

	// Return the selected saved feed, if any; replay leaves configured URLs unchanged.
	std::optional<LiveResultsInput::CurrentFile> const& getSnapshotInput() const { return snapshotInput; }

	// A run owns mutex-protected accumulators and must not be copied while
	// worker threads may be writing to it.
	SimulationRun(SimulationRun const&) = delete;
	SimulationRun& operator=(SimulationRun const&) = delete;

	// Run the main forecast lifecycle and retain its report on success. Preparation
	// and iteration failures handled here return false; other exceptions can reach
	// the caller. See the definition for message handlers and the precise scope of
	// report protection. Supporting calculations invoke the stages separately.
	bool run(
		FeedbackFunc feedback = [](std::string) {},
		ActionRequiredFunc actionRequired = {},
		FeedbackFunc progress = {});

	std::string getTermCode() const;

	// These functions return false while doing betting odds calibrations
	// even if the forecast is in fact live
	// Betting odds calibrations are done for the pre-election baseline
	// and should be performed *as if* there was no live data.
	bool isLiveAutomatic() const;
	bool isLiveManual() const;
	bool isLive() const { return isLiveManual() || isLiveAutomatic(); }
	LiveData::Provider const* getLiveElection() const { return liveElection.get(); }
	// Input warnings describe a received feed, independently of warnings drawn
	// from simulation iterations. Failed attempts expose diagnostics without
	// replacing the previous successful report or retaining the failed model.
	nlohmann::json inputDiagnostic() const;
	std::optional<std::filesystem::path> completedSnapshotPath() const { return snapshotExport; }
	void recordSnapshotExport(std::optional<std::filesystem::path> path) { snapshotExport = std::move(path); }
	nlohmann::json inputRecoveryDetails() const { return inputIssues.details(); }

	// Completed-run exports use these per-seat summaries to explain how manual
	// preference samples affected the forecast. Read only after iteration workers
	// have finished: they accumulate these totals while the simulation is running.
	std::vector<PreferenceModel::Summary> const& getPreferenceCountSummaries() const { return preferenceCountSummaries; }
	// Movement from the same draw's pre-count Labor TPP, split into the three
	// arithmetic contributions before any separate manual 3CP observation.
	struct ClassicTppSummary {
		int eligible = 0, used = 0;
		double primary = 0, measured = 0, learned = 0;
		double broadPreference = 0; // Election and region component already included in learned.
	};
	auto const& getClassicTppSummaries() const { return classicTppSummaries; }
	ExclusionTransfers::Estimate const* exclusionTransfers() const { return learnedExclusions.get(); }
	auto const& getDistributionProjections() const { return distributionProjections; }
	// Average conditional Labor TCP across every draw containing both partners,
	// even if one seldom survives exclusion. Pair order is Liberal, National.
	struct CoalitionMatchupSummary {
		bool nationalReference = false;
		int draws = 0;
		std::array<double,2> laborSum{};
		std::array<int,2> countedDraws{};
	};
	auto const& getCoalitionMatchupSummaries() const { return coalitionMatchupSummaries; }

private:
	// Only the main run opens this opt-in trace. Supporting baseline/calibration
	// simulations retain their separate sample indices and produce no trace.
	std::unique_ptr<SimulationAudit::Writer> precisionAudit;
	// Background jobs display stages without treating routine progress as an
	// operator warning. Synchronous callers retain their existing feedback path.
	FeedbackFunc progressFeedback;
	void reportProgress(std::string message) const {
		if (progressFeedback) progressFeedback(std::move(message));
	}
	std::optional<std::filesystem::path> snapshotExport;
	LiveInputRecovery::Registry inputIssues;
	std::vector<std::function<void()>> pendingLiveCommits;
	bool inputRunCompleted = false;
	std::string inputFailure;
	void commitLiveHistory();
	std::optional<LiveResultsInput::CurrentFile> snapshotInput;

	bool runIterations(
		SimulationRun& iterationRun,
		int iterationCount,
		int iterationStartIndex,
		std::string const& phase,
		FeedbackFunc feedback);

	bool runBettingOddsCalibrations(FeedbackFunc feedback = [](std::string) {});
	bool prepareSoftPairing(FeedbackFunc feedback, std::string const& term);
	void fitSoftPairing(SimulationRun const& reference);
	std::vector<SoftPairing::Shift> softPairingShifts;

	bool runLiveBaselineSimulation(FeedbackFunc feedback = [](std::string) {});

	struct Warning {
		int iterationIndex = 0;
		std::string description;
		int occurrenceCount = 1;
	};

	void recordWarning(
		WarningCategory category,
		int iterationIndex,
		std::string description);
	void reportWarnings(FeedbackFunc feedback) const;
	void logPreferenceCounts() const;
	void logActivePreferenceCounts() const;

	PollingProject& project;

	Simulation& sim;

	// Rebuilt by preparation in this run's project context, after seat import.
	// Background jobs bind these references to their own worker project, never
	// to the original GUI project or another live job.
	SimulationSeatLookup<Seat> seatLookup;
	// Reporting inputs fixed for this snapshot. Current seat sizes still come
	// from each scenario's turnout account when aggregating that scenario.
	std::vector<double> aggregationHistoricalWeights;
	double aggregationTurnoutFraction = 0;

	std::unique_ptr<LiveData::Provider> liveElection;

	bool doingBettingOddsCalibrations = false;
	bool estimatingPairingReference = false; // Includes the odds calibration used only to establish that reference.
	std::map<std::pair<int, int>, float> oddsCalibrationMeans; // transformed
	std::map<std::pair<int, int>, float> oddsFinalMeans; // transformed

	bool doingLiveBaselineSimulation = false; // Are we running the baseline simulation (i.e. NOT final output) for live results? 
	Date nowcastDate;
	// Main preparation and every supporting calibration/baseline run read the
	// same captured non-live files. They contain no project/window references.
	std::shared_ptr<SimulationInputs const> preparationInputs;
	// Each enabled run owns its prepared ranking model and count summaries.
	// Workers sample privately and merge one observation per successful
	// district result under the existing simulation recording mutex.
	std::optional<PreferenceModel::Model> preferenceModel;
	std::shared_ptr<ExclusionTransfers::Estimate const> learnedExclusions;
	void prepareExclusionTransfers();
	std::vector<PreferenceModel::Summary> preferenceCountSummaries;
	std::vector<ClassicTppSummary> classicTppSummaries;
	std::map<int,std::map<std::vector<int>,PublishedPiles::RoundAverage>> distributionProjections;
	std::map<int,CoalitionMatchupSummary> coalitionMatchupSummaries;
	std::map<std::array<int,3>,std::vector<double>> statewidePreferenceSamples;

	mutable std::mutex warningMutex;
	std::map<WarningCategory, Warning> warnings;

	float ppvcBiasNumerator = 0.0f;
	float ppvcBiasDenominator = 0.0f; // should be the total number of PPVC votes counted
	float ppvcBiasObserved = 0.0f; // ppvc swing minus ordinary swing, so e.g. negative indicates ppvcs are worse for ALP
	float ppvcBiasConfidence = 0.0f;
	int totalOldPpvcVotes = 0;
	std::string regionCode;
	std::string yearCode;

	int grnPartyIndex = -100000;
	int indPartyIndex = -100000;
	int natPartyIndex = -100000;

	float totalPopulation = 0.0f;

	float indEmergenceModifier = 1.0f; // modifier calculated from rate of already confirmed independents

	float previousOrdinaryVoteEnrolmentRatio = 1.0f;
	float previousDeclarationVoteEnrolmentRatio = 1.0f;

	float classicSeatCount = 0.0f;
	// A bunch of votes from one seat is less likely to be representative than from a wide variety of seats,
	// so this factor is introduced to avoid a small number of seats from having undue influence early in the count
	float sampleRepresentativeness = 0.0f;
	float regionalProportion = 0.0f; // proportion of seats classified as provincial or rural
	int total2cpVotes = 0;
	int totalEnrolment = 0;
	int totalPreviousTurnout = 0;

	constexpr static int BucketCount = 1000;

	std::map<int, int> partyMajority;
	std::map<int, int> partyMinority;
	std::map<int, int> partyMostSeats;
	int tiedParliament = 0;

	std::vector<double> seatPartyOneMarginSum;
	std::vector<double> partyOneWinPercent;
	std::vector<double> partyTwoWinPercent;
	std::vector<double> othersWinPercent;
	std::vector<std::map<int, double>> cumulativeSeatPartyFpShare;
	// Only the live baseline records these moments, retaining candidate shares
	// before the FP report merges small emerging independents into Others. These
	// means and variances describe the draws used by live integration, rather
	// than the report's thresholded categories. No individual draws are retained.
	std::vector<LiveFpIntegration::MomentAccumulator> liveBaselineFpMoments;
	LiveTppIntegration::Accumulator liveBaselineTppMoments;
	std::vector<std::map<int, std::array<int, BucketCount>>> seatPartyFpDistribution;
	// Zero FP entries include absent candidates and emerging independents whose
	// below-threshold primary shares were classified as Others for reporting.
	std::vector<std::map<int, int>> seatPartyFpZeros;
	std::vector<double> coalitionWinPercent;

	std::vector<std::map<int, std::array<int, BucketCount>>> regionPartyFpDistribution;
	std::vector<std::array<int, BucketCount>> regionTppDistribution;

	std::map<int, std::array<int, BucketCount>> electionPartyFpDistribution;
	std::array<int, BucketCount> electionTppDistribution;

	// Keep track of swing factors
	std::vector<double> seatRegionSwingSums;
	std::vector<double> seatElasticitySwingSums;
	std::vector<double> seatLocalEffectsSums;
	std::vector<double> seatPreviousSwingEffectSums;
	std::vector<double> seatFederalSwingEffectSums;
	std::vector<double> seatByElectionEffectSums;
	std::vector<double> seatThirdPartyExhaustEffectSums;
	std::vector<double> seatPollEffectSums;
	std::vector<double> seatMrpPollEffectSums;
	std::vector<std::vector<std::pair<std::string, double>>> seatLocalEffects;

	// Store all potential TCP results found in iterations
	// First index is seat
	// Second index is a pair containing the two parties involved in ascending order
	// Third index represents the bucket.
	// E.g. bucket 51 contains all TCP results for the first party (lower index) that fall between 51.0 and 52.0
	std::vector<std::map<std::pair<int, int>, std::array<int, BucketCount>>> seatTcpDistribution;
	std::vector<std::map<int, int>> seatPartyWins;
	// region, then party, then seat count
	std::vector<std::map<int, std::vector<int>>> regionPartyWins;
	std::vector<int> seatCoalitionWins;

	std::vector<std::array<int, BucketCount>> seatTppDistribution;

	std::vector<std::vector<int>> seatProminentMinors;
	// Resolved party indices for each seat's explicit independent-like
	// Greens/ALP preference exceptions; prepared once for all iterations.
	std::vector<std::vector<int>> seatIndependentLikePreferences;
	std::vector<float> seatPreviousTppSwing;
	std::vector<float> seatFirstPartyPreferenceFlow;
	std::vector<float> seatPreferenceFlowVariation;
	std::vector<std::array<int, 2>> seatTcpTally;
	std::vector<float> seatIndividualBoothGrowth;
	std::vector<PastSeatResult> pastSeatResults;
	// Optional starting Greens FP percentage, conditional on standing. Set only
	// when there is no previous result, separately from all measured votes.
	std::vector<std::optional<double>> missingGreensFpMedian;
	// The Victorian forecasts can reconstruct major-party primaries from a
	// named historic TPP. Where the old counts do not match, the current
	// Coalition split and the historical preference estimate are handled separately.
	bool useSeparateCoalitionPreferenceAccounting = false;
	bool projectBothCoalitionMatchups = false;
	bool preferencesMayExhaust = false;
	std::vector<SeatType> seatTypes;
	std::vector<float> seatPopulistModifiers;
	std::vector<float> seatCentristModifiers;
	std::vector<float> seatPartyOneTppModifier;
	std::vector<IndividualSeatParameters> seatParameters;
	std::vector<float> seatNationalsExpectation;
	std::map<int, float> previousFpVoteShare;
	std::map<int, float> previousPreferenceFlow;
	std::map<int, float> previousExhaustRate; // as proportion, i.e. in range 0-1
	std::map<int, std::map<std::pair<int, int>, float>> ncPreferenceFlow;

	std::vector<float> regionLocalModifierAverage;
	std::map<int, RegionBaseBehaviour> regionBaseBehaviour;
	std::map<int, RegionPollBehaviour> regionPollBehaviour;
	std::map<int, RegionMixBehaviour> regionMixBehaviour;
	RegionMixParameters regionMixParameters;
	RegionPollBehaviour generalPollBehaviour;
	TppSwingFactors tppSwingFactors;
	NationalsParameters nationalsParameters;
	std::map<int, float> regionSwingDeviations;
	std::map<int, std::map<int, float>> regionFpSwingDeviations;
	// Fixed changes to the centre of the local One Nation FP distribution,
	// measured in 25 times log odds. Present only in the Victorian booth trial.
	std::optional<int> oneNationDistrictFpParty;
	std::vector<double> oneNationDistrictFpOffsets;

	std::vector<int> indCount;
	std::vector<int> othCount;
	std::vector<GroupedOthersFp::District> groupedFpDistricts;
	std::vector<std::vector<std::string>> runningParties;

	std::vector<std::map<int, float>> seatBettingOdds;
	std::vector<std::map<int, float>> seatMinorViability;
	// Fixed local FP-poll targets/weights, prepared once per seat and party.
	// Iterations blend these with their own generated support; no draw or
	// candidate-presence decision is stored in this shared input.
	std::vector<SeatFpPolls::ByParty> seatFpPolls;
	std::vector<float> seatTppPolls; // combined estimate of all polls
	std::vector<float> seatTppMrpPolls; // combined estimate of all polls

	// Live results
	float liveOverallTppSwing = 0.0f; // swing to partyOne
	float liveOverallTppBasis = 0.0f;
	float liveOverallTcpPercentCounted = 0.0f;
	float liveOverallFpPercentCounted = 0.0f;
	std::map<int, float> liveOverallFpSwing; // transformed
	std::map<int, float> liveOverallFpNew;
	std::map<int, float> liveOverallFpSwingWeight;
	std::map<int, float> liveOverallFpNewWeight;
	std::map<int, float> liveOverallFpTarget;
	std::vector<float> liveSeatTppSwing;
	std::vector<float> liveSeatTppBasis; // weight of evidence for tpp swing, including estimations and extrapolations
	std::vector<float> liveSeatTcpCounted; // as percentage
	std::vector<std::map<int, float>> liveSeatFpSwing;
	std::vector<std::map<int, float>> liveSeatFpTransformedSwing;
	std::vector<std::map<int, float>> liveSeatFpPercent;
	std::vector<float> liveSeatTcpSwing; // swing to first entry in liveSeatTcpParties
	std::vector<float> liveSeatTcpPercent; // percent for first entry in liveSeatTcpParties
	std::vector<std::pair<int, int>> liveSeatTcpParties;
	std::vector<float> liveSeatTcpBasis; // weight of evidence for tcp swing, including estimations and extrapolations
	std::vector<float> liveSeatFpCounted; // as percentage
	std::vector<float> liveSeatPpvcSensitivity;
	std::vector<float> liveSeatDecVoteSensitivity;
	std::vector<float> liveEstDecVoteRemaining;
	std::vector<float> liveSeatPrefFlow; // to partyOne
	std::vector<float> liveSeatExhaustRate; // as percentage
	std::vector<float> liveSeatMajorFpDiff; // as percentage, for seats where TPP prefs can't be estimated directly

	std::vector<float> liveRegionTcpPercentCounted;
	std::vector<float> liveRegionTppBasis;
	std::vector<float> liveRegionSwing;
	std::vector<float> liveRegionClassicSeatCount;

	SeatStatistics greensSeatStatistics;
	SeatStatistics indSeatStatistics;
	SeatStatistics othSeatStatistics;
	float greensIndependentCorrelation = 0.0f;
	IndEmergence indEmergence;
	PopulistStatistics populistStatistics;
	PopulistStatistics centristStatistics;
};
