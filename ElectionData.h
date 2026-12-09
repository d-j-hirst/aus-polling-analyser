#pragma once

#include "LiveData.h"
#include "tinyxml2.h"
#include "json.h"
#include "LiveInputRecovery.h"

#include <array>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Results {

	struct Booth {
		struct Candidate {
			int affiliationId = -1;
			int candidateId = -1;
			int fpVotes = 0;
		};
		std::string name;
		int officialId = -1;
		std::array<int, 2> tcpVote = { 0, 0 };
		std::array<int, 2> newTcpVote = { 0, 0 };
		std::array<int, 2> tcpAffiliationId = { -1, -1 }; // independent = 0
		std::array<int, 2> tcpCandidateId = { -1, -1 };
		std::vector<Candidate> oldFpCandidates;
		std::vector<Candidate> fpCandidates;
		bool newResultsZero = false;
		float percentVote(int whichCandidate) const { return float(tcpVote[whichCandidate]) / float(tcpVote[0] + tcpVote[1]) * 100.0f; }
		bool hasOldResults() const { return tcpVote[0] + tcpVote[1]; }
		bool hasNewResults() const { return newResultsZero || (newTcpVote[0] + newTcpVote[1]); }
		bool hasOldAndNewResults() const { return hasOldResults() && hasNewResults(); }
		bool hasValidPreferenceData() const {
			// sometimes Fp and Tcp votes for a booth are not properly synchronised, this makes sure they're about the same
			return hasNewResults() && totalNewFpVotes() &&
				abs(totalNewTcpVotes() - totalNewFpVotes()) < std::min(10, totalNewTcpVotes() / 50 - 1);
		}
		int totalOldTcpVotes() const { return tcpVote[0] + tcpVote[1]; }
		int totalNewTcpVotes() const { return newTcpVote[0] + newTcpVote[1]; }
		int totalOldFpVotes() const { return std::accumulate(oldFpCandidates.begin(), oldFpCandidates.end(), 0, [](int val, Candidate c) {return val + c.fpVotes; }); }
		int totalNewFpVotes() const { return std::accumulate(fpCandidates.begin(), fpCandidates.end(), 0, [](int val, Candidate c) {return val + c.fpVotes; }); }
		bool isPPVC() const { return name.find("PPVC") != std::string::npos; }
		// raw Swing in proportion terms (not percentage)
		float rawSwing(int candidate = 0) const { 
			if (!(totalNewTcpVotes() && totalOldTcpVotes())) return 0.0f; 
			return float(newTcpVote[candidate]) / float(totalNewTcpVotes()) - float(tcpVote[candidate]) / float(totalOldTcpVotes());
		}
		struct Coords {
			float latitude = 0.0f; float longitude = 0.0f;
		};
		Coords coords;
	};

	struct Candidate {
		int affiliationId = 0;
		std::string name;
	};

	struct Affiliation {
		std::string shortCode;
	};

	struct Seat {
		struct Candidate {
			int candidateId = 0;
			int affiliationId = 0; // independent = 0
			int ordinaryVotes = 0;
			int absentVotes = 0;
			int provisionalVotes = 0;
			int prepollVotes = 0;
			int postalVotes = 0;
			int declarationVotes() const { return absentVotes + provisionalVotes + prepollVotes + postalVotes; }
			int totalVotes() const { return ordinaryVotes + declarationVotes(); }
		};

		std::string name;
		int officialId = -1;
		int enrolment = 0;
		bool classic2pp = true;
		std::array<Candidate, 2> finalCandidates;
		std::vector<Candidate> fpCandidates;
		std::vector<Candidate> oldFpCandidates;
		std::vector<int> booths; // stores official booth id
		Candidate const& leadingCandidate() const { return finalCandidates[0].totalVotes() > finalCandidates[1].totalVotes() ? finalCandidates[0] : finalCandidates[1]; }
		Candidate const& trailingCandidate() const { return finalCandidates[1].totalVotes() > finalCandidates[0].totalVotes() ? finalCandidates[0] : finalCandidates[1]; }
		int ordinaryVotes() const { return finalCandidates[0].ordinaryVotes + finalCandidates[1].ordinaryVotes; }
		int declarationVotes() const { return finalCandidates[0].declarationVotes() + finalCandidates[1].declarationVotes(); }
		int absentVotes() const { return finalCandidates[0].absentVotes + finalCandidates[1].absentVotes; }
		int provisionalVotes() const { return finalCandidates[0].provisionalVotes + finalCandidates[1].provisionalVotes; }
		int prepollVotes() const { return finalCandidates[0].prepollVotes + finalCandidates[1].prepollVotes; }
		int postalVotes() const { return finalCandidates[0].postalVotes + finalCandidates[1].postalVotes; }
		int total2cpVotes() const { return finalCandidates[0].totalVotes() + finalCandidates[1].totalVotes(); }
		float ordinaryVotePercent() const { return float(ordinaryVotes()) / float(total2cpVotes()) * 100.0f; }
		float declarationVotePercent() const { return float(declarationVotes()) / float(total2cpVotes()) * 100.0f; }
		float absentVotePercent() const { return float(absentVotes()) / float(total2cpVotes()) * 100.0f; }
		float provisionalVotePercent() const { return float(provisionalVotes()) / float(total2cpVotes()) * 100.0f; }
		float prepollVotePercent() const { return float(prepollVotes()) / float(total2cpVotes()) * 100.0f; }
		float postalVotePercent() const { return float(postalVotes()) / float(total2cpVotes()) * 100.0f; }
		int totalFpVotes() const { return std::accumulate(fpCandidates.begin(), fpCandidates.end(), 0, [](int val, Candidate c) {return val + c.totalVotes(); }); }
	};

	typedef std::unordered_map<int, Booth> BoothMap;
	typedef std::unordered_map<int, Seat> SeatMap;
}

namespace Results2 {
	using VoteType = LiveData::VoteType;

	inline std::string voteTypeName(VoteType v) {
		return std::string(LiveData::voteTypeName(v));
	}

	struct Party {
		int32_t id;
		std::string name;
		std::string shortCode;
	};

	struct Candidate {
		constexpr static int Independent = -1;
		int32_t id;
		std::string name;
		int32_t party = Independent;
	};

	struct Coalition {
		int32_t id;
		std::string name;
		std::string shortCode;
	};

	struct Booth {
		using Type = LiveData::BoothType;

		static std::string boothTypeName(Type t) {
			return std::string(LiveData::boothTypeName(t));
		}

		int32_t id;
		std::string name;
		Type type = Type::Normal;
		int32_t parentSeat;
		bool syntheticBaseline = false; // Reconstructed category allocation, not observed historical counts.
		std::string comparisonSeat; // Original district of a prepared historical venue; empty for ordinary inputs.
		bool incrementalFp = false; // A named location reporting multiple FP batches.
		int vecCentreSourceId = -1; // VEC location number within the reporting district.
		bool confirmedPresent; // "Phantom booths" can appear in the preload but not in the live data, this 

		// Unset when the feed has no lat/lon (typical for ECSA and declaration booths).
		std::optional<std::pair<float, float>> coords;

		std::unordered_map<int32_t, int32_t> fpVotes; // map candidate id -> vote count
		std::unordered_map<int32_t, int32_t> tcpVotes; // map affiliation id -> vote count
		std::unordered_map<int32_t, int32_t> tcpVotesCandidate; // map candidate id -> vote count
		std::unordered_map<int32_t, int32_t> tppVotes; // map affiliation id -> vote count

		std::unordered_map<int32_t, float> fpPercent; // as percentage
		std::unordered_map<int32_t, float> fpSwing; // as percentage
		std::unordered_map<int32_t, float> fpTransformedSwing;
		std::unordered_map<int32_t, float> tcpPercent; // as percentage
		std::unordered_map<int32_t, float> tcpSwing; // as percentage
		std::unordered_map<int32_t, float> tcpEstimate; // as percentage, for booths with fp but no tcp
		std::unordered_map<int32_t, float> tcpEstimateSwing; // as percentage, for booths with fp but no tcp
		std::unordered_map<int32_t, float> tppEstimate; // as percentage
		std::unordered_map<int32_t, float> tppSwing; // as percentage (either =tcp or an estimate)

		int totalVotesFp() const {
			return std::accumulate(fpVotes.begin(), fpVotes.end(), 0,
				[](int acc, decltype(fpVotes)::value_type v) {return acc + v.second; });
		}
		int totalVotesTcp() const {
			return std::accumulate(tcpVotes.begin(), tcpVotes.end(), 0,
				[](int acc, decltype(tcpVotes)::value_type v) {return acc + v.second; });
		}
		int totalVotesTpp() const {
			return std::accumulate(tppVotes.begin(), tppVotes.end(), 0,
				[](int acc, decltype(tppVotes)::value_type v) {return acc + v.second; });
		}
	};

	struct Seat {
		typedef std::unordered_map<int32_t, std::unordered_map<VoteType, int>> VotesByType;
		// AEC district totals explicitly known to be final. Candidate identities
		// remain commission IDs here; TPP keys are AEC coalition IDs (1 Labor,
		// 2 Coalition). Keep these separate from rebuilt booth/category sums:
		// an erroneous booth must not replace the authoritative final district.
		struct FinalResult {
			std::map<int, int> fp, tcp, tpp;
			std::string basis;
			std::optional<int> winner; // Published Elected candidate, including a resolved tie.
			std::optional<std::array<int, 2>> finalists; // Official identities even before the final total.
			std::vector<std::map<int,int>> stages{};
			std::optional<int> nextExcluded{};
			bool distributionStarted = false;
		};
		std::optional<FinalResult> finalResult;
		std::optional<FinalResult> distributionInProgress; // Final FP, possibly with a confirmed pair.
		// Published aggregate TPP, including progressive classic counts. Its
		// presence or a positive value alone does not establish finalisation.
		std::map<int, int> publishedTpp;

		int32_t id;
		std::string name;
		int32_t enrolment = 0;
		// Explicit FP completion or a validated AEC final district account closes
		// turnout. A winner declaration alone does not establish FP completion.
		bool fpFinalised = false;
		std::set<VoteType> syntheticBaselineTypes; // Historical declaration allocations reconstructed by the reader.
		std::set<VoteType> measuredFpInSyntheticTypes; // Actual FP count where only the preference split was reconstructed.
		std::vector<int32_t> booths;
		VotesByType fpVotes; // map candidate id -> (vote type -> vote count)
		VotesByType tcpVotes; // map party id -> (vote type -> vote count)
		VotesByType tcpVotesCandidate; // map candidate id -> (vote type -> vote count)
		VotesByType tppVotes; // map party id -> (vote type -> vote count)
		float fpProgress; // as percentage
		float tcpProgress; // as percentage
		float fpSwingProgress; // as percentage
		float tcpSwingProgress; // as percentage
		std::unordered_map<int32_t, float> fpPercent; // total booth as percentage
		std::unordered_map<int32_t, float> fpSwing; // as percentage
		std::unordered_map<int32_t, float> fpTransformedSwing; // as percentage
		std::unordered_map<int32_t, float> tcpPercent; // as percentage
		std::unordered_map<int32_t, float> tcpSwing; // as percentage
		std::unordered_map<int32_t, float> tppPercent; // as percentage
		std::unordered_map<int32_t, float> tppSwing; // as percentage
		float tcpSwingBasis = 0.0f; // indicates how much & how reliable data for the tcp swing in this seat is
		float tppSwingBasis = 0.0f; // indicates how much & how reliable data for the tpp swing in this seat is
		bool isTpp = true;

		int totalVotesFp(VoteType exclude = VoteType::Invalid) const {
			return std::accumulate(fpVotes.begin(), fpVotes.end(), 0,
				[&](int acc, decltype(fpVotes)::value_type val) {return acc +
				std::accumulate(val.second.begin(), val.second.end(), 0,
					[&](int acc, decltype(val.second)::value_type val2) {return val2.first != exclude ? acc + val2.second : acc; }
			); }
			);
		}

		int totalVotesFpCandidate(int candidate) const {
			return std::accumulate(fpVotes.at(candidate).begin(), fpVotes.at(candidate).end(), 0,
					[&](int acc, std::unordered_map<VoteType, int>::value_type val2) {return acc + val2.second; }
			);
		}

		int totalVotesTcp(std::vector<VoteType> const& exclude) const {
			return std::accumulate(tcpVotes.begin(), tcpVotes.end(), 0,
				[&](int acc, decltype(tcpVotes)::value_type val) {return acc +
				std::accumulate(val.second.begin(), val.second.end(), 0,
					[&](int acc, decltype(val.second)::value_type val2) {
						return std::find(exclude.begin(), exclude.end(), val2.first) == exclude.end() ? 
							acc + val2.second : acc;
					}
			); }
			);
		}

		int totalVotesTcpParty(int party) const {
			return std::accumulate(tcpVotes.at(party).begin(), tcpVotes.at(party).end(), 0,
				[&](int acc, std::unordered_map<VoteType, int>::value_type val2) {return acc + val2.second; }
			);
		}

		// The below are obsolete, kept around for file compatibility purposes but not longer used
		std::unordered_map<int32_t, int32_t> ordinaryVotesFp; // map candidate id -> vote count
		std::unordered_map<int32_t, int32_t> absentVotesFp; // map candidate id -> vote count
		std::unordered_map<int32_t, int32_t> provisionalVotesFp; // map candidate id -> vote count
		std::unordered_map<int32_t, int32_t> prepollVotesFp; // map candidate id -> vote count
		std::unordered_map<int32_t, int32_t> postalVotesFp; // map candidate id -> vote count
		std::unordered_map<int32_t, int32_t> ordinaryVotesTcp; // map candidate id -> vote count
		std::unordered_map<int32_t, int32_t> absentVotesTcp; // map candidate id -> vote count
		std::unordered_map<int32_t, int32_t> provisionalVotesTcp; // map candidate id -> vote count
		std::unordered_map<int32_t, int32_t> prepollVotesTcp; // map candidate id -> vote count
		std::unordered_map<int32_t, int32_t> postalVotesTcp; // map candidate id -> vote count
	};

	struct Election {
		// Clock supplied by the result source. Archive capture/file timestamps
		// can differ and are unsuitable for measuring pauses in counting.
		std::string sourceTime;
		typedef int32_t Id;
		std::string name;
		Id id = 0;
		std::string termCode;
		std::unordered_map<int32_t, Party> parties; // map affiliation id -> affiliation info
		std::unordered_map<int32_t, Candidate> candidates; // map candidate id -> candidate info
		std::unordered_map<int32_t, Coalition> coalitions; // map coalition id -> coalition info
		std::unordered_map<int32_t, Booth> booths; // map booth id -> booth info
		std::unordered_map<int32_t, Seat> seats; // map seat id -> seat info

		std::unordered_map<std::string, int> candidateNameToId; // for QEC as they don't have candidate identifiers

		// Current live counts can be individually unreadable while the enclosing
		// election remains valid. These tags refer to whole FP/TCP records; the
		// temporary parser zero is never accepted as a measured zero downstream.
		std::map<std::pair<std::string, bool>, std::string> invalidLiveCounts;
		LiveInputRecovery::RecordStatuses liveCountStatus;
		std::map<int, std::set<int>> liveCandidateRosters;
		std::set<std::pair<std::string,bool>> presentLiveCounts;
		std::map<std::pair<std::string,bool>, LiveInputRecovery::CountStage> liveCountStages;
		std::set<std::string> expectedLiveTcpWithdrawals;
		std::map<std::string, LiveInputRecovery::PreferenceCohort> liveTcpBases;
		bool liveCountsRead = false;
		// Frozen before recovery rebuilds district summaries. In particular, old
		// pairings may be retained for modelling without remaining current TCP.
		std::optional<LiveData::CountProgress> reportedCountProgress;

		enum class Format {
			AEC,
			VEC,
			NSWEC,
			QEC,
			WAEC,
			ECSA
		};

		Election(std::string const& termCode) : termCode(termCode) {parties.insert({-1, {-1, "Independent", "IND"}});}

		static Election createAec(tinyxml2::XMLDocument const& xml, std::string const& termCode);
		// Attach historical VEC counts to current polling-place IDs. The optional
		// map is current district name -> configured predecessor name. It resolves
		// shared venue names after a district rename; historical result ownership
		// still uses the original district, and genuinely ambiguous links stay unset.
		static Election createVec(
			nlohmann::json const& results,
			tinyxml2::XMLDocument const& input_candidates,
			tinyxml2::XMLDocument const& input_booths,
			std::string const& termCode,
			std::map<std::string, std::string> const& previousSeatNames = {}
		);
		static Election createVec(
			tinyxml2::XMLDocument const& input_candidates,
			tinyxml2::XMLDocument const& input_booths,
			std::string const& termCode
		);
		static Election createNswec(nlohmann::json const& results, tinyxml2::XMLDocument const& xml, std::string const& termCode);
		static Election createQec(nlohmann::json const& results, tinyxml2::XMLDocument const& xml, std::string const& termCode);
		static Election createWaec(tinyxml2::XMLDocument const& candidatesXml, tinyxml2::XMLDocument const& boothsXml, std::string const& termCode);
		static Election createEcsa(nlohmann::json const& results, tinyxml2::XMLDocument const& xml, std::string const& termCode);

		void update(tinyxml2::XMLDocument const& xml, Format format = Format::AEC);
		void updateLive(tinyxml2::XMLDocument const& xml, Format format);
		// Replay checks the selected source against the preload before applying
		// any counts. Different commissions place this identifier differently.
		bool matchesSnapshotElection(tinyxml2::XMLDocument const& xml, Format format) const;
		int readCount(tinyxml2::XMLElement const* element, std::string const& context,
			int seatId, int boothId, VoteType type, bool tcp, char const* attribute = nullptr);
		static std::string countKey(int seatId, int boothId, VoteType type);
		void updateQec(tinyxml2::XMLDocument const& xml);
		void updateWaec(tinyxml2::XMLDocument const& xml);
		void updateEcsa(tinyxml2::XMLDocument const& xml);

		void update2022VicPrev(nlohmann::json const& results, tinyxml2::XMLDocument const& input_candidates,
			tinyxml2::XMLDocument const& input_booths,
			std::map<std::string, std::string> const& previousSeatNames = {});
		void preload2022Vic(tinyxml2::XMLDocument const& input_candidates,
			tinyxml2::XMLDocument const& input_booths, bool includeSeatBooths = false);

		void preloadNswec(nlohmann::json const& results, tinyxml2::XMLDocument const& zeros, bool includeSeatBooths = false);
		void preloadQec(nlohmann::json const& results, tinyxml2::XMLDocument const& zeros);
		void preloadWaec(tinyxml2::XMLDocument const& candidatesXml, tinyxml2::XMLDocument const& boothsXml);
		// Read a prepared historical account whose current-venue links have been
		// checked by the WA preparation script. It contains no current results.
		void loadWaecBaseline(nlohmann::json const& baseline);
		void preloadEcsa(nlohmann::json const& results, tinyxml2::XMLDocument const& zeros);

		bool allocate2022saDeclarationVotes(int seatId, std::string const& seatName,
			nlohmann::json& seatValue,
			std::map<int, int> const& indexToId);

		void updateAecPollingPlaces(tinyxml2::XMLDocument const& xml);

		void applyResultOverrides();
	private:
		// The district is part of a joint venue's identity. A mobile team is
		// represented by its district account; a named EVC has its own booth.
		std::set<std::pair<int,int>> vecPooledLocations;
		std::map<std::pair<int,int>,int> vecNamedCentres;
		void beginLiveCountRead();
		void captureLiveCandidateRosters();
		void clearLiveCountRecords();
		// Set only during the current-feed reading entry point. Historical
		// loaders remain strict and never create recovery/history state.
		bool readingLiveCounts = false;
	};
}
