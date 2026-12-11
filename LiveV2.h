#pragma once

#include "LiveMinorCategory.h"
#include "LivePartialCount.h"
#include "LiveCategoryReversion.h"
#include "LiveIndependentFlow.h"
#include "LiveNewVotes.h"
#include "LiveFpEvidence.h"
#include "LiveFederalDeclarations.h"
#include "LiveEstimatedTpp.h"
#include "LiveTppComposition.h"
#include "LiveDistrictTppLearning.h"
#include "LiveCoalitionTcp.h"
#include "LivePartyConversion.h"
#include "LiveHistoricalPreferences.h"
#include "LivePartyMapping.h"
#include "LiveVariability.h"
#include "LivePreparedStorage.h"
#include "LiveSourceSeatTcp.h"
#include "LiveTransferredCoalition.h"

#include "ElectionData.h"
#include "General.h"
#include "Log.h"
#include "SpecialPartyCodes.h"
#include "LiveTurnout.h"
#include "LivePreferenceCorrections.h"
#include "LivePreferenceLearning.h"

#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>

class PollingProject;
struct Region;
class Simulation;
class SimulationRun;

namespace LiveV2 {

// Raw independent candidates occupy their own range, distinct from configured
// parties and other registered parties created by the feed adapter.
using LiveData::IndependentPartyIdOffset;

class Election;

/**
 * Represents a node in the election data hierarchy.
 * 
 * A Node stores vote counts, vote shares, and swings for both first preferences
 * and two-candidate/two-party preferred counts. It serves as the common data
 * structure for booths, seats, and regions.
 */
class Node {
public:
  void log() const;

  std::map<int, int> fpVotesCurrent;
  std::map<int, int> fpVotesPrevious;
  std::map<int, int> tcpVotesCurrent;
  std::map<int, int> tcpVotesPrevious;
  std::map<int, double> fpShares; // transformed vote share
  std::map<int, double> fpSwings; // change in transformed vote share
  std::map<int, double> tcpShares; // transformed vote share
  std::map<int, double> tcpSwings; // change in transformed vote share
  std::optional<double> tppSharePrevious; // 2pp share at previous election, estimate if not directly available
  std::optional<double> tppShare; // transformed vote share, only filled if 2pp is available at both elections
  std::optional<double> tppSwing; // change in transformed vote share, only filled if 2pp is available at both elections
  std::map<int, double> fpSharesBaseline; // transformed vote share, median result from baseline (no-results) simulation
  std::map<int, double> fpSwingsBaseline; // change in transformed vote share, median result from baseline (no-results) simulation
  std::map<int, double> tcpSharesBaseline; // transformed vote share, median result from baseline (no-results) simulation
  std::map<int, double> tcpSwingsBaseline; // change in transformed vote share, median result from baseline (no-results) simulation
  std::optional<double> tppShareBaseline; // transformed vote share, median result from baseline (no-results) simulation
  std::optional<double> tppSwingBaseline; // change in transformed vote share, median result from baseline (no-results) simulation
  std::map<int, double> fpDeviations; // observed deviation from baseline
  // For a reporting ordinary site, pool One Nation's common movement fitted
  // to the district's reported ballots while keeping its own local deviation
  // above for booth comparisons and export. Empty at all higher levels.
  std::optional<double> geographicPoolingDeviation;
  std::optional<double> tppDeviation; // observed deviation from baseline
  LiveCategoryReversion::Swing ordinaryTpp; // Same comparison restricted to election-day returns.
  std::map<int, double> specificFpDeviations; // deviations reduced according to confidence level
  std::optional<double> specificTppDeviation; // deviations reduced according to confidence level
  std::optional<double> preferenceFlowDeviation; // deviation from baseline preference flows
  std::optional<double> specificPreferenceFlowDeviation; // deviations reduced according to confidence level
  std::map<int, double> fpVotesProjected; // median projected vote count
  std::map<int, double> tppVotesProjected; // median projected vote count, use this for the process of calculating underlying tpp estimates
  std::map<int, double> tcpVotesProjected; // median projected vote count, Important: only calculated when a real TCP count is available.
  std::map<int, double> tempFpVotesProjected; // temporary storage for projected vote counts, used for determining seat-level variability
  std::map<int, double> tempTppVotesProjected; // temporary storage for projected vote counts, used for determining seat-level variability
  std::map<int, double> tempTcpVotesProjected; // temporary storage for projected vote counts, used for determining seat-level variability
  std::set<int> runningParties;

  // Confidence = how useful the existing results are for projection remaining results.
  // So this will include estimates from fp, but not include results where swing can't be calculated
  double fpConfidence = 0.0;
  // Candidate-specific effective votes for movement shared across districts.
  // These never reduce the confidence in this district's own reported FP.
  std::map<int, double> fpPoolingVotes;
  double tcpConfidence = 0.0;
  double tppConfidence = 0.0;
  double preferenceFlowConfidence = 0.0;

  // Completion = how much of this result is counted - for weghting versus pre-election and completion statistics
  // So this will include results where swing can't be calculated, but not include estimates from fp
  double fpCompletion = 0.0;
  double tcpCompletion = 0.0;
  double tppCompletion = 0.0;

  double relevanceModifier = 1.0;

  auto fpSharesPercent() const {
    std::map<int, double> result;
    for (auto const& [partyId, share] : fpShares) {
      result[partyId] = detransformVoteShare(share);
    }
    return result;
  }

  auto tcpSharesPercent() const {
    std::map<int, double> result;
    for (auto const& [partyId, share] : tcpShares) {
      result[partyId] = detransformVoteShare(share);
    }
    return result;
  }

  int totalFpVotesCurrent() const;
  int totalVotesPrevious() const;
  int totalTcpVotesCurrent() const;
  int totalTcpVotesPrevious() const;
  double totalFpVotesProjected() const;
  double totalTcpVotesProjected() const;
};

class Booth {
public:
  // For ordinary/ppvc booths
  Booth(
    Results2::Booth const& currentBooth,
    std::optional<Results2::Booth const*> previousBooth,
    std::function<int(int, bool)> partyMapper,
    int parentSeatId,
    int natPartyIndex,
    bool sameSeat
  );

  // For incremental vote categories, not ordinary polling locations
  Booth(
    Results2::Seat::VotesByType const& currentFpVotes,
    Results2::Seat::VotesByType const& currentTcpVotes,
    std::optional<Results2::Seat::VotesByType const*> previousFpVotes,
    std::optional<Results2::Seat::VotesByType const*> previousTcpVotes,
    Results2::VoteType voteType,
    std::function<int(int, bool)> partyMapper,
    int parentSeatId,
    int natPartyIndex,
    bool sameSeat
  );

  void calculateTppSwing(int natPartyIndex);

  void log() const;

  std::string name;

  const int parentSeatId;
  int sourceId = -1; // Commission polling-place ID. District declaration accounts have none.

  Results2::VoteType voteType = Results2::VoteType::Ordinary;
  Results2::Booth::Type boothType = Results2::Booth::Type::Normal;
  std::optional<std::pair<double, double>> coords; // latitude, longitude; unset if the source booth has none
  std::map<int, double> tppVotesEstimated; // estimate-only count for tpp votes, used for calculating general bias in TPP estimates

  // Prepared once from compatible accepted counts. Main scenarios share this
  // frozen measurement, never retaining source documents or disk history.
  std::optional<LivePartialCount::Evidence> preferenceEvidence;
  std::optional<LivePreferenceCorrections::CategoryFlowCheck> categoryFlowCheck;
  double preferenceReliability(LivePartialCount::Counts const& fp, LivePartialCount::Counts const& tcp) const {
    return categoryFlowCheck ? categoryFlowCheck->reliability(fp,tcp) : 1.;
  }
  // Prepared preference percentage to the district's TCP focus party for
  // this unreported booth, when the independent and opponent match history.
  std::optional<double> returningIndependentFocusFlow;
  // A compatible Labor/Coalition count from before a pairing change. It can
  // constrain TPP while the currently published pair owns the TCP account.
  struct RetainedClassicCount {
    LivePartialCount::TcpBasis basis;
    std::string observedAt;
    // Calculated once using neutral rates. The endpoints are independent of
    // those rates and supply the guaranteed count used by turnout.
    std::optional<LivePartialCount::RevisedTcp> fpRevisionBounds;
    // The transfer rate observed in this pair's own FP/TCP account, used
    // to estimate preferences in later batches for the same pair.
    std::optional<LivePartialCount::Evidence> preferenceEvidence;
  };
  std::optional<RetainedClassicCount> retainedClassic;
  std::optional<LivePartialCount::TcpBasis> tcpBasis;
  bool directionalRecheck = false;
  bool hasTcpRevision() const {
    if (!tcpBasis || tcpBasis->tcp != node.tcpVotesCurrent || tcpBasis->fp == node.fpVotesCurrent ||
      tcpBasis->fp.size() != node.fpVotesCurrent.size() || node.totalFpVotesCurrent() <= 0) return false;
    for (auto const& [candidate,votes] : tcpBasis->fp)
      if (!node.fpVotesCurrent.contains(candidate)) return false;
    return true;
  }
  std::map<int,double> tcpLowerBounds() const {
    // Share the same guaranteed vote account between turnout and recheck
    // scenarios; neither may reinstate the obsolete TCP after an FP revision.
    return hasTcpRevision() ? LivePartialCount::revisedLowerBounds(node.fpVotesCurrent,node.tcpVotesCurrent,*tcpBasis)
      : std::map<int,double>(node.tcpVotesCurrent.begin(),node.tcpVotesCurrent.end());
  }
  LivePartialCount::Counts const& tppCount(int natPartyIndex) const;
  LivePartialCount::Counts const& tppPreferencePrimaries() const;
  std::optional<LivePartialCount::Evidence> const& tppPreferenceEvidence() const {
    return retainedClassic ? retainedClassic->preferenceEvidence : preferenceEvidence;
  }
  bool hasTppRevision() const {
    return retainedClassic ? retainedClassic->fpRevisionBounds.has_value() : hasTcpRevision();
  }
  std::map<int,double> tppLowerBounds(int natPartyIndex) const;
  // Scratch shares of genuinely new voters, with raw ballot identities. FP
  // and pair preparation consume the same composition; preparation samples
  // own separate copies. Main draws use the prepared seat-level responses.
  LiveNewVotes::Shares futureFpShares;
  // Fixed centre for an SA declaration category, prepared from this snapshot's
  // in-person estimate and its own accepted count. Variability draws reuse it.
  std::optional<LiveFederalDeclarations::Estimate> federalDeclaration;
  // Trial shifts in log odds for this place's outstanding FP, keyed by ballot ID.
  std::map<int,double> historicalSupportTilts;
  std::optional<LiveMinorCategory::Target> minorCategoryTarget;

  // Booths from a different seat are much less reliable for extrapolation
  // so we use this to make sure they're treated differently
  bool sameSeat = false; 

  // Source district survives redistribution matching; historical party flows
  // must follow the old booth's electorate, not its new district's name.
  bool syntheticPreviousCategory = false;
  bool measuredFpInSyntheticCategory = false;
  bool incrementalFp = false;
  double ppvcTransferWeight = 1; // Representativeness for voters elsewhere.
  // Named VEC venues inherit this district EVC account and apply their own
  // geographic contrast. The parent holds actual historical aggregate votes.
  int evcDistrictAccount = -1;
    std::string evcDisplayName;
  std::array<double,3> evcPrimaryFactors{1.,1.,1.};
  double evcOneNationContrast = 0.;
  double evcPreferenceOffset = 0;
  double evcSiblingPreferenceShift = 0;
  double evcOpeningTpp = 0;
  bool receivesFpBatches() const { return incrementalFp || voteType != Results2::VoteType::Ordinary; }
  std::string previousPreferenceSeat;
  // A matched booth transferred into a two-partner contest uses its former
  // district to interpret the historical Liberal and Nationals votes.
  std::optional<LiveTransferredCoalition::Reference> transferredCoalition;
  // Independent old Labor/Coalition scrutiny, separate from the old contest's
  // actual TCP pairing. It is attached only after an exact original-FP match.
  // Its preference offset is fitted once after historical party priors; frozen
  // scenarios reuse that scalar rather than repeating the numerical fit.
  LivePartialCount::Counts notionalTppPrevious;
  std::optional<double> notionalPreferenceOffset;
  std::map<int, double> previousPartyPreferenceFlows;

  Node node;
};

class Seat {
public:
  // A separately modelled principal campaign can inform other independents.
  // A generic emerging/recontest possibility has no identified candidate to
  // compare and supplies no pooling baseline; it still receives local updates.
  double independentPoolingBaselineShare = 0;
  std::map<int, LiveTppComposition::CategoryHistory> categoryHistory;
  std::map<int, double> partyPreferenceFlows; // Prepared district priors, fractions.
  struct SupportFit { int ordinaryBooths; double slope; };
  std::map<int,SupportFit> historicalSupportFits; // Trial diagnostic by modelling party.
  Seat(Results2::Seat const& seat, int parentRegionIndex);

  void log(Election const& election, bool includeBooths = false) const;

  std::string name;

  // Int handles are used to index into the booths vector
  // This is preferred to using references as it avoids dangling references
  // and allows the vector to be resized
  std::vector<int> booths;

  // Live candidate ID matched to the baseline/prominent Independent
  // (ecCandidateId + 100000). Booth vote maps keep this raw ID; deviations
  // and projected votes remap it onto run.indPartyIndex.
  int independentPartyIndex = InvalidPartyIndex;
  // Candidate whose live votes use the regular IND slot. An exact match to
  // the named forecast takes priority, otherwise use the largest count.
  int liveIndependentPartyIndex = InvalidPartyIndex;
  // Largest other independent with counted FP, kept in commission-candidate
  // units until the ranking count has selected the finalists.
  std::optional<int> secondaryIndependent;
  bool namedIndependentMatches = true;
  bool liveIndependentUsesOwnHistory = false;
  bool namedIncumbentMatches = true;
  std::optional<int> groupedPreferenceDonor; // Distinct live FP account for the matched candidate.

  std::map<int, double> finalSpecificFpDeviations; // deviations taking into account change in voter categories
  std::optional<double> finalSpecificTppDeviation; // deviations taking into account change in voter categories
  std::map<int, double> offsetSpecificFpDeviations; // offset to account for new booths, redistribution, etc
  std::optional<double> offsetSpecificTppDeviation; // offset to account for new booths, redistribution, etc
  std::map<int, double> fpAllBoothsStdDev; // variability of (transformed) fp votes across all remaining booths
  std::optional<double> tppAllBoothsStdDev; // optional legacy RMS diagnostic; joint TPP uncertainty is always prepared
  // Frozen received-source evidence, shared by all scenarios in this snapshot.
  // Inferred TPP does not supply a counted lower bound, even at full FP count.
  LiveEstimatedTpp::Evidence estimatedTppEvidence;
  double estimatedTppInfluence = 0.0;
  std::optional<double> tcpAllBoothsStdDev; // variability of (transformed) tcp votes across all remaining booths
  double livePreferenceFlowDeviation = 0.0; // deviations from the "expected" pre-election preference flows
  std::map<Results2::VoteType, double> tppVoteTypeSensitivity; // expected number of (entirely) uncounted votes in this category
  std::map<Results2::Booth::Type, double> tppBoothTypeSensitivity; // expected number of (entirely) uncounted votes in this category
  std::map<int, std::map<Results2::VoteType, double>> fpVoteTypeSensitivity; // expected number of (entirely) uncounted votes in this category
  std::map<int, std::map<Results2::Booth::Type, double>> fpBoothTypeSensitivity; // expected number of (entirely) uncounted votes in this category
  std::optional<int> tcpFocusPartyIndex;
  std::optional<double> tcpFocusPartyPrefFlow; // batched among all parties not in the top 2
  std::optional<double> tcpFocusPartyConfidence;
  std::optional<double> nationalsProportion;
  // From the FP ballot roster. Zero indications in the TCP feed cannot
  // start or end a split Coalition contest.
  bool splitCoalitionCandidates = false;
  bool nationalTppReference = false;

  // Index into Election::largeRegions, not the persistent project region ID.
  const int parentRegionIndex;

  Node node;
  // Mapped authoritative district summary, fixed through turnout, preference
  // rechecking and simulation draws. Booth/category accounts remain separate;
  // a published notional TPP need not have a corresponding booth breakdown.
  std::optional<LiveData::FinalSeatResult> finalResult;
  std::optional<LiveData::FinalSeatResult> distributionInProgress;
};

class LargeRegion {
public:
  LargeRegion(Region const& region);

  void log(Election const& election, bool includeSeats = false, bool includeBooths = false) const;

  std::string name;

  // Int handles are used to index into the seats vector
  // This is preferred to using references as it avoids dangling references
  // and allows the vector to be resized
  std::vector<int> seats;

  std::map<int, double> finalSpecificFpDeviations; // deviations taking into account change in voter categories
  std::optional<double> finalSpecificTppDeviation; // deviations taking into account change in voter categories
  std::map<int, double> offsetSpecificFpDeviations; // offset to account for new booths, redistribution, etc
  std::optional<double> offsetSpecificTppDeviation; // offset to account for new booths, redistribution, etc

  Node node;
};

/**
 * Manages live election data aggregation and analysis.
 * 
 * The Election class coordinates the loading, mapping, and aggregation of
 * election data from both current and previous elections. It maintains
 * hierarchical relationships between booths, seats, and regions, and provides
 * methods to calculate swings and project results.
 */
class Election : public LiveData::Provider {
public:
  friend class LargeRegion;
  friend class LiveV2::Seat;
  friend class SimulationIteration;

  using FloatInformation = LiveData::ValueInformation;
  using FloatBaselineInformation = LiveData::BaselineInformation;
  using TcpShareInformation = LiveData::TcpShareInformation;
  using Internals = LiveData::Internals;
  using BoothSnapshot = LiveData::BoothSnapshot;

	Election(Results2::Election const& previousElection, Results2::Election const& currentElection, PollingProject& project, Simulation& sim, SimulationRun& run, TurnoutModelIO::Artifact turnoutInput,
    LiveInputRecovery::PreferenceHistories preferenceHistory = {},
    LiveInputRecovery::PairPreferenceHistory pairPreferenceHistory = {},
    LiveInputRecovery::PairPreferenceHistory revisedCoalitionFlowHistory = {});

  double getTppShareBaseline() const {
    return node.tppShareBaseline.value_or(0.0);
  }

  double getTransformedBaselineFp(int partyIndex) const {
    if (node.fpSharesBaseline.contains(partyIndex)) {
      return node.fpSharesBaseline.at(partyIndex);
    }
    return 1.0;
  }

  double getRegionTppBaseline(int regionIndex) const {
    return largeRegions[regionIndex].node.tppShareBaseline.value_or(0.0);
  }

   // baseline: revert "simulated" 2PP to this as confidence increases
   // deviation: deviation from prior baseline
   // confidence: confidence in the deviation for purposes of projecting remaining results
   // completion: how much of the result is in, should determine how this is weighted versus pre-election and completion statistics
   // Note this should be used from a randomized instance of the live results simulation
   // to reflect uncertainty in the remaining live results
  FloatBaselineInformation getFinalSpecificTppInformation() const override {
    double baseline = node.tppShareBaseline.value_or(0.0);
    double deviation = finalSpecificTppDeviation.value_or(0.0);
    double confidence = node.tppConfidence;
    double completion = node.tppCompletion;
    return { baseline, completion, confidence, deviation, };
  }

  std::map<int, double> getFinalSpecificFpDeviations() const override {
    return finalSpecificFpDeviations;
  }

  double getRegionFinalSpecificTppDeviation(int regionIndex) const override {
    return largeRegions[regionIndex].finalSpecificTppDeviation.value_or(0.0);
  }

  std::map<int, double> getRegionFinalSpecificFpDeviations(int regionIndex) const override {
    return largeRegions[regionIndex].finalSpecificFpDeviations;
  }

  FloatBaselineInformation getSeatTppInformation(std::string const& seatName) const override {
    int seatIndex = findSeatIndex(seatName);
		if (seatIndex != int(seats.size())) {
      double deviation = seats[seatIndex].finalSpecificTppDeviation.value_or(0.0);
      double confidence = seats[seatIndex].node.tppConfidence;
      double completion = seats[seatIndex].node.tppCompletion;
      double baseline = seats[seatIndex].node.tppShareBaseline.value_or(0.0);
      return { baseline, completion, confidence, deviation };
		}
    return {0.0, 0.0, 0.0, 0.0};
  }

  std::map<int, FloatBaselineInformation> getSeatFpInformation(std::string const& seatName) const override {
    int seatIndex = findSeatIndex(seatName);
		if (seatIndex != int(seats.size())) {
      std::map<int, FloatBaselineInformation> result;
      for (auto [party, deviation] : seats[seatIndex].finalSpecificFpDeviations) {
        if (!seats[seatIndex].node.fpSharesBaseline.contains(party)) continue;
        result[party] = { seats[seatIndex].node.fpSharesBaseline.at(party), seats[seatIndex].node.fpCompletion, seats[seatIndex].node.fpConfidence, deviation };
      }
			return result;
		}
    return {};
  }

  LiveData::FpIntegrationInformation const* getSeatFpIntegrationInformation(
    std::string const& seatName) const override;

  std::map<int, double> getSeatOverallFpDeviations(std::string const& seatName) const {
    int seatIndex = findSeatIndex(seatName);
		if (seatIndex != int(seats.size())) {
      std::map<int, double> seatDeviations = seats[seatIndex].finalSpecificFpDeviations;
      for (auto const& [partyId, deviation] : largeRegions[seats[seatIndex].parentRegionIndex].finalSpecificFpDeviations) {
        if (seatDeviations.contains(partyId)) {
          seatDeviations[partyId] += deviation;
        }
      }
      for (auto const& [partyId, deviation] : finalSpecificFpDeviations) {
        if (seatDeviations.contains(partyId)) {
          seatDeviations[partyId] += deviation;
        }
      }
			return seatDeviations;
		}
    return {};
  }

  double getSeatEstimatedTppSwing(std::string const& seatName) const override {
    int seatIndex = findSeatIndex(seatName);
		if (seatIndex != int(seats.size())) {
      auto const& seatNode = seats[seatIndex].node;
      // The Results column describes the prepared, seat-wide live estimate:
      // counted votes plus the expected composition of outstanding votes. The
      // historical booth comparisons still train the model, but their weighted
      // swing is not a seat-wide result, particularly after redistribution.
      // With no current evidence, leave the column blank rather than presenting
      // the pre-count forecast as a live swing.
      if (!seatNode.tppShareBaseline || !seatNode.tppSwingBaseline
          || (!seatNode.totalFpVotesCurrent() && !seatNode.totalTcpVotesCurrent())
          || !seatNode.tppVotesProjected.contains(0)
          || !seatNode.tppVotesProjected.contains(1)) {
        return std::numeric_limits<double>::quiet_NaN();
      }
      double const pairTotal = seatNode.tppVotesProjected.at(0)
        + seatNode.tppVotesProjected.at(1);
      if (!std::isfinite(pairTotal) || pairTotal <= 0.0) {
        return std::numeric_limits<double>::quiet_NaN();
      }
      double const originalTpp = detransformVoteShare(
        *seatNode.tppShareBaseline - *seatNode.tppSwingBaseline);
      double const currentTpp = preparedTppShare(seatIndex);
      return currentTpp - originalTpp;
		}
    return std::numeric_limits<double>::quiet_NaN();
  }

  double getSeatRawTppSwing(std::string const& seatName) const override;

  double getSeatFpCompletion(std::string const& seatName) const override {
    int seatIndex = findSeatIndex(seatName);
		if (seatIndex != int(seats.size())) {
			return seats[seatIndex].node.fpCompletion;
		}
    return 0.0;
  }

  double getSeatTppCompletion(std::string const& seatName) const override {
    int seatIndex = findSeatIndex(seatName);
    if (seatIndex != int(seats.size())) {
      return seats[seatIndex].node.tppCompletion;
    }
    return 0.0;
  }

  double getSeatTcpCompletion(std::string const& seatName) const override {
    int seatIndex = findSeatIndex(seatName);
    if (seatIndex != int(seats.size())) {
      return seats[seatIndex].node.tcpCompletion;
    }
    return 0.0;
  }

  // Returns *specific* preference flow deviations ()
  FloatInformation getSeatPreferenceFlowInformation(std::string const& seatName) const {
    int seatIndex = findSeatIndex(seatName);
    if (seatIndex != int(seats.size())) {
      double totalPreferenceFlowDeviation = 0.0;
      double totalPreferenceFlowConfidence = 0.0;
      auto const& seatNode = seats[seatIndex].node;
      totalPreferenceFlowDeviation += seatNode.specificPreferenceFlowDeviation.value_or(0.0);
      totalPreferenceFlowConfidence += seatNode.preferenceFlowConfidence;
      auto const& largeRegionNode = largeRegions[seats[seatIndex].parentRegionIndex].node;
      totalPreferenceFlowDeviation += largeRegionNode.specificPreferenceFlowDeviation.value_or(0.0);
      totalPreferenceFlowConfidence += largeRegionNode.preferenceFlowConfidence;
      totalPreferenceFlowDeviation += node.specificPreferenceFlowDeviation.value_or(0.0);
      totalPreferenceFlowConfidence += node.preferenceFlowConfidence;
      double finalConfidence = totalPreferenceFlowConfidence / 3.0;
      return {totalPreferenceFlowDeviation, 0, finalConfidence};
    }
    return {0.0, 0.0};
  }

  FloatInformation getSeatLivePreferenceFlowDeviation(std::string const& seatName) const {
    int seatIndex = findSeatIndex(seatName);
    if (seatIndex != int(seats.size())) {
      double confidence = std::min(
        seats[seatIndex].node.fpConfidence,
        seats[seatIndex].node.tppConfidence);
      return {seats[seatIndex].livePreferenceFlowDeviation, 0, confidence};
    }
    return {0.0, 0.0};
  }

  // Returns Labor's share of the major party vote (including Nationals)
  FloatInformation getSeatMajorPartyBalance(std::string const& seatName) const {
    int seatIndex = findSeatIndex(seatName);
    if (seatIndex != int(seats.size())) {
      auto const& fpVotes = seats[seatIndex].node.fpVotesCurrent;
      if (fpVotes.empty() || !fpVotes.contains(0) || fpVotes.at(0) == 0) return {0.0, 0.0};
      double totalMajorPartyVotes = 0.0;
      std::vector<int> majorPartyIds = {0, 1, natPartyIndex};
      for (auto const& partyId : majorPartyIds) {
        if (fpVotes.contains(partyId)) {
          totalMajorPartyVotes += fpVotes.at(partyId);
        }
      }
      double completion = seats[seatIndex].node.fpCompletion;
      double confidence = seats[seatIndex].node.fpConfidence;
      return {static_cast<double>(fpVotes.at(0)) / static_cast<double>(totalMajorPartyVotes), completion, confidence};
    }
    return {0.0, 0.0, 0.0};
  }

  TcpShareInformation getSeatTcpInformation(std::string const& seatName) const override {
    int seatIndex = findSeatIndex(seatName);
    if (seatIndex != int(seats.size())) {
      return {seats[seatIndex].node.tcpShares, seats[seatIndex].node.tcpCompletion, seats[seatIndex].node.tcpConfidence};
    }
    return {std::map<int, double>(), 0.0, 0.0};
  }

  std::optional<FloatInformation> getSeatNationalsProportion(std::string const& seatName) const override {
    int seatIndex = findSeatIndex(seatName);
    if (seatIndex != int(seats.size()) && seats[seatIndex].nationalsProportion.has_value()) {
      return std::make_optional<FloatInformation>(
        seats[seatIndex].nationalsProportion.value_or(0.0),
        seats[seatIndex].node.fpCompletion,
        seats[seatIndex].node.fpConfidence
      );
    }
    return std::nullopt;
  }

  void setVariabilitySeed(std::uint64_t seed) { variabilityBaseSeed = seed; }

  // Returns untransformed vote share belonging to parties not included among the project's
  // significant parties, along with independents who don't make the threshold for significance
  FloatInformation getSeatOthersInformation(std::string const& seatName, std::map<int, double> const& representedParties) const override;

  std::optional<LiveData::VoteCountAccount> getSeatVoteCountAccount(
    std::string const& seatName, LiveData::CountKind kind) const override;
  std::optional<double> getLearnedTcpShare(std::string const& seatName, PreferenceModel::Pair pair,
    std::span<PreferenceModel::FinalSource const> sources) const override;
  std::optional<LiveData::AggregateVoteTotals> getSeatAggregateVoteTotals(
    std::string const& seatName) const override;
  LiveData::FinalSeatResult const* getFinalSeatResult(std::string const& seatName) const override;
  LiveData::FinalSeatResult const* getOfficialPrimaries(std::string const& seatName) const override;
  PreferenceModel::PreparedCountObservation const* getPreferenceCountObservation(int district) const override;
  PreferenceModel::SharedThreeWay const* getSharedThreeWay() const override { return sharedThreeWay.get(); }

  // Expose some internals for diagnostics/analysis
  std::optional<LiveData::CountProgress> getCountProgress() const override { return countProgress; }
  LiveStatewidePreferences::Election const* statewidePreferenceInputs() const override { return statewidePreferences.get(); }
  LiveFpTpp::District const* classicPreferenceAccount(int district) const override;
  LiveSourceSeatTcp::Curve const* sourceSeatTcp(int district, int opponent) const override;

  Internals getInternals() const override {
    Internals internals;
    internals.boothTypeBiases = boothTypeTppBiases;
    internals.voteTypeBiases = voteTypeTppBiases;
    internals.boothTypeBiasStdDev = boothTypeTppBiasStdDev;
    internals.voteTypeBiasStdDev = voteTypeTppBiasStdDev;
    internals.boothTypeBiasesRaw = boothTypeTppBiasesRaw;
    internals.voteTypeBiasesRaw = voteTypeTppBiasesRaw;
    internals.boothTypeSourceCount = boothTypeTppSourceCount;
    internals.voteTypeSourceCount = voteTypeTppSourceCount;
    internals.boothTypeVoteCount = boothTypeTppVoteCount;
    internals.voteTypeVoteCount = voteTypeTppVoteCount;
    internals.projected2pp =
      node.tppVotesProjected.at(0)
      / (node.tppVotesProjected.at(0) + node.tppVotesProjected.at(1))
      * 100.0;
    internals.raw2ppDeviation = node.tppDeviation.value_or(0);
    return internals;
  }

  std::vector<BoothSnapshot> getBoothSnapshots() const override;

  nlohmann::json getDiagnosticSnapshot() const;

  std::unique_ptr<LiveData::Provider> generateScenario(
    int iterationIndex) const override;

  std::optional<std::vector<double>> integrateTpp(std::vector<double> const& prior) const override;
  void updateCoalitionMatchups(int district, CoalitionPreference::Scenario& scenario,
    CoalitionPreference::Shares const& current) const override;
  std::optional<LiveData::CoalitionTcpShare> getSeatCoalitionTcpShare(int district,
    int opponent, std::array<double,3> primaryShares) const override;

private:
  // Resolve identity only. The caller must read projections, confidence and
  // deviations from this Election's own seat after locating it, because those
  // values can differ in each scenario. Return seats.size() for an unknown name.
  int findSeatIndex(std::string const& seatName) const;
  // Callers choose a named copy path. Preparation samples own mutable booths;
  // forecast scenarios share frozen booths but still copy seat/region state.
  Election(Election const&) = default;
  Election copyForPreparation() const;
  std::unique_ptr<Election> copyForScenario() const;
  std::vector<Booth> const& readBooths() const { return boothStorage.read(); }
  std::vector<Booth>& preparationBooths() { return boothStorage.edit(); }
  void freezePreparedBooths() { boothStorage.freeze(); }

  void prepareTppIntegration();
  void identifyTppIntegrationSeats();
  void prepareTppCategoryAccounts();
  void prepareMatchedCategoryHistory(int seatIndex);
  void prepareTppReportingOrder();
  LiveTppIntegration::Moments tppJointPrior();
  LiveTppIntegration::Matrix tppReferenceMixtures() const;
  struct CoalitionTcpDistrict {
    int liveIndex;
    LiveCoalitionTcp::Prepared accounts;
  };
  void prepareCoalitionTcpForecasts(Results2::Election const& previousElection,
    Results2::Election const& currentElection, LiveInputRecovery::PairPreferenceHistory const& history,
    LiveInputRecovery::PairPreferenceHistory const& revisedFlows);
  std::vector<LiveTppIntegration::Observation> tppJointObservations();
  double tppExpectedVotes() const;
  std::map<int, double> tppMatchedPreferenceUnits() const;
  double tppPooledPreferenceUnits() const;
  std::optional<double> tppInferredEvidencePercent() const;
  LiveTppComposition::ObservationBlock tppSeatObservations(int seatIndex, double electionExpected,
    double matchedUnits) const;
  std::pair<std::vector<LiveTppIntegration::Observation>, LiveTppIntegration::Matrix>
    tppSeatObservationRows(int seatIndex, double matchedUnits) const;
  // Expected final continuing votes: turnout mean FP under compulsory
  // preferences, projected continuing TPP count under optional preferences.
  double tppBoothTarget(int boothIndex) const;
  // Prior booth expectation in 25*log-odds units: previous booth TPP plus
  // baseline seat swing, or baseline seat absolute TPP when unmatched.
  double tppBoothBaseline(int boothIndex) const;
  void prepareCategoryHistory(int seatIndex, Results2::Seat const& previousSeat,
    Results2::Election const& previousElection, Results2::Election const& currentElection,
    LivePartyConversion::History const& history,
    LiveHistoricalPreferences::History const& notionalHistory);

  double tppSeatReferenceShift(int seatIndex, double priorShare) const;
  double tppBoothMatchedPreferenceUnit(int boothIndex) const;
  void prepareMatchedConversion();
  double heldOutPreferenceOffset(int excludedSeat) const;
  LivePartyConversion::MatchedAccount matchedConversionAccount(int seatIndex) const;
  // seatIndex is the live seat-vector index. referenceShift aligns its booth
  // expectations to the pre-count baseline on the transformed scale. The source
  // group partitions information by TCP coverage, never by map coordinates;
  // Source groups remain private predictors of places whose FP has not arrived.
  std::map<int, LiveTppIntegration::CategoryEvidence> tppCategoryEvidence(int seatIndex, double referenceShift,
    LiveTppIntegration::EvidenceSourceGroup sourceGroup = LiveTppIntegration::EvidenceSourceGroup::All) const;
  void appendTppBoothEvidence(int boothIndex, double referenceShift,
    std::map<int, LiveTppIntegration::CategoryEvidence>& categories,
    LiveTppIntegration::EvidenceSourceGroup sourceGroup) const;
  double tppScenarioCountChange(int seatIndex) const;
  double preparedTppShare(int seatIndex) const;
  nlohmann::json tppIntegrationDiagnostic() const;
  nlohmann::json tppConversionDiagnostic() const;
  std::shared_ptr<LiveTppIntegration::Update const> tppIntegration;
  std::shared_ptr<std::map<int,CoalitionTcpDistrict> const> coalitionTcpDistricts;
  std::vector<int> tppProjectSeatIndices;
  std::vector<int> tppCategoryCodes;
  std::vector<int> tppSyntheticCategoryCodes;
  struct TppCategoryAccount {
    double referenceShift = 0;
    std::map<int, LiveTppComposition::BaselineSource> sources;
    LiveTppComposition::DirectVotes direct;
    std::map<int, LiveTppIntegration::CategoryEvidence> evidence;
    std::map<int, LiveTppComposition::CategoryVoteAccount> votes;
    std::array<std::map<int, LiveTppIntegration::CategoryEvidence>, 2> observationEvidence;
    std::map<int, LiveTppIntegration::ReportingProgress> fpProgress;
    std::vector<int> codes;
    LiveTppComposition::Account account;
    double expectedVotes() const;
  };
  TppCategoryAccount prepareTppCategoryAccount(int seatIndex);
  void prepareTppCategoryVotes(int seatIndex, TppCategoryAccount& account) const;
  LiveTppIntegration::Observation unifyTppCategoryObservation(TppCategoryAccount const& account,
    int category, std::vector<LiveTppIntegration::Observation> const& comparisons,
    double budgetFraction) const;
  void identifySyntheticTppCategories(std::vector<TppCategoryAccount> const& accounts);
  void prepareDirectTppVotes(int seatIndex, TppCategoryAccount& account) const;
  double accountedTpp(int seatIndex, double transformed, bool sample = false) const;
  double accountedTppDerivative(int seatIndex, double transformed) const;
  void prepareTppCategoryProgress(int seatIndex, TppCategoryAccount& account) const;
  void applyTppObservationCoverage(TppCategoryAccount const& account, int group, int code,
    LiveTppIntegration::Observation& observation) const;
  std::shared_ptr<std::vector<TppCategoryAccount> const> tppCategoryAccounts;
  std::shared_ptr<std::vector<LiveTppIntegration::Observation> const> tppReceivedObservations;
  std::shared_ptr<LiveTppComposition::Extension const> tppPriorExtension;
  std::shared_ptr<LivePartyConversion::Calibration const> tppTransferCalibration;
  struct ClassicAccounts;
  std::shared_ptr<ClassicAccounts const> classicPreferenceAccounts;
  void prepareClassicPreferenceAccounts();
  std::optional<LiveDistrictTppLearning::Observation> finalTppComparison(int seatIndex,
    LiveFpTpp::District const& account, std::map<int,double> const& measured) const;
  void prepareSourceSeatTcp();
  std::optional<LiveSourceSeatTcp::Curve> sourceAreaCurve(Seat const& seat, int opponent) const;
  std::shared_ptr<std::map<std::pair<int,int>,LiveSourceSeatTcp::Curve> const> sourceSeatCurves;
  double tppCompositionBudgetScale = 1;
  LiveTppIntegration::ReportingProgress tppOrdinaryReportingProgress;
  template<typename T, typename U>
  void aggregateCollection(T& parent, const std::vector<int>& childIndices, 
    const std::vector<U>& childNodes) const;

  void getNatPartyIndex();

  void loadEstimatedPreferenceFlows();
  LivePartyConversion::History readPartyConversionHistory(Results2::Election const& previousElection,
    Results2::Election const& currentElection) const;
  LiveHistoricalPreferences::History readNotionalPreferenceHistory(Results2::Election const& previousElection,
    Results2::Election const& currentElection) const;
  void prepareNotionalPreferenceOffsets(LivePartyConversion::History const& history);
  LivePartialCount::Counts const& historicalTppCounts(Booth const& booth) const;
  void preparePartyConversionPriors(LivePartyConversion::History const& history,
    Results2::Election const& previousElection,
    Results2::Election const& currentElection);
  LivePartialCount::Flows historicalPartyPreferenceFlows(LivePartyConversion::History const& history,
    std::string const& previousSeatName, LivePartialCount::Counts const& primaries,
    Results2::Election const& previousElection) const;
  void prepareHistoricalBoothFlows(LivePartyConversion::History const& history,
    Results2::Election const& previousElection);
  void prepareDistrictPartyFlows(LivePartyConversion::History const& history,
    Results2::Election const& currentElection);
  void prepareReturningIndependentFlows(Seat& seat, LivePartyConversion::History const& history,
    Results2::Election const& currentElection);
  double districtGreensStrength(Seat const& seat, int party) const;
  double districtGreensResidual(Seat const& seat, LivePartyConversion::History const& history) const;

  // Raw electoral-commission data is only needed while constructing the
  // derived live model. Scenarios copy that model without retaining the raw
  // elections or depending on their lifetime.
  void initializePartyMappings(
    Results2::Election const& previousElection,
    Results2::Election const& currentElection);

  using IndependentTcpMatches = std::map<int, LiveIndependentFlow::Match>; // keyed by live seat index
  IndependentTcpMatches createNodesFromElectionData(
    Results2::Election const& previousElection,
    Results2::Election const& currentElection,
    LivePartyConversion::History const& history,
    LiveHistoricalPreferences::History const& notionalHistory);

  template<typename T>
  std::vector<Node const*> getThisAndParents(T& child) const;

  void calculateTppEstimates(bool withTpp);
  double estimateBoothTpp(Booth const& booth) const;
  void calculatePreviousTpp(Booth& booth) const;
  void calculatePreferenceFlowEvidence(Booth& booth);
  std::optional<LivePartialCount::PreferenceTransfer> historicalPreferenceTransfer(Booth const& booth) const;
  void reportLimitedHistoricalPreferenceEvidence(std::string const& sourceTime);
  double limitedHistoricalPreferenceImpact(Booth const& booth,
    LivePartialCount::PreferenceTransfer const& historical, double reliability) const;
  void recordLimitedHistoricalPreferenceIssue(Booth const& booth,
    LivePartialCount::PreferenceTransfer const& historical, double reliability,
    double impact, std::string const& sourceTime);
  std::string describePreferenceCounts(std::map<int,int> const& counts) const;

  void preparePreferenceCohorts(Results2::Election const& previousElection,
    Results2::Election const& currentElection, LiveInputRecovery::PreferenceHistories const& history);
  void prepareUnreportedPreferenceCohorts(Results2::Election const& previousElection,
    Results2::Election const& currentElection, LiveInputRecovery::PreferenceHistories const& history);
  void preparePreferenceCohort(Booth& booth, Results2::Election const& previousElection,
    Results2::Election const& currentElection, LiveInputRecovery::PreferenceHistory const& history);
  LivePartialCount::Flows classicPreferenceFlows(Booth const& booth, int coalitionParty, bool previous = false) const;
  LivePartialCount::Flows pairPreferenceFlows(Booth const& booth, int first, int second) const;
  std::optional<double> preferenceRateOffset(Booth const& booth, bool current) const;
  double preferencePriorOffset(Booth const& booth, bool includeLocal = true) const;
  std::map<int,double> projectCountedTpp(int boothIndex, double contextShare);
  std::optional<double> rawPendingFirstVotes(Booth const& booth) const;
  void prepareTcpBases(Results2::Election const& previousElection, Results2::Election const& currentElection,
    LiveInputRecovery::PreferenceHistories const& history);
  std::optional<LivePartialCount::RevisedTcp> revisedBoothTcp(Booth const& booth,
    int first, int second, double variation = 0) const;
  std::optional<LivePartialCount::RevisedTcp> revisedBoothTpp(Booth const& booth,
    double variation = 0) const;
  std::optional<LiveTppIntegration::ReceivedTpp> receivedBoothTpp(Booth const& booth) const;
  std::map<int,double> projectDeclarationTpp(int boothIndex);
  bool usesUnmatchedFpTpp(Booth const& booth) const;
  double projectUnmatchedBoothTpp(int boothIndex, double futureShare, double preferenceVariation) const;
  void prepareRetainedClassicCounts(Results2::Election const& previousElection,
    Results2::Election const& currentElection, LiveInputRecovery::PairPreferenceHistory const& history);
  void preparePreferenceLearning(Results2::Election const& previousElection,
    Results2::Election const& currentElection, LiveInputRecovery::PairPreferenceHistory const& history);
  void preparePreferenceCountObservations(Results2::Election const& previousElection,
    Results2::Election const& currentElection);
  int coalitionFinalist(Booth const& booth) const;
  double futurePreferenceOffset(Booth const& booth, int first, int second) const;

  void calculatePreferenceFlowDeviations();

  void determineElectionPreferenceFlowDeviations();
  void determineLargeRegionPreferenceFlowDeviations();
  void determineSeatPreferenceFlowDeviations();
  void determineBoothPreferenceFlowDeviations();

  void includeBaselineResults(Results2::Election const& previousElection, Results2::Election const& currentElection);

  void includeSeatBaselineResults(Results2::Election const& previousElection, Results2::Election const& currentElection);
  void includeLargeRegionBaselineResults();
  void includeElectionBaselineResults();

  void extrapolateBaselineSwings();
  void prepareBoothGeography(TurnoutModel::Prior const& prior, LiveFederalDeclarations::Prior const& declarations);
  void linkVecCentres(TurnoutModelIO::Artifact const& input);
  void prepareVecCentreEstimates(TurnoutModelIO::Artifact const& input);
  void shareVecCentreReturns(std::vector<LiveNewVotes::Shares>& contexts);
  void balanceGeographicOpponents(std::vector<int> const& indexes,
    std::vector<LiveBoothGeography::Place> const& places, LiveBoothGeography::Prepared& geography);
  void prepareNarracanPrimaryPattern(std::vector<int> const& active,
    std::vector<LiveFpEvidence::GeographicRow> const& rows, LiveBoothGeography::Prepared& geography);
  std::optional<std::pair<int,int>> primarySupportHistory(int booth, int candidate) const;
  bool hasComparableFpReturn(int booth, int candidate) const;

  void calculateDeviationsFromBaseline();

  // Propagates information from lower levels to higher levels
  void aggregate();

  void aggregateToSeat(LiveV2::Seat& seat);
  void aggregateToLargeRegion(LargeRegion& largeRegion);
  void aggregateToElection();

  LiveNewVotes::FpEvidence primaryEvidence(Node const& node) const;
  void prepareIndependentPooling(LiveNewVotes::FpEvidence& evidence, Seat const& seat) const;
  void prepareSeatIndependentPooling(Seat& seat) const;
  double fpPoolingObservationWeight(Node const& node, int party, double strength) const;
  std::map<int,double> fpPoolingObservationWeights(LiveNewVotes::FpEvidence const& evidence, double strength) const;
  void retainObservedIndependentPooling(Node const& node, std::map<int,double>& finalDeviations) const;

  Node aggregateFromChildren(const std::vector<Node const*>& nodesToAggregate, Node const* parentNode = nullptr) const;

  // Propagates information from higher levels to lower levels
  void determineSpecificDeviations();
  
  void determineElectionSpecificDeviations();
  void determineLargeRegionSpecificDeviations();
  void determineSeatSpecificDeviations();
  void determineBoothSpecificDeviations();

  void measureFpBoothTypeBiases();
  void measureTppBoothTypeBiases();
  void measureOutstandingOrdinarySwing();
  double openingBoothTpp(Booth const& booth) const;

  using BlindFpProjections = std::vector<std::map<int,double>>;
  BlindFpProjections recomposeVoteCounts();
  void refreshProjectedVoteAggregates();
  void prepareFpEvidence(LiveFederalDeclarations::Prior const& declarations);
  void prepareFpSupportGradients(BlindFpProjections const& blind);
  void prepareFederalDeclarations(Seat const& seat, std::vector<LiveFpEvidence::Unit> const& units,
    LiveFpEvidence::Shares const& factors, LiveFederalDeclarations::Prior const& prior, int party);
  LiveFpEvidence::Unit fpEvidenceUnit(int boothIndex, bool varied = false) const;
  void applyFpEvidence(int boothIndex);
  void prepareMinorCategoryTargets();
  void prepareBorrowedCategorySpreads();
  void refreshFpEvidenceProjections();
  void prepareTppProjectionSensitivities();
  void prepareSeatTppProjectionSensitivities(int seatIndex);
  int fpEvidenceCandidate(int seatIndex, int partyId) const;
  double fpEvidenceNormalStdDev(int seatIndex, int partyId, double localStdDev) const;
  double fpEvidenceDisagreement(int seatIndex, int partyId, double quantile) const;
  void prepareFpIntegration(BlindFpProjections const& blind);
  double fpCategoryDeviation(Booth const& booth, int party) const;
  void prepareOrdinaryFpFit(int seatIndex, BlindFpProjections const& blind,
    LiveData::FpIntegrationInformation& information) const;
  std::vector<double> fittedBatchFp(int index, std::map<int,size_t> const& namedBallot,
    std::vector<double> const& fitted) const;
  void prepareFpBoothComparisons(int seatIndex, BlindFpProjections const& blind,
    LiveData::FpIntegrationInformation& information) const;
  std::vector<LiveData::FpIntegrationInformation> fpIntegrationCentres() const;
  std::vector<LiveData::FpDistributionMoments> measureFpCountMoments();
  void generateSharedFpVariability();
  std::map<int, double> drawSeatFpChanges(int seatIndex) const;

  void calculateTcpPreferenceFlows();
  void prepareReturningIndependentFlows(IndependentTcpMatches const& matches);

  void calculateNationalsProportions();

  // The turnout component supplies one finite count account to every live
  // projection. Prepare counts, refresh progress, then attach party composition.
  // Pair targets include preferences missing on already-counted FP votes.
  void configureInactiveTurnoutContests(TurnoutModelIO::Artifact const& artifact);
  void prepareTurnout(Results2::Election const& currentElection, TurnoutModelIO::Artifact artifact);
  void prepareFinalResults(Results2::Election const& previousElection, Results2::Election const& currentElection);
  double turnoutFpTarget(int boothIndex) const;
  double turnoutPairTarget(int boothIndex) const;
  void refreshTurnoutPairProgress();
  void prepareTurnoutComposition();
  void drawTurnoutCounts(int iterationIndex);
  void refreshTurnoutScenarioProgress();

  void refreshTurnoutFpProgress();

  void recomposeBoothFpVotes(bool allowCurrentData, int boothIndex);
  struct OrdinaryFpHierarchy {
    LiveNewVotes::FpEvidence election;
    std::vector<LiveNewVotes::FpEvidence> regions, seats;
    // Raw candidate counts from the same booth-style sources as seats' movement
    // evidence. Missing historical candidate comparisons use this filtered
    // account, not the whole district tally containing incremental FP batches.
    std::vector<LivePartialCount::Counts> seatCurrentVotes;
  };
  std::shared_ptr<OrdinaryFpHierarchy const> ordinaryFpHierarchy;
  OrdinaryFpHierarchy collectOrdinaryFpEvidence() const;
  void aggregateOrdinaryFpEvidence(OrdinaryFpHierarchy& hierarchy) const;
  void conditionOrdinaryFpEvidence(OrdinaryFpHierarchy& hierarchy) const;
  void prepareNewVoteContexts();
  std::vector<LiveNewVotes::Shares> declarationFpContexts(OrdinaryFpHierarchy const& hierarchy) const;
  LiveNewVotes::Shares declarationFpContext(bool allowCurrentData, int boothIndex,
    OrdinaryFpHierarchy const* hierarchy = nullptr) const;
  std::map<int,double> projectUnreportedFp(bool allowCurrentData, int boothIndex, double currentVoteTarget,
    OrdinaryFpHierarchy const* hierarchy = nullptr, Booth const* categorySource = nullptr) const;
  void projectDeclarationFp(int boothIndex);
  LiveNewVotes::Shares composeDeclarationFp(int boothIndex) const;
  LiveNewVotes::Shares composeDeclarationFp(int boothIndex, LiveNewVotes::Shares const& context) const;
  void updateDeclarationFpProgress(int boothIndex);
  void projectCountedOrdinaryFp(int boothIndex);
  void clearFpProjection(int boothIndex);
  std::map<int,double> mapFpProjection(int boothIndex, LiveNewVotes::Shares const& raw,
    bool allowCurrentData = true) const;
  void storeFpProjection(int boothIndex, std::map<int,double> projection);
  void recordFpProjectionSensitivity(int boothIndex, double additions);
  // recomposing 2CP votes is only ever done with current data
  // as there is no useful offset to calculate
  void recomposeBoothTcpVotes(int boothIndex);
  void recomposeBoothTppVotes(bool allowCurrentData, int boothIndex);

  void recomposeSeatFpVotes(int seatIndex);
  void recomposeSeatTcpVotes(int seatIndex);
  void recomposeSeatTppVotes(int seatIndex);

  void recomposeLargeRegionFpVotes(int largeRegionIndex);
  void recomposeLargeRegionTppVotes(int largeRegionIndex);

  void recomposeElectionFpVotes();
  void recomposeElectionTppVotes();

  void determineElectionFinalFpDeviations(bool allowCurrentData);
  void determineElectionFinalTppDeviation(bool allowCurrentData);

  void determineLargeRegionFinalFpDeviations(bool allowCurrentData, int largeRegionIndex);
  void determineLargeRegionFinalTppDeviation(bool allowCurrentData, int largeRegionIndex);

  void determineSeatFinalFpDeviations(bool allowCurrentData, int seatIndex);
  void determineSeatFinalTppDeviation(bool allowCurrentData, int seatIndex);

  void calculateTppEstimateBias();
  LiveEstimatedTpp::Unit estimatedTppUnit(int boothIndex) const;
  void prepareEstimatedTppEvidence();
  void calculateLivePreferenceFlowDeviations();

  void prepareVariability();
  void resetPreparedVariability();
  std::vector<LiveVariability::Baseline> prepareVariabilityBaselines(bool includeTpp) const;
  std::vector<LiveVariability::Sample> runVariabilitySamples(
    std::vector<LiveVariability::Baseline> const& baselines) const;
  void resetVariabilitySample(Election& working, int sampleIndex) const;
  LiveVariability::Sample sampleVariability(int sampleIndex,
    std::vector<LiveVariability::Baseline> const& baselines, Election& sampleElection) const;
  void storePreparedVariability(std::vector<LiveVariability::Sample> const& samples);
  void logPreparedSummary() const;

  // Rechecking is independent of additions. Prepare its distributions once
  // from current comparable booths, then change only scenario pair accounts.
  void preparePreferenceCorrections(LiveInputRecovery::RecordStatuses const& countStatuses);
  void applyPreferenceCorrections(int iterationIndex);
  void applyCountRevisions(int iterationIndex);
  void applyDirectionalRechecks(int iterationIndex, std::vector<LiveTurnout::Projection>& projected,
    LiveTurnout::ScenarioCounts& counted);

  void generateVariability(int iterationIndex);

  // Map a commission candidate to a forecast party using the election whose
  // votes are being read; current and historical numeric IDs may be reused.
  int mapPartyId(
    int ecCandidateId,
    bool isPrevious,
    Results2::Election const& previousElection,
    Results2::Election const& currentElection);

  double variabilityNormal(double mean, double sd, int itemIndex, std::uint64_t partyId, std::uint32_t tag) const;
  std::uint64_t variabilityKey(int itemIndex, std::uint64_t partyId, std::uint32_t tag) const;
  double drawFpVariability(int seatIndex, int partyId, double localStdDev) const;

  void log(bool includeLargeRegions = false, bool includeSeats = false, bool includeBooths = false) const;

  Node node;

  bool optionalPreferential = false;

  bool createRandomVariation = false;

  std::vector<LargeRegion> largeRegions;
  LivePreparedStorage<Booth> boothStorage;
  std::vector<LiveV2::Seat> seats;

  LivePartyMapping::CommissionIds ecPartyToInternalParty;
  std::map<std::string, int> ecAbbreviationToInternalParty;
  // Prepared once from both rosters and shared by every draw in the snapshot.
  std::shared_ptr<const std::set<int>> returningIndependentBallotIds;

  std::map<int, double> preferenceFlowMap; // preference flows as a percentage
  std::map<int, double> preferenceExhaustMap;
  std::map<int, double> prevPreferenceOverrides; // Covers cases where the preference flow last election is expected to be different

  
  std::map<int, double> finalSpecificFpDeviations; // deviations taking into account change in voter categories
  std::optional<double> finalSpecificTppDeviation; // deviations taking into account change in voter categories
  std::map<int, double> offsetSpecificFpDeviations; // offset to account for new booths, redistribution, etc
  std::optional<double> offsetSpecificTppDeviation; // offset to account for new booths, redistribution, etc

  std::map<Results2::Booth::Type, double> boothTypeTppBiases;
  LiveCategoryReversion::Evidence categoryReversionEvidence;
  std::map<Results2::VoteType, double> voteTypeTppBiases;
  std::map<Results2::Booth::Type, double> boothTypeTppBiasStdDev;
  std::map<Results2::VoteType, double> voteTypeTppBiasStdDev;
  std::map<Results2::Booth::Type, double> boothTypeTppSourceCount;
  std::map<Results2::VoteType, double> voteTypeTppSourceCount;
  std::map<Results2::Booth::Type, double> boothTypeTppVoteCount;
  std::map<Results2::VoteType, double> voteTypeTppVoteCount;

  std::map<int, std::map<Results2::Booth::Type, double>> boothTypeFpBiases;
  std::map<int, std::map<Results2::VoteType, double>> voteTypeFpBiases;
  std::map<int, std::map<Results2::Booth::Type, double>> boothTypeFpBiasStdDev;
  std::map<int, std::map<Results2::VoteType, double>> voteTypeFpBiasStdDev;
  std::map<int, std::map<Results2::Booth::Type, double>> boothTypeFpIterationVariation;
  std::map<int, std::map<Results2::VoteType, double>> voteTypeFpIterationVariation;
  std::map<int, std::map<Results2::Booth::Type, double>> boothTypeFpSourceCount;
  std::map<int, std::map<Results2::VoteType, double>> voteTypeFpSourceCount;
  std::map<int, std::map<Results2::Booth::Type, double>> boothTypeFpVoteCount;
  std::map<int, std::map<Results2::VoteType, double>> voteTypeFpVoteCount;

  // Debug/internal analysis only
  std::map<Results2::Booth::Type, double> boothTypeTppBiasesRaw;
  std::map<Results2::VoteType, double> voteTypeTppBiasesRaw;
  std::map<int, std::map<Results2::Booth::Type, double>> boothTypeFpBiasesRaw;
  std::map<int, std::map<Results2::VoteType, double>> voteTypeFpBiasesRaw;

  int natPartyIndex;

  double nonClassicTppBiasPercentagePoints = 0.0;
  double nonClassicTppBiasConfidence = 0.0;

  int variabilitySampleIndex = 0;
  std::uint64_t variabilityBaseSeed = 0x9e3779b97f4a7c15ULL;

  // Shared immutable preparation; each scenario owns only its projected votes.
  std::shared_ptr<LiveTurnout::Prepared const> turnout;
  struct LearnedPair {
    PreferenceModel::Shares referenceRates;
    std::map<int,LivePreferenceLearning::Projection> categories;
    LivePartialCount::Counts reportedFp;
    double countedFirst = 0, countedSecond = 0, excessTcp = 0;
  };
  using LearnedDistrict = std::map<PreferenceModel::Pair,LearnedPair>;
  struct RankedBoothPools {
    double countedFirst = 0, countedSecond = 0;
    PreferenceModel::Shares pending, future;
  };
  RankedBoothPools rankedBoothPools(Booth const& booth, Seat const& seat, PreferenceModel::Pair pair) const;
  std::map<int,nlohmann::json> rankedBoothBenchmarks(size_t seatIndex, nlohmann::json& seatJson) const;
  std::shared_ptr<std::vector<LearnedDistrict> const> learnedPreferences;
  std::shared_ptr<LiveStatewidePreferences::Election const> statewidePreferences;
  void collectExclusionDistricts(LiveStatewidePreferences::Election& prepared,
    Results2::Election const& previousElection, Results2::Election const& currentElection) const;
  int preferenceModelParty(int party, Seat const& seat) const;
  std::vector<PreferenceModel::Source> preferenceSources(std::map<int,double> const& counts,
    Seat const& seat, double total, bool includeZeroVoteFinalists = false) const;
  void prepareStatewidePreferences(Results2::Election const& previousElection, Results2::Election const& currentElection,
    LiveInputRecovery::PairPreferenceHistory const& history);
  int publishedPreferenceParty(int candidateId, Results2::Election const& previousElection,
    Results2::Election const& currentElection) const;
  void addStatewidePreferenceDistrict(LiveStatewidePreferences::Election& prepared, size_t seatIndex,
    std::set<int> roster, std::span<std::array<int,3> const> rows, Results2::Election const& previousElection,
    Results2::Election const& currentElection, LiveInputRecovery::PairPreferenceHistory const& history) const;
  std::map<PreferenceModel::Pair,LivePartialCount::TcpBasis> statewidePreferenceBatches(Booth const& booth,
    Seat const& seat, Results2::Election const& previousElection, Results2::Election const& currentElection,
    LiveInputRecovery::PairPreferenceHistory const& history) const;
  std::shared_ptr<nlohmann::json const> preferenceLearningDiagnostic;
  std::shared_ptr<std::map<int, PreferenceModel::PreparedCountObservation> const> preferenceCountObservations;
  std::shared_ptr<PreferenceModel::SharedThreeWay const> sharedThreeWay;
  std::set<int> sharedCountSourceDistricts;
  std::shared_ptr<nlohmann::json const> preferenceCountDiagnostic;
  std::optional<LiveData::CountProgress> countProgress;
  bool hasFinalResults = false; // Fast absent-result check in ordinary live iterations.
  // One immutable ordinary-based prior per declaration service. Scenarios
  // share these compact maps and own only their varied future compositions.
  std::shared_ptr<std::vector<LiveNewVotes::Shares> const> newVoteContexts;
  std::shared_ptr<std::vector<LiveFpEvidence::Prepared> const> fpEvidence;
  std::shared_ptr<LiveBoothGeography::Prepared const> boothGeography;
  std::shared_ptr<std::vector<LiveData::FpIntegrationInformation> const> fpIntegration;
  std::map<std::string, TurnoutModelIO::InactiveContest> inactiveContests;
  std::shared_ptr<nlohmann::json const> turnoutDiagnostic;

  struct PreferenceCorrectionSeat {
    int partyA = InvalidPartyIndex, partyB = InvalidPartyIndex;
    bool classic = false;
    LivePreferenceCorrections::SeatDistribution distribution;
  };
  struct PreferenceCorrectionPreparation {
    std::vector<PreferenceCorrectionSeat> seats;
    std::vector<std::map<int, double>> countedTcp;
  };
  // Raw counts and prepared distributions are immutable and shared. Revised
  // FP/TCP/TPP accounts belong to one scenario. The final finite-account handoff
  // retains both preference transfers and signed ballot corrections, including
  // when no routine votes remain outstanding.
  std::shared_ptr<PreferenceCorrectionPreparation const> preferenceCorrections;
  struct DirectionalCountRevision {
    int seat, booth, first, second;
    double votesToFirst;
  };
  std::vector<DirectionalCountRevision> directionalCountRevisions;
  // The separate Liberal and National matchup models use the same sampled
  // revision, but only for the partner whose ballots were actually counted.
  std::map<std::pair<int,int>,double> scenarioCoalitionRecheckVotes;
  std::shared_ptr<LiveTurnout::ScenarioCounts const> scenarioCountedVotes;
  std::shared_ptr<nlohmann::json const> preferenceCorrectionDiagnostic;

	PollingProject& project;
	Simulation& sim;
	SimulationRun& run;
};

} // namespace LiveV2
