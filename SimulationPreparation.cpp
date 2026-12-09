// Prepare the electoral evidence and model estimates shared by all iterations
// of a simulation run. prepareForIterations outlines the route from configured
// project information and previously generated analysis files to the inputs used
// by SimulationIteration; the helpers below load and check each part. Automatic
// live forecasts also use LivePreparation to obtain and interpret reported votes.

#include "SimulationPreparation.h"
#include "CoalitionPreference.h"
#include "GreensFpPrior.h"
#include "MinorPartyFpMath.h"
#include "LiveAggregation.h"
#include "LivePartyMapping.h"
#include "CoalitionCandidacy.h"
#include "SeatVolatility.h"

#include "LivePreparationBridge.h"
#include "PollingProject.h"
#include "Simulation.h"
#include "SimulationRun.h"
#include "SpecialPartyCodes.h"
#include "json.h"

#include <cctype>
#include <cmath>
#include <limits>
#include <set>

using Mp = Simulation::MajorParty;

namespace {
	float parseFiniteFloat(
		std::string const& value,
		std::string const& fileName,
		std::string const& description)
	{
		try {
			std::size_t processed = 0;
			float const parsed = std::stof(value, &processed);
			bool const trailingText = std::any_of(
				std::next(value.begin(), processed), value.end(),
				[](unsigned char character) {
					return !std::isspace(character);
				});
			if (!std::isfinite(parsed)) {
				throw SimulationPreparation::Exception(
					fileName + " contains a non-finite " + description + ".");
			}
			if (trailingText) {
				throw SimulationPreparation::Exception(
					fileName + " contains trailing text in " +
					description + ".");
			}
			return parsed;
		}
		catch (SimulationPreparation::Exception const&) {
			throw;
		}
		catch (std::exception const& error) {
			throw SimulationPreparation::Exception(
				"Could not parse " + description + " in " + fileName +
				": " + error.what());
		}
	}

	int parseInt(
		std::string const& value,
		std::string const& fileName,
		std::string const& description)
	{
		try {
			std::size_t processed = 0;
			int const parsed = std::stoi(value, &processed);
			bool const trailingText = std::any_of(
				std::next(value.begin(), processed), value.end(),
				[](unsigned char character) {
					return !std::isspace(character);
				});
			if (trailingText) {
				throw SimulationPreparation::Exception(
					fileName + " contains trailing text in " +
					description + ".");
			}
			return parsed;
		}
		catch (SimulationPreparation::Exception const&) {
			throw;
		}
		catch (std::exception const& error) {
			throw SimulationPreparation::Exception(
				"Could not parse " + description + " in " + fileName +
				": " + error.what());
		}
	}

	void requireColumns(
		std::vector<std::string> const& values,
		std::size_t required,
		std::string const& fileName,
		std::string const& description)
	{
		if (values.size() < required) {
			throw SimulationPreparation::Exception(
				fileName + " has " + description + " with " +
				std::to_string(values.size()) + " columns; expected at least " +
				std::to_string(required) + ".");
		}
	}

	std::vector<float> loadRequiredFloatLines(
		SimulationInputs const& inputs,
		std::string const& fileName,
		std::size_t required)
	{
		auto file = inputs.open(fileName);
		if (!file) {
			throw SimulationPreparation::Exception(
				"Could not find file " + fileName + "!");
		}

		std::vector<float> values;
		values.reserve(required);
		std::string line;
		while (values.size() < required && std::getline(file, line)) {
			values.push_back(parseFiniteFloat(
				line, fileName,
				"value " + std::to_string(values.size() + 1)));
		}
		if (values.size() != required) {
			throw SimulationPreparation::Exception(
				fileName + " contains " + std::to_string(values.size()) +
				" values; expected " + std::to_string(required) + ".");
		}
		return values;
	}

	int seatPartyIndex(
		PollingProject const& project,
		Seat const& seat,
		std::string const& partyCode,
		std::string const& inputName)
	{
		if (partyCode == OthersCode) return OthersIndex;

		int const partyIndex =
			project.parties().indexByShortCode(partyCode);
		if (partyIndex == PartyCollection::InvalidIndex) {
			throw SimulationPreparation::Exception(
				"Seat " + seat.name + " has an unknown party code (" +
				partyCode + ") in " + inputName + ".");
		}
		return partyIndex;
	}

	void loadSeatStatisticsFile(
		SimulationInputs const& inputs,
		std::string const& fileName,
		SimulationRun::SeatStatistics& statistics)
	{
		auto file = inputs.open(fileName);
		if (!file) {
			throw SimulationPreparation::Exception(
				"Could not find file " + fileName + "!");
		}

		try {
			std::string line;
			if (!std::getline(file, line)) {
				throw SimulationPreparation::Exception(
					"Seat-statistics file " + fileName + " is empty.");
			}

			auto scaleStrings = splitString(line, ",");
			if (scaleStrings.size() < 2) {
				throw SimulationPreparation::Exception(
					"Seat-statistics file " + fileName +
					" must contain at least two scale points.");
			}

			std::vector<float> scale;
			scale.reserve(scaleStrings.size());
			for (auto const& value : scaleStrings) {
				scale.push_back(parseFiniteFloat(
					value, fileName, "scale value"));
			}

			float const scaleStep = scale[1] - scale[0];
			if (!(scaleStep > 0.0f) || !std::isfinite(scaleStep)) {
				throw SimulationPreparation::Exception(
					"Seat-statistics file " + fileName +
					" must use a positive scale step.");
			}
			for (std::size_t index = 2; index < scale.size(); ++index) {
				float const expected = scale[0] + scaleStep * float(index);
				float const tolerance =
					0.0001f * std::max(1.0f, std::abs(expected));
				if (std::abs(scale[index] - expected) > tolerance) {
					throw SimulationPreparation::Exception(
						"Seat-statistics file " + fileName +
						" must use evenly spaced scale points.");
				}
			}

			statistics = SimulationRun::SeatStatistics();
			statistics.scaleLow = scale.front();
			statistics.scaleStep = scaleStep;
			statistics.scaleHigh = scale.back();

			int const trendTypeCount =
				int(SimulationRun::SeatStatistics::TrendType::Num);
			for (int trendType = 0; trendType < trendTypeCount; ++trendType) {
				if (!std::getline(file, line)) {
					throw SimulationPreparation::Exception(
						"Seat-statistics file " + fileName +
						" does not contain all required statistic rows.");
				}
				auto values = splitString(line, ",");
				if (values.size() != scale.size()) {
					throw SimulationPreparation::Exception(
						"Seat-statistics file " + fileName +
						" has a statistic row with " +
						std::to_string(values.size()) +
						" values; expected " +
						std::to_string(scale.size()) + ".");
				}
				for (auto const& value : values) {
					float const statistic =
						parseFiniteFloat(value, fileName, "statistic");
					auto const type =
						SimulationRun::SeatStatistics::TrendType(trendType);
					if ((type ==
						SimulationRun::SeatStatistics::TrendType::LowerRmse ||
						type ==
						SimulationRun::SeatStatistics::TrendType::UpperRmse) &&
						statistic < 0.0f) {
						throw SimulationPreparation::Exception(
							"Seat-statistics file " + fileName +
							" contains a negative RMSE.");
					}
					statistics.trend[trendType].push_back(statistic);
				}
			}
		}
		catch (SimulationPreparation::Exception const&) {
			throw;
		}
		catch (std::exception const& error) {
			throw SimulationPreparation::Exception(
				"Could not parse seat-statistics file " + fileName +
				": " + error.what());
		}
	}

	void loadSeatModifierFile(
		SimulationInputs const& inputs,
		PollingProject const& project,
		std::string const& regionCode,
		std::string const& fileName,
		std::vector<float>& modifiers)
	{
		modifiers.assign(
			project.seats().count(),
			std::numeric_limits<float>::quiet_NaN());
		std::vector<int> matchPriority(project.seats().count(), 0);
		auto file = inputs.open(fileName);
		if (!file) {
			throw SimulationPreparation::Exception(
				"Could not find file " + fileName + "!");
		}

		std::string line;
		while (std::getline(file, line)) {
			if (line.empty()) continue;
			auto const values = splitString(line, ",");
			requireColumns(values, 3, fileName, "seat-modifier row");
			if (values[1] != regionCode) continue;

			float const modifier =
				parseFiniteFloat(values[2], fileName, "seat modifier");
			if (modifier <= 0.0f) {
				throw SimulationPreparation::Exception(
					fileName + " has a non-positive modifier for " +
					values[0] + ".");
			}
			for (int seatIndex = 0;
				seatIndex < project.seats().count(); ++seatIndex) {
				auto const& seat = project.seats().viewByIndex(seatIndex);
				int priority = 0;
				if (values[0] == seat.name) {
					priority = 2;
				}
				else if (
					(!seat.previousName.empty() &&
						values[0] == seat.previousName) ||
					(!seat.useFpResults.empty() &&
						values[0] == seat.useFpResults)) {
					priority = 1;
				}
				if (priority >= matchPriority[seatIndex] && priority > 0) {
					modifiers[seatIndex] = modifier;
					matchPriority[seatIndex] = priority;
				}
			}
		}

		for (int seatIndex = 0;
			seatIndex < project.seats().count(); ++seatIndex) {
			if (!std::isfinite(modifiers[seatIndex])) {
				throw SimulationPreparation::Exception(
					fileName + " has no modifier for seat " +
					project.seats().viewByIndex(seatIndex).name + ".");
			}
		}
	}
}

SimulationPreparation::SimulationPreparation(PollingProject& project, Simulation& sim, SimulationRun& run)
	: project(project), sim(sim), run(run)
{
}

std::string const& SimulationPreparation::inputFile(SimulationInputs::File file) const
{
	return run.preparationInputs->path(file);
}

// Prepare the shared inputs for one simulation run before any iterations begin.
// SimulationRun divides those iterations into batches calculated concurrently;
// all batches use the inputs prepared here. Preparation is repeated for each
// supporting run, such as the forecast made before adding live counts.
//
// The loaded historical results and model estimates are shared across all
// iterations of this run. They describe both expected patterns and how much
// results may vary; each iteration uses them when drawing its own possible
// election. Most estimates come from earlier Python analysis, rather than being
// fitted during preparation.
// The main outputs here are inputs and empty result totals in run, plus the fresh
// report in sim that iteration and completion will fill.
void SimulationPreparation::prepareForIterations()
{
	// SimulationRun captures these files before deciding whether calibration and
	// the pre-count baseline can be reused. Every supporting run receives the
	// same immutable record, so file loading cannot disagree with that check.
	if (!run.preparationInputs) {
		throw Exception("Simulation inputs must be captured before preparation.");
	}
	// Start a new report for this run: the summary of vote shares, seat counts
	// and outcome probabilities across its simulated elections. For the main
	// forecast, this supplies the results that can later be exported to
	// Australian Election Forecasts.
	// SimulationRun::run protects the previously retained report if preparation
	// or the subsequent forecast fails.
	resetLatestReport();

	// Identify the election year and jurisdiction from the selected projection,
	// and connect named parties to their entries in the project's party list.
	// Check that the configured seats, regions and model settings can be used
	// together before loading the corresponding historical evidence.
	storeTermCode();
	determineSpecificPartyIndices();
	validateIterationInputs();
	prepareSeatLookups();

	// Clear seat, regional and overall totals so earlier calculations cannot
	// contribute to this run's probabilities or average vote shares. Reserve
	// storage for the current project's seats, regions and parties.
	resetRegionSpecificOutput();
	resetSeatSpecificOutput();
	resetOtherOutput();

	// Historical TPP relationships supply common effects such as incumbency.
	// These estimates come from analysis/scripts/pipeline/election_analysis.py
	// and its helpers, which write the tables under analysis/Seat Statistics.
	loadTppSwingFactors();

	// Maintained tables in analysis/Data supply previous preference estimates,
	// overall party vote shares and geographic seat types. The project's party
	// settings supply preference assumptions for final pairs other than the
	// usual Labor-Coalition contest. Also record the proportion of seats classed
	// as provincial or rural, used later when distributing minor-party support.
	loadPreviousPreferenceFlows();
	loadNcPreferenceFlows();
	loadPreviousElectionBaselineVotes();
	loadSeatTypes();
	calculateRegionalProportion();

	// The same historical election analysis supplies patterns for Greens,
	// independents and other minor parties: how support varies across seats,
	// how new competitive independents arise, and how Greens and independent
	// results move together. These estimates inform the range of possible local
	// results; they do not fix those results to their historical values.
	loadGreensSeatStatistics();
	loadIndSeatStatistics();
	loadIndEmergence();
	loadPopulistSeatStatistics();
	loadPopulistSeatModifiers();
	loadOneNationDistrictFp();
	loadCentristSeatStatistics();
	loadCentristSeatModifiers();
	loadOthSeatStatistics();
	loadGreensIndependentCorrelation();

	// Election-specific files from analysis/scripts/pipeline/seat_volatility.py
	// describe each seat's response to regional TPP movement and its additional
	// local uncertainty (see docs/seat-volatility.md). Historical vote counts and
	// shares come separately from analysis/elections/results_*.csv, exported by
	// analysis/lib/elections/election_store.py. Match them to the configured seats
	// and check that the required previous-election comparisons are available.
	loadIndividualSeatParameters();
	loadPastSeatResults();
	validatePastSeatResults();
	prepareMissingGreensFpMedians();

	// Combine historical estimates with configured local circumstances, such as
	// a retiring MP, to prepare each seat's expected TPP adjustment. Compare its
	// previous swing with the average seat swing in its region, and record each
	// region's average local adjustment for the later regional calculations.
	determineEffectiveSeatTppModifiers();
	determinePreviousSwingDeviations();
	accumulateRegionStaticInfo();

	// Load the seat-specific evidence already held in the project: betting odds,
	// assessments of minor-party competitiveness, and polls. Combine fixed FP
	// poll targets/weights here; iterations apply them to their own generated
	// shares alongside the broader model. None is a certain election outcome.
	loadSeatBettingOdds();
	loadSeatMinorViability();
	loadSeatPolls();
	loadSeatTppPolls();

	// Files under analysis/Nationals, produced by the historical election analysis,
	// supply expected Nationals shares of the Coalition vote and their uncertainty.
	// Check that the configured Coalition candidates, seat overrides and historical
	// shares provide a usable basis for splitting Coalition support between parties.
	loadNationalsParameters();
	loadNationalsSeatExpectations();
	validateCoalitionSeatSettings();

	// This older turnout-preparation call currently has no active calculation.
	determinePreviousVoteEnrolmentRatios();

	// Prepare regional seat-count summaries using the membership established
	// above. Record the configured starting seat leads as a reference for the
	// report's gains and losses; simulated wins will be counted separately.
	resizeRegionSeatCountOutputs();
	countInitialRegionSeatLeads();

	// Regional estimates let different areas move differently within the same
	// overall election swing. Historical federal relationships and polling
	// weights come from election_analysis.py; election-specific polling estimates
	// come from analysis/scripts/pipeline/region_model.py. Both use files under
	// analysis/Regional. Where these optional files are absent, the iteration
	// uses its default regional behaviour without the missing polling adjustment.
	loadRegionBaseBehaviours();
	loadRegionPollBehaviours();
	loadRegionMixBehaviours();
	loadOverallRegionMixParameters();
	loadRegionSwingDeviations();

	// Retain the total of the configured regional populations in the run, although
	// the current iteration calculations do not read this total.
	calculateTotalPopulation();

	// Use confirmed new prominent independents and time until the election to
	// adjust the chance of further competitive independents. Then translate the
	// project's candidate lists into the party information used by iterations:
	// which minor parties are prominent locally, which local campaigns use an
	// independent-like preference assumption, and which parties are running.
	calculateIndEmergenceModifier();
	prepareProminentMinors();
	prepareIndependentLikePreferences();
	prepareRunningParties();
	prepareGroupedFpDistricts();
	bool const hasRankingSettings = preparePreferenceModel();

	// A live forecast incorporates votes reported so far. The automatic route
	// obtains historical and current results, prepares turnout information, and
	// creates run.liveElection for iterations to use when estimating uncounted
	// votes. It also updates the project's records of the count so far. Supporting
	// betting-odds and baseline runs omit this step, even for a live simulation.
	// The older general-live initialisation below is disabled; SimulationRun also
	// rejects the incomplete manual-live mode before preparation can reach it.
	if (run.isLive()) initializeGeneralLiveData();
	if (run.isLiveManual()) loadLiveManualResults();
	if (run.isLiveAutomatic()) {
		try {
			LivePreparationBridge::prepareAutomatic(project, sim, run);
		}
		catch (LivePreparationBridge::Exception const& e) {
			// Pass input problems back through the same preparation-error route as
			// ordinary forecast inputs, so the failed run is reported and stopped.
			throw Exception(e.what());
		}
	}

	// This older live-summary call is also disabled; automatic live information
	// is prepared through LivePreparation above.
	calculateLiveAggregates();
	prepareAggregationInputs();

	// Live input recovery has now finished populating the Results panel.
	// Retain a configuration warning there as well as in run feedback, so
	// unattended operators can inspect it after the forecast finishes.
	if (!hasRankingSettings && !run.doingBettingOddsCalibrations && !run.doingLiveBaselineSimulation) {
		auto const& path = inputFile(SimulationInputs::File::PreferenceModel);
		std::string const warning = "Ranked preferences are unavailable for " + run.getTermCode() +
			". Using the legacy preference count. Missing settings file: " + path;
		run.recordWarning(SimulationRun::WarningCategory::MissingRankedPreferenceSettings,0,warning);
		if (run.isLiveAutomatic()) run.inputIssues.add({"ranked_preferences_unavailable",path,"",
			"Ranked preference count",warning,"Supply the election's ranking settings to enable this feature.","",0,false,{},{}});
	}

	// Start counts of government outcomes, seat totals and overall vote shares
	// at zero. Iterations will accumulate these and completion will turn them
	// into the forecast's probabilities and distributions of possible results.
	resetResultCounts();
}

void SimulationPreparation::prepareSeatLookups()
{
	// Seat import and validation precede this step. Iterations share this
	// calculation context without editing its seats or regions; a later run
	// rebuilds the lookup rather than retaining references to an earlier context.
	run.seatLookup.prepare(project.seats(), project.regions().count(),
		[&](Region::Id id) { return project.regions().idToIndex(id); });
}

void SimulationPreparation::prepareAggregationInputs()
{
	// Historical seat sizes and published count coverage are fixed for this
	// run. Cache their reporting-only inputs after live preparation has produced
	// the count-progress account. Supporting/ordinary runs retain historical
	// weighting. Neither the estimated final size of a seat nor its candidate
	// allocation is cached: both can vary between live scenarios.
	run.aggregationHistoricalWeights.clear();
	run.aggregationHistoricalWeights.reserve(run.pastSeatResults.size());
	for (auto const& seat : run.pastSeatResults)
		run.aggregationHistoricalWeights.push_back(double(seat.turnoutCount));
	std::optional<LiveData::CountProgress> progress;
	if (run.isLiveAutomatic() && !run.doingBettingOddsCalibrations
		&& !run.doingLiveBaselineSimulation && run.liveElection)
		progress = run.liveElection->getCountProgress();
	run.aggregationTurnoutFraction = LiveAggregation::turnoutFraction(progress);
}

void SimulationPreparation::resetLatestReport()
{
	sim.latestReport = Simulation::Report();
}

void SimulationPreparation::resetRegionSpecificOutput()
{
	run.regionLocalModifierAverage.assign(project.regions().count(), 0.0f);
	regionSeatCount.assign(project.regions().count(), 0);
	run.regionPartyWins.assign(project.regions().count(), {});
	run.regionPartyFpDistribution.assign(project.regions().count(), {});
	run.regionTppDistribution.assign(project.regions().count(), {});
	for (int i = 0; i < project.regions().count(); ++i) {
		for (int j = 0; j < project.parties().count(); ++j) {
			run.regionPartyFpDistribution[i][j] = {};
		}
		run.regionTppDistribution[i] = {};
	}
}

void SimulationPreparation::resetSeatSpecificOutput()
{
	std::size_t const seatCount = project.seats().count();
	run.seatPartyOneMarginSum.assign(seatCount, 0.0);
	run.partyOneWinPercent.assign(seatCount, 0.0);
	run.partyTwoWinPercent.assign(seatCount, 0.0);
	run.othersWinPercent.assign(seatCount, 0.0);
	if (run.natPartyIndex >= 0) {
		run.coalitionWinPercent.assign(seatCount, 0.0);
	}
	else {
		run.coalitionWinPercent.clear();
	}

	run.seatFirstPartyPreferenceFlow.assign(seatCount, 0.0f);
	run.seatPreferenceFlowVariation.assign(seatCount, 0.0f);
	run.seatTcpTally.assign(seatCount, { 0, 0 });
	run.seatIndividualBoothGrowth.assign(seatCount, 0.0f);
	run.seatPartyWins.assign(seatCount, {});
	run.cumulativeSeatPartyFpShare.assign(seatCount, {});
	if (run.doingLiveBaselineSimulation) run.liveBaselineFpMoments.assign(seatCount, {});
	if (run.doingLiveBaselineSimulation) run.liveBaselineTppMoments = {};
	run.seatPartyFpDistribution.assign(seatCount, {});
	run.seatPartyFpZeros.assign(seatCount, {});
	run.seatTcpDistribution.assign(seatCount, {});
	run.seatTppDistribution.assign(seatCount, {});
	if (run.natPartyIndex >= 0) {
		run.seatCoalitionWins.assign(seatCount, {});
	}
	else {
		run.seatCoalitionWins.clear();
	}

	run.seatRegionSwingSums.assign(seatCount, 0.0);
	run.seatElasticitySwingSums.assign(seatCount, 0.0);
	run.seatLocalEffectsSums.assign(seatCount, 0.0);
	run.seatPreviousSwingEffectSums.assign(seatCount, 0.0);
	run.seatFederalSwingEffectSums.assign(seatCount, 0.0);
	run.seatByElectionEffectSums.assign(seatCount, 0.0);
	run.seatThirdPartyExhaustEffectSums.assign(seatCount, 0.0);
	run.seatPollEffectSums.assign(seatCount, 0.0);
	run.seatMrpPollEffectSums.assign(seatCount, 0.0);
	run.seatLocalEffects.assign(seatCount, {});
}

void SimulationPreparation::resetOtherOutput()
{
	std::fill(run.electionTppDistribution.begin(), run.electionTppDistribution.end(), 0);
}

void SimulationPreparation::storeTermCode()
{
	if (project.projections().idToIndex(sim.settings.baseProjection) ==
		ProjectionCollection::InvalidIndex) {
		throw Exception("The simulation does not have a valid base projection.");
	}

	std::string const termCode = project.projections().view(
		sim.settings.baseProjection).getBaseModel(project.models()).getTermCode();
	bool const validYear = termCode.size() >= 4 &&
		std::all_of(termCode.begin(), std::next(termCode.begin(), 4),
			[](unsigned char character) { return std::isdigit(character); });
	if (!validYear || termCode.size() == 4) {
		throw Exception(
			"Election term code \"" + termCode +
			"\" must contain a four-digit year followed by a region code.");
	}
	run.yearCode = termCode.substr(0, 4);
	run.regionCode = termCode.substr(4);
}

void SimulationPreparation::validateIterationInputs() const
{
	auto requireFiniteRange = [](
		float value, float minimum, float maximum,
		std::string const& description, bool allowEndpoints = true) {
		bool const inRange = allowEndpoints ?
			value >= minimum && value <= maximum :
			value > minimum && value < maximum;
		if (!std::isfinite(value) || !inRange) {
			throw Exception(
				description + " must be " +
				(allowEndpoints ? "between " : "strictly between ") +
				std::to_string(minimum) + " and " +
				std::to_string(maximum) + ".");
		}
	};

	if (project.parties().count() < PartyCollection::NumMajorParties) {
		throw Exception("The simulation requires two major parties.");
	}
	if (project.regions().count() == 0) {
		throw Exception("The simulation requires at least one region.");
	}
	if (project.seats().count() == 0) {
		throw Exception("The simulation requires at least one seat.");
	}
	if (sim.settings.numIterations <= 0) {
		throw Exception("The simulation iteration count must be positive.");
	}

	requireFiniteRange(
		sim.settings.prevElection2pp, 0.0f, 100.0f,
		"Previous-election TPP", false);
	if (sim.settings.forceTpp) {
		requireFiniteRange(
			*sim.settings.forceTpp, 0.0f, 100.0f,
			"Forced TPP", false);
	}

	auto const& projection =
		project.projections().view(sim.settings.baseProjection);
	if (sim.settings.fedElectionDate.isValid() &&
		!projection.getSettings().endDate.isValid()) {
		throw Exception(
			"A federal election date was configured, but the base "
			"projection has no valid end date.");
	}

	for (int partyIndex = 0;
		partyIndex < project.parties().count(); ++partyIndex) {
		auto const& party = project.parties().viewByIndex(partyIndex);
		std::string const label = party.name.empty() ?
			"Party index " + std::to_string(partyIndex) :
			"Party " + party.name;

		requireFiniteRange(
			party.p1PreferenceFlow, 0.0f, 100.0f,
			label + " preference flow");
		requireFiniteRange(
			party.exhaustRate, 0.0f, 100.0f,
			label + " exhaust rate");
		if (!std::isfinite(party.seatTarget) ||
			party.seatTarget < 0.0f) {
			throw Exception(label + " has an invalid seat target.");
		}
		if (party.ideology < 0 || party.ideology > 4) {
			throw Exception(
				label + " ideology must be between 0 and 4.");
		}
		if (party.consistency < 0 || party.consistency > 2) {
			throw Exception(
				label + " preference consistency must be between 0 and 2.");
		}
		if (!party.homeRegion.empty() &&
			!project.regions().findbyName(party.homeRegion).second) {
			throw Exception(
				label + " refers to an unknown home region: " +
				party.homeRegion + ".");
		}
	}

	for (int regionIndex = 0;
		regionIndex < project.regions().count(); ++regionIndex) {
		auto const& region = project.regions().viewByIndex(regionIndex);
		std::string const label = region.name.empty() ?
			"Region index " + std::to_string(regionIndex) :
			"Region " + region.name;
		if (region.population <= 0) {
			throw Exception(label + " must have a positive population.");
		}
		requireFiniteRange(
			region.lastElection2pp, 0.0f, 100.0f,
			label + " previous-election TPP", false);
		if (!std::isfinite(region.homeRegionMod) ||
			region.homeRegionMod < 0.0f) {
			throw Exception(label + " has an invalid home-region modifier.");
		}
	}

	for (int seatIndex = 0;
		seatIndex < project.seats().count(); ++seatIndex) {
		auto const& seat = project.seats().viewByIndex(seatIndex);
		std::string const label = seat.name.empty() ?
			"Seat index " + std::to_string(seatIndex) :
			"Seat " + seat.name;
		if (project.regions().idToIndex(seat.region) ==
			RegionCollection::InvalidIndex) {
			throw Exception(label + " refers to a region that does not exist.");
		}
		if (project.parties().idToIndex(seat.incumbent) ==
			PartyCollection::InvalidIndex ||
			project.parties().idToIndex(seat.challenger) ==
			PartyCollection::InvalidIndex) {
			throw Exception(
				label + " must have valid incumbent and challenger parties.");
		}
		if (seat.incumbent == seat.challenger) {
			throw Exception(
				label + " has the same incumbent and challenger party.");
		}
		requireFiniteRange(
			seat.tppMargin, -50.0f, 50.0f,
			label + " TPP margin", false);
		for (auto const& [description, value] :
			std::initializer_list<std::pair<std::string, float>>{
				{ "miscellaneous TPP modifier", seat.miscTppModifier },
				{ "previous TPP swing", seat.previousSwing },
				{ "transposed federal swing", seat.transposedTppSwing },
				{ "by-election swing", seat.byElectionSwing } }) {
			if (!std::isfinite(value)) {
				throw Exception(
					label + " has a non-finite " + description + ".");
			}
		}
	}
}

void SimulationPreparation::validatePastSeatResults() const
{
	std::string const indAbbreviation =
		project.parties().viewByIndex(run.indPartyIndex).abbreviation;
	float const materialIndependentVote =
		detransformVoteShare(run.indEmergence.fpThreshold);
	for (int seatIndex = 0;
		seatIndex < int(run.pastSeatResults.size()); ++seatIndex) {
		auto const& results = run.pastSeatResults[seatIndex];
		auto const& seat = project.seats().viewByIndex(seatIndex);
		std::string const label =
			"Previous results for " + seat.name;
		if (results.turnoutCount < 0) {
			throw Exception(label + " have a negative turnout.");
		}
		for (auto const& [partyIndex, voteCount] : results.fpVoteCount) {
			if (voteCount < 0) {
				throw Exception(label + " contain a negative FP vote count.");
			}
		}
		for (auto const& [partyIndex, voteCount] : results.tcpVoteCount) {
			if (!std::isfinite(voteCount) || voteCount < 0.0f) {
				throw Exception(label + " contain an invalid TCP vote count.");
			}
		}
		for (auto const* voteShares :
			{ &results.fpVotePercent, &results.tcpVotePercent }) {
			for (auto const& [partyIndex, voteShare] : *voteShares) {
				if (!std::isfinite(voteShare) ||
					voteShare < 0.0f || voteShare > 100.0f) {
					throw Exception(
						label + " contain a vote share outside 0-100.");
				}
			}
		}
		if (seat.previousIndRunning) {
			if (project.parties().idToIndex(seat.incumbent) ==
				run.indPartyIndex) {
				throw Exception(
					"Seat " + seat.name +
					" marks an unsuccessful independent as recontesting, "
					"but its incumbent is IND.");
			}
			auto const previousInd =
				results.fpVotePercent.find(run.indPartyIndex);
			if (previousInd == results.fpVotePercent.end() ||
				previousInd->second < materialIndependentVote) {
				throw Exception(
					"Seat " + seat.name +
					" marks an unsuccessful independent as recontesting, "
					"but has no material previous IND primary vote.");
			}
			auto const previousIndTcp =
				results.tcpVotePercent.find(run.indPartyIndex);
			if (previousIndTcp != results.tcpVotePercent.end() &&
				previousIndTcp->second > 50.0f) {
				throw Exception(
					"Seat " + seat.name +
					" marks an unsuccessful independent as recontesting, "
					"but the previous IND candidate won the seat.");
			}
			int const currentIndependentCandidates = std::count_if(
				seat.candidateNames.begin(), seat.candidateNames.end(),
				[&](auto const& candidate) {
					return candidate.second == indAbbreviation;
				});
			if (currentIndependentCandidates != 1) {
				throw Exception(
					"Seat " + seat.name +
					" marks an unsuccessful independent as recontesting, "
					"but must name exactly one current IND candidate.");
			}
		}
	}
	if (run.totalPreviousTurnout <= 0) {
		throw Exception(
			"Previous results contain no first-preference turnout.");
	}
}

void SimulationPreparation::determineEffectiveSeatTppModifiers()
{
	run.seatPartyOneTppModifier.assign(
		project.seats().count(), 0.0f);
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		Seat const& seat = project.seats().viewByIndex(seatIndex);
		int const incumbentIndex =
			project.parties().idToIndex(seat.incumbent);
		bool const majorParty =
			incumbentIndex >= Mp::First && incumbentIndex <= Mp::Last;
		if (!majorParty) continue;
		typedef SimulationRun::SeatType ST;
		auto type = run.seatTypes[seatIndex];
		bool isRegional = type == ST::Provincial || type == ST::Rural;
		float const direction =
			incumbentIndex == Mp::One ? 1.0f : -1.0f;
		if (isRegional) {
			if (seat.sophomoreCandidate) {
				float effectSize = run.tppSwingFactors.sophomoreCandidateRegional * direction;
				run.seatPartyOneTppModifier[seatIndex] += effectSize;
				run.seatLocalEffects[seatIndex].push_back({ "Candidate sophomore effect", effectSize });
			}
			if (seat.sophomoreParty) {
				float effectSize = run.tppSwingFactors.sophomorePartyRegional * direction;
				run.seatPartyOneTppModifier[seatIndex] += effectSize;
				run.seatLocalEffects[seatIndex].push_back({ "Party sophomore effect", effectSize });
			}
			if (seat.retirement) {
				float effectSize = run.tppSwingFactors.retirementRegional * direction;
				run.seatPartyOneTppModifier[seatIndex] += effectSize;
				run.seatLocalEffects[seatIndex].push_back({ "Retirement effect", effectSize });
			}
		}
		else {
			if (seat.sophomoreCandidate) {
				float effectSize = run.tppSwingFactors.sophomoreCandidateUrban * direction;
				run.seatPartyOneTppModifier[seatIndex] += effectSize;
				run.seatLocalEffects[seatIndex].push_back({ "Candidate sophomore effect", effectSize });
			}
			if (seat.sophomoreParty) {
				float effectSize = run.tppSwingFactors.sophomorePartyUrban * direction;
				run.seatPartyOneTppModifier[seatIndex] += effectSize;
				run.seatLocalEffects[seatIndex].push_back({ "Party sophomore effect", effectSize });
			}
			if (seat.retirement) {
				float effectSize = run.tppSwingFactors.retirementUrban * direction;
				run.seatPartyOneTppModifier[seatIndex] += effectSize;
				run.seatLocalEffects[seatIndex].push_back({ "Retirement effect", effectSize });
			}
		}
		constexpr float DisendorsementMod = 3.2f;
		constexpr float PreviousDisendorsementMod = DisendorsementMod * -1.0f;
		if (seat.disendorsement) {
			float effectSize = DisendorsementMod * direction;
			run.seatPartyOneTppModifier[seatIndex] += DisendorsementMod * direction;
			run.seatLocalEffects[seatIndex].push_back({ "Disendorsement", effectSize });
		}
		if (seat.previousDisendorsement) {
			float effectSize = PreviousDisendorsementMod * direction;
			run.seatPartyOneTppModifier[seatIndex] += PreviousDisendorsementMod * direction;
			run.seatLocalEffects[seatIndex].push_back({ "Recovery from previous disendorsement", effectSize });
		}
		run.seatPartyOneTppModifier[seatIndex] += seat.miscTppModifier;
		if (seat.miscTppModifier != 0.0f) {
			run.seatLocalEffects[seatIndex].push_back({
				"Extraordinary circumstances (treat with extra caution)",
				seat.miscTppModifier });
		}
	}
}

void SimulationPreparation::determinePreviousSwingDeviations()
{
	// Not storing region ids here or relating them to any other process using indices,
	// so using ids rather than indices is fine
	// Also, this should ideally be population-weighted, but since
	// comparisons are being made within states and within-state population
	// differences are fairly small it's a lot easier for implementation to assume all seats
	// are the same size and it won't have a noticeable effect on the outcome
	std::map<int, std::vector<float>> swingsByRegion;
	for (auto const& [id, seat] : project.seats()) {
		swingsByRegion[seat.region].push_back(seat.previousSwing);
	}
	std::map<int, float> averages;
	for (auto const& [id, swings] : swingsByRegion) {
		float sum = std::accumulate(swings.begin(), swings.end(), 0.0f);
		float average = sum / float(swings.size());
		averages[id] = average;
	}
	run.seatPreviousTppSwing.assign(project.seats().count(), 0.0f);
	for (auto const& [id, seat] : project.seats()) {
		int index = project.seats().idToIndex(id);
		run.seatPreviousTppSwing[index] = seat.previousSwing - averages[seat.region];
	}
}

void SimulationPreparation::accumulateRegionStaticInfo()
{
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		Seat const& seat = project.seats().viewByIndex(seatIndex);
		int const regionIndex = project.regions().idToIndex(seat.region);
		if (regionIndex == RegionCollection::InvalidIndex) {
			throw Exception(
				"Seat " + seat.name +
				" refers to a region that does not exist.");
		}
		run.regionLocalModifierAverage[regionIndex] +=
			run.seatPartyOneTppModifier[seatIndex];
		++regionSeatCount[regionIndex];
	}
	for (int regionIndex = 0; regionIndex < project.regions().count(); ++regionIndex) {
		if (regionSeatCount[regionIndex] > 0) {
			run.regionLocalModifierAverage[regionIndex] /=
				float(regionSeatCount[regionIndex]);
		}
	}
}

void SimulationPreparation::loadSeatBettingOdds()
{
	run.seatBettingOdds.assign(project.seats().count(), {});
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		auto const& seat = project.seats().viewByIndex(seatIndex);
		for (auto const& [partyCode, odds] : seat.bettingOdds) {
			if (!std::isfinite(odds) || odds <= 0.0f) {
				throw Exception(
					"Seat " + seat.name +
					" has invalid betting odds for " + partyCode + ".");
			}
			int const partyIndex = seatPartyIndex(
				project, seat, partyCode, "betting odds");
			run.seatBettingOdds[seatIndex][partyIndex] = odds;
		}
	}
}

// Prepare the local FP evidence used by the seat generators. The seat settings
// supply reported percentages and credibility ratings, indexed by configured
// party codes (including aliases). Only named non-major parties and the existing
// IND treatment use this calculation: major-party primaries are allocated later
// from TPP/preferences, and Nationals use the separate Coalition split.
void SimulationPreparation::loadSeatPolls()
{
	run.seatFpPolls.assign(project.seats().count(), {});
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		auto const& seat = project.seats().viewByIndex(seatIndex);
		for (auto const& [partyCode, polls] : seat.polls) {
			int const partyIndex = seatPartyIndex(
				project, seat, partyCode, "seat polls");
			for (auto const& [voteShare, credibility] : polls) {
				if (!std::isfinite(voteShare) ||
					voteShare < 0.0f || voteShare > 100.0f) {
					throw Exception(
						"Seat " + seat.name +
						" has an invalid poll result for " +
						partyCode + ".");
				}
			}
			if (partyIndex < Mp::Others || partyIndex == run.natPartyIndex) {
				continue;
			}
			auto const treatment = partyIndex == run.indPartyIndex ?
				SeatFpPolls::ReadingTreatment::Independent :
				SeatFpPolls::ReadingTreatment::Reported;
			run.seatFpPolls[seatIndex][partyIndex] =
				SeatFpPolls::prepare(polls, treatment);
		}
	}
}

void SimulationPreparation::loadSeatTppPolls()
{
	run.seatTppPolls.assign(project.seats().count(), 0.0f);
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		auto const& seat = project.seats().viewByIndex(seatIndex);
		auto const& polls = seat.tppPolls;
		if (!polls.empty()) {
			float sum = 0.0f;
			for (auto const& [date, voteShare] : polls) {
				if (!std::isfinite(voteShare) ||
					voteShare <= 0.0f || voteShare >= 100.0f) {
					throw Exception(
						"Seat " + seat.name +
						" has a TPP poll outside the range 0-100.");
				}
				sum += voteShare;
			}
			run.seatTppPolls[seatIndex] = sum / float(polls.size());
		}
	}
	run.seatTppMrpPolls.assign(project.seats().count(), 0.0f);
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		auto const& seat = project.seats().viewByIndex(seatIndex);
		auto const& polls = seat.tppMrpPolls;
		if (!polls.empty()) {
			float sum = 0.0f;
			for (auto const& [date, voteShare] : polls) {
				if (!std::isfinite(voteShare) ||
					voteShare <= 0.0f || voteShare >= 100.0f) {
					throw Exception(
						"Seat " + seat.name +
						" has an MRP TPP estimate outside the range 0-100.");
				}
				sum += voteShare;
			}
			run.seatTppMrpPolls[seatIndex] = sum / float(polls.size());
		}
	}
}

void SimulationPreparation::loadSeatMinorViability()
{
	run.seatMinorViability.assign(project.seats().count(), {});
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		auto const& seat = project.seats().viewByIndex(seatIndex);
		for (auto const& [partyCode, minorViability] : seat.minorViability) {
			if (!std::isfinite(minorViability)) {
				throw Exception(
					"Seat " + seat.name +
					" has non-finite minor-party viability for " +
					partyCode + ".");
			}
			int const partyIndex = seatPartyIndex(
				project, seat, partyCode, "minor-party viability");
			run.seatMinorViability[seatIndex][partyIndex] = minorViability;
		}
	}
}

void SimulationPreparation::determinePreviousVoteEnrolmentRatios()
{
	// if (!run.isLiveAutomatic()) return;

	// // Calculating ordinary and declaration vote totals as a proportion of total enrolment
	// // Will be used to estimate turnout in seats without a previous result to extrapolate from
	// int ordinaryVoteNumerator = 0;
	// int declarationVoteNumerator = 0;
	// int voteDenominator = 0;
	// //for (auto&[key, seat] : project.seats()) {
	// //	if (seat.previousResults) {
	// //		ordinaryVoteNumerator += seat.previousResults->ordinaryVotes();
	// //		declarationVoteNumerator += seat.previousResults->declarationVotes();
	// //		voteDenominator += seat.previousResults->enrolment;
	// //	}
	// //}
	// if (!voteDenominator) return;
	// run.previousOrdinaryVoteEnrolmentRatio = float(ordinaryVoteNumerator) / float(voteDenominator);
	// run.previousDeclarationVoteEnrolmentRatio = float(declarationVoteNumerator) / float(voteDenominator);
}

void SimulationPreparation::resizeRegionSeatCountOutputs()
{
	sim.latestReport.regionPartyIncumbents.assign(
		project.regions().count(), {});
	if (run.natPartyIndex >= 0) {
		sim.latestReport.regionCoalitionIncumbents.assign(
			project.regions().count(), 0);
	}
	for (int regionIndex = 0; regionIndex < project.regions().count(); ++regionIndex) {
		sim.latestReport.regionPartyIncumbents[regionIndex].assign(
			project.parties().count(), 0);
		for (int partyIndex = 0; partyIndex < project.parties().count(); ++partyIndex) {
			run.regionPartyWins[regionIndex][partyIndex] = std::vector<int>(regionSeatCount[regionIndex] + 1);
		}
	}
}

void SimulationPreparation::countInitialRegionSeatLeads()
{
	for (auto&[key, seat] : project.seats()) {
		int const regionIndex = project.regions().idToIndex(seat.region);
		int const leadingPartyIndex =
			project.parties().idToIndex(seat.getLeadingParty());
		if (regionIndex == RegionCollection::InvalidIndex ||
			leadingPartyIndex == PartyCollection::InvalidIndex) {
			throw Exception(
				"Seat " + seat.name +
					" has an invalid region or leading party.");
		}
		if (run.natPartyIndex >= 0 &&
			(leadingPartyIndex == Mp::Two ||
				leadingPartyIndex == run.natPartyIndex)) {
			++sim.latestReport.regionCoalitionIncumbents[regionIndex];
		}
		++sim.latestReport.regionPartyIncumbents[regionIndex][leadingPartyIndex];
	}
}

void SimulationPreparation::calculateTotalPopulation()
{
	// Total population is needed for adjusting regional swings after
	// random variation is applied via simulation
	run.totalPopulation = 0.0;
	for (auto const& [key, region] : project.regions()) {
		run.totalPopulation += float(region.population);
	}
}

void SimulationPreparation::loadLiveManualResults()
{
	for (auto outcome = project.outcomes().rbegin(); outcome != project.outcomes().rend(); ++outcome) {
		run.liveSeatTppSwing[project.seats().idToIndex(outcome->seat)] = outcome->partyOneSwing;
		run.liveSeatTcpCounted[project.seats().idToIndex(outcome->seat)] = outcome->getPercentCountedEstimate();
	}
}

void SimulationPreparation::calculateLiveAggregates()
{
	// run.liveOverallTppSwing = 0.0f;
	// run.liveOverallTcpPercentCounted = 0.0f;
	// run.liveOverallTppBasis = 0.0f;
	// run.classicSeatCount = 0.0f;
	// run.sampleRepresentativeness = 0.0f;
	// run.total2cpVotes = 0;
	// run.totalEnrolment = 0;
	// if (run.isLive()) {
	// 	logger << "preparing live aggregates\n";
	// 	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
	// 		updateLiveAggregateForSeat(seatIndex);
	// 	}
	// 	finaliseLiveAggregates();
	// 	logger << "finished preparing live aggregates\n";
	// }

	// if (run.isLiveAutomatic()) {
	// 	sim.latestReport.total2cpPercentCounted = (float(run.totalEnrolment) ? float(run.total2cpVotes) / float(run.totalEnrolment) : 0.0f) * 100.0f;
	// }
	// else if (run.isLiveManual()) {
	// 	sim.latestReport.total2cpPercentCounted = run.liveOverallTcpPercentCounted;
	// }
	// else {
	// 	sim.latestReport.total2cpPercentCounted = 0.0f;
	// }
}

void SimulationPreparation::updateLiveAggregateForSeat([[maybe_unused]] int seatIndex)
{
	// Seat const& seat = project.seats().viewByIndex(seatIndex);
	// if (!seat.isClassic2pp()) return;
	// ++run.classicSeatCount;
	// int regionIndex = project.regions().idToIndex(seat.region);
	// float tcpPercentCounted = run.liveSeatTcpBasis[seatIndex];
	// float tppBasis = run.liveSeatTppBasis[seatIndex];
	// if (!std::isnan(run.liveSeatTppSwing[seatIndex])) {
	// 	float weight = 100.0f - 100.0f / (1.0f + tppBasis * tppBasis * 0.02f);
	// 	float weightedSwing = run.liveSeatTppSwing[seatIndex] * weight;
	// 	run.liveOverallTppSwing += weightedSwing;
	// 	run.liveOverallTppBasis += weight;
	// 	run.liveRegionSwing[regionIndex] += weightedSwing;
	// 	run.liveRegionTppBasis[regionIndex] += weight;
	// }
	// float fpPercentCounted = run.liveSeatFpCounted[seatIndex];
	// for (auto [party, vote] : run.liveSeatFpPercent[seatIndex]) {
	// 	if (!std::isnan(run.liveSeatFpTransformedSwing[seatIndex][party])) {
	// 		float weightedSwing = run.liveSeatFpTransformedSwing[seatIndex][party] * fpPercentCounted;
	// 		run.liveOverallFpSwing[party] += weightedSwing;
	// 		run.liveOverallFpSwingWeight[party] += fpPercentCounted;
	// 	}
	// 	else if (!run.pastSeatResults[seatIndex].fpVoteCount.contains(party) ||
	// 		run.pastSeatResults[seatIndex].fpVoteCount[party] == 0)
	// 	{
	// 		float weightedPercent = run.liveSeatFpPercent[seatIndex][party] * fpPercentCounted;
	// 		run.liveOverallFpNew[party] += weightedPercent;
	// 		run.liveOverallFpNewWeight[party] += fpPercentCounted;
	// 	}
	// }
	// run.liveOverallTcpPercentCounted += tcpPercentCounted;
	// run.liveOverallFpPercentCounted += fpPercentCounted;
	// run.liveRegionTcpPercentCounted[regionIndex] += tcpPercentCounted;
	// ++run.liveRegionClassicSeatCount[regionIndex];
	// run.sampleRepresentativeness += std::min(2.0f, tcpPercentCounted) * 0.5f;
	// //run.total2cpVotes += seat.latestResults->total2cpVotes();
	// //run.totalEnrolment += seat.latestResults->enrolment;
}

void SimulationPreparation::finaliseLiveAggregates()
{
	// if (run.liveOverallTcpPercentCounted) {
	// 	run.liveOverallTppSwing /= run.liveOverallTppBasis;
	// 	run.liveOverallTppBasis /= project.seats().count();
	// 	run.liveOverallTcpPercentCounted /= project.seats().count();
	// 	run.liveOverallFpPercentCounted /= project.seats().count();
	// 	run.sampleRepresentativeness /= run.classicSeatCount;
	// 	run.sampleRepresentativeness = std::sqrt(run.sampleRepresentativeness);
	// 	for (int regionIndex = 0; regionIndex < project.regions().count(); ++regionIndex) {
	// 		run.liveRegionSwing[regionIndex] /= run.liveRegionTppBasis[regionIndex];
	// 		run.liveRegionTppBasis[regionIndex] /= regionSeatCount[regionIndex];
	// 		run.liveRegionTcpPercentCounted[regionIndex] /= regionSeatCount[regionIndex];
	// 	}
	// 	PA_LOG_VAR(run.liveOverallTppSwing);
	// 	PA_LOG_VAR(run.liveOverallTcpPercentCounted);
	// 	PA_LOG_VAR(run.sampleRepresentativeness);
	// }
	// for (auto& [partyIndex, vote] : run.liveOverallFpSwing) {
	// 	vote /= run.liveOverallFpSwingWeight[partyIndex];
	// }
	// for (auto& [partyIndex, vote] : run.liveOverallFpNew) {
	// 	vote /= run.liveOverallFpNewWeight[partyIndex];
	// }
	// PA_LOG_VAR(run.liveOverallFpSwing);
	// PA_LOG_VAR(run.liveOverallFpNew);
}

void SimulationPreparation::resetResultCounts()
{
	run.partyMajority.clear();
	run.partyMinority.clear();
	run.partyMostSeats.clear();
	run.tiedParliament = 0;
	sim.latestReport.partySeatWinFrequency.clear();
	if (run.natPartyIndex >= 0) {
		sim.latestReport.coalitionSeatWinFrequency.assign(
			project.seats().count() + 1, 0);
	}
	sim.latestReport.othersSeatWinFrequency.assign(
		project.seats().count() + 1, 0);
	sim.latestReport.partyPrimaryFrequency.clear();
	sim.latestReport.tppFrequency.clear();
	if (run.natPartyIndex >= 0) sim.latestReport.coalitionFpFrequency.clear();
	sim.latestReport.partyOneSwing = 0.0;
}

void SimulationPreparation::determineSpecificPartyIndices()
{
	run.indPartyIndex = project.parties().indexByShortCode("IND");
	if (run.indPartyIndex == PartyCollection::InvalidIndex) {
		throw Exception(
			"Could not find a party with IND as a short code. "
			"The simulation requires an Independent party.");
	}
	run.grnPartyIndex = project.parties().indexByShortCode("GRN");
	if (run.grnPartyIndex == PartyCollection::InvalidIndex) {
		run.grnPartyIndex = InvalidPartyIndex;
	}
	run.natPartyIndex = project.parties().separateNationalsIndex();
	if (run.natPartyIndex == PartyCollection::InvalidIndex) {
		run.natPartyIndex = InvalidPartyIndex;
	}
	// Only a full-preference count gives every formal ballot a destination
	// in both hypothetical finals. Optional-preference contests retain their
	// existing continuing-vote calculation.
	auto const& model = project.projections().view(sim.settings.baseProjection).getBaseModel(project.models());
	run.preferencesMayExhaust = !model.allPreferencesContinue();
	run.projectBothCoalitionMatchups = run.natPartyIndex >= 0 && !run.preferencesMayExhaust;
	run.useSeparateCoalitionPreferenceAccounting = run.projectBothCoalitionMatchups &&
		(run.getTermCode() == "2022vic" || run.getTermCode() == "2026vic");
}

void SimulationPreparation::loadPreviousPreferenceFlows() {
	run.previousPreferenceFlow.clear();
	run.previousExhaustRate.clear();
	std::string const fileName = inputFile(SimulationInputs::File::Preferences);
	std::vector<std::vector<std::string>> lines;
	try {
		auto file = run.preparationInputs->open(fileName);
		lines = extractElectionDataFromStream(file, fileName, run.getTermCode());
	}
	catch (std::exception const& error) {
		throw Exception(error.what());
	}
	for (auto const& line : lines) {
		requireColumns(line, 4, fileName, "preference-estimate row");
		std::string party = splitString(line[2], " ")[0];
		int const partyIndex = party == OthersCode ?
			OthersIndex : project.parties().indexByShortCode(party);
		// Estimates for named parties not configured in this project are not
		// part of its simulation. They must not overwrite generic Others.
		if (partyIndex == PartyCollection::InvalidIndex &&
			party != OthersCode) {
			continue;
		}
		float const thisPreferenceFlow = parseFiniteFloat(
			line[3], fileName, "preference flow");
		if (thisPreferenceFlow <= 0.0f ||
			thisPreferenceFlow >= 100.0f) {
			throw Exception(
				fileName + " must have a preference flow strictly between "
				"0 and 100 for " + party + ".");
		}
		run.previousPreferenceFlow[partyIndex] = thisPreferenceFlow;
		if (line.size() >= 5 && !line[4].empty() &&
			line[4][0] != '#') {
			float const thisExhaustRate = parseFiniteFloat(
				line[4], fileName, "exhaust rate");
			if (thisExhaustRate < 0.0f ||
				thisExhaustRate >= 100.0f) {
				throw Exception(
					fileName + " must have an exhaust rate from 0 up to, "
					"but not including, 100 for " + party + ".");
			}
			run.previousExhaustRate[partyIndex] = thisExhaustRate * 0.01f;
		}
		else {
			run.previousExhaustRate[partyIndex] = 0.0f;
		}
	}

	if (!run.previousPreferenceFlow.contains(OthersIndex)) {
		throw Exception(
			fileName + " has no generic Others estimate for " +
			run.getTermCode() + ".");
	}
	run.previousPreferenceFlow[EmergingPartyIndex] = run.previousPreferenceFlow[OthersIndex];
	run.previousExhaustRate[EmergingPartyIndex] = run.previousExhaustRate[OthersIndex];
	run.previousPreferenceFlow[Mp::One] = 100.0f;
	run.previousPreferenceFlow[Mp::Two] = 0.0f;
	run.previousExhaustRate[Mp::One] = 0.0f;
	run.previousExhaustRate[Mp::Two] = 0.0f;
	run.previousPreferenceFlow[CoalitionPartnerIndex] = float(100.0 * MajorPartyFpMath::HistoricalPartnerToLabor);
	run.previousExhaustRate[CoalitionPartnerIndex] = 0.25f;

	// Ensure any other named parties without a specified preference flow
	// have the same as Others
	for (int partyIndex = 0; partyIndex < project.parties().count(); ++partyIndex) {
		if (!run.previousPreferenceFlow.contains(partyIndex)) {
			run.previousPreferenceFlow[partyIndex] = run.previousPreferenceFlow[OthersIndex];
			run.previousExhaustRate[partyIndex] = run.previousExhaustRate[OthersIndex];
		}
	}
	// This needs to be done last so the preceding step can fill out the IND
	// preference flows if they weren't already specified.
	run.previousPreferenceFlow[EmergingIndIndex] = run.previousPreferenceFlow[run.indPartyIndex];
	run.previousExhaustRate[EmergingIndIndex] = run.previousExhaustRate[run.indPartyIndex];
}

void SimulationPreparation::loadNcPreferenceFlows()
{
	run.ncPreferenceFlow.clear();
	for (auto const& [partyId, party] : project.parties()) {
		int const partyIndex = project.parties().idToIndex(partyId);
		for (auto const& prefFlow : party.ncPreferenceFlow) {
			int const firstParty =
				project.parties().indexByShortCode(prefFlow.first.first);
			int const secondParty =
				project.parties().indexByShortCode(prefFlow.first.second);
			if (firstParty == PartyCollection::InvalidIndex ||
				secondParty == PartyCollection::InvalidIndex) {
				throw Exception(
					"Party " + party.name +
					" has a non-classic preference flow referencing an "
					"unknown party.");
			}
			if (!std::isfinite(prefFlow.second) ||
				prefFlow.second <= 0.0f ||
				prefFlow.second >= 100.0f) {
				throw Exception(
					"Party " + party.name +
					" must have non-classic preference flows strictly "
					"between 0 and 100.");
			}
			run.ncPreferenceFlow[partyIndex][{firstParty, secondParty}] = prefFlow.second;
			run.ncPreferenceFlow[partyIndex][{secondParty, firstParty}] = 100.0f - prefFlow.second;
			if (prefFlow.first.first == "IND") {
				run.ncPreferenceFlow[partyIndex][{EmergingIndIndex, secondParty}] = prefFlow.second;
				run.ncPreferenceFlow[partyIndex][{secondParty, EmergingIndIndex}] = 100.0f - prefFlow.second;
			}
			else if (prefFlow.first.second == "IND") {
				run.ncPreferenceFlow[partyIndex][{firstParty, EmergingIndIndex}] = prefFlow.second;
				run.ncPreferenceFlow[partyIndex][{EmergingIndIndex, firstParty}] = 100.0f - prefFlow.second;
			}
		}
	}
	int oneNation = project.parties().indexByShortCode("ONP");
	if (oneNation < 0) oneNation = project.parties().indexByShortCode("ON");
	PreferenceModel::applyLiberalProxyForNationals(run.ncPreferenceFlow, Mp::Two,
		run.natPartyIndex, Mp::One, oneNation);
}

const std::map<std::string, std::string> simplifiedStringToPartyCode = {
	{"Labor", "ALP"},
	{"Liberal", "LIB"},
	{"National", "NAT"},
	{"Greens", "GRN"},
	{"One Nation", "ONP"},
	{"United Australia", "UAP"},
	{"Independent", "IND"},
	{"Katter's Australian", "KAP"},
	{"Centre Alliance", "CA"},
	{"Democrats", "DEM"},
	{"SFF", "SFF"}
};

void SimulationPreparation::loadPastSeatResults()
{
	if (sim.settings.prevTermCodes.empty()) {
		throw Exception("No previous term codes given!");
	}
	run.pastSeatResults.assign(
		project.seats().count(), SimulationRun::PastSeatResult());
	run.totalPreviousTurnout = 0;
	std::string const fileName = inputFile(SimulationInputs::File::PastSeatResults);
	auto file = run.preparationInputs->open(fileName);
	if (!file) throw Exception("Could not find file " + fileName + "!");
	bool fpMode = false;
	int currentSeat = -1;
	bool indSeen = false;
	std::string historicalSeat;
	std::vector<std::string> historicalSeats(run.pastSeatResults.size());
	std::map<std::string, SimulationRun::PastSeatResult> unmatchedResults;
	std::string currentUnmatched;
	std::string line;
	while (std::getline(file, line)) {
		if (line.empty()) continue;
		auto values = splitString(line, ",");
		if (values[0] == "fp") {
			fpMode = true;
		}
		else if (values[0] == "tcp") {
			fpMode = false;
		}
		else if (values[0] == "Seat") {
			requireColumns(values, 2, fileName, "seat row");
			indSeen = false;
			historicalSeat = values[1];
			try {
				currentSeat = project.seats().idToIndex(project.seats().accessByName(values[1], true).first);
				historicalSeats[currentSeat] = historicalSeat;
			}
			catch (SeatDoesntExistException) {
				// Seat might have been abolished, so no need to give an error, log it in case it's wrong
				if (!run.doingBettingOddsCalibrations) logger << "Could not find a match for seat " + values[1] + ". This is ok if the seat was abolished.\n";
				currentSeat = -1;
				unmatchedResults.insert({ values[1] , SimulationRun::PastSeatResult() });
				currentUnmatched = values[1];
			}
		}
		else if (values.size() >= 4) {
			// Candidate names are not quoted and can contain commas. The four
			// result fields are stable at the end of each row, so parse from
			// there rather than assuming the candidate occupies one column.
			std::size_t const partyColumn = values.size() - 4;
			std::string const partyStr = values[partyColumn];
			int const voteCount = parseInt(
				values[partyColumn + 1], fileName, "vote count");
			float const votePercent = parseFiniteFloat(
				values[partyColumn + 2], fileName, "vote percentage");
			if (voteCount < 0.0f ||
				votePercent < 0.0f || votePercent > 100.0f) {
				throw Exception(
					fileName + " contains a negative count or vote "
					"percentage outside 0-100.");
			}
			std::string shortCodeUsed;
			if (simplifiedStringToPartyCode.count(partyStr)) {
				shortCodeUsed = simplifiedStringToPartyCode.at(partyStr);
			}
			// Ordinarily a previous primary or preference count belongs to the
			// party recorded at that election. For the 2013 Kennedy forecast,
			// Bob Katter's 2010 Independent votes instead describe the sitting
			// candidate who is now running for Katter's Australian Party.
			// Carry that support into KAP in both the primary and TCP baselines.
			if (run.getTermCode() == "2013fed" && sim.settings.prevTermCodes[0] == "2010fed"
				&& historicalSeat == "Kennedy" && values[0] == "Bob Katter"
				&& shortCodeUsed == "IND" && project.parties().indexByShortCode("KAP") != PartyCollection::InvalidIndex) {
				shortCodeUsed = "KAP";
			}
			// Historical parties not represented in the current project are
			// deliberately combined into Others.
			int partyIndex =
				project.parties().indexByShortCode(shortCodeUsed);
			if (fpMode) {
				if (currentSeat < 0 && currentUnmatched.empty()) {
					throw Exception(fileName + " contains a result before its first seat.");
				}
				auto& result = currentSeat < 0 ? unmatchedResults.at(currentUnmatched) : run.pastSeatResults[currentSeat];
				// Count original nominees before merging their votes. A historical
				// ballot with no grouped candidates is different from missing history.
				bool const grouped = partyIndex == OthersIndex || partyIndex == run.indPartyIndex;
				result.groupedCandidateCount = result.groupedCandidateCount.value_or(0) + int(grouped);
				if (shortCodeUsed == "IND") {
					if (indSeen) {
						partyIndex = OthersIndex;
					}
					else {
						indSeen = true;
					}
				}
				result.fpVoteCount[partyIndex] += voteCount;
				result.fpVotePercent[partyIndex] += votePercent;
			}
			else {
				if (currentSeat < 0) {
					if (currentUnmatched.empty()) {
						throw Exception(
							fileName + " contains a result before its first seat.");
					}
					unmatchedResults.at(currentUnmatched).tcpVoteCount[partyIndex] += voteCount;
					unmatchedResults.at(currentUnmatched).tcpVotePercent[partyIndex] += votePercent;
				}
				else {
					run.pastSeatResults[currentSeat].tcpVoteCount[partyIndex] += voteCount;
					run.pastSeatResults[currentSeat].tcpVotePercent[partyIndex] += votePercent;
				}
			}
		}
	}
	for (auto& [key, seat] : project.seats()) {
		if (seat.useFpResults.size()) {
			int thisSeatIndex = project.seats().idToIndex(key);
			try {
				int otherSeatIndex = project.seats().idToIndex(project.seats().accessByName(seat.useFpResults).first);
				run.pastSeatResults[thisSeatIndex] = run.pastSeatResults[otherSeatIndex];
				historicalSeats[thisSeatIndex] = historicalSeats[otherSeatIndex];
			}
			catch (SeatDoesntExistException) {
				if (unmatchedResults.contains(seat.useFpResults)) {
					run.pastSeatResults[thisSeatIndex] = unmatchedResults.at(seat.useFpResults);
					historicalSeats[thisSeatIndex] = seat.useFpResults;
				}
				else {
					logger << "WARNING: Could not match FP results for seat " +
						project.seats().viewByIndex(thisSeatIndex).name +
						" - no seat found matching name " + seat.useFpResults + "\n";
				}
			}
		}
	}
	auto requireParty = [&](std::string const& code) {
		int const partyIndex = project.parties().indexByShortCode(code);
		if (partyIndex == PartyCollection::InvalidIndex) {
			throw Exception(
				"The " + run.getTermCode() +
				" historical-results override requires party " + code + ".");
		}
		return partyIndex;
	};
	auto eraseHistoricalParty = [](
		SimulationRun::PastSeatResult& results,
		int partyIndex) {
		results.fpVoteCount.erase(partyIndex);
		results.fpVotePercent.erase(partyIndex);
	};

	// These overrides represent known candidate continuity or by-election
	// evidence that cannot be expressed by the generic party mapping above.
	if (run.getTermCode() == "2023nsw") {
		int const sffPartyIndex = requireParty("SFF");
		int const onPartyIndex = requireParty("ON");
		// Due to the circumstances of these candidates leaving SFF and becoming independents,
		// a special adjustment needs to be made (there is no appropriate historical precedent.)
		// The SFF vote is treated as if it were independent.
		for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
			if (project.seats().viewByIndex(seatIndex).name == "Barwon") {
				auto& results = run.pastSeatResults[seatIndex];
				eraseHistoricalParty(results, sffPartyIndex);
				results.fpVoteCount[run.indPartyIndex] = 15218;
				results.fpVotePercent[run.indPartyIndex] = 32.96f;
				results.fpVoteCount[OthersIndex] = 5873;
				results.fpVotePercent[OthersIndex] = 12.72f;
				results.tcpVotePercent[run.indPartyIndex] = 56.6f;
			}
			else if (project.seats().viewByIndex(seatIndex).name == "Murray") {
				auto& results = run.pastSeatResults[seatIndex];
				eraseHistoricalParty(results, sffPartyIndex);
				eraseHistoricalParty(results, onPartyIndex);
				results.fpVoteCount[run.indPartyIndex] = 18305;
				results.fpVotePercent[run.indPartyIndex] = 38.75f;
				results.fpVoteCount[OthersIndex] = 6919;
				results.fpVotePercent[OthersIndex] = 14.65f;
				results.tcpVotePercent[run.indPartyIndex] = 53.54f;
			}
			else if (project.seats().viewByIndex(seatIndex).name == "Orange") {
				auto& results = run.pastSeatResults[seatIndex];
				eraseHistoricalParty(results, sffPartyIndex);
				results.fpVoteCount[run.indPartyIndex] = 24718;
				results.fpVotePercent[run.indPartyIndex] = 49.15f;
				results.fpVoteCount[OthersIndex] = 4849;
				results.fpVotePercent[OthersIndex] = 9.64f;
				results.tcpVotePercent[run.indPartyIndex] = 65.18f;
			}
		}
	} else if (run.getTermCode() == "2024qld") {
		int const kapPartyIndex = requireParty("KAP");
		int const onPartyIndex = requireParty("ONP");
		int const uapPartyIndex = requireParty("UAP");
		for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
			if (project.seats().viewByIndex(seatIndex).name == "Mirani") {
				auto& results = run.pastSeatResults[seatIndex];
				eraseHistoricalParty(results, onPartyIndex);
				eraseHistoricalParty(results, uapPartyIndex);
				results.fpVoteCount[kapPartyIndex] = 9320;
				results.fpVotePercent[kapPartyIndex] = 31.66f;
				results.fpVoteCount[OthersIndex] = 1871;
				results.fpVotePercent[OthersIndex] = 6.36f;
				results.tcpVotePercent[kapPartyIndex] = 58.98f;
			}
		}
	}
	else if (run.getTermCode() == "2028fed") {
		int onPartyIndex = project.parties().indexByShortCode("ONP");
		if (onPartyIndex == PartyCollection::InvalidIndex) {
			onPartyIndex = requireParty("ON");
		}
		for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
			if (project.seats().viewByIndex(seatIndex).name == "Calare") {
				// Assign Kate Hook's FPs to Andrew Gee - not doing this causes his support to be seriously underestimated
				run.pastSeatResults[seatIndex].fpVoteCount[run.indPartyIndex] = 41928;
				run.pastSeatResults[seatIndex].fpVotePercent[run.indPartyIndex] = 39.46f;
				run.pastSeatResults[seatIndex].fpVoteCount[OthersIndex] = 9723;
				run.pastSeatResults[seatIndex].fpVotePercent[OthersIndex] = 9.15f;
			}
			if (project.seats().viewByIndex(seatIndex).name == "Farrer") {
				// Model as direct LNP votes to ON directly to match by-election result
				// exact modelling of major party votes not critical as only the ON vote is used in a substantial way
				run.pastSeatResults[seatIndex].fpVoteCount[onPartyIndex] = 40751;
				run.pastSeatResults[seatIndex].fpVotePercent[onPartyIndex] = 39.53f;
				run.pastSeatResults[seatIndex].fpVoteCount[Mp::Two] = 10795;
				run.pastSeatResults[seatIndex].fpVotePercent[Mp::Two] = 10.47f;
			}
		}
	}
	else if (run.getTermCode() == "2027nsw") {
		for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
			if (project.seats().viewByIndex(seatIndex).name == "Kiama") {
				// Use preliminary by-election projection (temporary)
				auto& results = run.pastSeatResults[seatIndex];
				results.fpVoteCount.clear();
				results.fpVotePercent.clear();
				results.fpVoteCount[Mp::One] = 17423;
				results.fpVotePercent[Mp::One] = 37.5f;
				results.fpVoteCount[Mp::Two] = 12173;
				results.fpVotePercent[Mp::Two] = 26.2f;
				results.fpVoteCount[run.grnPartyIndex] = 3805;
				results.fpVotePercent[run.grnPartyIndex] = 8.2f;
				results.fpVoteCount[OthersIndex] = 13068;
				results.fpVotePercent[OthersIndex] = 28.1f;
			}
		}
	}

	// Overrides above are part of the effective historical result. Derive
	// turnout and the prior "others" strength only after they are applied so
	// all downstream weighting uses that final result.
	run.totalPreviousTurnout = 0;
	std::optional<int> coalitionPartner;
	if (run.natPartyIndex >= 0) {
		auto const& nationals = project.parties().viewByIndex(run.natPartyIndex);
		bool const belongsToCoalition = nationals.relationType == Party::RelationType::Coalition ||
			nationals.relationType == Party::RelationType::IsPartOf;
		if (belongsToCoalition && nationals.relationTarget == project.parties().indexToId(Mp::Two)) {
			coalitionPartner = run.natPartyIndex;
		}
	}
	double const othersCap = detransformVoteShare(run.indEmergence.fpThreshold);
	for (auto& results : run.pastSeatResults) {
		// In a measured Labor–Liberal final the separately listed Nationals
		// supplied transfers. A National finalist or a party outside the
		// Coalition cannot supply that historical partner comparison.
		results.excludedNationalAgainstLiberal = coalitionPartner && MajorPartyFpMath::excludedPartnerInLaborLiberalCount(
			getAt(results.tcpVoteCount, Mp::One, 0.0), getAt(results.tcpVoteCount, Mp::Two, 0.0),
			getAt(results.tcpVoteCount, *coalitionPartner, 0.0), getAt(results.fpVoteCount, *coalitionPartner, 0));
		results.prevOthers = MinorPartyFpMath::historicalOthersSupport(results.fpVotePercent,
			Mp::One, Mp::Two, run.grnPartyIndex, coalitionPartner, othersCap);
		results.turnoutCount = 0;
		for (auto const& [party, voteCount] : results.fpVoteCount) {
			results.turnoutCount += voteCount;
		}
		run.totalPreviousTurnout += results.turnoutCount;
	}
	if (run.projectBothCoalitionMatchups) {
		prepareCoalitionPreferenceHistory(historicalSeats);
		if (run.getTermCode() == "2026vic" && sim.settings.prevTermCodes.front() == "2022vic")
			loadIndicativePreferenceHistory(historicalSeats);
	}
}

// Ordinary Greens forecasts start from the previous local result, including
// the selected predecessor district where boundaries changed. Establish a
// separate prior for the other districts once, before iterations simulate
// candidacy. It supplies no historical ballots, booth swings or turnout.
void SimulationPreparation::prepareMissingGreensFpMedians()
{
	run.missingGreensFpMedian.assign(run.pastSeatResults.size(), std::nullopt);
	if (run.grnPartyIndex < 0) return;
	auto const& path = inputFile(SimulationInputs::File::GreensFpPriors);
	auto input = run.preparationInputs->open(path);
	GreensFpPrior::DistrictMedians olderEstimates;
	try {
		olderEstimates = GreensFpPrior::readDistrictMedians(input);
	}
	catch (std::exception const& error) {
		throw Exception("Invalid Greens FP estimates in " + path + ": " + error.what());
	}
	for (int index = 0; index < project.seats().count(); ++index) {
		auto const& previous = run.pastSeatResults[index].fpVotePercent;
		run.missingGreensFpMedian[index] = GreensFpPrior::missingResultMedian(
			previous.contains(run.grnPartyIndex), run.seatLookup.seat(index).name, olderEstimates);
	}
}

// Prepare the historical evidence used to estimate local minor-party flows.
// The normal result file keeps the real final pair. The optional table adds
// separately counted Labor/Coalition TPP and published limits on how many of
// the excluded partner's original voters went to Labor. Match the source seat
// and its FP counts so a renamed or substituted seat uses the same ballots in
// both accounts. Save the donor mix with the measured range so that each
// iteration can compare its assumed rates with the same historical count.
void SimulationPreparation::prepareCoalitionPreferenceHistory(std::vector<std::string> const& historicalSeats)
{
	struct PublishedCount {
		int liberalPrimary;
		int nationalPrimary;
		int coalitionFinalist;
		MajorPartyFpMath::HistoricalClassicVotes votes;
	};
	std::map<std::string, PublishedCount> published;
	auto const& fileName = inputFile(SimulationInputs::File::CoalitionPreferenceHistory);
	auto input = run.preparationInputs->open(fileName);
	if (input) {
		std::string line;
		std::getline(input, line);
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (line != "seat,formal,labor_fp,liberal_fp,national_fp,coalition_finalist,labor_tpp,partner_to_labor_min,partner_to_labor_max") {
			throw Exception("Unrecognised Coalition preference history header in " + fileName + ".");
		}
		while (std::getline(input, line)) {
			if (!line.empty() && line.back() == '\r') line.pop_back();
			if (line.empty()) continue;
			auto const fields = splitString(line, ",");
			requireColumns(fields, 9, fileName, "Coalition preference history row");
			std::string const& seat = fields[0];
			if (fields[5] != "LIB" && fields[5] != "NAT") {
				throw Exception(fileName + " has an unknown Coalition finalist for " + seat + ".");
			}
			bool const nationalFinalist = fields[5] == "NAT";
			int const liberalPrimary = parseInt(fields[3], fileName, "Liberal primary");
			int const nationalPrimary = parseInt(fields[4], fileName, "National primary");
			MajorPartyFpMath::HistoricalClassicVotes const votes{
				parseInt(fields[1], fileName, "formal votes"),
				parseInt(fields[2], fileName, "Labor primary"),
				nationalFinalist ? nationalPrimary : liberalPrimary,
				nationalFinalist ? liberalPrimary : nationalPrimary,
				parseInt(fields[6], fileName, "Labor TPP votes"),
				parseInt(fields[7], fileName, "minimum partner preferences to Labor"),
				parseInt(fields[8], fileName, "maximum partner preferences to Labor")};
			if (!MajorPartyFpMath::historicalMinorPreferenceRange(votes)) {
				throw Exception(fileName + " has incompatible preference counts for " + seat + ".");
			}
			int const finalist = nationalFinalist ? run.natPartyIndex : int(Mp::Two);
			if (!published.emplace(seat, PublishedCount{liberalPrimary, nationalPrimary, finalist, votes}).second) {
				throw Exception(fileName + " repeats Coalition preference history for " + seat + ".");
			}
		}
	}

	for (std::size_t index = 0; index < run.pastSeatResults.size(); ++index) {
		auto& results = run.pastSeatResults[index];
		int const laborPrimary = getAt(results.fpVoteCount, Mp::One, 0);
		int const liberalPrimary = getAt(results.fpVoteCount, Mp::Two, 0);
		int const nationalPrimary = getAt(results.fpVoteCount, run.natPartyIndex, 0);
		auto const& seat = run.seatLookup.seat(int(index));
		bool const configuredNational = project.parties().idToIndex(seat.incumbent) == run.natPartyIndex ||
			project.parties().idToIndex(seat.challenger) == run.natPartyIndex;
		results.nationalTppReference = CoalitionPreference::historicalNational(
			getAt(results.tcpVoteCount,Mp::One,0.) > 0, getAt(results.tcpVoteCount,Mp::Two,0.) > 0,
			getAt(results.tcpVoteCount,run.natPartyIndex,0.) > 0,liberalPrimary,nationalPrimary,configuredNational);
		results.hadNationalPrimary = nationalPrimary > 0;
		if (nationalPrimary <= 0 || laborPrimary <= 0) continue;

		// Prefer a complete real Labor/Coalition TCP. With a different final
		// pair, only a separately counted TPP supplies the historical split.
		int const countedFinalist = results.tcpVoteCount.contains(run.natPartyIndex) ? run.natPartyIndex : int(Mp::Two);
		bool const nationalFinalist = countedFinalist == run.natPartyIndex;
		int const finalistPrimary = nationalFinalist ? nationalPrimary : liberalPrimary;
		int const excludedPartnerPrimary = nationalFinalist ? liberalPrimary : nationalPrimary;
		double const countedLabor = getAt(results.tcpVoteCount, Mp::One, 0.0);
		double const countedCoalition = getAt(results.tcpVoteCount, countedFinalist, 0.0);
		bool const completeClassicCount = results.tcpVoteCount.size() == 2 &&
			finalistPrimary > 0 && countedLabor >= laborPrimary && countedCoalition >= finalistPrimary &&
			countedLabor + countedCoalition == results.turnoutCount;
		std::optional<MajorPartyFpMath::MinorPreferenceRange> laborFlow;
		auto const extra = published.find(historicalSeats[index]);
		if (extra != published.end()) {
			auto const& record = extra->second;
			bool const matchedPrimaries = record.votes.formal == results.turnoutCount &&
				record.votes.laborPrimary == laborPrimary && record.liberalPrimary == liberalPrimary &&
				record.nationalPrimary == nationalPrimary;
			bool const agreesWithClassic = !completeClassicCount ||
				(record.coalitionFinalist == countedFinalist && record.votes.laborTpp == countedLabor);
			if (matchedPrimaries && agreesWithClassic) {
				results.nationalTppReference = record.coalitionFinalist == run.natPartyIndex;
				laborFlow = MajorPartyFpMath::historicalMinorPreferenceRange(record.votes);
			}
		}
		if (!laborFlow && completeClassicCount) {
			laborFlow = MajorPartyFpMath::historicalMinorPreferenceRange({
				results.turnoutCount, laborPrimary, finalistPrimary, excludedPartnerPrimary,
				int(countedLabor), 0, excludedPartnerPrimary});
		}
		if (laborFlow && run.useSeparateCoalitionPreferenceAccounting) {
			SimulationRun::HistoricalCoalitionPreferences comparison{*laborFlow, {}, std::nullopt};
			for (auto const& [party, count] : results.fpVoteCount) {
				if (party == Mp::One || party == Mp::Two || party == run.natPartyIndex || party == CoalitionPartnerIndex) continue;
				comparison.donorFpPercent[party] = 100.0 * count / results.turnoutCount;
			}
			results.coalitionPreferences = std::move(comparison);
		}
	}
}

// In five Nationals districts the VEC later sorted the 2022 ballots through
// to a Labor–National final. Its opening counts differ slightly from the
// official recheck. Use this self-contained count only to measure the local
// preference discrepancy. Turnout, primary swings and candidate strength
// continue to use the ordinary historical results above.
void SimulationPreparation::loadIndicativePreferenceHistory(std::vector<std::string> const& historicalSeats)
{
	auto const& path = inputFile(SimulationInputs::File::IndicativePreferenceHistory);
	auto input = run.preparationInputs->open(path);
	std::string line;
	if (!std::getline(input, line)) throw Exception("Missing or empty indicative preference history: " + path);
	if (!line.empty() && line.back() == '\r') line.pop_back();
	if (line != "seat,formal,labor_fp,national_fp,greens_fp,independent_fp,others_fp,labor_final,national_final")
		throw Exception("Unrecognised indicative preference history header in " + path);

	int oneNation = project.parties().indexByShortCode("ONP");
	if (oneNation < 0) oneNation = project.parties().indexByShortCode("ON");
	std::set<std::string> districts;
	while (std::getline(input, line)) {
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (line.empty()) continue;
		auto const fields = splitString(line, ",");
		if (fields.size() != 9 || fields.front().empty()) throw Exception("Invalid indicative preference row in " + path);
		auto const& district = fields.front();
		if (!districts.insert(district).second) throw Exception("Duplicate indicative preference count for " + district);
		auto count = [&](int column) {
			int const value = parseInt(fields[column], path, district + " vote count");
			if (value < 0) throw Exception("Negative indicative vote count for " + district);
			return value;
		};
		int const formal = count(1), labor = count(2), national = count(3);
		int const greens = count(4), independent = count(5), others = count(6);
		int const laborFinal = count(7), nationalFinal = count(8);
		auto const donorVotes = int64_t(greens) + independent + others;
		if (!labor || !national || !donorVotes || labor + donorVotes + national != formal ||
			int64_t(laborFinal) + nationalFinal != formal || laborFinal < labor || nationalFinal < national)
			throw Exception("Opening and final indicative votes do not reconcile for " + district + " in " + path);

		// With no Liberal standing, subtracting Labor primaries gives an exact
		// total of transfers to Labor. Individual source flows remain estimated.
		double const rate = double(laborFinal - labor) / double(donorVotes);
		SimulationRun::HistoricalCoalitionPreferences comparison{{rate, rate}, {}, std::nullopt};
		comparison.donorFpPercent[OthersIndex] = 100.0 * others / formal;
		comparison.donorFpPercent[run.grnPartyIndex >= 0 ? run.grnPartyIndex : OthersIndex] += 100.0 * greens / formal;
		comparison.donorFpPercent[run.indPartyIndex >= 0 ? run.indPartyIndex : OthersIndex] += 100.0 * independent / formal;
		if (oneNation >= 0) comparison.partyOutsideHistoricalCorrection = oneNation;
		for (size_t i = 0; i < historicalSeats.size(); ++i) {
			if (historicalSeats[i] == district && run.seatLookup.seat(int(i)).name == district)
				run.pastSeatResults[i].coalitionPreferences = comparison;
		}
	}
	if (districts.empty()) throw Exception("No district counts in indicative preference history: " + path);
}

void SimulationPreparation::loadSeatTypes()
{
	run.seatTypes.assign(
		project.seats().count(), SimulationRun::SeatType::InnerMetro);
	std::vector<int> matchPriority(project.seats().count(), 0);
	std::string const fileName = inputFile(SimulationInputs::File::SeatTypes);
	auto file = run.preparationInputs->open(fileName);
	if (!file) throw Exception("Could not find file " + fileName + "!");
	std::string line;
	while (std::getline(file, line)) {
		if (line.empty()) continue;
		auto const values = splitString(line, ",");
		requireColumns(values, 3, fileName, "seat-type row");
		if (values[1] != run.regionCode) continue;

		int const seatType = parseInt(
			values[2], fileName, "seat type");
		if (seatType < int(SimulationRun::SeatType::InnerMetro) ||
			seatType > int(SimulationRun::SeatType::Rural)) {
			throw Exception(
				fileName + " has an invalid seat type for " +
				values[0] + ".");
		}
		for (int seatIndex = 0;
			seatIndex < project.seats().count(); ++seatIndex) {
			auto const& seat = project.seats().viewByIndex(seatIndex);
			int priority = 0;
			if (values[0] == seat.name) {
				priority = 2;
			}
			else if (
				(!seat.previousName.empty() &&
					values[0] == seat.previousName) ||
				(!seat.useFpResults.empty() &&
					values[0] == seat.useFpResults)) {
				priority = 1;
			}
			if (priority >= matchPriority[seatIndex] && priority > 0) {
				run.seatTypes[seatIndex] =
					SimulationRun::SeatType(seatType);
				matchPriority[seatIndex] = priority;
			}
		}
	}
	for (int seatIndex = 0;
		seatIndex < project.seats().count(); ++seatIndex) {
		if (!matchPriority[seatIndex]) {
			throw Exception(
				fileName + " has no type for seat " +
				project.seats().viewByIndex(seatIndex).name + ".");
		}
	}
}

void SimulationPreparation::loadGreensSeatStatistics()
{
	loadSeatStatisticsFile(
		*run.preparationInputs,
		inputFile(SimulationInputs::File::GreensStatistics),
		run.greensSeatStatistics);
}

void SimulationPreparation::loadIndSeatStatistics()
{
	loadSeatStatisticsFile(
		*run.preparationInputs,
		inputFile(SimulationInputs::File::IndependentStatistics),
		run.indSeatStatistics);
}

void SimulationPreparation::loadOthSeatStatistics()
{
	loadSeatStatisticsFile(
		*run.preparationInputs,
		inputFile(SimulationInputs::File::OthersStatistics),
		run.othSeatStatistics);
}

void SimulationPreparation::loadGreensIndependentCorrelation()
{
	std::string const fileName = inputFile(SimulationInputs::File::GreensIndependentCorrelation);
	run.greensIndependentCorrelation =
		loadRequiredFloatLines(*run.preparationInputs, fileName, 1).front();
}

void SimulationPreparation::loadIndEmergence()
{
	std::string const fileName = inputFile(SimulationInputs::File::IndependentEmergence);
	auto const values = loadRequiredFloatLines(*run.preparationInputs, fileName, 15);
	if (values[0] <= 0.0f || values[0] >= 100.0f) {
		throw Exception(
			fileName + " has an FP threshold outside the open range 0-100.");
	}
	run.indEmergence.fpThreshold = transformVoteShare(values[0]);
	run.indEmergence.baseRate = values[1];
	run.indEmergence.fedRateMod = values[2];
	run.indEmergence.ruralRateMod = values[3];
	run.indEmergence.provincialRateMod = values[4];
	run.indEmergence.outerMetroRateMod = values[5];
	run.indEmergence.prevOthersRateMod = values[6];
	run.indEmergence.voteRmse = values[7];
	run.indEmergence.voteKurtosis = values[8];
	run.indEmergence.fedVoteCoeff = values[9];
	run.indEmergence.ruralVoteCoeff = values[10];
	run.indEmergence.provincialVoteCoeff = values[11];
	run.indEmergence.outerMetroVoteCoeff = values[12];
	run.indEmergence.prevOthersVoteCoeff = values[13];
	run.indEmergence.voteIntercept = values[14];
	if (run.indEmergence.voteRmse < 0.0f) {
		throw Exception(fileName + " has a negative vote RMSE.");
	}
	if (std::abs(
		run.indEmergence.voteIntercept -
		run.indEmergence.fpThreshold) <= 0.000001f) {
		throw Exception(
			fileName + " has equal vote-intercept and FP-threshold "
			"values, which would cause division by zero.");
	}
}

void SimulationPreparation::loadPopulistSeatStatistics()
{
	std::string const fileName = inputFile(SimulationInputs::File::PopulistStatistics);
	auto const values = loadRequiredFloatLines(*run.preparationInputs, fileName, 5);
	run.populistStatistics.lowerRmse = values[0];
	run.populistStatistics.upperRmse = values[1];
	run.populistStatistics.lowerKurtosis = values[2];
	run.populistStatistics.upperKurtosis = values[3];
	run.populistStatistics.homeStateCoefficient = values[4];
	if (run.populistStatistics.lowerRmse < 0.0f ||
		run.populistStatistics.upperRmse < 0.0f) {
		throw Exception(fileName + " has a negative RMSE.");
	}
}

void SimulationPreparation::loadPopulistSeatModifiers()
{
	loadSeatModifierFile(
		*run.preparationInputs,
		project, run.regionCode,
		inputFile(SimulationInputs::File::PopulistModifiers),
		run.seatPopulistModifiers);
}

// Prepare an optional change to the local One Nation primary vote for 2026vic.
// The input contains 2025 federal One Nation and total formal vote counts for
// election-day booths assigned to each state district. These counts tell us
// where the party was relatively strong. The current projection supplies the
// statewide level of support for each simulated election.
void SimulationPreparation::loadOneNationDistrictFp()
{
	run.oneNationDistrictFpParty.reset();
	run.oneNationDistrictFpOffsets.clear();
	if (run.getTermCode() != "2026vic") return;

	auto const& fileName = inputFile(SimulationInputs::File::OneNationDistrictFp);
	auto input = run.preparationInputs->open(fileName);
	if (!input) return;
	try {
		auto const evidence = nlohmann::json::parse(input);
		double const transferWeight = evidence.at("transfer_weight").get<double>();
		if (evidence.at("election") != run.getTermCode() ||
			evidence.at("federal_event") != "31496" ||
			!std::isfinite(transferWeight) || transferWeight < 0.0 || transferWeight > 1.0) {
			throw Exception("Expected 2025 federal booth data for 2026vic and a transfer weight between zero and one.");
		}
		if (transferWeight == 0.0) return;

		int const partyIndex = project.parties().indexByShortCode("ONP");
		if (partyIndex == PartyCollection::InvalidIndex) {
			throw Exception("The trial requires One Nation in the project party list.");
		}
		int const seatCount = project.seats().count();
		auto const& districts = evidence.at("districts");
		if (!districts.is_object() || districts.size() != static_cast<std::size_t>(seatCount)) {
			throw Exception("Expected booth counts for every configured district.");
		}

		// Compare districts within the inner metro, outer metro, provincial and
		// rural categories used by the existing district priors. Every district
		// contributes equally to its category mean. Counts of formal votes weight
		// the booths within a district when generating the input file.
		struct CategoryTotal {
			double logOddsSum = 0.0;
			int districts = 0;
		};
		std::map<SimulationRun::SeatType, CategoryTotal> totals;
		std::vector<double> federalLogOdds(seatCount);
		for (int seatIndex = 0; seatIndex < seatCount; ++seatIndex) {
			auto const& seatName = run.seatLookup.seat(seatIndex).name;
			auto const& district = districts.at(seatName);
			auto const& oneNation = district.at("one_nation_votes");
			auto const& formal = district.at("formal_votes");
			double const oneNationVotes = oneNation.get<double>();
			double const formalVotes = formal.get<double>();
			if (!oneNation.is_number_integer() || !formal.is_number_integer() ||
				formalVotes <= 0.0 || oneNationVotes < 0.0 || oneNationVotes > formalVotes) {
				throw Exception("Invalid federal booth counts for " + seatName + ".");
			}
			// Log odds measure One Nation votes relative to all other formal
			// votes. Half a vote on an empty side keeps a genuine zero count
			// usable. The scale of 25 matches the simulator's vote transform.
			double const otherVotes = formalVotes - oneNationVotes;
			double const logOdds = 25.0 * std::log(
				std::max(oneNationVotes, 0.5) / std::max(otherVotes, 0.5));
			federalLogOdds[seatIndex] = logOdds;
			auto& total = totals[run.seatTypes[seatIndex]];
			total.logOddsSum += logOdds;
			++total.districts;
		}

		// Transfer a fraction of the difference from the category mean. This
		// shifts the local centre in either direction while leaving the same
		// variation around it on the transformed scale. The trial's half-weight
		// allows for differences between elections despite a near one-to-one
		// relationship observed across outer-metropolitan districts in 2026sa.
		for (int seatIndex = 0; seatIndex < seatCount; ++seatIndex) {
			auto const& total = totals.at(run.seatTypes[seatIndex]);
			double const categoryMean = total.logOddsSum / total.districts;
			federalLogOdds[seatIndex] = transferWeight * (federalLogOdds[seatIndex] - categoryMean);
		}
		run.oneNationDistrictFpOffsets = std::move(federalLogOdds);
		run.oneNationDistrictFpParty = partyIndex;
		if (!run.doingBettingOddsCalibrations && !run.doingLiveBaselineSimulation) {
			logger << "One Nation federal booth trial uses " << transferWeight
				<< " of local differences across " << seatCount << " districts.\n";
		}
	}
	catch (std::exception const& error) {
		throw Exception("Invalid One Nation district FP input in " + fileName + ": " + error.what());
	}
}

void SimulationPreparation::loadCentristSeatStatistics()
{
	std::string const fileName = inputFile(SimulationInputs::File::CentristStatistics);
	auto const values = loadRequiredFloatLines(*run.preparationInputs, fileName, 5);
	run.centristStatistics.lowerRmse = values[0];
	run.centristStatistics.upperRmse = values[1];
	run.centristStatistics.lowerKurtosis = values[2];
	run.centristStatistics.upperKurtosis = values[3];
	run.centristStatistics.homeStateCoefficient = values[4];
	if (run.centristStatistics.lowerRmse < 0.0f ||
		run.centristStatistics.upperRmse < 0.0f) {
		throw Exception(fileName + " has a negative RMSE.");
	}
}

void SimulationPreparation::loadCentristSeatModifiers()
{
	loadSeatModifierFile(
		*run.preparationInputs,
		project, run.regionCode,
		inputFile(SimulationInputs::File::CentristModifiers),
		run.seatCentristModifiers);
}

void SimulationPreparation::loadPreviousElectionBaselineVotes()
{
	run.previousFpVoteShare.clear();
	std::string const fileName = inputFile(SimulationInputs::File::PriorResults);
	auto file = run.preparationInputs->open(fileName);
	if (!file) throw Exception("Could not find file " + fileName + "!");
	std::string line;
	while (std::getline(file, line)) {
		if (line.empty()) continue;
		auto const values = splitString(line, ",");
		requireColumns(values, 4, fileName, "prior-result row");
		if (values[0] == run.yearCode && values[1] == run.regionCode) {
			std::string partyCode = splitString(values[2], " ")[0];
			// exclusive others is what we want to store, overall others isn't used
			if (partyCode == "OTH") continue;
			int partyIndex = project.parties().indexByShortCode(partyCode);
			// ignore parties that were significant last election but not expected to be so for this election
			if (partyIndex == OthersIndex && partyCode != UnnamedOthersCode) continue;
			float const voteShare = parseFiniteFloat(
				values[3], fileName, "prior vote share");
			if (voteShare < 0.0f || voteShare > 100.0f) {
				throw Exception(
					fileName + " has a prior vote share outside 0-100.");
			}
			run.previousFpVoteShare[partyIndex] = voteShare;
		}
	}
}

void SimulationPreparation::loadRegionBaseBehaviours()
{
	run.regionBaseBehaviour.clear();
	std::string const fileName = inputFile(SimulationInputs::File::RegionBase);
	auto file = run.preparationInputs->open(fileName);
	if (!file) {
		// Not finding a file is fine, but log a message in case this isn't intended behaviour
		if (run.regionCode == "fed") logger << "Info: Could not find file " + fileName + " - default region behaviours will be used\n";
		return;
	}
	std::string line;
	while (std::getline(file, line)) {
		if (line.empty()) continue;
		auto const values = splitString(line, ",");
		requireColumns(values, 5, fileName, "regional base row");
		if (values[0] == "all") continue;
		auto match = project.regions().findbyAnalysisCode(values[0]);
		if (match.first == Region::InvalidId) {
			if (values[0] != "all") logger << "Warning: Could not find region to match analysis code " + values[0] + "\n";
			continue;
		}
		auto regionIndex = project.regions().idToIndex(match.first);
		auto& behaviour = run.regionBaseBehaviour[regionIndex];
		behaviour.overallSwingCoeff = parseFiniteFloat(
			values[1], fileName, "overall-swing coefficient");
		behaviour.baseSwingDeviation = parseFiniteFloat(
			values[2], fileName, "base-swing deviation");
		behaviour.rmse = parseFiniteFloat(
			values[3], fileName, "regional RMSE");
		behaviour.kurtosis = parseFiniteFloat(
			values[4], fileName, "regional kurtosis");
		if (behaviour.rmse < 0.0f) {
			throw Exception(
				fileName + " has a negative RMSE for " + values[0] + ".");
		}
	}
}

void SimulationPreparation::loadRegionPollBehaviours()
{
	run.regionPollBehaviour.clear();
	run.generalPollBehaviour = SimulationRun::RegionPollBehaviour();
	std::string const fileName = inputFile(SimulationInputs::File::RegionPolls);
	auto file = run.preparationInputs->open(fileName);
	if (!file) {
		// Not finding a file is fine, but log a message in case this isn't intended behaviour
		if (run.regionCode == "fed") logger << "Info: Could not find file " + fileName + " - default region behaviours will be used\n";
		return;
	}
	std::string line;
	while (std::getline(file, line)) {
		if (line.empty()) continue;
		auto const values = splitString(line, ",");
		requireColumns(values, 3, fileName, "regional polling row");
		if (values[0] == "all") {
			// The simulation and calibration both blend these pooled coefficients
			// equally with the state's own fitted polling relationship.
			run.generalPollBehaviour.overallSwingCoeff = parseFiniteFloat(
				values[1], fileName, "overall polling coefficient");
			run.generalPollBehaviour.baseSwingDeviation = parseFiniteFloat(
				values[2], fileName, "overall polling deviation");
			continue;
		}
		auto match = project.regions().findbyAnalysisCode(values[0]);
		if (match.first == Region::InvalidId) {
			if (values[0] != "all") logger << "Warning: Could not find region to match analysis code " + values[0] + "\n";
			continue;
		}
		auto regionIndex = project.regions().idToIndex(match.first);
		auto& behaviour = run.regionPollBehaviour[regionIndex];
		behaviour.overallSwingCoeff = parseFiniteFloat(
			values[1], fileName, "regional polling coefficient");
		behaviour.baseSwingDeviation = parseFiniteFloat(
			values[2], fileName, "regional polling deviation");
	}
}

void SimulationPreparation::loadRegionMixBehaviours()
{
	run.regionMixBehaviour.clear();
	std::string const fileName = inputFile(SimulationInputs::File::RegionMix);
	auto file = run.preparationInputs->open(fileName);
	if (!file) {
		// Not finding a file is fine, but log a message in case this isn't intended behaviour
		if (run.regionCode == "fed") logger << "Info: Could not find file " + fileName + " - default region behaviours will be used\n";
		return;
	}
	std::string line;
	while (std::getline(file, line)) {
		if (line.empty()) continue;
		auto const values = splitString(line, ",");
		requireColumns(values, 3, fileName, "regional mix row");
		auto match = project.regions().findbyAnalysisCode(values[0]);
		if (match.first == Region::InvalidId) {
			if (values[0] != "all") logger << "Warning: Could not find region to match analysis code " + values[0] + "\n";
			continue;
		}
		auto regionIndex = project.regions().idToIndex(match.first);
		auto& behaviour = run.regionMixBehaviour[regionIndex];
		behaviour.bias = parseFiniteFloat(
			values[1], fileName, "regional mix bias");
		behaviour.rmse = parseFiniteFloat(
			values[2], fileName, "regional mix RMSE modifier");
		if (behaviour.rmse < 0.0f) {
			throw Exception(
				fileName + " has a negative RMSE modifier for " +
				values[0] + ".");
		}
	}
}

void SimulationPreparation::loadOverallRegionMixParameters()
{
	run.regionMixParameters = SimulationRun::RegionMixParameters();
	std::string const fileName = inputFile(SimulationInputs::File::RegionMixParameters);
	auto file = run.preparationInputs->open(fileName);
	if (!file) {
		// Not finding a file is fine, but log a message in case this isn't intended behaviour
		if (run.regionCode == "fed") logger << "Info: Could not find file " + fileName + " - default region behaviours will be used\n";
		return;
	}
	bool foundMixFactor = false;
	bool foundRmse = false;
	bool foundKurtosis = false;
	std::string line;
	while (std::getline(file, line)) {
		if (line.empty()) continue;
		auto const values = splitString(line, ",");
		if (values[0] == "mix_factor") {
			requireColumns(values, 3, fileName, "mix-factor row");
			run.regionMixParameters.mixFactorA = parseFiniteFloat(
				values[1], fileName, "mix-factor coefficient");
			run.regionMixParameters.mixFactorB = parseFiniteFloat(
				values[2], fileName, "mix-factor time coefficient");
			foundMixFactor = true;
		}
		else if (values[0] == "rmse") {
			requireColumns(values, 4, fileName, "RMSE row");
			run.regionMixParameters.rmseA = parseFiniteFloat(
				values[1], fileName, "RMSE coefficient");
			run.regionMixParameters.rmseB = parseFiniteFloat(
				values[2], fileName, "RMSE time coefficient");
			run.regionMixParameters.rmseC = parseFiniteFloat(
				values[3], fileName, "RMSE asymptote");
			foundRmse = true;
		}
		else if (values[0] == "kurtosis") {
			requireColumns(values, 3, fileName, "kurtosis row");
			run.regionMixParameters.kurtosisA = parseFiniteFloat(
				values[1], fileName, "kurtosis coefficient");
			run.regionMixParameters.kurtosisB = parseFiniteFloat(
				values[2], fileName, "kurtosis intercept");
			foundKurtosis = true;
		}
	}
	if (!foundMixFactor || !foundRmse || !foundKurtosis) {
		throw Exception(
			fileName + " must contain mix_factor, rmse, and kurtosis rows.");
	}
}

void SimulationPreparation::loadRegionSwingDeviations()
{
	run.regionSwingDeviations.clear();
	run.regionFpSwingDeviations.clear();

	auto loadValues = [&](std::string const& fileName) {
		std::vector<float> values;
		auto file = run.preparationInputs->open(fileName);
		if (!file) return values;

		std::string header;
		std::string data;
		if (!std::getline(file, header) || !std::getline(file, data)) {
			throw Exception(
				fileName + " must contain a header and one data row.");
		}
		auto const valueStrings = splitString(data, ",");
		if (valueStrings.empty()) {
			throw Exception(fileName + " has an empty data row.");
		}
		values.reserve(valueStrings.size());
		for (std::size_t index = 0; index < valueStrings.size(); ++index) {
			values.push_back(parseFiniteFloat(
				valueStrings[index], fileName,
				"regional deviation " + std::to_string(index + 1)));
		}
		return values;
	};

	auto requireRegionCount = [&](int required, std::string const& fileName) {
		if (project.regions().count() < required) {
			throw Exception(
				fileName + " requires at least " +
				std::to_string(required) + " configured regions.");
		}
	};
	auto requireValueCount = [&](
		std::vector<float> const& values,
		std::size_t required,
		std::string const& fileName) {
		if (values.size() < required) {
			throw Exception(
				fileName + " contains " +
				std::to_string(values.size()) +
				" regional deviations; expected at least " +
				std::to_string(required) + ".");
		}
	};

	// Generated files use broad analysis regions. Convert those positions to
	// the finer region ordering configured in each project.
	auto applyConversion = [&](
		std::vector<float> const& values,
		std::map<int, float>& destination,
		std::string const& fileName) {
		int const year = parseInt(run.yearCode, fileName, "election year");
		if (run.regionCode == "fed") {
			requireValueCount(values, 6, fileName);
			requireRegionCount(8, fileName);
			for (int index = 0; index < 6; ++index) {
				destination[index] = values[index];
			}
			// Tasmania, ACT and NT share the final generated value.
			destination[6] = values[5];
			destination[7] = values[5];
			return true;
		}
		if (run.regionCode == "vic" && year >= 2026) {
			requireValueCount(values, 4, fileName);
			requireRegionCount(14, fileName);
			for (int index : { 8, 9, 13 }) destination[index] = values[0];
			for (int index : { 5, 6, 7, 10, 11 }) {
				destination[index] = values[1];
			}
			for (int index : { 1, 4, 12 }) destination[index] = values[2];
			for (int index : { 0, 2, 3 }) destination[index] = values[3];
			return true;
		}
		if (run.regionCode == "nsw" && year >= 2027) {
			requireValueCount(values, 2, fileName);
			requireRegionCount(12, fileName);
			for (int index = 6; index < 12; ++index) {
				destination[index] = values[0];
			}
			for (int index = 0; index < 6; ++index) {
				destination[index] = values[1];
			}
			return true;
		}

		logger << "Warning: No region conversion is configured for " +
			fileName + "; skipping import.\n";
		return false;
	};

	std::string const tppFileName = inputFile(SimulationInputs::File::RegionTppDeviations);
	auto const tppValues = loadValues(tppFileName);
	if (!tppValues.empty()) {
		applyConversion(
			tppValues, run.regionSwingDeviations, tppFileName);
	}
	else if (run.regionCode == "fed") {
		logger << "Info: Could not find file " + tppFileName +
			" - default region behaviours will be used\n";
	}

	int const onIndex = project.parties().indexByShortCode("ON");
	if (onIndex != PartyCollection::InvalidIndex) {
		std::string onFileName = inputFile(SimulationInputs::File::RegionOnDeviations);
		if (!run.preparationInputs->open(onFileName)) {
			// Generated state files currently use a lowercase suffix.
			onFileName = inputFile(SimulationInputs::File::RegionOnDeviationsLowercase);
		}
		auto const onValues = loadValues(onFileName);
		if (!onValues.empty()) {
			std::map<int, float> converted;
			if (applyConversion(
				onValues, converted, onFileName)) {
				run.regionFpSwingDeviations[onIndex] =
					std::move(converted);
			}
		}
		else if (run.regionCode == "fed") {
			logger << "Info: Could not find file " + onFileName +
				" - default region behaviours will be used\n";
		}
	}
	PA_LOG_VAR(run.regionSwingDeviations);
}

void SimulationPreparation::loadTppSwingFactors()
{
	run.tppSwingFactors = SimulationRun::TppSwingFactors();
	std::string const fileName = inputFile(SimulationInputs::File::TppSwingFactors);
	auto file = run.preparationInputs->open(fileName);
	if (!file) throw Exception("Could not find file " + fileName + "!");
	std::map<std::string, float*> destinations = {
		{ "mean-swing-deviation",
			&run.tppSwingFactors.meanSwingDeviation },
		{ "swing-kurtosis", &run.tppSwingFactors.swingKurtosis },
		{ "federal-modifier", &run.tppSwingFactors.federalModifier },
		{ "retirement-urban", &run.tppSwingFactors.retirementUrban },
		{ "retirement-regional",
			&run.tppSwingFactors.retirementRegional },
		{ "sophomore-candidate-urban",
			&run.tppSwingFactors.sophomoreCandidateUrban },
		{ "sophomore-candidate-regional",
			&run.tppSwingFactors.sophomoreCandidateRegional },
		{ "sophomore-party-urban",
			&run.tppSwingFactors.sophomorePartyUrban },
		{ "sophomore-party-regional",
			&run.tppSwingFactors.sophomorePartyRegional },
		{ "previous-swing-modifier",
			&run.tppSwingFactors.previousSwingModifier },
		{ "by-election-modifier",
			&run.tppSwingFactors.byElectionSwingModifier }
	};
	std::map<std::string, bool> found;
	std::string line;
	while (std::getline(file, line)) {
		if (line.empty()) continue;
		auto const values = splitString(line, ",");
		requireColumns(values, 2, fileName, "TPP swing-factor row");
		auto const destination = destinations.find(values[0]);
		if (destination == destinations.end()) continue;
		*destination->second = parseFiniteFloat(
			values[1], fileName, values[0]);
		found[values[0]] = true;
	}
	for (auto const& [name, destination] : destinations) {
		if (!found[name]) {
			throw Exception(
				fileName + " has no " + name + " value.");
		}
	}
	if (run.tppSwingFactors.meanSwingDeviation < 0.0f) {
		throw Exception(fileName + " has a negative swing deviation.");
	}
	if (run.tppSwingFactors.meanSwingDeviation +
		run.tppSwingFactors.federalModifier < 0.0f) {
		throw Exception(
			fileName + " gives federal seats a negative swing deviation.");
	}
}

void SimulationPreparation::loadNationalsParameters()
{
	run.nationalsParameters = SimulationRun::NationalsParameters();
	std::string const fileName = inputFile(SimulationInputs::File::NationalsParameters);
	auto file = run.preparationInputs->open(fileName);
	if (!file) throw Exception("Could not find file " + fileName + "!");
	std::string header;
	std::string data;
	if (!std::getline(file, header) || !std::getline(file, data)) {
		throw Exception(
			fileName + " must contain a header and one data row.");
	}
	auto const values = splitString(data, ",");
	requireColumns(values, 7, fileName, "Nationals statistics row");
	run.nationalsParameters.rmse = parseFiniteFloat(
		values[3], fileName, "seat RMSE");
	run.nationalsParameters.kurtosis = parseFiniteFloat(
		values[4], fileName, "seat kurtosis");
	run.nationalsParameters.overallRmse = parseFiniteFloat(
		values[5], fileName, "overall RMSE");
	run.nationalsParameters.overallKurtosis = parseFiniteFloat(
		values[6], fileName, "overall kurtosis");
	if (run.nationalsParameters.rmse < 0.0f ||
		run.nationalsParameters.overallRmse < 0.0f) {
		throw Exception(fileName + " has a negative RMSE.");
	}
}

void SimulationPreparation::loadNationalsSeatExpectations()
{
	std::string const fileName = inputFile(SimulationInputs::File::NationalsSeats);
	auto file = run.preparationInputs->open(fileName);
	if (!file) throw Exception("Could not find file " + fileName + "!");
	std::string line;
	if (!std::getline(file, line)) {
		throw Exception(fileName + " is empty.");
	}
	std::map<std::string, float> oldExpectation;
	while (std::getline(file, line)) {
		if (line.empty()) continue;
		auto const values = splitString(line, ",");
		requireColumns(values, 2, fileName, "seat expectation row");
		float const expectation = parseFiniteFloat(
			values[1], fileName, "Nationals seat expectation");
		if (expectation < 0.0f || expectation > 1.0f) {
			throw Exception(
				fileName + " has an expectation outside 0-1 for " +
				values[0] + ".");
		}
		oldExpectation[values[0]] = expectation;
	}
	run.seatNationalsExpectation.assign(project.seats().count(), 0.0f);
	for (auto seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		auto const& seat = project.seats().viewByIndex(seatIndex);
		if (oldExpectation.contains(seat.name)) {
			run.seatNationalsExpectation[seatIndex] = oldExpectation[seat.name];
		}
		else if (oldExpectation.contains(seat.previousName)) {
			run.seatNationalsExpectation[seatIndex] = oldExpectation[seat.previousName];
		}
		else if (oldExpectation.contains(seat.useFpResults)) {
			run.seatNationalsExpectation[seatIndex] = oldExpectation[seat.useFpResults];
		}
		// Overrides for some special cases where seat was uncontested/didn't exist in previous election
		if (run.getTermCode() == "2025fed" && seat.name == "Bullwinkel") {
			run.seatNationalsExpectation[seatIndex] = 0.2f; // based on state election results + prominent candidate
		}
		if (run.getTermCode() == "2025fed" && seat.name == "O'Connor") {
			run.seatNationalsExpectation[seatIndex] = 0.23f; // based on 2019 results
		}
	}
}

void SimulationPreparation::validateCoalitionSeatSettings() const
{
	std::string const majorCoalitionCode =
		project.parties().viewByIndex(Mp::Two).abbreviation;
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		auto const& seat = project.seats().viewByIndex(seatIndex);
		if (seat.coalitionCandidates.empty() &&
			!seat.nationalsCoalitionShare) continue;

		std::string const label = "Seat " + seat.name;
		if (run.natPartyIndex < 0) {
			throw Exception(label +
				" configures Coalition candidates, but the election has no NAT party.");
		}
		bool hasGuaranteedCandidate = false;
		for (auto const& [partyCode, probability] :
			seat.coalitionCandidates) {
			if (partyCode != majorCoalitionCode && partyCode != "NAT") {
				throw Exception(label +
					" has non-Coalition party " + partyCode +
					" in sCoalitionCandidates; expected " +
					majorCoalitionCode + " or NAT.");
			}
			if (!std::isfinite(probability) ||
				probability < 0.0f || probability > 1.0f) {
				throw Exception(label + " gives " + partyCode +
					" an invalid Coalition candidacy probability.");
			}
			hasGuaranteedCandidate = hasGuaranteedCandidate ||
				probability == 1.0f;
		}
		if (seat.runningParties.empty() &&
			!seat.coalitionCandidates.empty() && !hasGuaranteedCandidate) {
			throw Exception(label +
				" must give at least one Coalition candidate probability 1.");
		}

		auto candidateChance = [&](std::string const& code) {
			return CoalitionCandidacy::candidateChance(
				seat.runningParties,seat.coalitionCandidates,code);
		};
		bool const bothCanRun =
			candidateChance(majorCoalitionCode) > 0.0f &&
			candidateChance("NAT") > 0.0f;
		if (!seat.coalitionCandidates.empty() && bothCanRun &&
			!seat.nationalsCoalitionShare &&
			(run.seatNationalsExpectation[seatIndex] <= 0.0f ||
			 run.seatNationalsExpectation[seatIndex] >= 1.0f)) {
			throw Exception(label +
				" can run both Coalition parties but has no usable historical "
				"share; set fNationalsCoalitionShare.");
		}
		if (seat.runningParties.empty() && !seat.coalitionCandidates.empty() &&
			seat.nationalsCoalitionShare && !bothCanRun) {
			throw Exception(label +
				" sets fNationalsCoalitionShare although both Coalition "
				"parties cannot run.");
		}
	}
}

void SimulationPreparation::loadIndividualSeatParameters()
{
    auto const table = readIndividualSeatParameters();
    applyIndividualSeatParameters(table);
}

SeatVolatility::Table SimulationPreparation::readIndividualSeatParameters() const
{
    std::string const fileName = inputFile(SimulationInputs::File::IndividualSeats);
    auto file = run.preparationInputs->open(fileName);
    if (!file) throw Exception("Could not find " + fileName +
        "; generate election-specific seat volatility parameters.");
    SeatVolatility::Table table;
    try {
        table = SeatVolatility::read(file, run.getTermCode());
    }
    catch (std::exception const& error) {
        throw Exception(fileName + ": " + error.what());
    }
    return table;
}

void SimulationPreparation::applyIndividualSeatParameters(SeatVolatility::Table const& table)
{
    // Load the term's historical tail shape and final local scales. Each scale
    // already includes generic padding and the disruption allowance; do not
    // blend it again with the legacy mean-absolute-deviation statistics.
    run.tppSwingFactors.swingKurtosis = float(table.kurtosis);
    run.seatParameters.assign(project.seats().count(), SimulationRun::IndividualSeatParameters());
    for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
        auto const& seat = project.seats().viewByIndex(seatIndex);
        auto const source = table.lookup(seat.name, seat.previousName, seat.useFpResults);
        auto& target = run.seatParameters[seatIndex];
        target.loaded = source.matched;
        target.elasticity = float(source.elasticity);
        target.volatility = float(source.sd);
    }
}

void SimulationPreparation::prepareProminentMinors()
{
	std::size_t seatCount = project.seats().count();
	run.seatProminentMinors.assign(seatCount, {});
	for (int seatIndex = 0; seatIndex < int(seatCount); ++seatIndex) {
		auto const& seat = project.seats().viewByIndex(seatIndex);
		for (auto const& code : seat.prominentMinors) {
			int const partyIndex = project.parties().indexByShortCode(code);
			if (partyIndex == PartyCollection::InvalidIndex) {
				throw Exception(
					"Seat " + seat.name +
					" lists an unknown prominent-minor party code: " +
					code + ".");
			}
			run.seatProminentMinors[seatIndex].push_back(partyIndex);
		}
	}
}

void SimulationPreparation::prepareIndependentLikePreferences()
{
	// Seat files retain the party label of quasi-independents such as Sharkie.
	// Resolve only their explicit preference exception here: lacking a national
	// trend is not sufficient evidence, since ordinary parties such as NXT in
	// 2016 can also lack one. The iteration uses these indices when Greens votes
	// are divided between Labor and a surviving centrist/independent candidate.
	run.seatIndependentLikePreferences.assign(project.seats().count(), {});
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		auto const& seat = project.seats().viewByIndex(seatIndex);
		for (auto const& code : seat.independentLikePreferences) {
			int const partyIndex = project.parties().indexByShortCode(code);
			if (partyIndex == PartyCollection::InvalidIndex || partyIndex < 2 ||
				project.parties().viewByIndex(partyIndex).countsAsMajor()) {
				throw Exception("Seat " + seat.name +
					" requires a known minor-party code in sIndependentLikePreferences: " +
					code + ".");
			}
			run.seatIndependentLikePreferences[seatIndex].push_back(partyIndex);
		}
	}
}

void SimulationPreparation::prepareRunningParties()
{
	std::size_t seatCount = project.seats().count();
	std::string const indAbbrev =
		project.parties().viewByIndex(run.indPartyIndex).abbreviation;
	run.runningParties.assign(seatCount, {});
	run.indCount.assign(seatCount, 0);
	run.othCount.assign(seatCount, 0);
	for (int seatIndex = 0; seatIndex < int(seatCount); ++seatIndex) {
		auto const& seat = project.seats().viewByIndex(seatIndex);
		for (auto const& code : seat.runningParties) {
			auto const asteriskSplit = splitString(code, "*");
			if (asteriskSplit.empty() || asteriskSplit[0].empty()) {
				throw Exception(
					"Seat " + seat.name +
					" has an empty running-party code.");
			}
			auto const& partyCode = asteriskSplit[0];
			if (partyCode != OthersCode &&
				project.parties().idByAbbreviation(partyCode) ==
					Party::InvalidId) {
				throw Exception(
					"Seat " + seat.name +
					" lists an unknown running-party abbreviation: " +
					partyCode + ".");
			}
			run.runningParties[seatIndex].push_back(partyCode);
			if (partyCode == indAbbrev) {
				run.indCount[seatIndex] = asteriskSplit.size();
			}
			else if (partyCode == OthersCode) {
				run.othCount[seatIndex] = asteriskSplit.size();
			}
		}
	}
	// Check once per live forecast so the operator can correct an unintended
	// separate party entry without interrupting counting.
	if (run.isLiveAutomatic()) {
		for (int id : LivePartyMapping::partiesMissingFromSeatLists(project.parties(), run.runningParties)) {
			auto const& party = project.parties().view(id);
			logger << "Warning: " << run.getTermCode() << " lists " << party.name
				<< " (" << party.abbreviation << ") in Parties but in no district's "
				<< "sRunningParties. Check whether to list it in a seat or include it in Others.\n";
		}
	}
}

namespace {
	// The optional election file identifies parties on the current ballot and
	// gives their historical votes on comparable boundaries. Convert each
	// observed party count to a percentage of all formal votes in that sample.
	using GroupedFpPriors = std::map<std::string, std::map<std::string, double>>;
	GroupedFpPriors readGroupedFpPriors(std::istream& input)
	{
		GroupedFpPriors priors;
		if (!input) return priors;
		auto const document = nlohmann::json::parse(input);
		auto const& districts = document.at("districts");
		if (!districts.is_object()) throw std::runtime_error("Expected a districts object.");
		for (auto const& [district, parties] : districts.items()) {
			if (!parties.is_object()) throw std::runtime_error("Expected grouped party codes in " + district);
			for (auto const& [code, counts] : parties.items()) {
				auto const& votes = counts.at("party_votes");
				auto const& formal = counts.at("formal_votes");
				if (code.empty() || !votes.is_number_integer() || !formal.is_number_integer() ||
					formal.get<double>() <= 0 || votes.get<double>() < 0 || votes.get<double>() > formal.get<double>()) {
					throw std::runtime_error("Invalid historical FP counts for " + code + " in " + district);
				}
				priors[district][code] = 100.0 * votes.get<double>() / formal.get<double>();
			}
		}
		return priors;
	}
}

// Resolve ballot sizes and optional evidence for identified parties still
// included in Others. This runs for the main forecast and its calibration and
// live baselines. Only original FP candidate rows establish a past field size.
// Unknown current ballots retain the ordinary historical forecast.
void SimulationPreparation::prepareGroupedFpDistricts()
{
	auto const& path = inputFile(SimulationInputs::File::GroupedFpPriors);
	auto input = run.preparationInputs->open(path);
	GroupedFpPriors priors;
	try {
		priors = readGroupedFpPriors(input);
	}
	catch (std::exception const& error) {
		throw Exception("Invalid grouped FP prior in " + path + ": " + error.what());
	}

	run.groupedFpDistricts.clear();
	for (int index = 0; index < project.seats().count(); ++index) {
		auto const& seat = run.seatLookup.seat(index);
		auto const& previous = run.pastSeatResults[index];
		int const current = run.indCount[index] + run.othCount[index];
		if (!current || previous.turnoutCount <= 0) continue;
		// The field-size comparison was checked in seats without a known
		// prominent independent. A personal campaign has separate evidence.
		bool const ordinary = previous.groupedCandidateCount && !seat.confirmedProminentIndependent && !seat.previousIndRunning &&
			project.parties().idToIndex(seat.incumbent) != run.indPartyIndex;
		double const growth = ordinary ? GroupedOthersFp::ballotGrowthOdds(*previous.groupedCandidateCount, current) : 1.0;
		GroupedOthersFp::District district{index, double(previous.turnoutCount), growth, 0, 0.0, ordinary};
		if (auto it = priors.find(seat.name); it != priors.end()) {
			for (auto const& [code, share] : it->second) {
				// A party can be promoted out of Others in a later project.
				// Its own ballot entry then supplies its only FP estimate.
				auto const& roster = run.runningParties[index];
				int const party = project.parties().indexByShortCode(code);
				if (contains(roster, code) || (party >= 0 &&
					contains(roster, project.parties().viewByIndex(party).abbreviation))) continue;
				++district.knownParties;
				district.knownShareSum += share;
			}
			if (district.knownParties > run.othCount[index]) {
				throw Exception("More grouped party FP priors than party slots in " + seat.name + " (" + path + ")");
			}
		}
		if (ordinary || district.knownParties) run.groupedFpDistricts.push_back(district);
	}
}

bool SimulationPreparation::preparePreferenceModel()
{
	run.preferenceModel.reset();
	run.preferenceCountSummaries.clear();
	run.coalitionMatchupSummaries.clear();
	run.classicTppSummaries.assign(run.isLiveAutomatic() ? project.seats().count() : 0,{});
	run.distributionProjections.clear();
	run.statewidePreferenceSamples.clear();

	// Resolve party and independent identities after roster preparation. The
	// main forecast and supporting runs read the same captured settings. Active
	// mode uses the same count to calibrate odds, generate the pre-count live
	// baseline and report the forecast, so the supporting results describe the
	// same model that will predict the seat winners.
	auto const& fileName = inputFile(SimulationInputs::File::PreferenceModel);
	auto input = run.preparationInputs->open(fileName);
	if (!input && run.preparationInputs->has(SimulationInputs::File::GroupedPreferenceEvidence))
		throw Exception("Grouped candidate preferences require the missing ranked preference file: " + fileName);
	if (!input) return false;
	// Use the project's own ballot roles. South Australia lists One Nation
	// as ON. In the 2022 Victorian replay those candidates belong to Others,
	// while Liberal and National can still meet as separate finalists.
	int oneNation = project.parties().indexByShortCode("ONP");
	if (oneNation < 0) oneNation = project.parties().indexByShortCode("ON");
	std::optional<int> national;
	if (run.natPartyIndex >= 0) national = run.natPartyIndex;
	std::optional<int> separateOneNation;
	if (oneNation >= 0) separateOneNation = oneNation;
	PreferenceModel::Roles const roles{
		Mp::One, Mp::Two, national, run.grnPartyIndex, separateOneNation,
		run.indPartyIndex, EmergingIndIndex, OthersIndex};
	std::vector<PreferenceModel::District> districts;
	districts.reserve(project.seats().count());
	auto const& independentCode = project.parties().viewByIndex(run.indPartyIndex).abbreviation;
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		auto const& seat = run.seatLookup.seat(seatIndex);
		int const incumbent = project.parties().idToIndex(seat.incumbent);
		std::string independentName;
		for (auto const& [candidateName, code] : seat.candidateNames) {
			if (code != independentCode) continue;
			if (!independentName.empty()) {
				// The simulated independent slot identifies a single candidate.
				// An ambiguous list uses the generic independent context.
				independentName.clear();
				break;
			}
			independentName = candidateName;
		}
		// A recorded preference split follows the incumbent shown on the
		// forecast ballot. A party code alone could identify a different
		// candidate, and an ambiguous independent slot uses the general priors.
		auto const& independentLike = run.seatIndependentLikePreferences[seatIndex];
		std::optional<PreferenceModel::District::NamedIncumbent> namedIncumbent;
		if (incumbent == run.indPartyIndex && !independentName.empty()) {
			namedIncumbent = PreferenceModel::District::NamedIncumbent{incumbent, independentName};
		}
		else if (incumbent >= 0 && incumbent != Mp::One && incumbent != Mp::Two &&
			incumbent != run.natPartyIndex && incumbent != run.indPartyIndex) {
			auto const& code = project.parties().viewByIndex(incumbent).abbreviation;
			for (auto const& [candidateName, candidateCode] : seat.candidateNames) {
				if (candidateCode != code) continue;
				if (namedIncumbent) {
					namedIncumbent.reset();
					break;
				}
				namedIncumbent = PreferenceModel::District::NamedIncumbent{incumbent, candidateName};
			}
		}
		// Reuse the seat types already loaded for the other forecast inputs.
		// Only an election opting into geographic Liberal preferences uses
		// this distinction; the ranking model centres it over this seat roster.
		auto const seatType = run.seatTypes[seatIndex];
		bool const regional = seatType == SimulationRun::SeatType::Provincial ||
			seatType == SimulationRun::SeatType::Rural;
		districts.push_back({seat.name, std::move(independentName),
			incumbent == Mp::Two || incumbent == run.natPartyIndex,
			independentLike, std::move(namedIncumbent), regional, {run.othCount[seatIndex], run.indCount[seatIndex]}});
	}
	std::map<std::string, int> partyCodes;
	for (int party = 0; party < project.parties().count(); ++party) {
		partyCodes.emplace(project.parties().viewByIndex(party).abbreviation, party);
	}
	try {
		run.preferenceModel = PreferenceModel::Model::load(input, roles, districts, run.ncPreferenceFlow, partyCodes);
		if (run.preparationInputs->has(SimulationInputs::File::GroupedPreferenceEvidence)) {
			auto grouped = run.preparationInputs->open(inputFile(SimulationInputs::File::GroupedPreferenceEvidence));
			if (!grouped || !run.preferenceModel) throw std::invalid_argument("Grouped candidate preferences require the evidence file and ranked preferences.");
			run.preferenceModel->loadGroupedDonors(grouped, districts, partyCodes);
		}
	}
	catch (std::exception const& error) {
		throw Exception("Invalid preference model in " + fileName + ": " + error.what());
	}
	// A comparison is only needed for the main report. Its supporting runs
	// use the ordinary count so the two main counts can share that forecast.
	if (run.preferenceModel) {
		bool const supportingRun = run.doingBettingOddsCalibrations || run.doingLiveBaselineSimulation;
		bool const disableComparison = supportingRun && !run.preferenceModel->isActive();
		bool const disableLiveTrial = run.preferenceModel->isLiveTrial() && !run.isLiveAutomatic();
		if (disableComparison || disableLiveTrial) run.preferenceModel.reset();
	}
	if (run.preferenceModel) run.preferenceCountSummaries.resize(districts.size());
	return true;
}

void SimulationPreparation::calculateIndEmergenceModifier()
{
	// More independents should be expected to emerge if more new prominent
	// candidates are already confirmed relative to the usual number. Returning
	// candidates are seat-specific evidence, not evidence of wider emergence.
	int numConfirmed = std::count_if(project.seats().begin(), project.seats().end(),
		[](const decltype(project.seats().begin())::value_type& seatPair) {
			return !seatPair.second.previousIndRunning &&
				seatPair.second.confirmedProminentIndependent &&
				seatPair.second.minorViability.contains("IND") &&
				seatPair.second.minorViability.at("IND") >= 0; }
		);
	// Only the sampled date is needed here. A nowcast uses the run's fixed current
	// date; other forecasts retain the projection's possible-date distribution.
	auto const sampleDate = sim.isNowcast() ? run.nowcastDate : Date{};
	int const daysToElection = project.projections().view(
		sim.settings.baseProjection).generateSupportSample(
			project.models(), sampleDate, 0).daysToElection;
	float expectedConfirmed = std::max(float(daysToElection) * -0.02f + 3.5f, 0.0f) * project.seats().count() / 100.0f;
	float const campaignModifier = std::min(
		(float(numConfirmed) + 1.0f) / (expectedConfirmed + 1.0f),
		2.5f);
	// Candidate information is too sparse far from polling day for isolated
	// announcements to imply a nationwide independent wave. Phase in the
	// established modifier smoothly over the final part of the campaign.
	constexpr float PhaseInStartDays = 175.0f;
	constexpr float FullEffectDays = 60.0f;
	float const phaseIn = std::clamp(
		(PhaseInStartDays - float(daysToElection)) /
			(PhaseInStartDays - FullEffectDays),
		0.0f, 1.0f);
	run.indEmergenceModifier =
		1.0f + phaseIn * (campaignModifier - 1.0f);
}

void SimulationPreparation::calculateRegionalProportion()
{
	int regionalSeats = 0;
	for (auto const& seatType : run.seatTypes) {
		if (seatType == SimulationRun::SeatType::Provincial ||
			seatType == SimulationRun::SeatType::Rural) {
			++regionalSeats;
		}
	}
	run.regionalProportion =
		float(regionalSeats) / float(run.seatTypes.size());
}

void SimulationPreparation::initializeGeneralLiveData()
{
	// run.liveSeatTppSwing.resize(project.seats().count(), 0.0f);
	// run.liveSeatTcpCounted.resize(project.seats().count(), 0.0f);
	// run.liveSeatFpSwing.resize(project.seats().count());
	// run.liveSeatFpTransformedSwing.resize(project.seats().count());
	// run.liveSeatFpPercent.resize(project.seats().count());
	// run.liveSeatFpCounted.resize(project.seats().count(), 0.0f);
	// run.liveSeatTcpParties.resize(project.seats().count(), { -1000, -1000 });
	// run.liveSeatTcpSwing.resize(project.seats().count(), 0.0f);
	// run.liveSeatTcpPercent.resize(project.seats().count(), 0.0f);
	// run.liveSeatTcpBasis.resize(project.seats().count(), 0.0f);
	// run.liveSeatTppBasis.resize(project.seats().count(), 0.0f);
	// run.liveSeatPpvcSensitivity.resize(project.seats().count(), 0.0f);
	// run.liveSeatDecVoteSensitivity.resize(project.seats().count(), 0.0f);
	// run.liveEstDecVoteRemaining.resize(project.seats().count(), 0.0f);
	// run.liveRegionSwing.resize(project.regions().count(), 0.0f);
	// run.liveRegionTcpPercentCounted.resize(project.regions().count(), 0.0f);
	// run.liveRegionTppBasis.resize(project.regions().count(), 0.0f);
	// run.liveRegionClassicSeatCount.resize(project.regions().count(), 0.0f);
}
