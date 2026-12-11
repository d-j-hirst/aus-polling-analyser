#include "LivePreparation.h"
#include "LiveInputAdapter.h"
#include "LiveDistrictDistribution.h"
#include "LiveInputHistory.h"
#include "LiveHistoryScope.h"
#include "LiveIndependentMapping.h"
#include "Log.h"

#include "Date.h"
#include "LatestResultsDataRetriever.h"
#include "LiveResultsInput.h"
#include "LiveV2.h"
#include "PollingProject.h"
#include "ResultsDownloader.h"
#include "Simulation.h"
#include "SimulationRun.h"
#include "TurnoutModelIO.h"
#include "Utf16ToUtf8.h"
#include <wx/wfstream.h>
#include <wx/zipstrm.h>

// This file owns automatic-live setup and file acquisition only:
// - validateAutomaticSetup checks configuration and durable support files;
// - parsePreviousResults/parsePreload build the two election structures;
// - downloadLatestResults/acquireCurrentResults select the current feed;
// - parseCurrentResults applies that feed before LiveV2 takes over.
// Jurisdiction-specific XML/JSON interpretation belongs to ElectionData.

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string_view>
#include <vector>

namespace {

std::optional<std::string> fixedWidthDigits(
	std::string_view text,
	size_t offset,
	size_t length)
{
	if (offset > text.size() || text.size() - offset < length) {
		return std::nullopt;
	}
	auto const value = text.substr(offset, length);
	if (!std::ranges::all_of(value, [](unsigned char character) {
		return std::isdigit(character);
	})) {
		return std::nullopt;
	}
	return std::string(value);
}
// The 2026 feed distinguishes three early populations. Its prepared copy of
// the previous results supplies matching comparisons while older Victorian
// replays read the combined Early account published for their feed.
std::string victorianHistoryPath(std::string const& election, std::string const& previous)
{
	return election == "2026vic" ? "forecasts/2026vic/live-inputs/historical-baseline.json"
		: "analysis/Booth Results/" + previous + ".json";
}

void requireLiveInputFile(std::filesystem::path const& path, std::vector<std::string>& missingFiles)
{
	std::error_code error;
	if (!std::filesystem::is_regular_file(path, error)) {
		missingFiles.push_back(LiveResultsInput::pathToUtf8(path));
		return;
	}

	auto const fileSize = std::filesystem::file_size(path, error);
	if (error || fileSize == 0) {
		missingFiles.push_back(LiveResultsInput::pathToUtf8(path));
	}
}

std::filesystem::path currentResultsDirectory(
	Simulation::Settings const& settings)
{
	std::string const configured = settings.currentResultsDirectory.empty() ?
		LiveResultsInput::defaultDirectory() : settings.currentResultsDirectory;
	auto const path = LiveResultsInput::resolveDirectory(configured);
	if (!path.is_absolute()) {
		throw LivePreparation::Exception(
			"The current results directory must be an absolute path: " +
			configured);
	}
	return path.lexically_normal();
}

std::string compactLocalTimestamp()
{
	std::string timestamp;
	for (unsigned char character : Timestamp::now().formatIsoLocal()) {
		if (std::isdigit(character)) timestamp.push_back(char(character));
	}
	return timestamp;
}

std::string cachedUrlFilename(std::string url, std::string const& suffix = ".xml")
{
	return LiveResultsInput::pathToUtf8(LiveResultsInput::cachedSupportFile(std::move(url), suffix));
}

std::string latestFilenameFromListing(std::string const& listing)
{
	auto const end = listing.find_last_not_of(" \t\r\n");
	if (end == std::string::npos) {
		throw LivePreparation::Exception("The current-results directory listing was empty.");
	}
	auto const lineStart = listing.find_last_of("\r\n", end);
	auto const tokenStart = listing.find_last_of(" \t", end);
	auto const start = tokenStart != std::string::npos &&
		(lineStart == std::string::npos || tokenStart > lineStart) ?
		tokenStart + 1 : (lineStart == std::string::npos ? 0 : lineStart + 1);
	return listing.substr(start, end - start + 1);
}

std::optional<std::string> timestampBeforeExtension(std::string const& filename)
{
	auto const dotOffset = filename.rfind('.');
	if (dotOffset == std::string::npos || dotOffset < 14) return std::nullopt;
	return fixedWidthDigits(filename, dotOffset - 14, 14);
}

constexpr int LiveArchiveDaysBeforeElection = 14;
constexpr int LiveArchiveDaysAfterElection = 42;

bool isLiveArchiveDate(Date date, Date electionDate)
{
	return date.isValid() && electionDate.isValid() &&
		date >= electionDate - LiveArchiveDaysBeforeElection &&
		date <= electionDate + LiveArchiveDaysAfterElection;
}

std::optional<std::string> ecsaCompactUpdateTimestamp(
	tinyxml2::XMLDocument const& document)
{
	auto const* root = document.FirstChildElement("HouseOfAssemblyDetail");
	auto const* updateElement = root ?
		root->FirstChildElement("last_updated") : nullptr;
	char const* updateText = updateElement ? updateElement->GetText() : nullptr;
	if (!updateText) return std::nullopt;

	std::string digits;
	for (unsigned char character : std::string(updateText)) {
		if (std::isdigit(character)) digits.push_back(char(character));
	}
	if (digits.size() != 14 ||
		!Timestamp::parseCompactLocal(digits).has_value()) {
		return std::nullopt;
	}
	return digits;
}

nlohmann::json loadLiveJson(std::string const& filename)
{
	std::ifstream file(filename);
	if (!file) {
		throw LivePreparation::Exception("Could not open required live input file: " + filename);
	}

	try {
		return nlohmann::json::parse(file);
	}
	catch (nlohmann::json::parse_error const& e) {
		throw LivePreparation::Exception("Could not parse required live input file " +
			filename + ": " + e.what());
	}
}

void loadLiveXml(tinyxml2::XMLDocument& document, std::string const& filename)
{
	if (document.LoadFile(filename.c_str()) != tinyxml2::XML_SUCCESS) {
		throw LivePreparation::Exception("Could not load required live input file " +
			filename + ": " + document.ErrorStr());
	}
}

}

LivePreparation::LivePreparation(PollingProject& project, Simulation& sim, SimulationRun& run)
	: project(project), sim(sim), run(run),
	previousElection(run.getTermCode()), currentElection(run.getTermCode())
{
}

void LivePreparation::validateAutomaticSetup(PollingProject const& project, Simulation const& sim,
    std::optional<LiveResultsInput::CurrentFile> const& snapshot, bool waitingForDelivery)
{
	auto const& settings = sim.getSettings();
	auto const& projection = project.projections().view(settings.baseProjection);
	std::string const termCode = projection.getBaseModel(project.models()).getTermCode();
	if (termCode.size() < 5) {
		throw Exception("The base model has an invalid election code: " + termCode);
	}
	if (settings.prevTermCodes.empty()) {
		throw Exception("No previous election code has been configured.");
	}

	std::string const regionCode = termCode.substr(4);
	if (waitingForDelivery && regionCode == "nsw")
		throw Exception("Folder watching for NSW needs a validated snapshot identity reader before it can be enabled.");
	std::string const previousTermCode = settings.prevTermCodes.front();
	std::vector<std::string> missingFiles;
	// The count prior is a normal live-election input. Report a missing one in
	// setup validation, before downloading feeds or constructing the live model.
	requireLiveInputFile(TurnoutModelIO::priorPath(project.paths().root(), termCode), missingFiles);
	if (regionCode == "vic") {
		if (termCode == "2026vic")
			requireLiveInputFile(TurnoutModelIO::priorPath(project.paths().root(),termCode).parent_path()/"evc-centres.json", missingFiles);
		requireLiveInputFile("downloads/" + termCode + "_candidates.xml", missingFiles);
		requireLiveInputFile("downloads/" + termCode + "_booths.xml", missingFiles);
		requireLiveInputFile(victorianHistoryPath(termCode, previousTermCode), missingFiles);
		if (auto path = LiveFederalDeclarations::inputPath(project.paths().root(),termCode))
			requireLiveInputFile(*path, missingFiles);
	}
	else if (regionCode == "nsw" || regionCode == "qld") {
		requireLiveInputFile("downloads/" + termCode + "_zeros.xml", missingFiles);
		requireLiveInputFile("analysis/Booth Results/" + previousTermCode + ".json", missingFiles);
	}
	else if (regionCode == "wa") {
		if (termCode == "2025wa")
			requireLiveInputFile("forecasts/2025wa/live-inputs/historical-baseline.json", missingFiles);
		requireLiveInputFile("downloads/" + termCode + "_candidates_prev.xml", missingFiles);
		requireLiveInputFile("downloads/" + termCode + "_booths_prev.xml", missingFiles);
		requireLiveInputFile("downloads/" + termCode + "_results_prev.xml", missingFiles);
		requireLiveInputFile("downloads/" + termCode + "_candidates_current.xml", missingFiles);
		requireLiveInputFile("downloads/" + termCode + "_booths_current.xml", missingFiles);
	}
	else if (regionCode == "sa") {
		requireLiveInputFile("downloads/" + termCode + "_zeros.xml", missingFiles);
		requireLiveInputFile("analysis/Booth Results/" + previousTermCode + ".json", missingFiles);
	}
	else if (regionCode == "fed") {
		if (settings.previousResultsUrl.empty()) {
			throw Exception("No previous-results URL has been configured.");
		}
		if (settings.preloadUrl.empty()) {
			throw Exception("No preload URL has been configured.");
		}
		if (auto files = LiveResultsInput::localPreloadFiles(settings.preloadUrl)) {
			requireLiveInputFile(files->results, missingFiles);
			requireLiveInputFile(files->pollingPlaces, missingFiles);
		}
		else if (waitingForDelivery) {
			requireLiveInputFile(LiveResultsInput::cachedSupportFile(settings.preloadUrl),missingFiles);
			requireLiveInputFile(LiveResultsInput::cachedSupportFile(settings.preloadUrl,"@polling_places.xml"),missingFiles);
		}
		if (waitingForDelivery) {
			auto previous = settings.previousResultsUrl.starts_with("local:")
				? LiveResultsInput::pathFromUtf8(settings.previousResultsUrl.substr(6))
				: LiveResultsInput::cachedSupportFile(settings.previousResultsUrl);
			requireLiveInputFile(previous,missingFiles);
		}
		if (!waitingForDelivery && !snapshot && settings.currentRealUrl.empty() && settings.currentTestUrl.empty()) {
			throw Exception("No current-results URL has been configured.");
		}
	}
	else {
		throw Exception("Automatic live preparation is not supported for region code " + regionCode + ".");
	}

	auto const* activeCurrentSource = &settings.currentRealUrl;
	if (regionCode == "fed" && settings.currentRealUrl.empty()) {
		activeCurrentSource = &settings.currentTestUrl;
	}
	if (!waitingForDelivery && !snapshot && activeCurrentSource->starts_with("local:")) {
		requireLiveInputFile(
			"downloads/" + activeCurrentSource->substr(6), missingFiles);
	}

	if (snapshot) requireLiveInputFile(snapshot->path, missingFiles);

	if (!missingFiles.empty()) {
		std::string message = "The live simulation is not set up for " + termCode +
			". Missing required file";
		message += missingFiles.size() == 1 ? ":\n" : "s:\n";
		for (auto const& filename : missingFiles) {
			message += filename + "\n";
		}
		throw Exception(message);
	}

	if (!waitingForDelivery && !snapshot && regionCode != "fed" && settings.currentRealUrl.empty()) {
		auto const inputDirectory = currentResultsDirectory(settings);
		std::error_code directoryError;
		if (!std::filesystem::is_directory(inputDirectory, directoryError)) {
			throw Exception(
				"The configured current results directory could not be opened: " +
				LiveResultsInput::pathToUtf8(inputDirectory));
		}
		if (!LiveResultsInput::findCurrentFile(
			inputDirectory, regionCode, termCode)) {
			throw Exception("No current-results file for " + regionCode +
				" was found in the configured directory: " +
				LiveResultsInput::pathToUtf8(inputDirectory));
		}
	}
}

void LivePreparation::loadEcsaXmlDocument(tinyxml2::XMLDocument& document, std::string const& filename) const
{
	try {
		XmlEncoding::loadUtf16AwareXmlDocument(document, filename);
	}
	catch (std::runtime_error const& e) {
		throw Exception("Failed to load ECSA XML file: " + filename + " (" + e.what() + ")");
	}
}

void LivePreparation::prepareLiveAutomatic()
{
	downloadPreviousResults();
	parsePreviousResults();
	downloadPreload();
	parsePreload();
	downloadPollingPlaces();
	parsePollingPlaces();
	if (run.getSnapshotInput()) {
		acquireSnapshot(*run.getSnapshotInput());
	}
	else if (sim.settings.currentRealUrl.size()) {
		downloadLatestResults();
	}
	else {
		acquireCurrentResults();
	}
	parseCurrentResults();
	applyConfiguredCandidateIdentities();
	auto turnoutInput = prepareCurrentInput();
	run.liveElection = std::make_unique<LiveV2::Election>(previousElection, currentElection, project, sim, run,
		std::move(turnoutInput), std::move(preferenceHistory), std::move(pairPreferenceHistory),
		std::move(revisedCoalitionFlowHistory));
	recordCountedOutcomes();
}

void LivePreparation::applyConfiguredCandidateIdentities()
{
	// Candidate-name configuration can deliberately represent one registered-
	// party campaign as IND without grouping its party's other candidates with
	// it. Resolve that identity after source parsing and before recovery rebuilds
	// the derived party accounts. Original source counts/history retain their
	// commission candidate IDs; previous-election affiliations are untouched.
	LiveIndependentMapping::NamesBySeat namedIndependents;
	for (auto const& [seatId, seat] : project.seats()) {
		(void)seatId;
		for (auto const& [candidateName, partyCode] : seat.candidateNames)
			if (partyCode == "IND") namedIndependents[seat.name].push_back(candidateName);
	}
	for (int candidateId : LiveIndependentMapping::apply(currentElection, namedIndependents))
		logger << "Treating configured candidate " << currentElection.candidates.at(candidateId).name
			<< " as an independent for this live forecast\n";
}

LiveInputRecovery::Snapshot LivePreparation::readSnapshot(PollingProject& project, Simulation& sim,
    LiveResultsInput::CurrentFile const& snapshot)
{
    // Parsing may set the report's date label. Keep this work private: a bad or
    // skipped feed must not relabel the last successfully calculated forecast.
    auto privateSimulation = sim.copyForLiveRun();
    SimulationRun ingestion(project, privateSimulation, false, false, snapshot);
    auto term = project.projections().view(sim.getSettings().baseProjection).getBaseModel(project.models()).getTermCode();
    ingestion.yearCode = term.substr(0,4);
    ingestion.regionCode = term.substr(4);
    LivePreparation preparation(project, privateSimulation, ingestion);
    TurnoutModelIO::Artifact prior;
    try {
        preparation.downloadPreload();
        preparation.parsePreload();
        preparation.downloadPollingPlaces();
        preparation.parsePollingPlaces();
        prior = TurnoutModelIO::loadForElection(project.paths().root(), term);
    } catch (std::exception const& error) {
        throw LiveResultsInput::ProcessingError(std::string("Cannot prepare live supporting inputs: ")+error.what());
    }
    preparation.acquireSnapshot(snapshot);
    preparation.parseCurrentResults();
    // Both ingestion and normal forecasting must identify a configured
    // quasi-independent identically, or that candidate's retained counts would
    // be discarded as belonging to a different contest on the next forecast.
    preparation.applyConfiguredCandidateIdentities();
    return LiveInputAdapter::identify(preparation.currentElection, prior,
        LiveInputRecovery::fingerprint(preparation.xmlFilename));
}

void LivePreparation::recordCountedOutcomes()
{
	// Usually each seat supplies a positive measured completion percentage. An
	// unreported/recovered-to-unavailable account must also replace its displayed
	// current outcome, rather than leaving a stale earlier percentage on screen.
	// The run transaction retains the entire old outcome list if calculation fails.
	for (int seatIndex = 0; seatIndex < project.seats().count(); ++seatIndex) {
		auto seat = project.seats().viewByIndex(seatIndex);
		project.outcomes().add(Outcome(
			seatIndex,
			run.liveElection->getSeatEstimatedTppSwing(seat.name),
			run.liveElection->getSeatFpCompletion(seat.name) * 100.0f,
			run.liveElection->getSeatTcpCompletion(seat.name) * 100.0f,
			0,
			40,
			run.liveElection->getSeatRawTppSwing(seat.name)
		));
	}
}

void LivePreparation::downloadPreviousResults()
{
	if (run.regionCode != "fed") return;
	ResultsDownloader resultsDownloader;
	std::string mangledName = sim.settings.previousResultsUrl;
	if (mangledName.starts_with("local:")) {
		xmlFilename = mangledName.substr(6);
		return;
	}
	mangledName = cachedUrlFilename(mangledName);
	std::filesystem::path mangledPath(mangledName);
	if (std::filesystem::exists(mangledPath)) {
		logger << "Already found previous results file at: " << mangledName << "\n";
		xmlFilename = mangledName;
	}
	else {
		xmlFilename = resultsDownloader.loadZippedFile(sim.settings.previousResultsUrl, mangledName);
		logger << "Downloaded file: " << sim.settings.previousResultsUrl << "\n";
		logger << "and saved it as: " << mangledName << "\n";
	}
}

void LivePreparation::parsePreviousResults()
{
	std::string prevTermCode = sim.settings.prevTermCodes.at(0);
	if (run.regionCode == "fed") {
		loadLiveXml(xml, xmlFilename);
		previousElection = Results2::Election::createAec(xml, prevTermCode);
	}
	else if (run.regionCode == "vic") {
		tinyxml2::XMLDocument candidatesXml;
		loadLiveXml(candidatesXml, "downloads/" + getTermCode() + "_candidates.xml");
		tinyxml2::XMLDocument boothsXml;
		loadLiveXml(boothsXml, "downloads/" + getTermCode() + "_booths.xml");
		nlohmann::json resultsJson = loadLiveJson(victorianHistoryPath(getTermCode(), prevTermCode));
		// The historical reader needs predecessor names while linking shared
		// venue names to current IDs. Supplying them only later to LiveV2 cannot
		// recover a historical booth that the reader left unattached here.
		std::map<std::string, std::string> previousSeatNames;
		for (auto const& [seatId, seat] : project.seats()) {
			(void)seatId;
			if (!seat.previousName.empty()) previousSeatNames[seat.name] = seat.previousName;
		}
		previousElection = Results2::Election::createVec(resultsJson, candidatesXml, boothsXml, prevTermCode, previousSeatNames);
	}
	else if (run.regionCode == "nsw") {
		tinyxml2::XMLDocument zerosXml;
		loadLiveXml(zerosXml, "downloads/" + getTermCode() + "_zeros.xml");
		nlohmann::json resultsJson = loadLiveJson("analysis/Booth Results/" + prevTermCode + ".json");
		previousElection = Results2::Election::createNswec(resultsJson, zerosXml, prevTermCode);
	}
	else if (run.regionCode == "qld") {
		tinyxml2::XMLDocument zerosXml;
		loadLiveXml(zerosXml, "downloads/" + getTermCode() + "_zeros.xml");
		nlohmann::json resultsJson = loadLiveJson("analysis/Booth Results/" + prevTermCode + ".json");
		previousElection = Results2::Election::createQec(resultsJson, zerosXml, prevTermCode);
	}
	else if (run.regionCode == "wa") {
		tinyxml2::XMLDocument candidatesXml;
		loadLiveXml(candidatesXml, "downloads/" + getTermCode() + "_candidates_prev.xml");
		tinyxml2::XMLDocument boothsXml;
		loadLiveXml(boothsXml, "downloads/" + getTermCode() + "_booths_prev.xml");
		previousElection = Results2::Election::createWaec(candidatesXml, boothsXml, prevTermCode);
		tinyxml2::XMLDocument resultsXml;
		loadLiveXml(resultsXml, "downloads/" + getTermCode() + "_results_prev.xml");
		previousElection.update(resultsXml, Results2::Election::Format::WAEC);
		if (getTermCode() == "2025wa")
			previousElection.loadWaecBaseline(loadLiveJson("forecasts/2025wa/live-inputs/historical-baseline.json"));
	}
	else if (run.regionCode == "sa") {
		tinyxml2::XMLDocument zerosXml;
		loadEcsaXmlDocument(zerosXml, "downloads/" + getTermCode() + "_zeros.xml");
		nlohmann::json resultsJson = loadLiveJson("analysis/Booth Results/" + prevTermCode + ".json");
		previousElection = Results2::Election::createEcsa(resultsJson, zerosXml, prevTermCode);
	}
}

void LivePreparation::downloadPreload()
{
	if (run.regionCode != "fed") return;
	// Remote preloads retain the normal cache/download path below. A local
	// normalized roster is read explicitly, without impersonating that cache.
	if (auto files = LiveResultsInput::localPreloadFiles(sim.settings.preloadUrl)) {
		xmlFilename = LiveResultsInput::pathToUtf8(files->results);
		return;
	}
	ResultsDownloader resultsDownloader;
	std::string mangledName = cachedUrlFilename(sim.settings.preloadUrl);
	std::filesystem::path mangledPath(mangledName);
	xmlFilename = mangledName;
	if (std::filesystem::exists(mangledPath)) {
		logger << "Already found preload file at: " << mangledName << "\n";
	}
	else {
		xmlFilename = resultsDownloader.loadZippedFile(sim.settings.preloadUrl, mangledName);
		logger << "Downloaded file from: " << sim.settings.preloadUrl << "\n";
		logger << "and saved preload data as: " << mangledName << "\n";
	}
}

void LivePreparation::parsePreload()
{
	if (run.regionCode == "fed") {
		loadLiveXml(xml, xmlFilename);
		currentElection = Results2::Election::createAec(xml, run.getTermCode());
	}
	else if (run.regionCode == "vic") {
		tinyxml2::XMLDocument candidatesXml;
		loadLiveXml(candidatesXml, "downloads/" + getTermCode() + "_candidates.xml");
		tinyxml2::XMLDocument boothsXml;
		loadLiveXml(boothsXml, "downloads/" + getTermCode() + "_booths.xml");
		currentElection = Results2::Election::createVec(candidatesXml, boothsXml, run.getTermCode());
	}
	else if (run.regionCode == "nsw") {
		tinyxml2::XMLDocument zerosXml;
		loadLiveXml(zerosXml, "downloads/" + getTermCode() + "_zeros.xml");
		currentElection = Results2::Election::createNswec(nlohmann::json(), zerosXml, run.getTermCode());
	}
	else if (run.regionCode == "qld") {
		tinyxml2::XMLDocument zerosXml;
		loadLiveXml(zerosXml, "downloads/" + getTermCode() + "_zeros.xml");
		currentElection = Results2::Election::createQec(nlohmann::json(), zerosXml, run.getTermCode());
	}
	else if (run.regionCode == "wa") {
		tinyxml2::XMLDocument candidatesXml;
		loadLiveXml(candidatesXml, "downloads/" + getTermCode() + "_candidates_current.xml");
		tinyxml2::XMLDocument boothsXml;
		loadLiveXml(boothsXml, "downloads/" + getTermCode() + "_booths_current.xml");
		currentElection = Results2::Election::createWaec(candidatesXml, boothsXml, run.getTermCode());
	}
	else if (run.regionCode == "sa") {
		tinyxml2::XMLDocument zerosXml;
		loadEcsaXmlDocument(zerosXml, "downloads/" + getTermCode() + "_zeros.xml");
		currentElection = Results2::Election::createEcsa(nlohmann::json(), zerosXml, run.getTermCode());
	}
}

void LivePreparation::downloadPollingPlaces()
{
	// Polling places data contains location data that is used to estimate
	// votes for booths that don't have a previous-election match.
	if (run.regionCode != "fed") return;
	if (auto files = LiveResultsInput::localPreloadFiles(sim.settings.preloadUrl)) {
		xmlFilename = LiveResultsInput::pathToUtf8(files->pollingPlaces);
		return;
	}
	ResultsDownloader resultsDownloader;
	std::string mangledName = cachedUrlFilename(
		sim.settings.preloadUrl, "@polling_places.xml");
	std::filesystem::path mangledPath(mangledName);
	xmlFilename = mangledName;
	if (std::filesystem::exists(mangledPath)) {
		logger << "Already found preload file at: " << mangledName << "\n";
	}
	else {
		xmlFilename = resultsDownloader.loadZippedFile(sim.settings.preloadUrl, mangledName, true);
		logger << "Downloaded file from: " << sim.settings.preloadUrl << "\n";
		logger << "and saved polling places data as: " << mangledName << "\n";
	}
}

void LivePreparation::parsePollingPlaces()
{
	if (run.regionCode == "fed") {
		loadLiveXml(xml, xmlFilename);
		currentElection.updateAecPollingPlaces(xml);
	}
}

void LivePreparation::downloadLatestResults()
{
	if (sim.settings.currentRealUrl.starts_with("local:")) {
		xmlFilename = "downloads/" + sim.settings.currentRealUrl.substr(6);
		if (auto timestamp = timestampBeforeExtension(xmlFilename)) {
			sim.latestReport.dateCode = *timestamp;
		}
		return;
	}
	ResultsDownloader resultsDownloader;
	std::string directoryListing;
	resultsDownloader.loadUrlToString(sim.settings.currentRealUrl, directoryListing);
	std::string const latestFileName = latestFilenameFromListing(directoryListing);
	std::string latestUrl = sim.settings.currentRealUrl + latestFileName;
	xmlFilename = resultsDownloader.loadZippedFile(latestUrl, LatestResultsDataRetriever::UnzippedFileName);
	logger << "Downloaded file: " << latestUrl << "\n";
	logger << "and saved it as: " << xmlFilename << "\n";

	auto const timestamp = timestampBeforeExtension(latestUrl);
	if (!timestamp) {
		throw Exception("The latest current-results filename does not contain the expected 14-digit timestamp: " + latestFileName);
	}
	sim.latestReport.dateCode = *timestamp;
}

void LivePreparation::acquireSnapshot(LiveResultsInput::CurrentFile const& snapshot)
{
	// Replay selects exactly one local capture. Archive members are streamed to
	// a private working XML, never extracted by their paths or through C:\a.
	auto working = project.paths().resolve("downloads/snapshot-input-" + run.getTermCode() + ".xml");
	if (!LiveHistoryScope::active.empty()) working = LiveHistoryScope::active/"working-input.xml";
	std::filesystem::create_directories(working.parent_path());
	auto extension = snapshot.path.extension().string();
	std::transform(extension.begin(), extension.end(), extension.begin(),
		[](unsigned char c) { return char(std::tolower(c)); });
	if (extension == ".zip") {
		wxFileInputStream input(wxString::FromUTF8(LiveResultsInput::pathToUtf8(snapshot.path)));
		if (!input.IsOk()) throw LiveResultsInput::ProcessingError("Could not open the retained snapshot archive.");
		wxZipInputStream zip(input);
		bool found = false;
		while (auto entry = std::unique_ptr<wxZipEntry>(zip.GetNextEntry())) {
			auto name = entry->GetName().ToStdString();
			if (!LiveResultsInput::isSnapshotResultsXml(name, run.regionCode)) continue;
			if (found) throw Exception("The snapshot archive contains more than one detailed results XML.");
			wxFileOutputStream output(wxString::FromUTF8(LiveResultsInput::pathToUtf8(working)));
			if (!output.IsOk()) throw LiveResultsInput::ProcessingError("Could not write the snapshot working XML.");
			zip.Read(output);
			if (!output.IsOk() || !output.Close())
				throw LiveResultsInput::ProcessingError("Could not finish writing the snapshot working XML.");
			if (zip.GetLastError() != wxSTREAM_EOF)
				throw Exception("Could not read the snapshot results XML completely.");
			found = true;
		}
		if (!found) throw Exception("The snapshot archive has no detailed results XML.");
	}
	else std::filesystem::copy_file(snapshot.path, working, std::filesystem::copy_options::overwrite_existing);
	xmlFilename = LiveResultsInput::pathToUtf8(working);
	if (run.regionCode == "sa") loadEcsaXmlDocument(xml, xmlFilename);
	else {
		loadLiveXml(xml, xmlFilename);
		auto format = run.regionCode == "qld" ? Results2::Election::Format::QEC :
			run.regionCode == "vic" ? Results2::Election::Format::VEC :
			run.regionCode == "wa" ? Results2::Election::Format::WAEC : Results2::Election::Format::AEC;
		if (!currentElection.matchesSnapshotElection(xml, format))
			throw Exception("The snapshot election identifier does not match the configured preload.");
	}
	if (snapshot.timestamp)
		sim.latestReport.dateCode = snapshot.timestamp->size() == 12 ? "20" + *snapshot.timestamp : *snapshot.timestamp;
	if (run.regionCode == "wa") waObservationTime = LiveResultsInput::waObservationTime(snapshot);
}

void LivePreparation::acquireCurrentResults()
{
	ResultsDownloader resultsDownloader;
	if (run.regionCode == "fed") {
		if (sim.settings.currentTestUrl.starts_with("local:")) {
			xmlFilename = "downloads/" + sim.settings.currentTestUrl.substr(6);
			if (auto timestamp = timestampBeforeExtension(xmlFilename)) {
				sim.latestReport.dateCode = *timestamp;
			}
			return;
		}

		std::string mangledName = cachedUrlFilename(sim.settings.currentTestUrl);
		std::filesystem::path mangledPath(mangledName);
		if (std::filesystem::exists(mangledPath)) {
			logger << "Already found current test file at: " << mangledName << "\n";
		}
		else {
			resultsDownloader.loadZippedFile(sim.settings.currentTestUrl, mangledName);
			logger << "Downloaded file: " << sim.settings.currentTestUrl << "\n";
			logger << "and saved it as: " << mangledName << "\n";
		}
		xmlFilename = mangledName;

		auto const timestamp = timestampBeforeExtension(sim.settings.currentTestUrl);
		if (!timestamp) {
			throw Exception("The current test-results filename does not contain the expected 14-digit timestamp.");
		}
		sim.latestReport.dateCode = *timestamp;
	}
	else {
		auto const inputDirectory = currentResultsDirectory(sim.settings);
		std::error_code directoryError;
		if (!std::filesystem::is_directory(inputDirectory, directoryError)) {
			throw Exception(
				"The configured current results directory could not be opened: " +
				LiveResultsInput::pathToUtf8(inputDirectory));
		}
		auto const selected = LiveResultsInput::findCurrentFile(
			inputDirectory, run.regionCode, run.getTermCode());
		if (!selected) {
			throw Exception("No current-results file for " + run.regionCode +
				" was found in the configured directory: " +
				LiveResultsInput::pathToUtf8(inputDirectory));
		}
		auto const& selectedPath = selected->path;
		if (run.regionCode == "wa") waObservationTime = LiveResultsInput::waObservationTime(*selected);
		if (selected->timestamp) {
			sim.latestReport.dateCode = *selected->timestamp;
		}

		xmlFilename = "downloads/" + run.getTermCode() + "_latest.xml";
		if (run.regionCode == "sa") {
			std::filesystem::copy_file(selectedPath, xmlFilename,
				std::filesystem::copy_options::overwrite_existing);
			// Replay snapshots are always usable, but only genuine live-period
			// feeds are archived as at-the-time captures.
			auto const electionDate = project.projections().view(
				sim.settings.baseProjection).getSettings().endDate;
			tinyxml2::XMLDocument archiveXml;
			loadEcsaXmlDocument(archiveXml, xmlFilename);
			auto const updateTimestamp = ecsaCompactUpdateTimestamp(archiveXml);
			if (updateTimestamp) {
				sim.latestReport.dateCode = *updateTimestamp;
			}
			bool const archiveCurrent = isLiveArchiveDate(
				Date::todayLocal(), electionDate) && updateTimestamp &&
				isLiveArchiveDate(
					Timestamp::parseCompactLocal(*updateTimestamp)->localDate(),
					electionDate);
			if (archiveCurrent) {
				auto const archivedPath = inputDirectory /
					("el" + run.getTermCode().substr(0, 4) +
						updateTimestamp->substr(2) + ".xml");
				if (!std::filesystem::exists(archivedPath)) {
					std::filesystem::copy_file(selectedPath, archivedPath);
					logger << "Archived SA results file as: " <<
						LiveResultsInput::pathToUtf8(archivedPath) << "\n";
				}
			}
		}
		else if (run.regionCode == "wa") {
			auto const electionDate = project.projections().view(
				sim.settings.baseProjection).getSettings().endDate;
			if (isLiveArchiveDate(Date::todayLocal(), electionDate)) {
				auto archiveName = selectedPath.filename().native();
				auto const marker =
					std::filesystem::path("LA VERBOSE RESULTS").native();
				auto const markerOffset = archiveName.find(marker);
				auto const timestamp = compactLocalTimestamp();
				if (markerOffset != std::string::npos && timestamp.size() == 14) {
					archiveName.replace(markerOffset, marker.size(),
						std::filesystem::path(timestamp.substr(2)).native());
					auto const archivedPath = selectedPath.parent_path() /
						std::filesystem::path(archiveName);
					if (std::filesystem::copy_file(selectedPath, archivedPath,
						std::filesystem::copy_options::skip_existing)) {
						logger << "Archived WA results file as: " <<
							LiveResultsInput::pathToUtf8(archivedPath) << "\n";
					}
				}
			}
			std::filesystem::copy_file(selectedPath, xmlFilename,
				std::filesystem::copy_options::overwrite_existing);
		}
		else {
			// The existing extractor invokes PowerShell. Stage the selected ZIP
			// under an ASCII repository path so custom paths with spaces or
			// Unicode characters remain safe.
			std::filesystem::path const stagedArchive =
				"downloads/TempCurrentResults.zip";
			std::filesystem::copy_file(selectedPath, stagedArchive,
				std::filesystem::copy_options::overwrite_existing);
			try {
				resultsDownloader.unzipFile(
					stagedArchive.string(), xmlFilename);
			}
			catch (...) {
				std::error_code removeError;
				std::filesystem::remove(stagedArchive, removeError);
				throw;
			}
			std::error_code removeError;
			std::filesystem::remove(stagedArchive, removeError);
		}
		logger << "Prepared current results from: " <<
			LiveResultsInput::pathToUtf8(selectedPath) <<
			"\nSaved current results as: " << xmlFilename << "\n";
	}
}

void LivePreparation::parseCurrentResults()
{
	if (run.regionCode == "sa") {
		// ECSA's XML files are UTF-16 encoded, so we need to use a special function to load them
		loadEcsaXmlDocument(xml, xmlFilename);
	}
	else {
		loadLiveXml(xml, xmlFilename);
	}
	Results2::Election::Format format;
	if (run.regionCode == "fed") format = Results2::Election::Format::AEC;
	else if (run.regionCode == "vic") format = Results2::Election::Format::VEC;
	else if (run.regionCode == "nsw") format = Results2::Election::Format::NSWEC;
	else if (run.regionCode == "qld") format = Results2::Election::Format::QEC;
	else if (run.regionCode == "wa") format = Results2::Election::Format::WAEC;
	else if (run.regionCode == "sa") format = Results2::Election::Format::ECSA;
	else format = Results2::Election::Format::AEC;
	auto const expectedEvent = currentElection.id;
	currentElection.updateLive(xml, format);
	if (run.regionCode == "wa") {
		currentElection.sourceTime = waObservationTime;
		std::string code;
		for (unsigned char character : waObservationTime) if (std::isdigit(character)) code += char(character);
		sim.latestReport.dateCode = code;
	}
	if (expectedEvent && currentElection.id != expectedEvent)
		throw Exception("The current feed identifies a different election from its preload.");
	// A fixed local AEC replay filename has no capture timestamp. Label the
	// report with the parsed feed's own clock, including when a cached report
	// already contains a date from a different snapshot. This also makes live
	// AEC report labels agree with the source time used by the turnout updater.
	if (run.regionCode == "fed" && !currentElection.sourceTime.empty()) {
		std::string sourceCode;
		for (unsigned char character : currentElection.sourceTime.substr(0, 19)) {
			if (std::isdigit(character)) sourceCode.push_back(char(character));
		}
		if (!Timestamp::parseCompactLocal(sourceCode)) {
			throw Exception("The AEC feed has an invalid Created timestamp: " +
				currentElection.sourceTime);
		}
		sim.latestReport.dateCode = sourceCode;
	}
}

std::string LivePreparation::getTermCode() const
{
	return run.yearCode + run.regionCode;
}

// Victorian distributions arrive separately from the booth feed. Join them
// after recovering the XML but before measuring count progress. Each watched
// live attempt has a fixed evidence time. An undated replay or local file
// falls back to its own feed clock, so it cannot pick up tomorrow's result.
void LivePreparation::applyDistrictDistributions(std::string const& feedTime)
{
	if (run.regionCode != "vic") return;
	auto path = LiveResultsInput::vecDistributionPath(project.paths().root(), run.getTermCode());
	if (!std::filesystem::exists(path)) return;
	auto cutoff = LiveResultsInput::snapshotPreferenceCutoff(run.getSnapshotInput(), run.regionCode);
	if (!cutoff) {
		bool fixed = run.getSnapshotInput().has_value() || sim.getSettings().currentRealUrl.starts_with("local:");
		cutoff = LiveResultsInput::PreferenceCountCutoff{
			fixed ? feedTime : Timestamp::now().formatIsoUtcMilliseconds(), run.regionCode};
	}
	if (cutoff->time.empty()) return;
	std::ifstream data(path);
	auto issues = LiveDistrictDistribution::apply(currentElection, nlohmann::json::parse(data),
		run.getTermCode(), cutoff->time, cutoff->clockRegion);
	if (!issues.empty()) {
		std::string message = "Some published district count data could not be used:";
		for (auto const& issue : issues) message += "\n" + issue;
		run.recordWarning(SimulationRun::WarningCategory::DistrictDistribution, 0, message);
	}
}

TurnoutModelIO::Artifact LivePreparation::prepareCurrentInput()
{
	// Ordinary valid feeds pass through unchanged. Clear contradictions are
	// resolved here, once, before any model or completion statistic sees them.
	auto artifact = TurnoutModelIO::loadForElection(project.paths().root(), run.getTermCode());
	auto const recoveryStarted = std::chrono::steady_clock::now();
	auto const historyBefore = LiveInputHistory::statistics();
	logger << "Recovering current counts and updating accepted-count history...\n";
	auto recovered = LiveInputAdapter::recoverSource(currentElection, artifact,
		project.paths().root(), LiveResultsInput::pathFromUtf8(xmlFilename));
	auto const preferencesStarted = std::chrono::steady_clock::now();
	auto folder = LiveInputRecovery::directory(project.paths().root(), run.getTermCode());
	applyDistrictDistributions(recovered.snapshot.sourceTime);
	auto handover = LiveInputAdapter::apply(currentElection,recovered.snapshot,folder);
	preferenceHistory = LiveInputRecovery::loadPreferenceHistory(folder,recovered.snapshot);
	LiveInputRecovery::retainPreferenceHistory(recovered.snapshot,preferenceHistory);
	if (!artifact.optionalPreferential) {
		bool const learnAllPairs = run.preferenceModel && run.preferenceModel->isActive()
			&& !run.preferenceModel->isLiveTrial();
		int const nationals = project.parties().separateNationalsIndex();
		auto partyIndex = [&](int id) {
			auto candidate = currentElection.candidates.find(id);
			if (candidate == currentElection.candidates.end()) return -1;
			auto party = currentElection.parties.find(candidate->second.party);
			if (party == currentElection.parties.end()) return -1;
			return project.parties().indexByShortCode(party->second.shortCode);
		};
		std::set<std::string> splitCoalitionSeats;
		if (nationals > 1) {
			for (auto const& [id,seat] : currentElection.seats) {
				bool liberal = false, national = false;
				auto add = [&](int candidate) {
					int const party = partyIndex(candidate);
					liberal |= party == 1;
					national |= party == nationals;
				};
				auto const roster = currentElection.liveCandidateRosters.find(id);
				if (roster != currentElection.liveCandidateRosters.end())
					for (int candidate : roster->second) add(candidate);
				for (auto const& entry : seat.fpVotes) add(entry.first);
				if (liberal && national) splitCoalitionSeats.insert(seat.name);
			}
		}
		// Classic votes can inform TPP under either preference model. Most
		// districts only need a historical lookup when the effective count
		// is missing or non-classic. Split Coalition districts also need the
		// older matchup after a replacement starts reporting at the same booth.
		LiveInputRecovery::RetiredPairFlowEvidence retiredFlows{
			[&](LiveInputRecovery::Record const& record, LiveInputRecovery::CandidatePair pair) {
				// After a larger FP revision the original matched transfers
				// can still inform the parallel estimates, with less weight.
				if (!splitCoalitionSeats.contains(record.district)) return false;
				int const a = partyIndex(pair.first), b = partyIndex(pair.second);
				return (a == 0 && (b == 1 || b == nationals)) ||
					(b == 0 && (a == 1 || a == nationals));
			},{}};
		pairPreferenceHistory = LiveInputRecovery::loadPairPreferenceHistory(folder,recovered.snapshot,
			[&](LiveInputRecovery::Record const& record) {
				if (learnAllPairs || splitCoalitionSeats.contains(record.district)) return true;
				if (!record.tcp.votes || record.tcp.votes->size() != 2 ||
					LivePartialCount::total(*record.tcp.votes) == 0) return true;
				auto status = currentElection.liveCountStatus.find(record.key);
				if (status != currentElection.liveCountStatus.end() && !status->second.second.available) return true;
				bool labor = false, coalition = false;
				for (auto const& entry : *record.tcp.votes) {
					int const index = partyIndex(entry.first);
					if (index < 0) return true;
					labor = labor || index == 0;
					coalition = coalition || index == 1 || (index >= 2 && index == nationals);
				}
				return !(labor && coalition);
			}, splitCoalitionSeats.empty() ? nullptr : &retiredFlows, &preferenceHistory);
		revisedCoalitionFlowHistory = std::move(retiredFlows.cohorts);
	}
	// Use the earlier FP batch for any TCP carried into the forecast during
	// SA's handover. Leave the recovered snapshot and pair history tied to
	// their own observation clocks so the fallback cannot perpetuate itself.
	for (auto const& [key,record] : handover) {
		auto& history = preferenceHistory[key];
		history = {};
		if (record.tcpBasis) history.tcpBasis = history.matchingCurrentTcp = record.tcpBasis;
		else history.matchingCurrentTcp = record.matchedPreferences;
	}
	// Separate history work from count-model preparation so a one-off index build
	// is visible in the log instead of appearing as unexplained forecast slowness.
	auto const historyAfter = LiveInputHistory::statistics();
	logger << "Live input recovery: "
		<< std::chrono::duration<double>(preferencesStarted - recoveryStarted).count()
		<< " seconds; preference history: "
		<< std::chrono::duration<double>(std::chrono::steady_clock::now() - preferencesStarted).count()
		<< " seconds; history index source reads: " << historyAfter.sourceReads - historyBefore.sourceReads
		<< "; builds: " << historyAfter.builds - historyBefore.builds
		<< "; append batches: " << historyAfter.appendBatches - historyBefore.appendBatches
		<< "; authoritative adoptions: " << historyAfter.adoptions - historyBefore.adoptions << "\n";
	if (historyAfter.fallbacks > historyBefore.fallbacks)
		logger << "Live history used original snapshots because its derived index was unavailable: "
			<< historyAfter.lastFailure << "\n";
	run.inputIssues = std::move(recovered.issues);
	run.pendingLiveCommits.push_back([folder, counts = std::move(recovered.snapshot)] {
		auto const started = std::chrono::steady_clock::now();
		auto const before = LiveInputHistory::statistics();
		LiveInputRecovery::commit(folder, counts);
		auto const after = LiveInputHistory::statistics();
		logger << "Live accepted-count history commit: "
			<< std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count()
			<< " seconds; legacy source reads: " << after.sourceReads - before.sourceReads
			<< "; unchanged commits: " << after.unchangedCommits - before.unchangedCommits << "\n";
	});
	return artifact;
}
