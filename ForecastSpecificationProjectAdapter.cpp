#include "ForecastSpecificationProjectAdapter.h"

#include "PollingProject.h"
#include "WorkspacePaths.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <iomanip>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <utility>

namespace {
	using Diagnostic = ForecastSpecificationDiagnostic;

	void addError(std::vector<Diagnostic>& diagnostics,
		std::string location, std::string message)
	{
		diagnostics.push_back({ Diagnostic::Severity::Error,
			std::move(location), std::move(message) });
	}

	bool hasErrors(std::vector<Diagnostic> const& diagnostics)
	{
		return std::any_of(diagnostics.begin(), diagnostics.end(),
			[](auto const& diagnostic) {
				return diagnostic.severity == Diagnostic::Severity::Error;
			});
	}

	// Older projects kept a separate column for minor parties now counted in
	// Others. Recognise the exact saved and replacement layouts before moving
	// poll columns or seat references. Custom lists may have different IDs.
	using PartyLayout = std::array<int, 8>; // old index to new index, or -1 for Others
	// A forecast may start publishing a previously grouped minor party during
	// the count. Append its column only when the existing roster is an exact
	// prefix and every new poll column was unused. Older reports carry their
	// own party identities. No historical poll or seat reference is moved.
	bool canAppendParties(PollingProject const& project, ForecastSpecification const& spec)
	{
		int const count = project.parties().count();
		if (count < PartyCollection::NumMajorParties || spec.parties.size() <= size_t(count) ||
			spec.parties.size() > PartyCollection::MaxParties) return false;
		for (int i=0; i<int(spec.parties.size()); ++i) {
			if (spec.parties[i].index != i) return false;
			if (i<count && project.parties().viewByIndex(i).abbreviation != spec.parties[i].abbreviation)
				return false;
		}
		for (auto const& [id,poll] : project.polls())
			for (int i=count; i<int(spec.parties.size()); ++i)
				if (poll.primary[i]!=Poll::NullValue) return false;
		return true;
	}
	std::optional<PartyLayout> oldPartyLayout(PollingProject const& project, ForecastSpecification const& spec)
	{
		if (project.parties().count() != 8 || spec.parties.size() != 5) return {};
		std::array<std::string, 8> oldCodes;
		PartyLayout newIndex;
		if (spec.electionCode == "2026sa") {
			oldCodes = {"ALP","LNP","GRN","SAB","DEM","FF","IND","ON"};
			newIndex = {0,1,2,-1,-1,-1,3,4};
		} else if (spec.electionCode == "2022vic") {
			oldCodes = {"ALP","LNP","GRN","IND","ONP","UAP","DEM","NAT"};
			newIndex = {0,1,2,3,-1,-1,-1,4};
		} else return {};
		for (int i = 0; i < int(oldCodes.size()); ++i) {
			if (project.parties().indexToId(i) != i || project.parties().viewByIndex(i).abbreviation != oldCodes[i])
				return {};
			if (newIndex[i] >= 0) {
				auto const& destination = spec.parties.at(newIndex[i]);
				if (destination.index != newIndex[i] || destination.abbreviation != oldCodes[i]) return {};
			}
		}
		return newIndex;
	}

	void importOldPartyTable(PollingProject& project, PartyLayout const& newIndex, std::vector<Diagnostic>& diagnostics)
	{
		// Moving the surviving parties into their new positions preserves their
		// colours, poll settings and identities across the next save/reopen.
		// Saved forecasts already carry their own party labels and vote shares.
		for (auto const& [id, seat] : project.seats()) {
			// A customised project may have explicitly selected a party that
			// this package removes. Report the seat before changing any records.
			for (int party : {seat.incumbent, seat.challenger, seat.livePartyOne, seat.livePartyTwo, seat.livePartyThree}) {
				if (party != Party::InvalidId && (party < 0 || party >= int(newIndex.size()) || newIndex[party] < 0)) {
					addError(diagnostics, "parties.csv", "cannot match the configured incumbent, challenger or live override in " + seat.name);
					return;
				}
			}
		}
		for (auto& [id, seat] : project.seats()) {
			for (auto field : {&seat.incumbent, &seat.challenger, &seat.challenger2,
				&seat.livePartyOne, &seat.livePartyTwo, &seat.livePartyThree}) {
				if (*field >= 0 && *field < int(newIndex.size())) *field = newIndex[*field];
			}
		}
		for (auto& [id, poll] : project.polls()) {
			// The poll file's Others column excludes separately reported
			// parties. Preserve an unreported residual as missing.
			auto& others = poll.primary[PartyCollection::MaxParties];
			auto const oldPrimary = poll.primary;
			for (int i = 0; i < int(newIndex.size()); ++i) {
				if (newIndex[i] >= 0) poll.primary[newIndex[i]] = oldPrimary[i];
				else if (others >= 0) others += std::max(0.0f, oldPrimary[i]);
			}
		}
		auto& parties = project.parties();
		for (int i = 0; i < int(newIndex.size()); ++i) {
			if (newIndex[i] >= 0 && newIndex[i] != i) parties.replace(newIndex[i], parties.view(i));
		}
		for (int obsolete : {7,6,5}) parties.remove(obsolete);
	}

	std::string diagnosticsText(std::vector<Diagnostic> const& diagnostics)
	{
		std::string message;
		for (auto const& diagnostic : diagnostics) {
			if (diagnostic.severity != Diagnostic::Severity::Error) continue;
			if (!message.empty()) message += '\n';
			message += diagnostic.location + ": " + diagnostic.message;
		}
		return message;
	}

	std::vector<std::string> splitValues(std::string const& text)
	{
		std::vector<std::string> values;
		std::size_t start = 0;
		while (start <= text.size()) {
			auto const separator = text.find(',', start);
			auto const end =
				separator == std::string::npos ? text.size() : separator;
			auto const first = text.find_first_not_of(" \t", start);
			if (first == std::string::npos || first >= end) {
				values.emplace_back();
			}
			else {
				auto const last = text.find_last_not_of(" \t", end - 1);
				values.push_back(text.substr(first, last - first + 1));
			}
			if (separator == std::string::npos) break;
			start = separator + 1;
		}
		return values;
	}

	std::optional<std::vector<float>> parseFloatValues(
		std::string const& text)
	{
		std::vector<float> values;
		for (auto const& value : splitValues(text)) {
			try {
				std::size_t consumed = 0;
				float const parsed = std::stof(value, &consumed);
				if (consumed != value.size() || !std::isfinite(parsed)) {
					return std::nullopt;
				}
				values.push_back(parsed);
			}
			catch (std::exception const&) {
				return std::nullopt;
			}
		}
		return values;
	}

	std::string joinStrings(std::vector<std::string> const& values)
	{
		std::ostringstream output;
		for (std::size_t index = 0; index < values.size(); ++index) {
			if (index) output << ',';
			output << values[index];
		}
		return output.str();
	}

	std::string joinFloats(std::vector<float> const& values)
	{
		std::ostringstream output;
		output << std::setprecision(std::numeric_limits<float>::max_digits10);
		for (std::size_t index = 0; index < values.size(); ++index) {
			if (index) output << ',';
			output << values[index];
		}
		return output.str();
	}

	bool sameFloatValues(std::string const& current,
		std::vector<float> const& configured)
	{
		auto const parsed = parseFloatValues(current);
		return parsed && *parsed == configured;
	}

	Party::RelationType relationType(
		ForecastSpecification::PartyRelationType type)
	{
		switch (type) {
		case ForecastSpecification::PartyRelationType::Supports:
			return Party::RelationType::Supports;
		case ForecastSpecification::PartyRelationType::Coalition:
			return Party::RelationType::Coalition;
		case ForecastSpecification::PartyRelationType::IsPartOf:
			return Party::RelationType::IsPartOf;
		}
		return Party::RelationType::None;
	}

	Simulation::Settings::Mode simulationMode(
		ForecastSpecification::SimulationMode mode)
	{
		return static_cast<Simulation::Settings::Mode>(mode);
	}

	Simulation::Settings::ReportMode reportMode(
		ForecastSpecification::ReportMode mode)
	{
		return static_cast<Simulation::Settings::ReportMode>(mode);
	}

	bool sameProjectionSettings(Projection::Settings const& first,
		Projection::Settings const& second)
	{
		return first.name == second.name &&
			first.baseModel == second.baseModel &&
			first.numIterations == second.numIterations &&
			first.possibleDates == second.possibleDates &&
			first.endDate == second.endDate;
	}

	bool sameSimulationSettings(Simulation::Settings const& first,
		Simulation::Settings const& second)
	{
		return first.name == second.name &&
			first.prevTermCodes == second.prevTermCodes &&
			first.numIterations == second.numIterations &&
			first.live == second.live &&
			first.reportMode == second.reportMode &&
			first.baseProjection == second.baseProjection &&
			first.fedElectionDate == second.fedElectionDate &&
			first.prevElection2pp == second.prevElection2pp &&
			first.forceTpp == second.forceTpp &&
			first.previousResultsUrl == second.previousResultsUrl &&
			first.preloadUrl == second.preloadUrl &&
			first.currentTestUrl == second.currentTestUrl &&
			first.currentRealUrl == second.currentRealUrl &&
			first.currentResultsDirectory == second.currentResultsDirectory;
	}
}

bool ForecastSpecificationProjectApplyResult::valid() const
{
	return !hasErrors(diagnostics);
}

std::string ForecastSpecificationProjectApplyResult::errorMessage() const
{
	return diagnosticsText(diagnostics);
}

ForecastSpecificationProjectConstructionResult::
ForecastSpecificationProjectConstructionResult() = default;

ForecastSpecificationProjectConstructionResult::
~ForecastSpecificationProjectConstructionResult() = default;

ForecastSpecificationProjectConstructionResult::
ForecastSpecificationProjectConstructionResult(
	ForecastSpecificationProjectConstructionResult&&) noexcept = default;

ForecastSpecificationProjectConstructionResult&
ForecastSpecificationProjectConstructionResult::operator=(
	ForecastSpecificationProjectConstructionResult&&) noexcept = default;

bool ForecastSpecificationProjectConstructionResult::valid() const
{
	return project && !hasErrors(diagnostics);
}

std::string ForecastSpecificationProjectConstructionResult::errorMessage() const
{
	return diagnosticsText(diagnostics);
}

ForecastSpecificationProjectApplyResult
ForecastSpecificationProjectAdapter::apply(
	PollingProject& project,
	ForecastSpecification const& specification)
{
	ForecastSpecificationProjectApplyResult result;
	auto requireCount = [&](std::string const& collection, int projectCount,
		std::size_t specificationCount) {
		if (projectCount != int(specificationCount)) {
			addError(result.diagnostics, collection,
				"the project contains " + std::to_string(projectCount) +
				" entries but the forecast specification contains " +
				std::to_string(specificationCount));
		}
	};
	auto const migration = oldPartyLayout(project, specification);
	bool const append = canAppendParties(project,specification);
	if (!migration && !append)
		requireCount("parties.csv", project.parties().count(), specification.parties.size());
	requireCount("regions.csv", project.regions().count(),
		specification.regions.size());
	requireCount("forecast.json.models", project.models().count(),
		specification.models.size());
	requireCount("forecast.json.projections", project.projections().count(),
		specification.projections.size());
	requireCount("forecast.json.simulations", project.simulations().count(),
		specification.simulations.size());
	if (hasErrors(result.diagnostics)) return result;
	if (append) {
		while (project.parties().count() < int(specification.parties.size())) {
			Party added;
			added.colour = Party::createColour(106,86,112);
			project.parties().add(added);
		}
	}
	if (migration) {
		importOldPartyTable(project, *migration, result.diagnostics);
		if (hasErrors(result.diagnostics)) return result;
	}

	for (auto const& party : specification.parties) {
		result.runtimeIds.parties[party.id] =
			project.parties().indexToId(party.index);
	}
	for (auto const& region : specification.regions) {
		result.runtimeIds.regions[region.id] =
			project.regions().indexToId(region.index);
	}
	for (std::size_t index = 0; index < specification.models.size(); ++index) {
		result.runtimeIds.models[specification.models[index].id] =
			project.models().indexToId(int(index));
	}
	for (std::size_t index = 0;
		index < specification.projections.size(); ++index) {
		result.runtimeIds.projections[specification.projections[index].id] =
			project.projections().indexToId(int(index));
	}
	for (std::size_t index = 0;
		index < specification.simulations.size(); ++index) {
		result.runtimeIds.simulations[specification.simulations[index].id] =
			project.simulations().indexToId(int(index));
	}

	// Reference validation is performed while loading the specification. Once
	// these maps exist, malformed input cannot leave a partially configured
	// project.
	project.setElectionName(specification.electionName);
	bool simulationInputsChanged = migration.has_value() || append;
	for (auto const& configured : specification.regions) {
		auto& region = project.regions().access(
			result.runtimeIds.regions.at(configured.id));
		simulationInputsChanged = simulationInputsChanged ||
			region.name != configured.name ||
			region.population != configured.population ||
			region.analysisCode != configured.analysisCode ||
			region.lastElection2pp != configured.previousElectionTpp;
		region.name = configured.name;
		region.population = configured.population;
		region.analysisCode = configured.analysisCode;
		region.lastElection2pp = configured.previousElectionTpp;
	}

	std::map<std::string, std::vector<std::string>> officialCodes;
	for (auto const& code : specification.partyOfficialCodes) {
		officialCodes[code.partyId].push_back(code.officialCode);
	}
	std::map<std::string, std::vector<Party::NcPreferenceFlow>> preferences;
	for (auto const& preference : specification.nonClassicPreferences) {
		preferences[preference.sourcePartyId].push_back({
			{ preference.firstTargetCode, preference.secondTargetCode },
			preference.preferenceToFirst });
	}
	for (auto const& configured : specification.parties) {
		auto const partyId = result.runtimeIds.parties.at(configured.id);
		auto party = project.parties().view(partyId);
		auto const configuredHomeRegion = configured.homeRegionId ?
			project.regions().view(
				result.runtimeIds.regions.at(*configured.homeRegionId)).name :
			"";
		simulationInputsChanged = simulationInputsChanged ||
			party.name != configured.name ||
			party.abbreviation != configured.abbreviation ||
			party.homeRegion != configuredHomeRegion ||
			party.seatTarget != configured.seatTarget ||
			party.ideology != static_cast<int>(configured.ideology) ||
			party.consistency !=
				static_cast<int>(configured.preferenceConsistency) ||
			party.officialCodes != officialCodes[configured.id] ||
			party.ncPreferenceFlow != preferences[configured.id];
		if (configured.index >= PartyCollection::NumMajorParties) {
			auto const configuredRelationType = configured.relation ?
				relationType(configured.relation->type) :
				Party::RelationType::None;
			auto const configuredRelationTarget = configured.relation ?
				result.runtimeIds.parties.at(
					configured.relation->targetPartyId) : 0;
			simulationInputsChanged = simulationInputsChanged ||
				party.relationType != configuredRelationType ||
				party.relationTarget != configuredRelationTarget;
		}
		party.name = configured.name;
		party.abbreviation = configured.abbreviation;
		party.homeRegion = configuredHomeRegion;
		party.seatTarget = configured.seatTarget;
		party.ideology = static_cast<int>(configured.ideology);
		party.consistency =
			static_cast<int>(configured.preferenceConsistency);
		party.officialCodes = officialCodes[configured.id];
		party.ncPreferenceFlow = preferences[configured.id];
		if (configured.relation) {
			party.relationType = relationType(configured.relation->type);
			party.relationTarget = result.runtimeIds.parties.at(
				configured.relation->targetPartyId);
		}
		else {
			party.relationType = Party::RelationType::None;
			party.relationTarget = 0;
		}
		project.parties().replace(partyId, std::move(party));
	}

	std::set<ModelCollection::Id> changedModels;
	for (std::size_t index = 0; index < specification.models.size(); ++index) {
		auto const& configured = specification.models[index];
		auto const modelId = result.runtimeIds.models.at(configured.id);
		auto& model = project.models().access(modelId);
		std::vector<std::string> codes;
		std::vector<float> deviations;
		std::vector<float> samples;
		for (auto const& party : configured.parties) {
			codes.push_back(party.code);
			deviations.push_back(party.preferenceDeviation);
			samples.push_back(party.preferenceSamples);
		}
		bool const behaviourChanged = model.termCode != configured.termCode ||
			splitValues(model.partyCodes) != codes ||
			!sameFloatValues(model.preferenceDeviation, deviations) ||
			!sameFloatValues(model.preferenceSamples, samples);
		if (behaviourChanged) {
			auto const legacyPreferenceFlow = model.preferenceFlow;
			model = StanModel(configured.name, configured.termCode,
				joinStrings(codes));
			model.preferenceFlow = legacyPreferenceFlow;
			model.preferenceDeviation = joinFloats(deviations);
			model.preferenceSamples = joinFloats(samples);
			changedModels.insert(modelId);
		}
		else {
			model.name = configured.name;
			model.termCode = configured.termCode;
			model.partyCodes = joinStrings(codes);
			model.preferenceDeviation = joinFloats(deviations);
			model.preferenceSamples = joinFloats(samples);
		}
	}

	std::set<Projection::Id> changedProjections;
	for (auto const& configured : specification.projections) {
		auto const projectionId =
			result.runtimeIds.projections.at(configured.id);
		auto& projection = project.projections().access(projectionId);
		Projection::Settings settings;
		settings.name = configured.name;
		settings.baseModel =
			result.runtimeIds.models.at(configured.baseModelId);
		settings.numIterations = configured.numIterations;
		settings.endDate = configured.endDate;
		for (auto const& possibleDate : configured.possibleDates) {
			settings.possibleDates.push_back(
				{ possibleDate.date.formatIso(), possibleDate.weight });
		}
		if (!sameProjectionSettings(projection.getSettings(), settings)) {
			projection.replaceSettings(std::move(settings));
			changedProjections.insert(projectionId);
		}
		else if (changedModels.contains(settings.baseModel)) {
			projection.invalidate();
			changedProjections.insert(projectionId);
		}
	}

	for (auto const& configured : specification.simulations) {
		auto& simulation = project.simulations().access(
			result.runtimeIds.simulations.at(configured.id));
		auto settings = simulation.getSettings();
		settings.name = configured.name;
		settings.prevTermCodes =
			specification.electionSettings.previousTermCodes;
		// A saved project's draw count controls the precision and running time
		// of this simulation. A rehearsal and a short replay of the same
		// election can therefore use different counts when opened together.
		settings.live = simulationMode(configured.mode);
		settings.reportMode = reportMode(configured.reportMode);
		settings.baseProjection =
			result.runtimeIds.projections.at(configured.baseProjectionId);
		settings.fedElectionDate =
			specification.electionSettings.federalElectionDate.value_or(Date());
		settings.prevElection2pp =
			specification.electionSettings.previousElectionTpp;
		if (specification.electionSettings.liveSources) {
			auto const& sources =
				*specification.electionSettings.liveSources;
			settings.previousResultsUrl = sources.previousResultsUrl;
			settings.preloadUrl = sources.preloadUrl;
			settings.currentTestUrl = sources.currentTestUrl;
			settings.currentRealUrl = sources.currentRealUrl;
		}
		else {
			settings.previousResultsUrl.clear();
			settings.preloadUrl.clear();
			settings.currentTestUrl.clear();
			settings.currentRealUrl.clear();
		}
		if (!sameSimulationSettings(simulation.getSettings(), settings) ||
			changedProjections.contains(settings.baseProjection) ||
			simulationInputsChanged) {
			simulation.replaceSettings(std::move(settings));
		}
	}

	project.seats().configureImportSource(
		specification.dataSources.seats, true);
	result.applied = true;
	return result;
}

ForecastSpecificationProjectConstructionResult
ForecastSpecificationProjectAdapter::construct(
	ForecastSpecification const& specification,
	WorkspacePaths const& workspacePaths)
{
	ForecastSpecificationProjectConstructionResult result;
	try {
		// Populate placeholders so construction and legacy overlay share exactly
		// the same conversion and reference-mapping path.
		auto project = std::unique_ptr<PollingProject>(
			new PollingProject(workspacePaths));
		for (std::size_t index = 0;
			index < specification.parties.size(); ++index) {
			project->parties().add(Party());
		}
		for (std::size_t index = 0;
			index < specification.regions.size(); ++index) {
			// RegionCollection recalculates weighted values after every add.
			// A positive placeholder population keeps intermediate values finite.
			project->regions().add(Region("", 1, 50.0f, 50.0f));
		}
		for (std::size_t index = 0;
			index < specification.models.size(); ++index) {
			project->models().add(StanModel());
		}
		for (std::size_t index = 0;
			index < specification.projections.size(); ++index) {
			project->projections().add(Projection());
		}
		for (auto const& configured : specification.simulations) {
			// A project created directly from the package has no saved draw
			// counts. Seed each simulation with its own command-line default.
			Simulation::Settings settings;
			settings.numIterations = configured.numIterations;
			project->simulations().add(Simulation(std::move(settings)));
		}

		auto applied = apply(*project, specification);
		result.runtimeIds = std::move(applied.runtimeIds);
		result.diagnostics = std::move(applied.diagnostics);
		if (!applied.valid()) return result;

		project->name = specification.id;
		project->finalizeFileLoading();
		project->seats().importInfo();
		project->valid = true;
		result.project = std::move(project);
	}
	catch (SeatImportException const& exception) {
		addError(result.diagnostics, "forecast.json.data_sources.seats",
			exception.what());
	}
	catch (std::exception const& exception) {
		addError(result.diagnostics, "forecast specification",
			"could not construct the project: " +
			std::string(exception.what()));
	}
	return result;
}
