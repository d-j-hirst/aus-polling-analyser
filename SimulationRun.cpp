// Coordinate the calculation of an election forecast: check its inputs, prepare
// any supporting forecasts, simulate possible elections and assemble the report.
// SimulationPreparation, SimulationIteration and SimulationCompletion contain
// those stages' detailed work. This file also coordinates the separate runs used
// to incorporate betting odds and establish a baseline without current live counts.
#include "SimulationRun.h"

#include "General.h"
#include "LivePreparationBridge.h"
#include "LiveRunExport.h"
#include "ThreeWayExclusionLearning.h"
#include "Log.h"
#include "MajorPartyFpMath.h"
#include "PollingProject.h"
#include "Simulation.h"
#include "SimulationCompletion.h"
#include "SimulationIteration.h"
#include "SimulationPreparation.h"
#include "SimulationInputs.h"
#include "RetainedLiveState.h"
#include "SpecialPartyCodes.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <exception>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace {
	class ScopedBooleanState {
	public:
		ScopedBooleanState(bool& state, bool temporaryValue)
			: state(state), previousValue(state)
		{
			state = temporaryValue;
		}

		~ScopedBooleanState()
		{
			state = previousValue;
		}

		ScopedBooleanState(ScopedBooleanState const&) = delete;
		ScopedBooleanState& operator=(ScopedBooleanState const&) = delete;

	private:
		bool& state;
		bool previousValue;
	};

	// Convert decimal betting odds (for example, $1.65) to an implied chance.
	// The cap and longshot correction prevent very long odds from exerting
	// disproportionate influence on the seat calibration.
	float calculateImpliedChance(
		float odds,
		float evenOdds = 1.88f,
		float cap = 15.0f)
	{
		float const cappedOdds = std::min(odds, cap);
		float impliedChance = 1.0f / (cappedOdds * (2.0f / evenOdds));
		float const longshotAdjustment = impliedChance < 0.4f ?
			-0.6f * (0.4f - impliedChance) :
			0.0f;
		return basicTransformedSwing(
			impliedChance * 100.0f,
			longshotAdjustment * 100.0f) * 0.01f;
	}

	bool hasNowcastProjectionName(std::string const& name)
	{
		std::string normalisedName;
		normalisedName.reserve(name.size());
		for (unsigned char character : name) {
			if (std::isalnum(character)) {
				normalisedName.push_back(char(std::tolower(character)));
			}
		}
		return normalisedName.find("nowcast") != std::string::npos;
	}
}

// Carry out the main forecast attempt for the project and simulation supplied
// when this SimulationRun was created. The simulation selects the projection,
// number of possible elections to calculate, and whether to use live counts;
// the project supplies the shared election configuration and prepared models.
// Preparation loads the historical inputs and, for a live run, the selected feed.
//
// feedback receives warnings and failures, actionRequired handles requests for
// operator intervention, and progress receives stage descriptions. Return true
// when the main report is complete, or false for a handled failure. Unhandled
// exceptions can reach the caller; the report protection below also applies when
// an exception leaves that protected section. Local export or history warnings
// can accompany a completed forecast, so success does not certify every file write.
bool SimulationRun::run(
	FeedbackFunc feedback,
	ActionRequiredFunc actionRequired,
	FeedbackFunc progress) {
	progressFeedback = std::move(progress);
	if (!actionRequired) actionRequired = feedback;
	// A nowcast estimates an election held today. Fix that date for the whole
	// attempt, including supporting runs, so crossing midnight cannot mix two
	// dates within one forecast. Other forecasts use their configured election date.
	nowcastDate = Date::todayLocal();
	if (!nowcastDate.isValid()) {
		feedback("Could not determine the current local date for this simulation run.");
		return false;
	}
	// Start a fresh warning collection. Iterations record calculation issues here
	// so reportWarnings can summarise matters needing operator attention after a
	// successful run. Details of rejected attempts are recorded in the log.
	{
		std::lock_guard<std::mutex> lock(warningMutex);
		warnings.clear();
	}
	// Require at least one simulated election. The configured count is the main
	// report's sample size, not the number of voters or polls; supporting runs
	// have separate iteration counts.
	if (sim.settings.numIterations <= 0) {
		feedback(
			"Could not run simulation: the configured iteration count must be positive.");
		return false;
	}
	// Automatic live runs may also save a record of an update's forecast and
	// supporting analysis, called a diagnostic snapshot. This is an output, unlike
	// the saved input feeds used for replay. Check the requested folder name before
	// calculating; an empty name disables these diagnostic files. They are separate
	// from website report submission.
	if (sim.isLiveAutomatic()) {
		auto const outputError = LiveRunExport::validateOutputFolder(
			sim.settings.liveOutputFolder);
		if (outputError) {
			feedback(
				"Could not run live simulation because its diagnostic output "
				"folder is invalid:\n" + *outputError);
			return false;
		}
	}

	// The base projection supplies possible overall party vote shares from which
	// the seat simulation starts. Each simulated election draws a set of shares
	// according to the projection's distribution of possible support, so different
	// iterations can start with different overall shares. The projection must
	// contain generated results; its settings alone do not supply those results.
	Projection const& thisProjection = project.projections().view(sim.settings.baseProjection);

	if (int(thisProjection.getProjectionLength()) == 0) {
		feedback("Base projection has not yet been run. Run the simulation's base projection before running the simulation itself.");
		return false;
	}

	// Both ordinary forecasts and nowcasts use the full-election projection;
	// a nowcast requests support for today's date, usually earlier than the
	// projection's election-date endpoint.
	// Older projects sometimes supplied a separate projection named "nowcast";
	// reject that recognised legacy arrangement rather than treating its earlier
	// endpoint as the election date. The current report mode selects a nowcast.
	int const projectionIndex =
		project.projections().idToIndex(sim.settings.baseProjection);
	if (projectionIndex >= 1 &&
		hasNowcastProjectionName(thisProjection.getSettings().name)) {
		std::string const message =
			"This simulation appears to use a legacy nowcast configuration. "
			"Nowcasts must use a full-election projection as their base. "
			"Select the general election projection as the Base projection and "
			"set Forecast/report mode to Nowcast.";
		logger << "Warning: " << message << "\n";
		feedback(message);
		return false;
	}

	// A nowcast asks about support at today's date, which must not be after the
	// projection's election date. Otherwise scenarios use the specified election
	// date, or sample from configured possible dates. Record which interpretation
	// is in use; SimulationIteration::determineOverallTpp performs the sampling.
	if (sim.isNowcast()) {
		auto projectionEndDate = thisProjection.getSettings().endDate;
		if (!projectionEndDate.isValid()) {
			feedback("Could not run nowcast: the base projection has no valid end date.");
			return false;
		}
		if (nowcastDate > projectionEndDate) {
			feedback(
				"Could not run nowcast: the current date is after the base "
				"projection's election date.");
			return false;
		}
		logger << "Projection sampling mode: nowcast; projection: "
			<< thisProjection.getSettings().name << "; date: "
			<< nowcastDate.formatIso() << "\n";
	}
	else {
		logger << "Projection sampling mode: forecast; projection: "
			<< thisProjection.getSettings().name;
		if (thisProjection.getSettings().possibleDates.empty()) {
			logger << "; date: " << thisProjection.getEndDateString();
		}
		else {
			logger << "; dates: configured possible-date distribution";
		}
		logger << "\n";
	}

	// Ordinary forecasts need no current count feed. Automatic live forecasts
	// additionally need valid source settings and support files. For replay, a
	// supplied snapshot is a saved results feed from a particular time: this run
	// uses that file instead of the configured current-results source. Loading and
	// analysis occur later during preparation, so passing this check is not
	// acceptance of the vote counts themselves.
	if (sim.isLiveAutomatic()) {
		try {
			LivePreparationBridge::validateAutomaticSetup(project, sim, snapshotInput);
		}
		catch (LivePreparationBridge::Exception const& e) {
			feedback("Could not run live simulation because its live data is not set up:\n" +
				std::string(e.what()));
			return false;
		}
	}
	// The supported live route reads automatic feeds. The older manual-entry
	// route is retained in settings but is not adapted to the current pipeline.
	if (sim.isLiveManual()) {
		feedback(
			"Manual live simulation is retained for possible future use, "
			"but it has not yet been adapted to the current live-results "
			"pipeline.");
		return false;
	}

	// Refresh seat information from the project's configured seat source before
	// calibration and preparation use it. In particular, seat-level inputs such
	// as betting odds must be available when deciding which supporting work to do.
	// Capture the other non-live preparation files and relevant project settings
	// too. Compare these with the retained calibration and pre-count baseline,
	// then use the captured files throughout preparation and its supporting runs.
	// Live snapshot sources and export locations do not affect those calculations.
	//
	// Seat settings and all other simulation inputs must remain fixed throughout
	// this run, including calibration, baseline generation and main iterations.
	// Editing them while calculation is active is unsupported; this start-of-run
	// check is not a file watcher or a mechanism for updating an active forecast.
	try {
		auto const seatFileContents = project.seats().importInfo();
		preparationInputs = SimulationInputs::capture(project, sim, seatFileContents, nowcastDate);
		sim.checkPreparationInputs(preparationInputs);
	}
	catch (SeatImportException const& exception) {
		feedback(
			"Could not run simulation because the seat configuration is invalid:\n" +
			std::string(exception.what()));
		return false;
	}
	catch (std::exception const& exception) {
		feedback("Could not capture simulation inputs:\n" + std::string(exception.what()));
		return false;
	}
	// Supporting runs and the main preparation temporarily overwrite latestReport.
	// Live preparation also adds seat swing and count-progress records to outcomes.
	// Preserve both collections until the main calculation completes: an earlier
	// return or exception restores them instead of leaving a partial forecast.
	// This protection covers these two in-memory objects, not seat imports,
	// reusable calibration/baseline information or files written during the run.
	RetainedLiveState reportTransaction(sim.latestReport);
	RetainedLiveState outcomesTransaction(project.outcomes());

	if (!prepareSoftPairing(feedback, thisProjection.getBaseModel(project.models()).getTermCode())) return false;

	// Where seat betting odds have been supplied, supporting simulations estimate
	// vote-share adjustments that bring simulated winning chances towards the
	// chances implied by those odds. The helper skips these runs when there are no
	// odds, and can reuse matching live-run calibration results. These simulations
	// exclude current counts and do not contribute iterations to the main report.
	reportProgress("Checking betting-odds calibration...");
	if (!runBettingOddsCalibrations(feedback)) return false;

	// A live forecast also needs a baseline: the election simulation without
	// current counts, against which the new count evidence is interpreted. Build
	// it when absent or when its stored seat coverage no longer matches. The
	// seat-file check above clears it after any file change; the odds helper also
	// clears it if the odds or iteration count changed since it was prepared.
	// Retain this reference separately; its iterations are not live-report samples.
	if (sim.isLiveAutomatic() && (!sim.liveBaselineReport
		|| sim.liveBaselineReport->liveBaselineTppMoments.mean.size() != std::size_t(project.seats().count()))) {
		reportProgress("Calculating the live baseline...");
		if (!runLiveBaselineSimulation(feedback)) return false;
	}

	auto const mainRunStart = std::chrono::steady_clock::now();

	// Prepare once for the main run: load historical seat and regional inputs,
	// clear the totals used to collect results, and, for a live forecast, acquire
	// and interpret the current counts. Subsequent iterations share these prepared
	// inputs while varying the uncertain electoral quantities.
	SimulationPreparation preparations(project, sim, *this);
	reportProgress("Preparing the live model...");
	try {
		preparations.prepareForIterations();
	}
	catch (SimulationPreparation::Exception const& e) {
		inputFailure = e.what();
		feedback("Could not run simulation due to the following issue: \n" + std::string(e.what()));
		return false;
	}

	// A revision can change or withdraw an official result. Build the shared
	// evidence afresh before generating the scenarios for this forecast.
	learnedExclusions.reset();
	if (isLiveAutomatic() && liveElection && liveElection->statewidePreferenceInputs() &&
		!liveElection->statewidePreferenceInputs()->exclusionDistricts.empty()) {
		reportProgress("Learning preferences from completed distributions...");
		try { prepareExclusionTransfers(); }
		catch (std::exception const& error) {
			std::string message="Could not use completed distributions for shared preference flows: ";
			message+=error.what();
			recordWarning(WarningCategory::StatewidePreferenceReport,0,message);
			feedback(message);
		}
	}
	// Each iteration represents one possible whole election, including seat and
	// government outcomes. runIterations calculates groups of scenarios in parallel
	// and waits for them to finish. A reported failure prevents an incomplete set of
	// scenarios from being passed to the report-summary stage.
	const int cycleIterations = sim.settings.numIterations;
	auto const& auditDirectory = project.config().getSimulationAuditDirectory();
	precisionAudit.reset();
	if (!auditDirectory.empty()) {
		std::vector<std::string> seatNames;
		for (int s = 0; s < project.seats().count(); ++s) seatNames.push_back(seatLookup.seat(s).name);
		std::vector<std::string> partyCodes;
		for (int p = 0; p < project.parties().count(); ++p) partyCodes.push_back(project.parties().viewByIndex(p).abbreviation);
		precisionAudit = std::make_unique<SimulationAudit::Writer>(project.paths().resolve(auditDirectory),
			nlohmann::json{{"election", getTermCode()}, {"seats", seatNames},
				{"parties", partyCodes}, {"simulation", sim.settings.name},
				{"snapshot", snapshotInput ? snapshotInput->timestamp.value_or("") : ""},
				{"iterations", cycleIterations}, {"automatic_live", isLiveAutomatic()}});
		logger << "Full-precision simulation comparison: " << precisionAudit->filename().string() << "\n";
	}
	reportProgress("Calculating forecast iterations...");
	if (!runIterations(*this, cycleIterations, 0, "simulation", feedback)) return false;
	if (precisionAudit) precisionAudit->finish(cycleIterations);
	logPreferenceCounts();

	// Summarise only the main iterations into vote shares, seat counts and outcome
	// probabilities. Automatic live completion also attempts local summary and
	// optional diagnostic exports. The website uses the retained report through
	// a separate selection, JSON-export and submission path.
	SimulationCompletion completion(project, sim, *this, cycleIterations);
	reportProgress("Completing the forecast and writing snapshot exports...");
	completion.completeRun(feedback, actionRequired);

	// Measure the main calculation separately from supporting calibration and
	// baseline runs, then surface any warnings collected during its iterations.
	auto const mainRunElapsed =
		std::chrono::steady_clock::now() - mainRunStart;
	double const mainRunSeconds =
		std::chrono::duration<double>(mainRunElapsed).count();
	logger << "*** Main simulation run completed in " << mainRunSeconds
		<< " seconds (includes preparation, iterations, and completion; "
		<< "excludes betting-odds calibration and live baseline simulation) ***\n";

	reportWarnings(feedback);

	// The main report is complete. Mark this attempt successful and write the
	// accepted live-count history queued during preparation. Reported history-write
	// failures are warnings and do not discard the calculated forecast. Committing
	// the two protected objects keeps their new values; Simulation::run can then
	// retain this run. Named report saving and website submission happen separately.
	sim.lastUpdated = Timestamp::now();
	inputRunCompleted = true;
	commitLiveHistory();
	reportTransaction.commit();
	outcomesTransaction.commit();
	return true;
}

namespace {

// Summarise one comparison from its per-pair tallies. Finalist frequencies
// use all paired draws. Win rates and margins within a pair use the draws
// where that count reached the pair. The shared draws let us measure margin
// changes on the same finalists without mixing in changes to exclusions.
void appendPreferencePairComparison(std::ostream& report, std::string const& district,
	char const* description, PreferenceModel::PairComparisonSummary const& summary,
	auto const& partyName)
{
	if (summary.compared == 0 && summary.failed == 0) return;
	report << "  " << district << " | " << description
		<< " | " << summary.compared << " paired draws, " << summary.failed << " test failures"
		<< ", changed pair " << summary.changedPair << ", changed winner " << summary.changedWinner << "\n";
	auto appendMargin = [&](PreferenceModel::PairComparisonSummary::Outcomes const& side) {
		if (side.draws == 0) report << "n/a";
		else {
			double const n = static_cast<double>(side.draws);
			double const mean = side.firstShareSum / n;
			double const variance = std::max(0.0, side.firstShareSquaredSum / n - mean * mean);
			report << 100.0 * (mean - 0.5) << " (SD " << 100.0 * std::sqrt(variance) << ")";
		}
	};
	std::map<int, std::array<std::uint64_t, 2>> winners;
	for (auto const& [pair, totals] : summary.pairs) {
		auto const& [reference, alternative] = totals.outcomes;
		std::string const first = partyName(pair[0]);
		report << "    " << first << "/" << partyName(pair[1]) << " | finalists "
			<< reference.draws << " -> " << alternative.draws
			<< " | " << first << " wins within pair " << reference.firstWins << "/" << reference.draws
			<< " -> " << alternative.firstWins << "/" << alternative.draws << " | mean TCP margin ";
		appendMargin(reference);
		report << " -> ";
		appendMargin(alternative);
		report << " pp | same pair in " << totals.samePairDraws << " draws";
		if (totals.samePairDraws > 0) {
			double const n = static_cast<double>(totals.samePairDraws);
			report << ", winner changed in " << totals.samePairWinnerChanges
				<< ", " << first << " wins " << totals.samePairFirstWins[0] << " -> " << totals.samePairFirstWins[1]
				<< ", mean margin change " << 100.0 * totals.samePairShareChange / n
				<< " pp, mean absolute change " << 100.0 * totals.samePairAbsoluteChange / n << " pp";
		}
		report << "\n";
		for (std::size_t side = 0; side < totals.outcomes.size(); ++side) {
			auto const& outcomes = totals.outcomes[side];
			winners[pair[0]][side] += outcomes.firstWins;
			winners[pair[1]][side] += outcomes.draws - outcomes.firstWins;
		}
	}
	for (auto const& [party, counts] : winners) {
		report << "    " << partyName(party) << " wins across all paired draws "
			<< counts[0] << " -> " << counts[1] << " of " << summary.compared << "\n";
	}
	for (auto const& [transition, counts] : summary.winnerTransitions) {
		if (transition.first == transition.second) continue;
		report << "    winner changed " << partyName(transition.first) << " -> " << partyName(transition.second)
			<< " | same finalists " << counts[0] << ", different finalists " << counts[1] << "\n";
	}
}

// These are arithmetic contributions to a TCP-share change, conditional on
// both counts reaching the same pair with the same FP. They do not allocate
// changes in win probability to individual sources: winners depend on the
// combined transfers and on which candidates survive earlier exclusions.
void appendPreferenceSourceComparison(std::ostream& report, std::string const& district,
	PreferenceModel::SourceComparisonSummary const& summary, auto const& sourceName, auto const& partyName)
{
	for (auto const& [pair, totals] : summary.pairs) {
		report << "  " << district << " | source account for " << partyName(pair[0]) << "/" << partyName(pair[1])
			<< " | matched draws " << totals.draws << ", unavailable " << totals.unavailable
			<< ", " << partyName(pair[0]) << " wins " << totals.referenceFirstWins << " -> " << totals.alternativeFirstWins << "\n";
		if (totals.draws == 0) continue;
		double const draws = static_cast<double>(totals.draws);
		double contributionSum = 0.0;
		for (auto const& [source, values] : totals.sources) {
			double const present = static_cast<double>(values.draws);
			double const contribution = (values.firstVotesSum[1] - values.firstVotesSum[0]) / draws;
			contributionSum += contribution;
			report << "    " << sourceName(source) << " | present " << values.draws << "/" << totals.draws
				<< ", mean FP " << 100.0 * values.primarySum / draws << "% | to " << partyName(pair[0]) << " ";
			for (std::size_t side = 0; side < 2; ++side) {
				double const mean = values.rateSum[side] / present;
				double const variance = std::max(0.0, values.rateSquaredSum[side] / present - mean * mean);
				if (side) report << " -> ";
				report << 100.0 * mean << "% (SD " << 100.0 * std::sqrt(variance) << " pp)";
			}
			report << " | TCP contribution " << 100.0 * contribution << " pp"
				<< " | wins if only this source changes "
				<< static_cast<std::int64_t>(totals.referenceFirstWins) + values.firstWinChangeOnlyThisSource
				<< "/" << totals.draws << "\n";
		}
		report << "    contribution sum " << 100.0 * contributionSum
			<< " pp, observed mean TCP change " << 100.0 * totals.tcpChangeSum / draws << " pp"
			<< ", largest per-draw account error " << std::scientific << 100.0 * totals.maximumAccountError
			<< std::fixed << " pp\n";
	}
}

}

// An active count supplies the forecast's seat winners, including in
// supporting runs. Summarise how often the existing count had to resolve a
// seat instead, so an incompatible input stays visible without rejecting
// the whole simulated election. These totals count districts across draws.
void SimulationRun::logActivePreferenceCounts() const
{
	std::uint64_t ranked = 0, official = 0, infeasible = 0, invalid = 0, classicPairs = 0;
	double maxClassicError = 0.0;
	std::ostringstream fallbackDetails;
	for (std::size_t seatIndex = 0; seatIndex < preferenceCountSummaries.size(); ++seatIndex) {
		auto const& seat = preferenceCountSummaries[seatIndex];
		ranked += seat.compared;
		official += seat.official;
		infeasible += seat.infeasible;
		invalid += seat.invalid;
		classicPairs += seat.classicPairs;
		maxClassicError = std::max(maxClassicError, seat.maximumClassicError);
		if (seat.conditionedOnLiveSample) {
			fallbackDetails << "  " << seatLookup.seat(static_cast<int>(seatIndex)).name
				<< " | manual preference count used in " << seat.conditionedOnLiveSample
				<< " of " << seat.compared << " ranked draws\n";
		}
		if (seat.jointThreeCandidateDraws) {
			fallbackDetails << "  " << seatLookup.seat(static_cast<int>(seatIndex)).name
				<< " | joint 3CP account in " << seat.jointThreeCandidateDraws
				<< " draws. Mean share of all redistributed ballots";
			for (auto const& [id, sum] : seat.jointThreeCandidateFlowSums) {
				auto const name = id >= 0 && id < project.parties().count()
					? project.parties().viewByIndex(id).abbreviation : std::to_string(id);
				fallbackDetails << " " << name << " " << 100.0 * sum / double(seat.jointThreeCandidateDraws) << "%";
			}
			fallbackDetails << "\n";
		}
		if (seat.jointThreeCandidateIncompatible) {
			fallbackDetails << "  " << seatLookup.seat(static_cast<int>(seatIndex)).name
				<< " | joint 3CP not used in " << seat.jointThreeCandidateIncompatible
				<< " draws with incompatible FP counts or earlier exclusions\n";
		}
		if (seat.firstIssue) {
			auto const& example = *seat.firstIssue;
			fallbackDetails << "  " << seatLookup.seat(static_cast<int>(seatIndex)).name
				<< " | incompatible TPP " << seat.infeasible << ", other issue " << seat.invalid
				<< ", first at iteration " << example.iteration << " | ";
			if (example.result.status == PreferenceModel::Status::InfeasibleClassicTpp) {
				fallbackDetails << "Labor TPP " << 100.0 * example.result.laborTpp
					<< "%, attainable " << 100.0 * example.result.classic.lower
					<< "% to " << 100.0 * example.result.classic.upper << "%";
			}
			else fallbackDetails << example.result.issue;
			fallbackDetails << "\n";
		}
	}
	std::string phase = sim.settings.name;
	if (doingBettingOddsCalibrations) phase += " betting-odds calibration";
	if (doingLiveBaselineSimulation) phase += " pre-count live baseline";
	std::ostringstream report;
	report << "Active ranking count for " << getTermCode() << " (" << preferenceModel->version()
		<< "), " << phase << " | ranked " << ranked << ", official " << official
		<< ", fallback to existing count " << infeasible + invalid
		<< " (incompatible TPP " << infeasible << ", other issue " << invalid << ")"
		<< ", classic pairs checked " << classicPairs << ", largest classic discrepancy "
		<< std::scientific << std::setprecision(3) << 100.0 * maxClassicError << " pp\n"
		<< fallbackDetails.str();
	logger << report.str();
}

void SimulationRun::logPreferenceCounts() const
{
	if (!preferenceModel) return;
	if (preferenceModel->isActive()) {
		logActivePreferenceCounts();
		return;
	}
	// One bounded report per completed run. Pair counts use only successful
	// comparisons, giving both methods the same denominator. Record official
	// results and compatibility failures separately, so an unusual seat's
	// omitted comparisons remain visible.
	std::ostringstream report;
	report << "\nPreference comparison for " << getTermCode() << " (" << preferenceModel->version()
		<< "), " << sim.settings.name;
	if (doingBettingOddsCalibrations) report << " betting-odds calibration";
	if (doingLiveBaselineSimulation) report << " pre-count live baseline";
	if (snapshotInput && snapshotInput->timestamp) report << ", snapshot " << *snapshotInput->timestamp;
	report << "\nOne observation is one district in one successful simulation iteration.\n"
		<< "Pair and winner changes compare the two counts before manual overrides. "
		<< "Same-pair TCP differences and source rate changes are in percentage points.\n";

	auto partyName = [&](int party) -> std::string {
		if (party == OthersIndex) return "OTH";
		if (party == EmergingIndIndex) return "Emerging IND";
		if (party == EmergingPartyIndex) return "Emerging party";
		if (party >= 0 && party < project.parties().count()) return project.parties().viewByIndex(party).abbreviation;
		return std::to_string(party);
	};
	auto difference = [](auto const& counts) {
		return std::max(counts.first, counts.second) - std::min(counts.first, counts.second);
	};
	std::uint64_t compared = 0, official = 0, infeasible = 0, invalid = 0, classicPairs = 0;
	double maxClassicError = 0.0;
	for (std::size_t s = 0; s < preferenceCountSummaries.size(); ++s) {
		auto const& seat = preferenceCountSummaries[s];
		compared += seat.compared;
		official += seat.official;
		infeasible += seat.infeasible;
		invalid += seat.invalid;
		classicPairs += seat.classicPairs;
		maxClassicError = std::max(maxClassicError, seat.maximumClassicError);
		report << "  " << seatLookup.seat(static_cast<int>(s)).name
			<< " | compared " << seat.compared << ", official " << seat.official
			<< ", incompatible TPP " << seat.infeasible << ", other issue " << seat.invalid
			<< ", changed pair " << seat.changedPair << ", changed winner " << seat.changedWinner
			<< " (with matching live evidence " << seat.changedWinnerWithLiveEvidence << ")"
			<< ", matching live TCP used " << seat.livePairMatches;
		if (seat.samePair > 0) {
			double const divisor = static_cast<double>(seat.samePair);
			report << std::fixed << std::setprecision(3)
				<< ", mean absolute same-pair TCP difference " << 100.0 * seat.samePairAbsoluteChange / divisor
				<< " (with live evidence " << 100.0 * seat.samePairLiveAbsoluteChange / divisor << ")";
		}
		if (seat.classicPairs > 0) {
			report << std::fixed << std::setprecision(3) << ", mean largest source shift "
				<< 100.0 * seat.sumLargestRateChange / static_cast<double>(seat.compared);
		}
		report << "\n";
		if (seat.jointThreeCandidateDraws || seat.jointThreeCandidateIncompatible) {
			// Sample eligibility does not guarantee that its candidate totals
			// fit an individual draw. Show successful uses and fallbacks.
			report << "    joint 3CP account in " << seat.jointThreeCandidateDraws
				<< " draws, incompatible in " << seat.jointThreeCandidateIncompatible << "\n";
		}
		std::vector<std::pair<PreferenceModel::Pair, std::pair<std::uint64_t, std::uint64_t>>> changed;
		for (auto const& pair : seat.pairs) {
			if (difference(pair.second) > 0) changed.push_back(pair);
		}
		std::stable_sort(changed.begin(), changed.end(),
			[&](auto const& a, auto const& b) { return difference(a.second) > difference(b.second); });
		for (std::size_t i = 0; i < std::min<std::size_t>(changed.size(), 3); ++i) {
			auto const& [pair, counts] = changed[i];
			report << "    " << partyName(pair[0]) << "/" << partyName(pair[1])
				<< " finalist frequency " << counts.first << " -> " << counts.second
				<< " of " << seat.compared << "\n";
		}
		for (auto const& [party, counts] : seat.winners) {
			if (difference(counts) > 0) {
				report << "    " << partyName(party) << " winner frequency with live evidence "
					<< counts.first << " -> " << counts.second << " of " << seat.compared << "\n";
			}
		}
	}
	report << "  Total compared " << compared << ", official " << official
		<< ", incompatible TPP " << infeasible << ", other issue " << invalid
		<< ", classic pairs checked " << classicPairs << ", largest classic discrepancy "
		<< std::scientific << std::setprecision(3) << 100.0 * maxClassicError << " pp\n";

	using Example = PreferenceModel::Summary::Example;
	using SeatExample = std::pair<std::size_t, Example const*>;
	std::vector<SeatExample> issues, adjustments;
	for (std::size_t s = 0; s < preferenceCountSummaries.size(); ++s) {
		auto const& seat = preferenceCountSummaries[s];
		if (seat.firstIssue) issues.emplace_back(s, &*seat.firstIssue);
		if (seat.largestAdjustment) adjustments.emplace_back(s, &*seat.largestAdjustment);
	}
	std::stable_sort(issues.begin(), issues.end(), [](auto const& a, auto const& b) {
		return a.second->iteration < b.second->iteration;
	});
	std::stable_sort(adjustments.begin(), adjustments.end(), [](auto const& a, auto const& b) {
		return a.second->result.classic.largestRateChange > b.second->result.classic.largestRateChange;
	});
	report << std::fixed << std::setprecision(3);
	for (std::size_t i = 0; i < std::min<std::size_t>(issues.size(), 5); ++i) {
		auto const& [seat, example] = issues[i];
		auto const& result = example->result;
		report << "  Issue in " << seatLookup.seat(static_cast<int>(seat)).name << " at iteration " << example->iteration << " | ";
		if (result.status == PreferenceModel::Status::InfeasibleClassicTpp) {
			report << "Labor TPP " << 100.0 * result.laborTpp << "%, attainable "
				<< 100.0 * result.classic.lower << "% to " << 100.0 * result.classic.upper << "%";
		}
		else report << result.issue;
		report << "\n";
	}
	for (std::size_t i = 0; i < std::min<std::size_t>(adjustments.size(), 5); ++i) {
		auto const& [seat, example] = adjustments[i];
		auto const& result = example->result;
		report << "  Source adjustment in " << seatLookup.seat(static_cast<int>(seat)).name
			<< " at iteration " << example->iteration << " | " << partyName(result.classic.changedSource)
			<< " to Labor in the classic pair " << 100.0 * result.classic.previousRate << "% -> "
			<< 100.0 * result.classic.adjustedRate << "%, Labor TPP " << 100.0 * result.laborTpp << "%\n";
	}
	bool wroteSensitivityHeader = false;
	for (std::size_t s = 0; s < preferenceCountSummaries.size(); ++s) {
		auto const& seat = preferenceCountSummaries[s];
		if (seat.standardVsRanking.compared == 0) continue;
		if (!wroteSensitivityHeader) {
			report << "\nPreference comparisons on the same draws, before live evidence and manual overrides\n"
				<< "TCP margins are percentage points above 50% for the first listed candidate. "
				<< "SD describes the spread across simulated draws, not the error in the estimated mean. "
				<< "Changes on the same pair use only draws where both counts reached it.\n"
				<< "The count without classic TPP matching uses the original source rates for exclusions "
				<< "and the accepted TPP when Labor and the Coalition are the finalists.\n";
			wroteSensitivityHeader = true;
		}
		auto const& district = seatLookup.seat(static_cast<int>(s)).name;
		appendPreferencePairComparison(report, district, "standard count -> ranking count",
			seat.standardVsRanking, partyName);
		appendPreferencePairComparison(report, district, "ranking count -> without classic TPP matching",
			seat.withoutClassicTppMatching, partyName);
		appendPreferencePairComparison(report, district, "ranking count -> reduced Labor to Greens flow",
			seat.reducedLaborToGreens, partyName);
	}
	bool wroteSourceHeader = false;
	auto sourceName = [&](int party) {
		if (party == preferenceModel->partyRoles().liberal && preferenceModel->partyRoles().national) {
			return std::string("Coalition (LIB+NAT)");
		}
		return partyName(party);
	};
	for (std::size_t s = 0; s < preferenceCountSummaries.size(); ++s) {
		auto const& sources = preferenceCountSummaries[s].sourceTransfers;
		if (sources.pairs.empty()) continue;
		if (!wroteSourceHeader) {
			report << "\nPre-election source transfers: existing -> ranking count\n"
				<< "Only matching finalist pairs and matching original FP accounts are attributed. "
				<< "FP and TCP contributions average over all matched draws for that pair; "
				<< "flow means and SD use draws with a positive vote for that source. "
				<< "Finalists' own FP is included. Coalition sources are combined because the existing count groups them.\n"
				<< "Positive contributions favour the first named finalist. Their sum explains the TCP-share change, "
				<< "not the win-probability change. The one-source win test holds other transfers and finalists fixed; "
				<< "its win changes must not be added together. Classic-TPP and LIB/NAT shortcuts have no comparable source account.\n";
			wroteSourceHeader = true;
		}
		appendPreferenceSourceComparison(report, seatLookup.seat(static_cast<int>(s)).name, sources, sourceName, partyName);
	}
	logger << report.str();
}

nlohmann::json SimulationRun::inputDiagnostic() const
{
	return {{"completed",inputRunCompleted}, {"issues",inputIssues.summary()},
		{"failure",inputRunCompleted ? "" : (inputFailure.empty() ? "The attempted update did not complete; the previous forecast is retained." : inputFailure)}};
}

void SimulationRun::commitLiveHistory()
{
	// These writes are queued by preparation but cannot run on a rejected
	// source. IO failure after a good forecast is an operator warning rather
	// than a reason to discard calculated results or advance history silently.
	for (auto& commit : pendingLiveCommits) {
		try { commit(); }
		catch (std::exception const& error) {
			inputIssues.add({"history_write_failed","history","", "Accepted-count history",
				error.what(),"Check free space and permissions before the next update.","",0,false,{}, {}});
			logger << "Live history was not saved: " << error.what() << "\n";
		}
	}
	pendingLiveCommits.clear();
}

void SimulationRun::recordWarning(
	WarningCategory category,
	int iterationIndex,
	std::string description)
{
	std::lock_guard<std::mutex> lock(warningMutex);
	auto const warningIt = warnings.find(category);
	if (warningIt == warnings.end()) {
		warnings.emplace(category, Warning{iterationIndex, std::move(description)});
		return;
	}
	// Worker completion order is nondeterministic, so retain the lowest
	// iteration index rather than whichever thread reached the mutex first.
	++warningIt->second.occurrenceCount;
	if (iterationIndex < warningIt->second.iterationIndex) {
		warningIt->second.iterationIndex = iterationIndex;
		warningIt->second.description = std::move(description);
	}
}

void SimulationRun::reportWarnings(FeedbackFunc feedback) const
{
	std::string message;
	{
		std::lock_guard<std::mutex> lock(warningMutex);
		if (warnings.empty()) return;

		for (auto const& [category, warning] : warnings) {
			if (category == WarningCategory::DiscardedIteration) continue;
			if (category ==
					WarningCategory::FrequentTerminalFpReconciliation &&
				int64_t(warning.occurrenceCount) * 100 <=
					sim.settings.numIterations) {
				continue;
			}
			if (message.empty()) {
				message =
					"Simulation \"" + sim.settings.name +
					"\" completed with the following warnings:";
			}

			std::string categoryCode;
			switch (category) {
			case WarningCategory::DistrictDistribution:
				message += "\n- [DISTRICT_DISTRIBUTION] " + warning.description;
				continue;
			case WarningCategory::MissingRankedPreferenceSettings:
				// This describes the configuration of the whole run.
				message += "\n- [RANKED_PREFERENCES_UNAVAILABLE] " + warning.description;
				continue;
			case WarningCategory::FpReconciliation:
				categoryCode = "FP_RECONCILIATION";
				break;
			case WarningCategory::FrequentTerminalFpReconciliation:
				categoryCode = "FREQUENT_TERMINAL_FP_RECONCILIATION";
				break;
			case WarningCategory::DiagnosticTest:
				categoryCode = "DIAGNOSTIC_TEST";
				break;
			case WarningCategory::StatewidePreferenceReport:
				categoryCode = "STATEWIDE_PREFERENCE_REPORT";
				break;
			default:
				categoryCode = "UNKNOWN";
				break;
			}
			message +=
				"\n- [" + categoryCode + "] " +
				std::to_string(warning.occurrenceCount) +
				(warning.occurrenceCount == 1 ?
					" occurrence; first at iteration " :
					" occurrences; first at iteration ") +
				std::to_string(warning.iterationIndex) +
				": " + warning.description;
		}
		if (message.empty()) return;
		message += "\n\nSee PALog.log for diagnostic details.";
	}

	logger << message << "\n";
	feedback(message);
}

bool SimulationRun::runIterations(
	SimulationRun& iterationRun,
	int iterationCount,
	int iterationStartIndex,
	std::string const& phase,
	FeedbackFunc feedback)
{
	if (iterationCount <= 0) {
		feedback("Could not run " + phase + ": the configured iteration count must be positive.");
		return false;
	}

	int const numThreads = std::clamp(
		project.config().getSimulationThreads(), 1, iterationCount);
	std::vector<int> batchSizes(numThreads, iterationCount / numThreads);
	for (int i = 0; i < iterationCount % numThreads; ++i) {
		++batchSizes[i];
	}

	std::atomic<int> totalRetries = 0;
	std::atomic<bool> abortRequested = false;
	std::exception_ptr failure;
	std::mutex failureMutex;

	auto captureFailure = [&](std::exception_ptr error) {
		bool expected = false;
		if (!abortRequested.compare_exchange_strong(expected, true)) return;
		std::lock_guard<std::mutex> lock(failureMutex);
		failure = error;
	};

	auto runBatch = [&](int batchSize, int batchStartIndex) {
		try {
			for (int i = 0; i < batchSize && !abortRequested.load(); ++i) {
				SimulationIteration iteration(
					project, sim, iterationRun, batchStartIndex + i);
				int const iterationRetries = iteration.runIteration();
				int const updatedRetries =
					totalRetries.fetch_add(iterationRetries) + iterationRetries;

				// Use integer arithmetic so "exceeds 1%" has an exact boundary.
				// A few in-flight workers may finish before observing the abort.
				if (int64_t(updatedRetries) * 100 > iterationCount) {
					captureFailure(std::make_exception_ptr(std::runtime_error(
						"The " + phase + " produced " +
						std::to_string(updatedRetries) + " retries across " +
						std::to_string(iterationCount) +
						" expected iterations, exceeding the 1% safety limit.")));
				}
			}
		}
		catch (...) {
			captureFailure(std::current_exception());
		}
	};

	std::vector<std::thread> threads;
	threads.reserve(numThreads);
	int iterationsStarted = iterationStartIndex;
	try {
		for (int thread = 0; thread < numThreads; ++thread) {
			threads.emplace_back(runBatch, batchSizes[thread], iterationsStarted);
			iterationsStarted += batchSizes[thread];
		}
	}
	catch (...) {
		captureFailure(std::current_exception());
	}
	for (std::thread& thread : threads) {
		if (thread.joinable()) thread.join();
	}

	// Recovered retries used to lose their reason unless a single iteration
	// exhausted every attempt. Record one representative failure after workers
	// finish, including when the phase's stricter aggregate limit stops the run.
	{
		std::lock_guard<std::mutex> lock(iterationRun.warningMutex);
		auto const discarded = iterationRun.warnings.find(
			WarningCategory::DiscardedIteration);
		if (discarded != iterationRun.warnings.end()) {
			auto const& warning = discarded->second;
			logger << "Discarded attempts in " << phase << ": " <<
				warning.occurrenceCount << "; first at iteration " <<
				warning.iterationIndex << ": " << warning.description << "\n";
		}
	}

	if (!failure) {
		int const retryCount = totalRetries.load();
		if (retryCount > 0) {
			logger << "Completed " << phase << " with " << retryCount <<
				" retried simulation iterations.\n";
		}
		return true;
	}

	std::string detail = "Unknown worker-thread error.";
	try {
		std::rethrow_exception(failure);
	}
	catch (std::exception const& e) {
		detail = e.what();
	}
	catch (...) {
	}

	logger << "Aborted " << phase << ": " << detail << "\n";
	feedback(
		"Could not complete the " + phase + ":\n" + detail +
		"\n\nThe simulation report was not completed. Check PALog.log for the first invalid values.");
	return false;
}

std::string SimulationRun::getTermCode() const
{
	return yearCode + regionCode;
}

// Compare the commission's transfers with this snapshot's own unadjusted
// estimate. A small deterministic sample of ordinary forecast draws retains
// the district's counted TCP, FP mix, geography and other preference evidence.
// Its median defines the reference, so an effect already visible there does
// not get learned a second time. These draws add no outcomes to the report.
void SimulationRun::prepareExclusionTransfers() {
	auto const& inputs=*liveElection->statewidePreferenceInputs();
	auto districts=inputs.exclusionDistricts;
	using Row=LiveStatewidePreferences::Row;
	std::map<int,std::map<Row,std::vector<double>>> samples;
	// This is precision for the starting estimates, not electoral evidence.
	// Spread the fixed-size sample across the same keyed draws on each snapshot.
	const int count=std::min(128,sim.settings.numIterations);
	for (int i=0;i<count;++i) {
		int index=int(std::int64_t(i)*sim.settings.numIterations/count);
		LiveStatewidePreferences::DistrictAccounts accounts;
		SimulationIteration iteration(project,sim,*this,index);
		iteration.runIteration(&accounts);
		for (auto const& [seat,rows]:accounts) for (auto const& [row,total]:rows) {
			if (total.donors<=0.) continue;
			double rate=total.first/total.donors;
			Row key=row;
			if (key[1]>key[2]) { std::swap(key[1],key[2]); rate=1.-rate; }
			samples[seat][key].push_back(rate);
		}
	}
	for (auto const& account:inputs.districts) {
		auto found=districts.find(account.index);
		if (found==districts.end()) continue;
		auto& district=found->second;
		std::map<int,int> recipients;
		for (auto const& c:district.candidates) if (c.target) ++recipients[c.source];
		for (auto const& [a,na]:recipients) for (auto const& [b,nb]:recipients) {
			if (a>=b || na!=1 || nb!=1) continue;
			PreferenceModel::Pair pair{a,b};
			auto rates=preferenceModel->referencePairRates(account.index,account.sources,pair,account.namedIndependentMatches);
			for (auto& [source,rate]:rates) {
				auto& distribution=samples[account.index][{source,a,b}];
				if (distribution.empty()) continue; // A pairing without a published flow uses its ranked reference.
				std::sort(distribution.begin(),distribution.end());
				size_t n=distribution.size();
				rate=std::midpoint(distribution[(n-1)/2],distribution[n/2]);
			}
			district.reference.emplace(pair,std::move(rates));
		}
	}
	auto fit=ExclusionTransfers::estimate(districts);
	if (!fit.changes.empty()) learnedExclusions=std::make_shared<ExclusionTransfers::Estimate const>(fit);
	auto const* shared = liveElection->getSharedThreeWay();
	PreferenceModel::SharedThreeWay const empty;
	auto const& pooled = shared ? *shared : empty;
	auto groups = ExclusionTransfers::recurringThreeWayTransfers(districts,pooled);
	if (groups.empty()) return;

	// Only fields with observed transfers need a second benchmark. A district
	// must identify one candidate for each of the four distinct parties.
	ExclusionTransfers::ThreeWayReferences references;
	for (auto const& [seat, district] : districts) {
		std::map<int,int> present;
		for (auto const& c : district.candidates) if (c.target) ++present[c.source];
		for (auto const& [field, observations] : groups)
			if (present[field.first]==1 && std::ranges::all_of(field.second,[&](int p){ return present[p]==1; }))
				references[seat].try_emplace(field);
	}
	for (int i=0; i<count; ++i) {
		int index=int(std::int64_t(i)*sim.settings.numIterations/count);
		LiveStatewidePreferences::DistrictAccounts accounts;
		SimulationIteration iteration(project,sim,*this,index);
		iteration.runIteration(&accounts,&references);
	}
	ExclusionTransfers::learnThreeWay(fit,groups,references,pooled);
	if (!fit.threeWay.empty()) learnedExclusions=std::make_shared<ExclusionTransfers::Estimate const>(std::move(fit));
}

bool SimulationRun::isLiveAutomatic() const
{
	return sim.isLiveAutomatic() && !doingBettingOddsCalibrations && !doingLiveBaselineSimulation;
}

bool SimulationRun::isLiveManual() const
{
	return sim.isLiveManual() && !doingBettingOddsCalibrations && !doingLiveBaselineSimulation;
}

// Before the main forecast, translate configured seat betting odds into primary-
// vote centres for the candidate-support calculations in SimulationIteration.
// Supporting simulations vary those centres to approach the odds-implied winning
// chances under the configured preference assumptions. The main forecast blends
// the fitted centres with its other candidate evidence; odds do not directly set
// the final live win probability. Current counts are excluded from calibration.
//
// Repeated live snapshots can reuse this expensive work from Simulation. The
// caller has already compared the non-live files, settings and prepared model
// using SimulationInputs. Keep this local check of the effective odds and sample
// size as well: it describes the calibration results stored below and also drops
// the pre-count baseline if those particular inputs no longer match.
// This checks reuse between runs, not manual edits during a calculation. feedback
// reports failures to the caller; false stops the main forecast from proceeding.
bool SimulationRun::runBettingOddsCalibrations(FeedbackFunc feedback)
{
	ScopedBooleanState calibrationState(doingBettingOddsCalibrations, true);

	// key is (seatIndex, partyIndex)
	std::map<std::pair<int, int>, float> impliedChances;
	for (auto const& [seatId, seat] : project.seats()) {
		int const seatIndex = project.seats().idToIndex(seatId);
		for (auto const& [partyCode, odds] : seat.bettingOdds) {
			if (!std::isfinite(odds) || odds <= 0.0f) {
				feedback(
					"Could not run betting odds calibrations: seat " +
					seat.name + " has invalid betting odds for " +
					partyCode + ".");
				return false;
			}
			int const partyIndex =
				project.parties().indexByShortCode(partyCode);
			if (partyIndex < 0) {
				std::string const message =
					"Could not run betting odds calibrations: party code " +
					partyCode + " in seat " + seat.name +
					" does not match a configured party.";
				logger << message << "\n";
				feedback(message);
				return false;
			}
			impliedChances[{seatIndex, partyIndex}] =
				calculateImpliedChance(odds);
		}
	}

	oddsCalibrationMeans.clear();
	oddsFinalMeans.clear();
	bool const calibrationInputsChanged =
		sim.cachedOddsIterations != sim.settings.numIterations ||
		sim.cachedOddsInputs != impliedChances;
	if (calibrationInputsChanged) {
		// The retained baseline is the forecast before adding current counts.
		// Rebuild it for this run instead of combining new live draws with a
		// baseline using a different calibration or simulation sample size.
		sim.liveBaselineReport.reset();
	}

	if (impliedChances.empty()) {
		sim.cachedOddsFinalMeans.clear();
		sim.cachedOddsInputs.clear();
		sim.cachedOddsIterations = sim.settings.numIterations;
		logger << "*** Skipping betting odds calibrations as there are no odds currently entered ***\n";
		return true;
	}

	bool const cachedOddsMatch =
		sim.isLive() &&
		!sim.cachedOddsFinalMeans.empty() &&
		!calibrationInputsChanged;
	if (cachedOddsMatch) {
		logger << "*** Skipping betting odds calibrations for a live forecast as there are already cached results ***\n";
		oddsFinalMeans = sim.cachedOddsFinalMeans;
		return true;
	}
	if (sim.isLive() && !sim.cachedOddsFinalMeans.empty()) {
		logger <<
			"*** Recalculating cached live betting odds because the odds or "
			"iteration count changed ***\n";
	}

	logger << "*** Doing betting odds calibrations ***\n";
	PA_LOG_VAR(impliedChances);

	std::map<std::pair<int, int>, bool> previouslyHigh;
	std::map<std::pair<int, int>, float> currentIncrement;
	float const initialValue = transformVoteShare(20.0f);
	for (auto const& impliedChance : impliedChances) {
		auto const& identifier = impliedChance.first;
		oddsCalibrationMeans[identifier] = initialValue;
		previouslyHigh[identifier] = false;
		currentIncrement[identifier] = 20.0f;
	}

	constexpr int NumRevisionRounds = 20;
	constexpr int CycleIterationsDivisor = 20;
	int const cycleIterations =
		std::max(10, sim.settings.numIterations / CycleIterationsDivisor);
	for (int revision = 0; revision < NumRevisionRounds; ++revision) {
		SimulationRun newRun(project, sim, true);
		newRun.estimatingPairingReference = estimatingPairingReference;
		newRun.softPairingShifts = softPairingShifts;
		newRun.nowcastDate = nowcastDate;
		newRun.preparationInputs = preparationInputs;
		SimulationPreparation preparations(project, sim, newRun);
		try {
			preparations.prepareForIterations();
		}
		catch (SimulationPreparation::Exception const& e) {

			feedback("Could not run betting odds calibrations due to the following issue: \n" + std::string(e.what()));
			return false;
		}
		newRun.oddsCalibrationMeans = oddsCalibrationMeans;

		// Keep calibration indices outside the main run. Reusing the same range
		// in every revision compares successive adjustments against identical
		// deterministic scenarios, reducing calibration noise.
		if (!runIterations(
			newRun, cycleIterations, sim.settings.numIterations,
			"betting-odds calibration", feedback)) {
			return false;
		}
		newRun.logPreferenceCounts();

		SimulationCompletion completion(project, sim, newRun, cycleIterations);
		completion.completeRun(feedback);

		// This directional search reduces its step when it crosses the target,
		// but does not retain the tested mean with the smallest probability
		// error. In particular, the final update below produces an untested next
		// estimate. A future refinement should validate that estimate and choose
		// the best result observed across all rounds.
		for (auto const& [identifier, impliedChance] : impliedChances) {
			auto const& seatWinPercent =
				sim.latestReport.seatPartyWinPercent[identifier.first];
			auto const winPercentIt = seatWinPercent.find(identifier.second);
			float const winPercent = winPercentIt == seatWinPercent.end() ?
				0.0f : winPercentIt->second;
			if (revision == NumRevisionRounds - 1) {
				PA_LOG_VAR(project.seats().viewByIndex(identifier.first).name);
				PA_LOG_VAR(identifier);
				PA_LOG_VAR(oddsCalibrationMeans[identifier]);
				PA_LOG_VAR(impliedChance);
				PA_LOG_VAR(winPercent);
			}
			if (winPercent * 0.01f < impliedChance) {
				if (revision && previouslyHigh[identifier]) {
					currentIncrement[identifier] *= 0.4f;
				}
				oddsCalibrationMeans[identifier] += currentIncrement[identifier];
				previouslyHigh[identifier] = false;
			}
			else {
				if (revision && !previouslyHigh[identifier]) {
					currentIncrement[identifier] *= 0.4f;
				}
				oddsCalibrationMeans[identifier] -= currentIncrement[identifier];
				previouslyHigh[identifier] = true;
			}
		}
	}

	oddsFinalMeans = oddsCalibrationMeans;
	oddsCalibrationMeans.clear();
	sim.cachedOddsFinalMeans = oddsFinalMeans;
	sim.cachedOddsInputs = impliedChances;
	sim.cachedOddsIterations = sim.settings.numIterations;

	logger << "*** Finished betting odds calibrations ***\n";
	return true;
}

// Use the present projection and odds to measure the unadjusted pairing. An
// earlier published report may have different polls or already include this
// correction. A private pre-count run avoids either dependency, including on
// replay restart. 4,096 draws give at most about 0.8 pp sampling error (one
// standard deviation) in a pairing frequency. The taper is continuous there.
bool SimulationRun::prepareSoftPairing(FeedbackFunc feedback, std::string const& term)
{
	if (term != "2022vic" && term != "2026vic") return true;
	if (sim.isLive() && sim.cachedPairingShifts) {
		softPairingShifts = *sim.cachedPairingShifts;
		return true;
	}
	try {
		auto config = preparationInputs->open(preparationInputs->path(SimulationInputs::File::PreferenceModel));
		if (!config || nlohmann::json::parse(config).at("mode") != "active") return true;
		auto const& evidenceFile = preparationInputs->path(SimulationInputs::File::SoftPairingEvidence);
		if (!preparationInputs->open(evidenceFile))
			throw std::runtime_error("Missing district preference evidence: " + evidenceFile);
		reportProgress("Estimating pre-count Labor-Greens pairing frequencies...");
		auto settings = sim.settings;
		settings.numIterations = std::min(settings.numIterations,4096);
		Simulation referenceSimulation(settings);
		SimulationRun reference(project, referenceSimulation, false, true);
		reference.estimatingPairingReference = true;
		reference.nowcastDate = nowcastDate;
		reference.preparationInputs = preparationInputs;
		// Fit odds once on this small reference. The normal calibration runs
		// afterwards with the shifts in place and its usual iteration budget.
		if (!reference.runBettingOddsCalibrations(feedback)) return false;
		SimulationPreparation prep(project,referenceSimulation,reference);
		prep.prepareForIterations();
		if (!reference.runIterations(reference,settings.numIterations,0,"pre-count pairing reference",feedback)) return false;
		SimulationCompletion completion(project,referenceSimulation,reference,settings.numIterations);
		completion.completeRun(feedback);
		fitSoftPairing(reference);
		if (sim.isLive()) sim.cachedPairingShifts = softPairingShifts;
		return true;
	}
	catch (std::exception const& error) {
		feedback("Could not prepare Victorian soft-pairing adjustment: " + std::string(error.what()));
		return false;
	}
}

// From the unadjusted district forecast, obtain the average primaries, their
// middle-half ranges, and the frequency of the Labor–Greens matchup. Combine
// these with the historical district evidence and local Liberal ticket once.
// Store district percentage-point shifts for the later calibrated simulations.
void SimulationRun::fitSoftPairing(SimulationRun const& reference)
{
	using Mp = Simulation::MajorParty;
	auto const& model = reference.preferenceModel;
	if (!model || !model->isActive()) throw std::runtime_error("Missing ranked pre-count reference");
	auto input = preparationInputs->open(preparationInputs->path(SimulationInputs::File::SoftPairingEvidence));
	auto data = nlohmann::json::parse(input);
	if (data.at("election") != reference.getTermCode() || sim.settings.prevTermCodes.empty() ||
		data.at("previous_election") != sim.settings.prevTermCodes.front())
		throw std::runtime_error("Pairing evidence belongs to a different election or comparison year");
	auto fraction = [](nlohmann::json const& value) {
		double const n = value.get<double>();
		if (!(n > 0. && n < 1.)) throw std::runtime_error("Expected a preference rate between zero and one");
		return n;
	};
	double const slope = data.at("greens_strength_slope").get<double>();
	double const intercept = SoftPairing::logOdds(fraction(data.at("greens_rate"))) -
		slope*data.at("greens_reference_log_odds").get<double>();
	double const ordinaryOther = fraction(data.at("other_rate")), on = fraction(data.at("one_nation_rate"));
	auto const& report = reference.sim.latestReport;
	softPairingShifts.assign(report.seatName.size(), {});
	int const green = reference.grnPartyIndex;
	auto const& roles = model->partyRoles();
	for (int s=0; s<int(report.seatName.size()); ++s) {
		auto const& seat = reference.seatLookup.seat(s);
		auto const& pairs = report.seatTcpScenarioPercent.at(s);
		auto const pair = pairs.find({Mp::One,green});
		if (pair == pairs.end() || !SoftPairing::weight(pair->second)) continue;
		auto const& shares = report.seatPartyMeanFpShare.at(s);
		if (!shares.contains(Mp::One) || !shares.contains(Mp::Two) || !shares.contains(green) ||
			(reference.natPartyIndex >= 0 && shares.contains(reference.natPartyIndex))) continue;
		auto const& districts = data.at("districts");
		if (!districts.contains(seat.name)) continue; // nominations can include a second Coalition candidate
		auto const& row = districts.at(seat.name);
		double const offset = row.at("history_log_odds").get<double>();
		auto adjusted = [&](double rate) { return SoftPairing::probability(SoftPairing::logOdds(rate)+offset); };
		double const groupRate = fraction(row.at("grouped_rate"));
		double const laborTpp = 50.+report.seatPartyOneMarginAverage.at(s);
		double otherToLabor = 0.;
		for (auto [id, share] : shares) {
			if (id==Mp::One || id==Mp::Two || id==green) continue;
			double rate = groupRate;
			if (roles.oneNation && id==*roles.oneNation) rate = adjusted(on);
			else if (id==reference.indPartyIndex && row.at("named_independent").get<bool>())
				rate = adjusted(.01*MajorPartyFpMath::tacticalFlow(share,laborTpp,
					seat.tppMargin-.5*seat.previousSwing,100.*ordinaryOther));
			otherToLabor += share*rate;
		}
		auto spread = [&](int party) {
			// The saved 25th and 75th percentiles span 1.349 standard deviations
			// for a bell-shaped distribution. Use the same 0.5 pp floor as the trial.
			auto const& band = report.seatFpProbabilityBand.at(s).at(party);
			return std::max(.5,(band.at(8)-band.at(6))/1.349);
		};
		auto& shift = softPairingShifts[s];
		shift = SoftPairing::fit({shares.at(Mp::One),shares.at(Mp::Two),shares.at(green),laborTpp,
			spread(Mp::One),spread(Mp::Two),spread(green),otherToLabor,intercept+offset,slope,
			model->referenceLiberalToLaborOverGreens(s)},pair->second);
		logger << "Soft pairing " << seat.name << ": reference ALP-GRN " << 100.*pair->second
			<< "%, starting shifts (pp) ALP " << shift.labor << ", LIB " << -shift.labor-shift.greens
			<< ", GRN " << shift.greens << ", ALP TPP " << shift.tpp << "\n";
	}
}

bool SimulationRun::runLiveBaselineSimulation(FeedbackFunc feedback) {
	ScopedBooleanState baselineState(doingLiveBaselineSimulation, true);

	logger << "*** Doing live baseline simulation ***\n";

	SimulationRun newRun(project, sim, false, true);
	newRun.softPairingShifts = softPairingShifts;
	newRun.nowcastDate = nowcastDate;
	newRun.preparationInputs = preparationInputs;
	SimulationPreparation preparations(project, sim, newRun);
	newRun.oddsFinalMeans = oddsFinalMeans;
	newRun.oddsCalibrationMeans = oddsCalibrationMeans;
	try {
		preparations.prepareForIterations();
	}
	catch (SimulationPreparation::Exception const& e) {

		feedback("Could not run live baseline simulation due to the following issue: \n" + std::string(e.what()));
		return false;
	}

	int const cycleIterations = std::max(10, sim.settings.numIterations);

	// Keep baseline indices outside the main run. Overlap with the temporary
	// calibration range is harmless because those results are discarded.
	if (!runIterations(
		newRun, cycleIterations, sim.settings.numIterations,
		"live baseline simulation", feedback)) {
		return false;
	}
	newRun.logPreferenceCounts();

	SimulationCompletion completion(project, sim, newRun, cycleIterations);
	completion.completeRun(feedback);
	sim.liveBaselineReport = sim.latestReport;

	logger << "*** Finished live baseline simulation ***\n";
	return true;
}

