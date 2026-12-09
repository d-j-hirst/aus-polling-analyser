#pragma once

#include "ElectionData.h"
#include "LiveResultsInput.h"
#include "TurnoutModelIO.h"
#include <optional>

#include "tinyxml2.h"

#include <stdexcept>
#include <string>

class PollingProject;
class Simulation;
class SimulationRun;

// Validates and acquires the files needed by an automatic live simulation,
// builds previous/current Results2 elections, then passes them to LiveV2.
// ElectionData owns the jurisdiction-specific parsing rules.
class LivePreparation {
public:
	class Exception : public std::runtime_error {
	public:
		explicit Exception(std::string what) : std::runtime_error(what) {}
	};

	LivePreparation(PollingProject& project, Simulation& sim, SimulationRun& run);
	static void validateAutomaticSetup(PollingProject const& project, Simulation const& sim,
        std::optional<LiveResultsInput::CurrentFile> const& snapshot = {}, bool waitingForDelivery = false);
	void prepareLiveAutomatic();
	// Parse a complete capture for the history queue without preparing uncertainty
	// or running a forecast. Commission identities are retained in the result.
	static LiveInputRecovery::Snapshot readSnapshot(PollingProject& project, Simulation& sim,
		LiveResultsInput::CurrentFile const& snapshot);

private:

	void downloadPreviousResults();
	void parsePreviousResults();
	void downloadPreload();
	void parsePreload();
	void downloadPollingPlaces();
	void parsePollingPlaces();
	void acquireCurrentResults();
	void acquireSnapshot(LiveResultsInput::CurrentFile const& snapshot);
	void downloadLatestResults();
	void parseCurrentResults();
	void applyConfiguredCandidateIdentities();
	void applyDistrictDistributions(std::string const& feedTime);
	TurnoutModelIO::Artifact prepareCurrentInput();
	void recordCountedOutcomes();

	std::string getTermCode() const;
	void loadEcsaXmlDocument(tinyxml2::XMLDocument& document, std::string const& filename) const;

	PollingProject& project;
	Simulation& sim;
	SimulationRun& run;

	std::string xmlFilename;
	// WA records timestamp individual counts, not the capture. Keep the chosen
	// capture's WA-local clock separately so quiet days still advance progress.
	std::string waObservationTime;
	tinyxml2::XMLDocument xml;
	Results2::Election previousElection;
	Results2::Election currentElection;
	LiveInputRecovery::PreferenceHistories preferenceHistory;
	LiveInputRecovery::PairPreferenceHistory pairPreferenceHistory;
	LiveInputRecovery::PairPreferenceHistory revisedCoalitionFlowHistory;
};
