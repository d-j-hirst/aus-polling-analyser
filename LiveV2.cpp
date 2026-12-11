#include "LiveV2.h"
#include "LiveVecCentreGeography.h"

#include "General.h"
#include "PollingProject.h"
#include "RandomGenerator.h"
#include "SpecialPartyCodes.h"
#include "LiveTurnoutMath.h"
#include "LivePartyMapping.h"
#include "LiveIndependentMapping.h"
#include "LiveTppSensitivity.h"
#include "LiveResultsInput.h"
#include "LiveStatewidePreferences.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <exception>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <numeric>
#include <ranges>
#include <set>
#include <sstream>
#include <string_view>
#include <thread>

// LiveV2 turns parsed current/previous election results into the hierarchical
// live-data provider consumed by SimulationIteration. The main processing flow
// is coordinated by Election::Election:
//
// * Node/Booth/Seat/LargeRegion hold mapped counts and derived state.
// * initializePartyMappings/createNodesFromElectionData build the hierarchy.
// * calculateTppEstimates through determineSpecificDeviations derive observed
//   swings relative to the no-results simulation baseline.
// * recomposeVoteCounts projects complete FP/TCP/TPP counts.
// * prepareVariability/generateVariability add deterministic scenario noise.
//
// Raw electoral-commission parsing belongs in ElectionData.cpp; this file
// assumes that parser-level structural validation has already succeeded.

using namespace LiveV2;

constexpr double VoteObsWeightStrength = 250.0;
constexpr double PreferenceFlowObsWeightStrength = 200.0;
// Operator notices concern materially limited historical evidence. A tiny
// genuine unanimous pool can be weak information without being a data error.
// This vote-scale threshold controls notices only, not the reliability fade.
constexpr double HistoricalPreferenceWarningVotes = 10;
constexpr double DifferentSeatRelevanceModifier = 0.1;
// Effective breadth scale for the retained inferred-TPP bias diagnostic.
constexpr double NonClassicBiasEffectiveBoothScale = 5.0;
constexpr double MaxPreferenceVoteTotalDifference = double(LivePartialCount::ComparableTotalFraction);
constexpr int VariabilityPreparationSamples = 288;
constexpr int VariabilityPreparationThreads = 24;

// Keep LiveV2 draws independent from other deterministic RNG users whose tag
// enums start at the same values and otherwise produce identical keys.
constexpr std::uint64_t LiveVariabilityDomain = 0x4c69766556320001ULL;

namespace {

// A physical early centre and the aggregate Early service represent in-
// district early voting. Declaration PrePoll is kept separate because it
// can represent early absent voters. Special election-day locations also
// have their own category and inherit the ordinary baseline when sparse.
int preferenceCategory(Booth const& booth) {
  if (booth.voteType == Results2::VoteType::Early || booth.boothType == Results2::Booth::Type::Ppvc)
    return int(Results2::VoteType::Early);
  if (booth.voteType != Results2::VoteType::Ordinary) return int(booth.voteType);
  if (booth.boothType == Results2::Booth::Type::Normal || booth.boothType == Results2::Booth::Type::Invalid)
    return LivePreferenceLearning::Ordinary;
  return 100 + int(booth.boothType);
}

std::string_view preferenceCategoryName(int code) {
  if (code == LivePreferenceLearning::Ordinary) return "Ordinary";
  if (code >= 100) return LiveData::boothTypeName(LiveData::BoothType(code - 100));
  return LiveData::voteTypeName(LiveData::VoteType(code));
}

std::vector<std::string> normalizeCandidateNameTokens(std::string const& name) {
  std::string cleaned;
  cleaned.reserve(name.size());
  for (char ch : name) {
    unsigned char uch = static_cast<unsigned char>(ch);
    if (std::isalnum(uch)) {
      cleaned.push_back(static_cast<char>(std::tolower(uch)));
    } else {
      cleaned.push_back(' ');
    }
  }

  std::istringstream tokenStream(cleaned);
  std::vector<std::string> tokens;
  std::string token;
  while (tokenStream >> token) {
    tokens.push_back(token);
  }
  std::sort(tokens.begin(), tokens.end());
  return tokens;
}

int candidateNameMatchScore(std::string const& lhs, std::string const& rhs) {
  auto lhsTokens = normalizeCandidateNameTokens(lhs);
  auto rhsTokens = normalizeCandidateNameTokens(rhs);
  if (lhsTokens.empty() || rhsTokens.empty()) return 0;
  if (lhsTokens == rhsTokens) return 1000 + int(lhsTokens.size());

  std::set<std::string> lhsSet(lhsTokens.begin(), lhsTokens.end());
  std::set<std::string> rhsSet(rhsTokens.begin(), rhsTokens.end());
  int overlap = 0;
  for (auto const& token : lhsSet) {
    if (rhsSet.contains(token)) {
      ++overlap;
    }
  }
  if (overlap == 0) return 0;

  int unionSize = int(lhsSet.size() + rhsSet.size() - overlap);
  return overlap * 100 - unionSize;
}

std::string lowerCasePrefix(std::string const& value, size_t length) {
  std::string prefix = value.substr(0, length);
  std::ranges::transform(prefix, prefix.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return prefix;
}

void rejectTcpWithoutFpCandidates(
  std::map<int, int>& tcpVotes,
  std::map<int, int> const& fpVotes,
  std::string const& boothName,
  std::string_view electionDescription) {
  for (auto const& [partyId, _] : tcpVotes) {
    if (fpVotes.contains(partyId)) continue;

    logger << "Warning: Rejecting " << electionDescription << " TCP votes for booth "
      << boothName << " because mapped party " << partyId
      << " has no corresponding FP candidate.\n";
    tcpVotes.clear();
    return;
  }
}

double expectedVotesForAggregation(Node const& node) {
  double const projectedVotes = node.totalFpVotesProjected();
  if (projectedVotes > 0.0) return projectedVotes;

  int const previousVotes = node.totalVotesPrevious();
  if (previousVotes > 0) return double(previousVotes);

  // Newly created booths have no historical size. Their current count is the
  // best available lower-bound estimate and must not be silently weighted zero.
  return double(node.totalFpVotesCurrent());
}

std::map<int, double> projectedVoteShares(
  std::map<int, double> const& projectedVotes,
  std::string_view scope) {
  double totalVotes = 0.0;
  for (auto const& [partyId, votes] : projectedVotes) {
    if (!std::isfinite(votes) || votes < 0.0) {
      throw std::runtime_error(
        std::string(scope) + " has invalid projected FP votes for party "
        + std::to_string(partyId) + ".");
    }
    totalVotes += votes;
  }
  if (!std::isfinite(totalVotes) || totalVotes <= 0.0) {
    throw std::runtime_error(
      std::string(scope) + " has no positive projected FP vote total.");
  }

  std::map<int, double> shares;
  for (auto const& [partyId, votes] : projectedVotes) {
    shares[partyId] = votes / totalVotes;
  }
  return shares;
}

std::optional<double> projectedTppAlpShare(
  std::map<int, double> const& projectedVotes,
  std::string_view scope) {
  double totalVotes = 0.0;
  for (auto const& [partyId, votes] : projectedVotes) {
    if (!std::isfinite(votes) || votes < 0.0) {
      throw std::runtime_error(
        std::string(scope) + " has invalid projected TPP votes for party "
        + std::to_string(partyId) + ".");
    }
    totalVotes += votes;
  }
  if (!std::isfinite(totalVotes)) {
    throw std::runtime_error(
      std::string(scope) + " has a non-finite projected TPP total.");
  }
  if (totalVotes == 0.0) return std::nullopt;
  if (!projectedVotes.contains(0) || !projectedVotes.contains(1)) {
    throw std::runtime_error(
      std::string(scope) + " does not contain both major-party TPP votes.");
  }
  return projectedVotes.at(0) / totalVotes;
}


}

double obsWeight(double confidence, double strength = VoteObsWeightStrength) {
  // TODO: Calibrate this confidence-to-weight curve against historical live
  // counts. Its shape and the level-specific strengths are currently heuristic.
  return LiveSimulationMath::observationWeight(confidence, strength);
}

double variabilityProgressWeight(double completion) {
  if (!std::isfinite(completion)) {
    throw std::runtime_error(
      "Cannot weight variability using non-finite completion.");
  }
  // This fast phase-in preserves exact zero-results behaviour. Its shape is a
  // heuristic and should eventually be calibrated from historical snapshots.
  return 1.0 - std::exp(-std::clamp(completion, 0.0, 1.0) * 50.0);
}

enum class VariabilityTag : std::uint32_t {
  BoothProjectionFp = 2,
  NonOrdinaryTcp = 3,
  PreferenceFlow = 4,
  TcpSwing = 5,
  TcpSwingDifferentCandidate = 6,
  NonOrdinaryTpp = 7,
  BoothProjectionTpp = 8,
  GenerateFpVariability = 11,
  GenerateTcpVariability = 13,
  GenerateBoothTypeFpVariability = 16,
  GenerateVoteTypeFpVariability = 17,
  GenerateFpEvidenceEndpoint = 18,
  RevisedTcpTransfers = 73,
  SharedLearnedPreferenceCategory = 820,
  DistrictLearnedPreferenceCategory = 821,
};

void Node::log() const
{
  PA_LOG_VAR(relevanceModifier);
  PA_LOG_VAR(fpVotesCurrent);
  PA_LOG_VAR(fpVotesPrevious);
  PA_LOG_VAR(fpShares);
  PA_LOG_VAR(fpSwings);
  PA_LOG_VAR(tcpVotesCurrent);
  PA_LOG_VAR(tcpVotesPrevious);
  PA_LOG_VAR(tcpShares);
  PA_LOG_VAR(tcpSwings);
  PA_LOG_VAR(tppSharePrevious);
  PA_LOG_VAR(tppShare);
  PA_LOG_VAR(tppSwing);
  PA_LOG_VAR(fpConfidence);
  PA_LOG_VAR(tcpConfidence);
  PA_LOG_VAR(tppConfidence);
  PA_LOG_VAR(fpCompletion);
  PA_LOG_VAR(tcpCompletion);
  PA_LOG_VAR(tppCompletion);
  PA_LOG_VAR(fpSharesPercent());
  PA_LOG_VAR(tcpSharesPercent());
  PA_LOG_VAR(fpSharesBaseline);
  PA_LOG_VAR(fpSwingsBaseline);
  PA_LOG_VAR(tppShareBaseline);
  PA_LOG_VAR(tppSwingBaseline);
  PA_LOG_VAR(fpDeviations);
  PA_LOG_VAR(tppDeviation);
  PA_LOG_VAR(specificFpDeviations);
  PA_LOG_VAR(specificTppDeviation);
  PA_LOG_VAR(preferenceFlowDeviation);
  PA_LOG_VAR(preferenceFlowConfidence);
  PA_LOG_VAR(specificPreferenceFlowDeviation);
  PA_LOG_VAR(runningParties);
  PA_LOG_VAR(fpVotesProjected);
  PA_LOG_VAR(tppVotesProjected);
  PA_LOG_VAR(tcpVotesProjected);
}

int Node::totalFpVotesCurrent() const {
  return std::accumulate(fpVotesCurrent.begin(), fpVotesCurrent.end(), 0,
    [](int sum, const auto& pair) { return sum + pair.second; });
}

int Node::totalTcpVotesCurrent() const {
  return std::accumulate(tcpVotesCurrent.begin(), tcpVotesCurrent.end(), 0,
    [](int sum, const auto& pair) { return sum + pair.second; });
}

int Node::totalTcpVotesPrevious() const {
  return std::accumulate(tcpVotesPrevious.begin(), tcpVotesPrevious.end(), 0,
    [](int sum, const auto& pair) { return sum + pair.second; });
}

int Node::totalVotesPrevious() const {
  return std::accumulate(fpVotesPrevious.begin(), fpVotesPrevious.end(), 0,
    [](int sum, const auto& pair) { return sum + pair.second; });
}

double Node::totalFpVotesProjected() const {
  return std::accumulate(fpVotesProjected.begin(), fpVotesProjected.end(), 0.0,
    [](double sum, const auto& pair) { return sum + pair.second; });
}

double Node::totalTcpVotesProjected() const {
  return std::accumulate(tcpVotesProjected.begin(), tcpVotesProjected.end(), 0.0,
    [](double sum, const auto& pair) { return sum + pair.second; });
}

bool isMajorParty(int partyId, int natPartyIndex) {
  return partyId == 0 || partyId == 1 || partyId == natPartyIndex;
}

// Helper function to determine if a given tcp set is a valid tpp set
bool isTppSet(const auto& shares, int natPartyIndex) {
  return shares.contains(0) && (shares.contains(1) || shares.contains(natPartyIndex));
};

Booth::Booth(
  Results2::Booth const& currentBooth,
  std::optional<Results2::Booth const*> previousBooth,
  std::function<int(int, bool)> partyMapper,
  int parentSeatId,
  int natPartyIndex,
  bool sameSeat
)
  : name(currentBooth.name), parentSeatId(parentSeatId), sourceId(currentBooth.vecCentreSourceId >= 0 ? currentBooth.vecCentreSourceId : currentBooth.id),
  voteType(Results2::VoteType::Ordinary), boothType(currentBooth.type),
  coords(currentBooth.coords), sameSeat(sameSeat)
{

  // Helper function to process votes, calculate shares and swings
  auto processVotes = [this, &currentBooth, &partyMapper](
      const auto& currentVotes, const auto& previousVotes, 
      auto& currentMap, auto& previousMap, auto& sharesMap, auto& swingsMap, bool isTcp = false) {
    // Usually each candidate maps to a different modelling party. Configured
    // aliases can combine parties, so add their counts rather than allowing
    // the last candidate to replace votes already assigned to that group.
    for (auto const& [id, votes] : currentVotes) {
      int mappedPartyId = partyMapper(id, false);
      currentMap[mappedPartyId] += votes;
    }

    // Extract votes from previous booth if available
    if (previousVotes) {
      for (auto const& [id, votes] : *previousVotes) {
        int mappedPartyId = partyMapper(id, true);
        previousMap[mappedPartyId] += votes;
      }
    }

    if (isTcp) {
      rejectTcpWithoutFpCandidates(
        previousMap, node.fpVotesPrevious, name, "previous-election");
    }

    for (auto const& [partyId, votes] : currentMap) {
      node.runningParties.insert(partyId);
    }

    // Current records were validated and recovered before party mapping.
    // Keep historical comparability checks above, but do not silently alter
    // this shared effective account or omit its operator warning here.
    int totalCurrentVotesCounted = std::accumulate(currentMap.begin(), currentMap.end(), 0,
      [](int sum, const auto& pair) { return sum + pair.second; });

    // FP and TCP shares must each use the total from their own count. In
    // particular, savings provisions can make the two totals differ.
    double totalCurrentVotes = static_cast<double>(totalCurrentVotesCounted);
    double totalPreviousVotes = static_cast<double>(std::accumulate(
      previousMap.begin(), previousMap.end(), 0,
      [](int sum, const auto& pair) { return sum + pair.second; }));

    // Calculate shares and swings
    if (totalCurrentVotes > 0) {
      for (auto const& [partyId, votes] : currentMap) {
        // Smooth only analytical FP proportions. TCP and integer observations
        // retain their recorded values and their own count denominator.
        double currentShare = isTcp ? static_cast<double>(votes) / totalCurrentVotes * 100.0 :
          double(100*LiveNewVotes::smoothedShare(votes,totalCurrentVotes,currentMap.size()));
        double currentTransformed = isTcp ? transformVoteShare(std::clamp(currentShare, 0.01, 99.99)) :
          double(25*LivePartialCount::logOdds(currentShare*.01));
        sharesMap[partyId] = currentTransformed;
        if (previousMap.contains(partyId) && totalPreviousVotes > 0) {
          double previousShare = static_cast<double>(previousMap.at(partyId)) / totalPreviousVotes * 100.0;
          double previousTransformed = transformVoteShare(std::clamp(previousShare, 0.01, 99.99));
          double change = currentTransformed - previousTransformed;
          swingsMap[partyId] = change;
        }
      }
    }
  };

  // Process first preference votes
  processVotes(
    currentBooth.fpVotes, 
    previousBooth ? std::optional(previousBooth.value()->fpVotes) : std::nullopt,
    node.fpVotesCurrent, node.fpVotesPrevious, node.fpShares, node.fpSwings
  );

  // Process two-candidate-preferred votes
  processVotes(
    currentBooth.tcpVotesCandidate, 
    previousBooth ? std::optional(previousBooth.value()->tcpVotesCandidate) : std::nullopt,
    node.tcpVotesCurrent, node.tcpVotesPrevious, node.tcpShares, node.tcpSwings, true
  );


  // Determine tpp share and swing, if available
  calculateTppSwing(natPartyIndex);

  // Booths are either complete or not in, so confidence is 1 if there are votes, 0 otherwise
  // We'll handle partial results (like absent/postal votes that are in different batches) later
  // as well as the usually very minor changes that occur when the check count is performed.
  node.fpConfidence = node.fpSwings.size() > 0 ? 1 : 0;
  node.tcpConfidence = node.tcpSwings.size() > 1 ? 1 : 0;
  node.tppConfidence = node.tppSwing.has_value() ? 1 : 0;

  node.fpCompletion = node.totalFpVotesCurrent() > 0 ? 1 : 0;
  node.tcpCompletion = node.totalTcpVotesCurrent() > 0 ? 1 : 0;
  node.tppCompletion = node.totalTcpVotesCurrent() > 0 && isTppSet(node.tcpVotesCurrent, natPartyIndex) ? 1 : 0;

  if (currentBooth.incrementalFp) {
    // Before the turnout account is prepared, historical size supplies only a
    // provisional progress denominator for mixed early/day places. A first day
    // batch must not enter the initial pooled swings as a completed early place.
    // refreshFpBoothProgress replaces this denominator with the common turnout
    // target once available; the published candidate counts are unchanged.
    double expected = double(std::max(node.totalVotesPrevious(),node.totalFpVotesCurrent()));
    double fpProgress = expected > 0 ? double(node.totalFpVotesCurrent())/expected : 0;
    double tcpProgress = expected > 0 ? std::min(1.0,double(node.totalTcpVotesCurrent())/expected) : 0;
    node.fpConfidence *= fpProgress; node.fpCompletion *= fpProgress;
    node.tcpConfidence *= tcpProgress; node.tcpCompletion *= tcpProgress;
    node.tppConfidence *= tcpProgress; node.tppCompletion *= tcpProgress;
  }

  // For booths previously different seat, we reduce their relevance for projections
  // as they are less likely to be indicative of the remaining votes in the seat
  // than booths from the same seat
  node.relevanceModifier = sameSeat ? 1.0 : DifferentSeatRelevanceModifier;
  // Either count can establish the size of this centre. A ballot counted
  // on both FP and TCP contributes once. This scales shared evidence only.
  ppvcTransferWeight = LiveFpEvidence::ppvcTransferWeight(
    boothType == Results2::Booth::Type::Ppvc && !currentBooth.incrementalFp,
    std::max(node.totalFpVotesCurrent(),node.totalTcpVotesCurrent()));
  node.relevanceModifier *= ppvcTransferWeight;
}

Booth::Booth(
  Results2::Seat::VotesByType const& currentFpVotes,
  Results2::Seat::VotesByType const& currentTcpVotes,
  std::optional<Results2::Seat::VotesByType const*> previousFpVotes,
  std::optional<Results2::Seat::VotesByType const*> previousTcpVotes,
  Results2::VoteType voteType,
  std::function<int(int, bool)> partyMapper,
  int parentSeatId,
  int natPartyIndex,
  bool sameSeat
)
  : name(Results2::voteTypeName(voteType)), parentSeatId(parentSeatId), voteType(voteType), boothType(Results2::Booth::Type::Other),
  sameSeat(sameSeat)
{
  auto processVotes = [this, &partyMapper, voteType](
    Results2::Seat::VotesByType const& currentVotes,
    std::optional<Results2::Seat::VotesByType const*> previousVotes,
    auto& currentMap, auto& previousMap, auto& sharesMap, auto& swingsMap, bool isTcp = false)
    {
      // Incremental categories use the same grouping as ordinary booths:
      // preserve all candidate votes when configured aliases share a party.
      for (auto const& [partyId, votes] : currentVotes) {
        auto const voteIt = votes.find(voteType);
        if (voteIt == votes.end()) continue;
        int mappedPartyId = partyMapper(partyId, false);
        currentMap[mappedPartyId] += voteIt->second;
      }
      // Extract votes from previous booth if available
      if (previousVotes) {
        for (auto const& [partyId, votes] : *(previousVotes.value())) {
          if (!votes.contains(voteType)) continue;
          int mappedPartyId = partyMapper(partyId, true);
          previousMap[mappedPartyId] += votes.at(voteType);
        }
      }

      if (isTcp) {
        rejectTcpWithoutFpCandidates(
          previousMap, node.fpVotesPrevious, name, "previous-election");
      }

      for (auto const& [partyId, votes] : currentMap) {
        node.runningParties.insert(partyId);
      }

      // Partial declaration preferences remain valid measured counts. Current
      // contradictions have already been handled by the shared input boundary.
      // Calculate total votes for percentages
      // Need to actually calculate this because the fp and tcp can be legitimately different for incremental booths
      double totalCurrentVotes = static_cast<double>(std::accumulate(currentMap.begin(), currentMap.end(), 0,
        [](int sum, const auto& pair) { return sum + pair.second; }));
      double totalPreviousVotes = static_cast<double>(std::accumulate(previousMap.begin(), previousMap.end(), 0,
        [](int sum, const auto& pair) { return sum + pair.second; }));
      // Calculate shares and swings
      if (totalCurrentVotes > 0) {
        for (auto const& [partyId, votes] : currentMap) {
          if (isTcp && (votes == 0 || votes >= totalCurrentVotes)) {
            continue;
          }
          // A tiny first declaration batch must provide finite, weak FP
          // evidence even when a candidate happens to receive no votes yet.
          double share = isTcp ? static_cast<double>(votes) / totalCurrentVotes * 100.0 :
            double(100*LiveNewVotes::smoothedShare(votes,totalCurrentVotes,currentMap.size()));
          double currentTransformed = isTcp ? transformVoteShare(share) :
            double(25*LivePartialCount::logOdds(share*.01));
          sharesMap[partyId] = currentTransformed;
          if (previousMap.contains(partyId) && totalPreviousVotes > 0) {
            if (previousMap.at(partyId) == 0 || previousMap.at(partyId) >= totalPreviousVotes) {
              continue;
            }
            double previousTransformed = transformVoteShare(static_cast<double>(previousMap.at(partyId)) / totalPreviousVotes * 100.0);
            double change = currentTransformed - previousTransformed;
            swingsMap[partyId] = change;
          }
        }
      }
    };

  // Process first preference votes
  processVotes(
    currentFpVotes,
    previousFpVotes ? std::optional(previousFpVotes.value()) : std::nullopt,
    node.fpVotesCurrent, node.fpVotesPrevious, node.fpShares, node.fpSwings
  );

  // Process two-candidate-preferred votes
  processVotes(
    currentTcpVotes,
    previousTcpVotes && (*previousTcpVotes)->size() ? std::optional(previousTcpVotes.value()) : std::nullopt,
    node.tcpVotesCurrent, node.tcpVotesPrevious, node.tcpShares, node.tcpSwings, true
  );

  // Determine tpp share and swing, if available
  calculateTppSwing(natPartyIndex);

  // For incremental booths our confidence will increase as more votes are counted
  // but as we don't actually know how many votes are left to be counted
  // the confidence will plateau at 0.95
  // (this needs to be quite high to prevent the offset from incorrectly bleeding into the
  // votes for close TPP seats)
  double const previousVoteTotal = double(node.totalVotesPrevious());
  auto progressFromPrevious = [previousVoteTotal](int currentVotes) {
    if (previousVoteTotal <= 0.0) return 0.0;
    return std::min(double(currentVotes) / previousVoteTotal, 0.95);
  };
  node.fpConfidence = progressFromPrevious(node.totalFpVotesCurrent());
  // If we can't compare tcp swings due to difference matchup, keep tcp confidence to zero 
  node.tcpConfidence = node.tcpSwings.size()
    ? progressFromPrevious(node.totalTcpVotesCurrent())
    : 0.0;
  node.tppConfidence = std::min(
    std::max(
      // TCP vote progress should only be counted as TPP confidence if it's actually a TPP matchup
      isTppSet(node.tcpVotesCurrent, natPartyIndex)
        ? progressFromPrevious(node.totalTcpVotesCurrent())
        : 0.0,
      progressFromPrevious(node.totalFpVotesCurrent()) * 0.5
    ),
    0.95
  );

  node.fpCompletion = node.fpConfidence;
  node.tcpCompletion = node.tcpConfidence;
  // The same as tppConfidence but without the approximation from FPs
  node.tppCompletion = isTppSet(node.tcpVotesCurrent, natPartyIndex)
    ? progressFromPrevious(node.totalTcpVotesCurrent())
    : 0.0;

  // For booths previously different seat, we reduce their relevance for projections
  // as they are less likely to be indicative of the remaining votes in the seat
  // than booths from the same seat
  node.relevanceModifier = sameSeat ? 1.0 : DifferentSeatRelevanceModifier;
}

std::optional<double> Election::rawPendingFirstVotes(Booth const& booth) const {
  auto const& n = booth.node;
  auto const& tcp = booth.tppCount(natPartyIndex);
  double const tcpVotes = LivePartialCount::total(tcp);
  double const pending = n.totalFpVotesCurrent()-tcpVotes;
  if (tcpVotes <= 0 || pending <= 0) return {};
  // Match projectCountedTpp/projectDeclarationTpp's received-vote accounting.
  // Counted preferences stay fixed; only FP awaiting preferences is inferred,
  // using the same historical/pooled flows and retained matching FP/TCP cohort.
  // This deliberately excludes the forecast's not-yet-received FP voters.
  if (optionalPreferential) return pending*tcp.at(0)/tcpVotes;
  int const coalition = tcp.contains(natPartyIndex) ? natPartyIndex : 1;
  return LivePartialCount::pendingFirst(n.fpVotesCurrent,tcp,
    classicPreferenceFlows(booth,coalition),preferencePriorOffset(booth),
    booth.tppPreferenceEvidence(),0,coalition);
}

LivePartialCount::Counts const& Booth::tppCount(int natPartyIndex) const {
  if (node.tcpVotesCurrent.size() == 2 && isTppSet(node.tcpVotesCurrent,natPartyIndex) &&
      node.totalTcpVotesCurrent() > 0)
    return node.tcpVotesCurrent;
  if (retainedClassic) return retainedClassic->basis.tcp;
  static LivePartialCount::Counts const unavailable;
  return unavailable;
}

// Match the classic count to the primary votes that accompanied it. The
// active non-classic TCP may have its own independent FP revision account.
LivePartialCount::Counts const& Booth::tppPreferencePrimaries() const {
  if (retainedClassic) return retainedClassic->basis.fp;
  return hasTcpRevision() ? tcpBasis->fp : node.fpVotesCurrent;
}

std::map<int,double> Booth::tppLowerBounds(int natPartyIndex) const {
  auto const& tcp = tppCount(natPartyIndex);
  if (&tcp == &node.tcpVotesCurrent) return tcpLowerBounds();
  if (retainedClassic && retainedClassic->fpRevisionBounds) {
    int const coalition = tcp.contains(natPartyIndex) ? natPartyIndex : 1;
    auto const& bounds = *retainedClassic->fpRevisionBounds;
    return {{0,bounds.lower},{coalition,bounds.votes-bounds.upper}};
  }
  return {tcp.begin(),tcp.end()};
}

void Election::prepareRetainedClassicCounts(Results2::Election const& previousElection,
  Results2::Election const& currentElection, LiveInputRecovery::PairPreferenceHistory const& history) {
  // A valid earlier Labor/Coalition count is still a count of those same
  // ballots. Attach it to TPP independently of the current indicative TCP.
  // The history lookup allows a small number of primary removals. For those
  // rechecks use a bounded TPP estimate of the original count plus the changes.
  if (history.empty()) return;
  auto mapCounts = [&](LivePartialCount::Counts const& original) {
    LivePartialCount::Counts mapped;
    for (auto const& [candidate,votes] : original)
      mapped[mapPartyId(candidate,false,previousElection,currentElection)] += votes;
    return mapped;
  };
  for (auto& booth : preparationBooths()) {
    if (!booth.tppCount(natPartyIndex).empty()) continue;
    auto const& seat = seats.at(booth.parentSeatId);
    std::string role = booth.voteType != Results2::VoteType::Ordinary ? "declaration" :
      booth.boothType == Results2::Booth::Type::Ppvc ? "ppvc" : "ordinary";
    auto found = history.find(seat.name+"/"+role+"/"+booth.name);
    if (found == history.end()) continue;
    for (auto const& [pair,cohort] : found->second) {
      auto tcp = mapCounts(cohort.tcp);
      if (tcp.size() != 2 || !isTppSet(tcp,natPartyIndex) || (booth.retainedClassic &&
          booth.retainedClassic->observedAt >= cohort.tcpTime)) continue;
      auto fp = mapCounts(cohort.fp);
      bool const fpRevised = std::any_of(fp.begin(),fp.end(),[&](auto const& row) {
        return row.second > LivePartialCount::value(booth.node.fpVotesCurrent,row.first);
      });
      LivePartialCount::TcpBasis basis{std::move(fp),std::move(tcp),{},cohort.recheckedReconciledPair};
      for (auto const& [candidate,counts] : cohort.transfers) {
        auto& target = basis.transfers[mapPartyId(candidate,false,previousElection,currentElection)];
        for (auto const& [finalist,votes] : mapCounts(counts)) target[finalist] += votes;
      }
      Booth::RetainedClassicCount retained{std::move(basis),cohort.tcpTime,{},{}};
      if (fpRevised) {
        // A TCP excess over the original FP cannot be assigned to a known
        // cohort. Keep that case out of the revised count path.
        int const coalition = retained.basis.tcp.contains(natPartyIndex) ? natPartyIndex : 1;
        LivePartialCount::Flows neutral;
        for (auto const& [party,votes] : booth.node.fpVotesCurrent)
          neutral[party] = party == 0 ? 1.0 : party == coalition ? 0.0 : .5;
        retained.fpRevisionBounds = LivePartialCount::reviseRetainedTcp(booth.node.fpVotesCurrent,
          retained.basis,neutral,0,0,coalition);
        if (!retained.fpRevisionBounds) continue;
      }
      booth.retainedClassic = std::move(retained);
    }
    if (booth.retainedClassic) {
      auto& retained = *booth.retainedClassic;
      auto const& tcp = retained.basis.tcp;
      auto const& fp = retained.basis.fp;
      int const coalition = tcp.contains(natPartyIndex) ? natPartyIndex : 1;
      auto const flows = classicPreferenceFlows(booth,coalition);
      // Train from the original measurements. A later allocation estimated
      // from these flows supplies no additional evidence about those flows.
      retained.preferenceEvidence = LivePartialCount::measure(fp,tcp,flows,0,coalition,true);
      if (retained.preferenceEvidence && (booth.notionalPreferenceOffset || booth.evcDistrictAccount >= 0)) {
        auto exact = LiveHistoricalPreferences::fitOffset(fp,tcp,flows,0,coalition);
        if (exact) retained.preferenceEvidence->offset = *exact;
      }
      double const votes = LivePartialCount::total(tcp);
      auto const& bounds = retained.fpRevisionBounds;
      double const measured = bounds ? bounds->votes-bounds->uncertainVotes() : votes;
      booth.node.tppShare = 25*std::log((tcp.at(0)+.25)/(votes-tcp.at(0)+.25));
      booth.node.tppCompletion = std::min(1.,measured/booth.node.totalFpVotesCurrent());
      booth.node.tppConfidence = booth.node.tppCompletion;
    }
  }
}

void Election::prepareTcpBases(Results2::Election const& previousElection,
  Results2::Election const& currentElection, LiveInputRecovery::PreferenceHistories const& history) {
  // Map original counted accounts before any preference-flow training. Keep
  // candidate identity until this boundary, including independent identities.
  auto mapCounts = [&](auto const& counts) {
    LivePartialCount::Counts mapped;
    for (auto const& [candidate,votes] : counts)
      mapped[mapPartyId(candidate,false,previousElection,currentElection)] += votes;
    return mapped;
  };
  auto& locations = preparationBooths();
  for (int b = 0; b < int(locations.size()); ++b) {
    auto& booth = locations[b];
    auto role = booth.voteType != Results2::VoteType::Ordinary ? "declaration" :
      booth.boothType == Results2::Booth::Type::Ppvc ? "ppvc" : "ordinary";
    auto found = history.find(seats.at(booth.parentSeatId).name+"/"+role+"/"+booth.name);
    if (found == history.end()) continue;
    if (auto const& revision = found->second.directionalRecheck; revision && revision->votesToFirst != 0) {
      int first = mapPartyId(revision->finalists.first,false,previousElection,currentElection);
      int second = mapPartyId(revision->finalists.second,false,previousElection,currentElection);
      auto const& tcp = booth.node.tcpVotesCurrent;
      // Category aggregation or a handover can change the represented pair.
      // Carry a correction only when the booth used by this forecast still
      // has both of the original, separately identifiable candidates.
      if (first != second && tcp.size()==2 && tcp.contains(first) && tcp.contains(second)) {
        booth.directionalRecheck = true;
        directionalCountRevisions.push_back({booth.parentSeatId,b,first,second,revision->votesToFirst});
      }
    }
    auto const& source = found->second.tcpBasis ? found->second.tcpBasis : found->second.matchingCurrentTcp;
    if (!source) continue;
    LivePartialCount::TcpBasis basis{mapCounts(source->fp),mapCounts(source->tcp),{},source->recheckedReconciledPair};
    for (auto const& [candidate,counts] : source->transfers) {
      auto& target = basis.transfers[mapPartyId(candidate,false,previousElection,currentElection)];
      for (auto const& [finalist,votes] : mapCounts(counts)) target[finalist] += votes;
    }
    // Source-matched batches are normally exact. SA's forecast-only handover
    // can explicitly supply a partial original account after a small recheck.
    // A nearby historical flow measurement alone cannot establish such a batch.
    basis.partialHandover = found->second.tcpBasis && LivePartialCount::usablePartialTcp(basis.fp,basis.tcp);
    if ((basis.partialHandover || LivePartialCount::validBasis(basis)) && basis.tcp == booth.node.tcpVotesCurrent)
      booth.tcpBasis = std::move(basis);
  }
}

std::optional<LivePartialCount::RevisedTcp> Election::revisedBoothTcp(Booth const& booth,
  int first, int second, double variation) const {
  if (optionalPreferential || !booth.hasTcpRevision()) return {};
  auto flows = first == 0 && (second == 1 || second == natPartyIndex)
    ? classicPreferenceFlows(booth,second) : pairPreferenceFlows(booth,first,second);
  auto const& basis = *booth.tcpBasis;
  // With no per-candidate transfers, calibrate the existing flow assumptions
  // against the original pair. Use the same assumptions on both sides of the
  // revision, so unchanged ballots cancel rather than acquiring a new mean.
  auto evidence = LivePartialCount::measure(basis.fp,basis.tcp,flows,first,second);
  double prior = first == 0 && (second == 1 || second == natPartyIndex) ? preferencePriorOffset(booth) : 0;
  double offset = LivePartialCount::evidenceOffset(prior,evidence,first,second);
  return LivePartialCount::reviseTcp(booth.node.fpVotesCurrent,booth.node.tcpVotesCurrent,
    basis,flows,offset,first,second,variation);
}

// Apply the same primary-revision accounting to the Labor–Coalition count
// used for TPP. A retained count and the active TCP can cover the same ballots
// under different pairings, with separate bounds on each allocation.
std::optional<LivePartialCount::RevisedTcp> Election::revisedBoothTpp(Booth const& booth,
  double variation) const {
  if (!booth.hasTppRevision() || booth.tppCount(natPartyIndex).empty()) return {};
  int const coalition = coalitionFinalist(booth);
  if (!booth.retainedClassic) return revisedBoothTcp(booth,0,coalition,variation);
  auto const& basis = booth.retainedClassic->basis;
  auto flows = classicPreferenceFlows(booth,coalition);
  double const offset = LivePartialCount::evidenceOffset(preferencePriorOffset(booth),
    booth.tppPreferenceEvidence(),0,coalition);
  return LivePartialCount::reviseRetainedTcp(booth.node.fpVotesCurrent,basis,flows,offset,0,coalition,variation);
}

std::optional<LiveTppIntegration::ReceivedTpp> Election::receivedBoothTpp(Booth const& booth) const {
  auto const& n = booth.node;
  auto const& measured = booth.tppCount(natPartyIndex);
  double tcp = LivePartialCount::total(measured);
  if (auto revised = revisedBoothTpp(booth)) {
    double first = revised->first, total = revised->votes;
    double uncertain = revised->uncertainVotes();
    // The whole booth has not become inferred. Only the feasible revised
    // transfer interval is unresolved; known finalist corrections stay exact.
    // A batch-scale allowance prevents disproportionate corrections acquiring
    // binomial precision merely because many ballots were revised together.
    double jacobian = 25*(1/(first+.25)+1/(total-first+.25));
    return LiveTppIntegration::ReceivedTpp{total,25*std::log((first+.25)/(total-first+.25)),
      uncertain/total,LiveTppIntegration::samplingVariance(total,first)+std::pow(jacobian*uncertain/2,2),
      first-revised->lower};
  }
  return LiveTppIntegration::receivedComparison(n.totalFpVotesCurrent(),tcp,tcp > 0 ? measured.at(0) : 0,
    n.tppShare,rawPendingFirstVotes(booth),optionalPreferential);
}

double Election::getSeatRawTppSwing(std::string const& seatName) const {
  auto seat = std::find_if(seats.begin(),seats.end(),[&](auto const& s) { return s.name == seatName; });
  if (seat == seats.end()) return std::numeric_limits<double>::quiet_NaN();
  LiveData::RawTppSwing swing;
  auto percent = [](std::optional<double> share) -> std::optional<double> {
    return share ? std::optional<double>(detransformVoteShare(*share)) : std::nullopt;
  };
  for (int index : seat->booths) {
    auto const& booth = readBooths().at(index);
    auto const& n = booth.node;
    // The raw booth shares are established from received TCP or FP before
    // turnout recomposition and forecast blending. Using projected vote totals
    // here would reintroduce the prior-heavy seat estimate into the raw column.
    if (auto revised = revisedBoothTpp(booth)) {
      swing.add({},n.tcpVotesPrevious,natPartyIndex,revised->votes,
        100*revised->first/revised->votes,percent(n.tppSharePrevious));
      continue;
    }
    swing.add(booth.tppCount(natPartyIndex),n.tcpVotesPrevious,natPartyIndex,
      n.totalFpVotesCurrent(),percent(n.tppShare),percent(n.tppSharePrevious),
      rawPendingFirstVotes(booth));
  }
  return swing.value().value_or(std::numeric_limits<double>::quiet_NaN());
}

void Booth::calculateTppSwing(int natPartyIndex) {
  if (node.totalTcpVotesCurrent() > 0
    && isTppSet(node.tcpVotesCurrent, natPartyIndex)
    && node.tcpShares.contains(0)) {
    node.tppShare = node.tcpShares.at(0);
  }
  if (!node.tppShare) {
    return;
  }
  if (node.totalTcpVotesPrevious() > 0 && isTppSet(node.tcpVotesPrevious, natPartyIndex)) {
    node.tppSharePrevious = transformVoteShare(std::clamp(static_cast<double>(node.tcpVotesPrevious.at(0)) / static_cast<double>(node.totalTcpVotesPrevious()) * 100.0, 1.0, 99.0));
  }
  if (node.tppSharePrevious) {
    node.tppSwing = node.tppShare.value() - node.tppSharePrevious.value();
  }
}

void Booth::log() const
{
  logger << "Booth: " << name << "\n";
  logger << "Vote type: " << voteTypeName(voteType) << "\n";
  logger << "Booth type: " << Results2::Booth::boothTypeName(boothType) << "\n";
  if (coords) {
    logger << "Coordinates: (" << coords->first << ", " << coords->second << ")\n";
  }
  else {
    logger << "Coordinates: (not available)\n";
  }
  logger << "Same seat: " << (sameSeat ? "true" : "false") << "\n";
  logger << "tppVotesEstimated: (" << tppVotesEstimated << ")\n";
  node.log();
}

LiveV2::Seat::Seat(Results2::Seat const& seat, int parentRegionIndex)
  : name(seat.name), parentRegionIndex(parentRegionIndex)
{
}

void LiveV2::Seat::log(Election const& election, bool includeBooths) const
{
  logger << "\nSeat: " << name << "\n";
  PA_LOG_VAR(finalSpecificFpDeviations);
  PA_LOG_VAR(finalSpecificTppDeviation);
  PA_LOG_VAR(offsetSpecificFpDeviations);
  PA_LOG_VAR(offsetSpecificTppDeviation);
  PA_LOG_VAR(fpAllBoothsStdDev);
  PA_LOG_VAR(tppAllBoothsStdDev);
  PA_LOG_VAR(estimatedTppInfluence);
  PA_LOG_VAR(tcpAllBoothsStdDev);
  PA_LOG_VAR(independentPartyIndex);
  PA_LOG_VAR(tcpFocusPartyIndex);
  PA_LOG_VAR(tcpFocusPartyPrefFlow);
  PA_LOG_VAR(tcpFocusPartyConfidence);
  PA_LOG_VAR(nationalsProportion);

  node.log();
  if (includeBooths) {
    for (auto const& booth : booths) {
      election.readBooths().at(booth).log();
    }
  }
}



LiveV2::LargeRegion::LargeRegion(Region const& region)
  : name(region.name)
{
}

void LiveV2::LargeRegion::log(Election const& election, bool includeSeats, bool includeBooths) const
{
  logger << "\nLargeRegion: " << name << "\n";
  PA_LOG_VAR(finalSpecificFpDeviations);
  PA_LOG_VAR(finalSpecificTppDeviation);
  PA_LOG_VAR(offsetSpecificFpDeviations);
  PA_LOG_VAR(offsetSpecificTppDeviation);
  node.log();
  if (includeSeats) {
    for (auto const& seat : seats) {
      election.seats.at(seat).log(election, includeBooths);
    }
  }
}

LiveV2::Election LiveV2::Election::copyForPreparation() const {
  boothStorage.requirePreparing();
  return Election(*this);
}

std::unique_ptr<LiveV2::Election> LiveV2::Election::copyForScenario() const {
  boothStorage.requireFrozen();
  // The private copy constructor preserves every field and all indices. Its
  // frozen booth owner is shared; mutable seat/region projections and draw
  // maps are ordinary value copies, just as before this optimisation.
  return std::unique_ptr<Election>(new Election(*this));
}

std::unique_ptr<LiveData::Provider> LiveV2::Election::generateScenario(
  int iterationIndex) const {
  auto newElection = copyForScenario();

  newElection->drawTurnoutCounts(iterationIndex);
  newElection->generateVariability(iterationIndex);

  return newElection;
}

int LiveV2::Election::findSeatIndex(std::string const& seatName) const {
  // Completed models already share turnout's checked name-to-index map. An
  // absent/inactive district returns the same end index as the original scan.
  // Keep the scan available during construction, before party composition has
  // attached that index; this fallback stores no partial or scenario values.
  if (turnout && turnout->hasComposition()) {
    auto index = turnout->findSeatIndex(seatName);
    return index ? int(*index) : int(seats.size());
  }
  return int(std::find_if(seats.begin(), seats.end(),
    [&seatName](Seat const& s) { return s.name == seatName; }) - seats.begin());
}

LiveV2::Election::FloatInformation LiveV2::Election::getSeatOthersInformation(std::string const& seatName, std::map<int, double> const& representedParties) const {
  int seatIndex = findSeatIndex(seatName);
  if (seatIndex != int(seats.size())) {
    double othersVotes = 0.0;
    double totalVotes = seats[seatIndex].node.totalFpVotesProjected();
    if (totalVotes <= 0.0) {
      return {0.0, seats[seatIndex].node.fpCompletion,
        seats[seatIndex].node.fpConfidence};
    }
    for (auto [partyIndex, votes] : seats[seatIndex].node.fpVotesProjected) {
      bool isRepresented = representedParties.contains(partyIndex);
      // This is a partition of the current scenario, not a decision about
      // which independent was large enough to model before results arrived.
      // An explicitly represented candidate cannot also be inside Others.
      // Unrepresented candidates belong there even when their share is large.
      bool isOthers = !isRepresented;
      if (isOthers && votes > 0.0) {
        othersVotes += votes;
      }
    }
    double othersShare = othersVotes / totalVotes * 100.0;
    return {othersShare, seats[seatIndex].node.fpCompletion, seats[seatIndex].node.fpConfidence};
  }
  return {0.0, 0.0, 0.0};
}

std::vector<LiveV2::Election::BoothSnapshot> LiveV2::Election::getBoothSnapshots() const {
  std::vector<BoothSnapshot> snapshots;
  snapshots.reserve(readBooths().size());
  for (auto const& booth : readBooths()) {
    BoothSnapshot snapshot;
    if (booth.parentSeatId >= 0 && booth.parentSeatId < int(seats.size())) {
      snapshot.seatName = seats[booth.parentSeatId].name;
    }
    snapshot.boothName = booth.evcDisplayName.empty() ? booth.name : booth.evcDisplayName;
    snapshot.boothType = booth.boothType;
    snapshot.voteType = booth.voteType;
    snapshot.sameSeat = booth.sameSeat;
    snapshots.push_back(std::move(snapshot));
  }
  return snapshots;
}

LiveV2::Election::Election(Results2::Election const& previousElection, Results2::Election const& currentElection, PollingProject& project, Simulation& sim, SimulationRun& run, TurnoutModelIO::Artifact turnoutInput,
  LiveInputRecovery::PreferenceHistories preferenceHistory,
  LiveInputRecovery::PairPreferenceHistory pairPreferenceHistory,
  LiveInputRecovery::PairPreferenceHistory revisedCoalitionFlowHistory)
	: optionalPreferential(turnoutInput.optionalPreferential), project(project), sim(sim), run(run)
{
  configureInactiveTurnoutContests(turnoutInput);
  getNatPartyIndex();
  loadEstimatedPreferenceFlows();
  initializePartyMappings(previousElection, currentElection);
  // Both complete historical categories and matched booths need the same
  // previous-election preference information. Read it once before constructing
  // either account; this local preparation input is not retained by scenarios.
  auto partyFlowHistory = readPartyConversionHistory(previousElection,currentElection);
  auto notionalHistory = readNotionalPreferenceHistory(previousElection,currentElection);
  auto const independentTcpMatches = createNodesFromElectionData(previousElection, currentElection, partyFlowHistory, notionalHistory);
  linkVecCentres(turnoutInput);
  prepareTcpBases(previousElection,currentElection,preferenceHistory);
  preparePartyConversionPriors(partyFlowHistory, previousElection, currentElection);
  prepareNotionalPreferenceOffsets(partyFlowHistory);
  prepareRetainedClassicCounts(previousElection,currentElection,pairPreferenceHistory);
  calculateTppEstimates(true); // This is done now so that we can observe deviations from preference flows
  aggregate(); // preliminary, for calculating preference flow and seat fp totals
  calculatePreferenceFlowDeviations();
  prepareUnreportedPreferenceCohorts(previousElection, currentElection, preferenceHistory);
  calculateTppEstimates(false); // Calculate again, this time using the observed deviations from preference flows
  includeBaselineResults(previousElection, currentElection);
  extrapolateBaselineSwings();
  LiveFederalDeclarations::Prior declarations;
  if (auto path = LiveFederalDeclarations::inputPath(project.paths().root(),run.getTermCode()))
    declarations = LiveFederalDeclarations::readPrior(*path,run.getTermCode());
  prepareBoothGeography(turnoutInput.prior,declarations);
  prepareVecCentreEstimates(turnoutInput);
  calculateDeviationsFromBaseline();
  aggregate();
  determineSpecificDeviations();
  calculateNationalsProportions();
  // Test measured flows before these same ballots train the remaining count.
  // The scenario transfer for counted ballots still runs after turnout varies.
  prepareFinalResults(previousElection,currentElection);
  preparePreferenceCorrections(currentElection.liveCountStatus);
  calculateTcpPreferenceFlows();
  prepareReturningIndependentFlows(independentTcpMatches);
  preparePreferenceCohorts(previousElection, currentElection, preferenceHistory);
  prepareTurnout(currentElection, std::move(turnoutInput));
  // The election-wide comparison needs the projected size of each outstanding
  // ordinary booth. The turnout model is independent of party composition.
  measureTppBoothTypeBiases();
  measureFpBoothTypeBiases();
  reportLimitedHistoricalPreferenceEvidence(currentElection.sourceTime);
  prepareNewVoteContexts();
  auto blindFp = recomposeVoteCounts();
  prepareFpEvidence(declarations);
  prepareMinorCategoryTargets();
  if (run.getSnapshotInput() && run.getSnapshotInput()->jointFpTrial)
    prepareFpSupportGradients(blindFp);
  refreshFpEvidenceProjections();
  preparePreferenceLearning(previousElection,currentElection,pairPreferenceHistory);
  prepareTppProjectionSensitivities();
  prepareEstimatedTppEvidence();
  calculateLivePreferenceFlowDeviations();
  prepareVariability();
  prepareTurnoutComposition();
  prepareFpIntegration(blindFp);
  // Compare manual samples to the district FP and TPP projections after
  // turnout and local counts have been prepared. TPP integration needs to
  // know which districts already have a direct, joint three-way account.
  preparePreferenceCountObservations(previousElection,currentElection);
  prepareTppIntegration();
  prepareCoalitionTcpForecasts(previousElection,currentElection,pairPreferenceHistory,revisedCoalitionFlowHistory);
  try {
    prepareStatewidePreferences(previousElection,currentElection,pairPreferenceHistory);
  }
  catch (std::exception const& error) {
    run.recordWarning(SimulationRun::WarningCategory::StatewidePreferenceReport,0,
      std::string("Statewide preference table unavailable for this report: ")+error.what());
  }
  freezePreparedBooths();
  logPreparedSummary();
}

// Read the manual observations once after the feed and its candidate identities
// are known. Keep one revision per district at the snapshot's time. Scenario
// copies share the resolved ballot IDs and grow no additional collection state.
void Election::preparePreferenceCountObservations(Results2::Election const& previousElection,
  Results2::Election const& currentElection) {
  if (!run.preferenceModel) return;
  auto const path = project.paths().root() / "forecasts" / run.getTermCode() /
    "live-inputs" / "preference-counts.json";
  try {
    if (!std::filesystem::exists(path)) return;
    std::ifstream input(path);
    if (!input) throw std::runtime_error("Could not open the file.");
    std::string cutoff = Timestamp::now().formatIsoUtc() + "Z";
    std::string clock = run.regionCode;
    auto const& settings = sim.getSettings();
    auto const snapshotCutoff = LiveResultsInput::snapshotPreferenceCutoff(run.getSnapshotInput(), run.regionCode);
    if (snapshotCutoff) {
      cutoff = snapshotCutoff->time;
      clock = snapshotCutoff->clockRegion;
    }
    else if (settings.currentRealUrl.starts_with("local:") ||
        (run.regionCode == "fed" && settings.currentRealUrl.empty())) {
      // A fixed input can be an old capture. Use the feed clock and leave
      // out the manual evidence if the file supplies no usable cutoff.
      cutoff = currentElection.sourceTime;
      if (cutoff.empty()) return;
    }
    auto const observations = PreferenceModel::loadCountObservations(input, cutoff, clock);
    if (observations.empty()) return;
    std::map<int, PreferenceModel::PreparedCountObservation> prepared;
    PreferenceModel::SharedThreeWay shared;
    auto diagnostics = nlohmann::json::array();
    auto const& model = *run.preferenceModel;
    auto const& roles = model.partyRoles();
    for (auto const& [districtName, observation] : observations) {
      int const seatIndex = findSeatIndex(districtName);
      if (seatIndex == int(seats.size())) throw std::runtime_error("Unknown district " + districtName + ".");
      int const district = project.seats().indexByName(districtName);
      if (district < 0 || !model.coversDistrict(district))
        throw std::runtime_error("Ranking model is disabled for " + districtName + ".");
      auto const& seat = seats.at(seatIndex);
      auto const sourceSeat = std::find_if(currentElection.seats.begin(), currentElection.seats.end(),
        [&](auto const& item) { return item.second.name == districtName; });
      if (sourceSeat == currentElection.seats.end()) throw std::runtime_error("No live ballot for " + districtName + ".");
      auto const& official = seat.finalResult ? seat.finalResult : seat.distributionInProgress;
      std::vector<int> ballotIds;
      if (official && official->distribution) {
        for (auto const& candidate : official->distribution->candidates) ballotIds.push_back(candidate.id);
      } else {
        for (auto const& [id, votes] : sourceSeat->second.fpVotes) ballotIds.push_back(id);
      }
      auto resolve = [&](std::string const& label, bool donor) {
        bool const independent = label.starts_with("IND:");
        if (donor && label == "OTH") return roles.others;
        int party = independent ? roles.independent
          : project.parties().idToIndex(project.parties().idByAbbreviation(label));
        if (!independent && party < 0) party = project.parties().indexByShortCode(label);
        if (!independent && (party < 0 || party == roles.independent))
          throw std::runtime_error("Use a recognised party code or IND:Full Name in " + districtName + ": " + label);
        std::optional<int> resolved;
        for (int id : ballotIds) {
          auto const found = currentElection.candidates.find(id);
          if (found == currentElection.candidates.end()) continue;
          int const mapped = mapPartyId(id, false, previousElection, currentElection);
          if (independent) {
            if (mapped < IndependentPartyIdOffset ||
                candidateNameMatchScore(found->second.name, label.substr(4)) < 1000) continue;
          }
          else if (party < 0 || mapped != party) continue;
          if (resolved) throw std::runtime_error("Ambiguous candidate " + label + " in " + districtName + ".");
          resolved = mapped == seat.liveIndependentPartyIndex ? roles.independent : mapped;
        }
        if (!resolved)
          throw std::runtime_error("Unknown candidate " + label + " on the " + districtName + " ballot.");
        if (*resolved >= project.parties().count() && seat.secondaryIndependent != *resolved)
          throw std::runtime_error("The ranking ballot cannot distinguish " + label + " in " + districtName + ".");
        return *resolved;
      };

      PreferenceModel::PreparedCountObservation count{};
      double largestSamplingVariance = 0.0;
      for (auto const& [candidate, fraction] : observation.flows) {
        if (!count.flows.emplace(resolve(candidate, false), fraction).second)
          throw std::runtime_error("Repeated recipient in " + districtName + ".");
        largestSamplingVariance = std::max(largestSamplingVariance,
          fraction * (1.0 - fraction) / observation.ballots);
      }
      for (auto const& [candidate, votes] : observation.firstPreferences) {
        int const id = resolve(candidate, true);
        if (count.flows.contains(id) || !count.firstPreferences.emplace(id, votes).second)
          throw std::runtime_error("A sampled donor is repeated or is also a recipient in " + districtName + ".");
      }
      // With full three-way totals we can account for these ballots before
      // estimating transfers on the rest. Optional preferential voting can
      // have exhausted ballots outside these totals and needs a separate
      // count account. Continue using its sample as evidence about flows.
      if (!optionalPreferential) {
        for (auto const& [candidate, votes] : observation.candidateTotals) {
          int const id = resolve(candidate, false);
          if (!count.candidateTotals.emplace(id, votes).second)
            throw std::runtime_error("Repeated sampled candidate total in " + districtName + ".");
          count.candidateFirstPreferences.emplace(id, observation.candidateFirstPreferences.at(candidate));
        }
      }
      count.ballots = observation.ballots;
      // The reviewed prototype used at least ten points of uncertainty for
      // transfers outside the sample. Those ballots may be disproportionately
      // drawn from declaration votes even when the sample is nearly complete.
      count.outsideFlowSd = std::max(0.10, observation.additionalSd);
      count.tppPrior = observation.tppPrior;
      // Use the noisiest recipient's binomial variance for the joint split.
      // Between-booth differences and missing vote sources belong in the
      // separate, operator-supplied allowance in preference percentage points.
      count.variance = largestSamplingVariance + observation.additionalSd * observation.additionalSd;
      // A completed source district can still inform other districts. Each
      // source contributes only its latest eligible revision at this timestamp.
      bool sharedSample = false;
      if (count.candidateTotals.size() == 3) {
        // Match the sampled voters to the same ranking identities before, during
        // and after their district's distribution. Its final TCP settles the
        // local contest, but does not replace what the sample tells other seats.
        PreferenceModel::Shares mix;
        double total = 0.;
        for (auto [id,votes] : LiveData::preferenceSourcePrimaries(seat.node.fpVotesProjected,official)) {
          mix[preferenceModelParty(id,seat)] += votes;
          total += votes;
        }
        auto const& tpp = seat.node.tppVotesProjected;
        double const tppTotal = tpp.contains(roles.labor) && tpp.contains(roles.liberal)
          ? tpp.at(roles.labor) + tpp.at(roles.liberal) : 0.;
        if (total > 0 && tppTotal > 0) {
          auto sources = preferenceSources(mix,seat,total);
          sharedSample = model.addThreeWayEvidence(shared,district,count,sources,
            tpp.at(roles.labor)/tppTotal,seat.namedIndependentMatches);
          if (sharedSample) sharedCountSourceDistricts.insert(district);
        }
      }
      if (!seat.finalResult) prepared.emplace(district, std::move(count));
      diagnostics.push_back({{"district", districtName}, {"available_at", observation.availableAt},
        {"sample", observation.sample}, {"source", observation.source},
        {"sampled_preference_ballots", observation.ballots}, {"flow_percent", nlohmann::json::object()},
        {"sampled_first_preferences", observation.firstPreferences}, {"additional_sd_pp", 100 * observation.additionalSd},
        {"eligible_for_ranking", !seat.finalResult.has_value()}, {"shared_with_other_districts",sharedSample}});
      if (!observation.candidateTotals.empty()) {
        diagnostics.back()["sampled_candidate_totals"] = observation.candidateTotals;
        diagnostics.back()["sampled_finalist_first_preferences"] = observation.candidateFirstPreferences;
        diagnostics.back()["joint_three_candidate_enabled"] = !optionalPreferential && !seat.finalResult.has_value();
      }
      for (auto const& [candidate, fraction] : observation.flows)
        diagnostics.back()["flow_percent"][candidate] = 100 * fraction;
      logger << "Manual preference count for " << districtName << " as of " << observation.availableAt
        << " (" << observation.ballots << " redistributed ballots)"
        << (seat.finalResult ? " superseded locally by the final result" : "")
        << (sharedSample ? "; used as evidence in other districts" : "") << "\n";
    }
    preferenceCountObservations = std::make_shared<decltype(prepared) const>(std::move(prepared));
    if (!shared.empty()) sharedThreeWay = std::make_shared<decltype(shared) const>(std::move(shared));
    preferenceCountDiagnostic = std::make_shared<nlohmann::json const>(std::move(diagnostics));
  }
  catch (std::exception const& error) {
    throw std::runtime_error("Invalid preference-count input " + LiveResultsInput::pathToUtf8(path) + ": " + error.what());
  }
}

PreferenceModel::PreparedCountObservation const* Election::getPreferenceCountObservation(int district) const {
  if (!preferenceCountObservations) return nullptr;
  auto const found = preferenceCountObservations->find(district);
  return found == preferenceCountObservations->end() ? nullptr : &found->second;
}

// Use the same party identities for learning from published preference counts
// and for reporting how those voters divide between possible finalists.
int Election::preferenceModelParty(int party, Seat const& seat) const {
  auto const& roles = run.preferenceModel->partyRoles();
  if (party == seat.liveIndependentPartyIndex || party == run.indPartyIndex) return roles.independent;
  if (party == seat.secondaryIndependent) return party;
  if (party >= 0 && party < project.parties().count()) return party;
  return roles.others;
}

// Turn original vote totals into the district ballot used to estimate transfer
// rates. Its source shares, local assumptions and candidate identities are also
// used when interpreting a mixed count that names only the two finalists.
std::vector<PreferenceModel::Source> Election::preferenceSources(std::map<int,double> const& counts,
  Seat const& seat, double total, bool includeZeroVoteFinalists) const {
  auto const& roles = run.preferenceModel->partyRoles();
  std::vector<PreferenceModel::Source> sources;
  for (auto const& [party,votes] : counts) {
    if (votes < 0 || (votes == 0 && !includeZeroVoteFinalists)) continue;
    double rate = preferenceFlowMap.at(PartyCollection::InvalidIndex) * .01;
    if (preferenceFlowMap.contains(party)) rate = preferenceFlowMap.at(party) * .01;
    if (seat.partyPreferenceFlows.contains(party)) rate = seat.partyPreferenceFlows.at(party);
    int ideology = 2, consistency = 1;
    if (party >= 0 && party < project.parties().count()) {
      auto const& info = project.parties().viewByIndex(party);
      ideology = info.ideology;
      consistency = info.consistency;
    }
    bool const secondary = party == seat.secondaryIndependent;
    if (secondary) consistency = 0;
    bool const principal = party == roles.independent && seat.secondaryIndependent.has_value();
    sources.push_back({party,votes/total,ideology,
      PreferenceModel::proximityForConsistency(consistency),std::clamp(rate,0.0,1.0),secondary,principal,seat.namedIncumbentMatches});
    // Use the district's projected or officially counted composition of Others,
    // even for a reference built from a partial booth count with unknown donors.
    if (party == roles.others && seat.groupedPreferenceDonor) {
      auto const& official = seat.finalResult ? seat.finalResult : seat.distributionInProgress;
      auto const sourceFp = LiveData::preferenceSourcePrimaries(seat.node.fpVotesProjected,official);
      double grouped = 0.;
      for (auto const& [id,amount] : sourceFp)
        if (preferenceModelParty(id,seat) == roles.others) grouped += amount;
      auto named = sourceFp.find(*seat.groupedPreferenceDonor);
      if (grouped > 0. && named != sourceFp.end())
        sources.back().groupedDonorPrimary = sources.back().primary * std::clamp(named->second/grouped,0.,1.);
    }
  }
  return sources;
}

// Divide one booth into the same three groups for the simulation and for
// later comparisons with its forecast. The pending voters have known FP.
// The future voters have an estimated mix, including a separate estimate
// for the next batch at a partially counted service such as Postal.
Election::RankedBoothPools Election::rankedBoothPools(Booth const& booth, Seat const& seat,
  PreferenceModel::Pair pair) const {
  RankedBoothPools pools;
  auto const& n = booth.node;
  bool const matching = n.tcpVotesCurrent.size() == 2 && n.tcpVotesCurrent.contains(pair[0]) &&
    n.tcpVotesCurrent.contains(pair[1]) && n.totalTcpVotesCurrent() > 0;
  if (matching) {
    auto const bounds = booth.tcpLowerBounds();
    pools.countedFirst = bounds.at(pair[0]);
    pools.countedSecond = bounds.at(pair[1]);
  }
  pools.pending = LivePreferenceLearning::pendingPrimaries(n.fpVotesCurrent,booth.preferenceEvidence,
    pair,pools.countedFirst+pools.countedSecond,matching && booth.hasTcpRevision());
  if (booth.receivesFpBatches()) {
    double const extra = std::max(0.,n.totalFpVotesProjected()-n.totalFpVotesCurrent());
    for (auto const& [party,share] : booth.futureFpShares) pools.future[party] = share*extra;
  } else {
    for (auto const& [party,votes] : n.fpVotesProjected) {
      int const original = party == run.indPartyIndex ? seat.liveIndependentPartyIndex : party;
      pools.future[party] = std::max(0.,votes-LivePartialCount::value(n.fpVotesCurrent,original));
    }
  }
  return pools;
}

void Election::preparePreferenceLearning(Results2::Election const& previousElection,
  Results2::Election const& currentElection, LiveInputRecovery::PairPreferenceHistory const& history) {
  if (history.empty() || !run.preferenceModel || !run.preferenceModel->isActive() ||
      run.preferenceModel->isLiveTrial()) return;
  auto const& model = *run.preferenceModel;
  using namespace LivePreferenceLearning;
  auto mapCounts = [&](auto const& counts, Seat const& seat) {
    LivePartialCount::Counts mapped;
    for (auto const& [id,votes] : counts)
      mapped[preferenceModelParty(mapPartyId(id,false,previousElection,currentElection),seat)] += votes;
    return mapped;
  };

  // Preserve candidate identities in history. Mapping to model parties is
  // done here, once the district's configured ballot is known. Pool only the
  // supported party pairs and keep the data for each type of polling place.
  struct Measurement {
    int district, category;
    Pair pair;
    LivePartialCount::Counts fp, tcp;
    bool retired;
    double reliability;
  };
  std::vector<Measurement> measurements;
  std::set<Pair> pairs;
  for (auto const& booth : readBooths()) {
    auto const& seat = seats.at(booth.parentSeatId);
    std::string role = booth.voteType != Results2::VoteType::Ordinary ? "declaration" :
      booth.boothType == Results2::Booth::Type::Ppvc ? "ppvc" : "ordinary";
    auto found = history.find(seat.name+"/"+role+"/"+booth.name);
    if (found == history.end()) continue;
    for (auto const& [candidates,cohort] : found->second) {
      auto tcp = mapCounts(cohort.tcp,seat);
      if (tcp.size() != 2) continue;
      Pair pair{tcp.begin()->first,tcp.rbegin()->first};
      if (!model.learnsPair(pair)) continue;
      bool retired = !booth.node.tcpVotesCurrent.contains(pair[0]) || !booth.node.tcpVotesCurrent.contains(pair[1]);
      double reliability = 1;
      if (booth.categoryFlowCheck) {
        // Test the original candidate account before ranking groups some
        // candidates together. A different historical pair keeps its weight.
        auto originalParties = [&](auto const& raw) {
          LivePartialCount::Counts totals;
          for (auto const& [candidate,votes] : raw)
            totals[mapPartyId(candidate,false,previousElection,currentElection)] += votes;
          return totals;
        };
        reliability = booth.preferenceReliability(originalParties(cohort.fp),originalParties(cohort.tcp));
      }
      measurements.push_back({booth.parentSeatId,preferenceCategory(booth),pair,
        mapCounts(cohort.fp,seat),std::move(tcp),retired,reliability});
      pairs.insert(pair);
    }
  }
  if (pairs.empty()) return;

  // Strength-dependent rates and Liberal ticket assumptions belong to the
  // district. Use its prepared FP mix to choose the profile, then use each
  // observed booth's actual FP mix when measuring the residual.
  std::vector<LearnedDistrict> prepared(seats.size());
  // Live districts follow the feed's order. Match each to the project's
  // prepared seat type so geographic weighting uses the right district.
  std::vector<int> seatTypeByDistrict(seats.size());
  for (int s = 0; s < int(seats.size()); ++s) {
    auto const& seat = seats.at(s);
    int const district = project.seats().indexByName(seat.name);
    seatTypeByDistrict[s] = int(run.seatTypes.at(district));
    std::map<int,double> districtFp;
    for (auto const& [party,votes] : seat.node.fpVotesProjected)
      districtFp[preferenceModelParty(party,seat)] += votes;
    double const total = seat.node.totalFpVotesProjected();
    if (total <= 0) continue;
    auto sources = preferenceSources(districtFp,seat,total);
    for (auto const& pair : pairs) {
      if (!districtFp.contains(pair[0]) || !districtFp.contains(pair[1])) continue;
      prepared[s][pair].referenceRates = model.referencePairRates(district, sources, pair, seat.namedIndependentMatches);
    }
  }

  std::map<Pair,Districts> evidence;
  std::map<Pair,std::map<int,int>> retiredUnits;
  for (auto const& measurement : measurements) {
    auto found = prepared[measurement.district].find(measurement.pair);
    if (found == prepared[measurement.district].end()) continue;
    auto rates = found->second.referenceRates;
    auto const& seat = seats.at(measurement.district);
    bool const needsBoothRates = std::any_of(measurement.fp.begin(),measurement.fp.end(),[&](auto const& row) {
      return row.second > 0 && !rates.contains(row.first);
    });
    if (needsBoothRates) {
      auto boothSources = preferenceSources(std::map<int,double>(measurement.fp.begin(),measurement.fp.end()),
        seat,LivePartialCount::total(measurement.fp));
      auto boothRates = model.referencePairRates(project.seats().indexByName(seat.name),
        boothSources, measurement.pair, seat.namedIndependentMatches);
      rates.insert(boothRates.begin(),boothRates.end());
    }
    for (auto const& [party,votes] : measurement.fp)
      if (votes == 0) rates.try_emplace(party,.5);
    auto offset = observedOffset(measurement.fp,measurement.tcp,rates,measurement.pair);
    if (!offset) continue;
    double const pool = LivePartialCount::total(measurement.fp) -
      LivePartialCount::value(measurement.fp,measurement.pair[0]) -
      LivePartialCount::value(measurement.fp,measurement.pair[1]);
    evidence[measurement.pair][measurement.district][measurement.category].add(*offset,pool,measurement.reliability);
    if (measurement.retired) ++retiredUnits[measurement.pair][measurement.district];
  }

  auto diagnostic = nlohmann::json::array();
  for (int s = 0; s < int(seats.size()); ++s) {
    auto const& seat = seats.at(s);
    for (auto& [pair,account] : prepared[s]) {
      auto pool = evidence.find(pair);
      if (pool == evidence.end()) continue;
      // Booth FP exports retain the original candidate IDs. Preserve their
      // link to the ranked model's parties so a later TCP return can be
      // compared with the rates in force before that booth reported.
      std::map<int,std::map<int,int>> pendingSources;
      for (int index : seat.booths) {
        auto const& booth = readBooths().at(index);
        auto const& n = booth.node;
        int const category = preferenceCategory(booth);
        auto& projection = account.categories[category];
        auto const pools = rankedBoothPools(booth,seat,pair);
        account.countedFirst += pools.countedFirst;
        account.countedSecond += pools.countedSecond;
        double const counted = pools.countedFirst+pools.countedSecond;
        account.excessTcp += std::max(0.0,counted-n.totalFpVotesCurrent());
        for (auto const& [party,votes] : n.fpVotesCurrent)
          account.reportedFp[preferenceModelParty(party,seat)] += votes;
        for (auto const& [party,votes] : pools.pending) {
          int const source = preferenceModelParty(party,seat);
          projection.pending[source] += votes;
          pendingSources[category][party] = source;
        }
        for (auto const& [party,votes] : pools.future)
          projection.future[preferenceModelParty(party,seat)] += votes;
      }
      auto local = pool->second.find(s);
      for (auto& [code,projection] : account.categories) {
        projection.adjustment = estimate(pool->second,s,code,seatTypeByDistrict);
        if (!projection.adjustment.hasEvidence()) continue;
        auto const& fit = projection.adjustment;
        auto row = nlohmann::json{{"seat",seat.name},{"pair",pair},{"category",preferenceCategoryName(code)},
          {"ordinary_offset",fit.ordinary},{"category_offset",fit.category},{"local_offset",fit.local},
          {"other_district_weight",fit.otherDistrictWeight},{"category_district_weight",fit.categoryDistrictWeight},
          {"retained_prior_spread",fit.retainedPriorSpread},{"counted_first",account.countedFirst},
          {"counted_second",account.countedSecond}};
        double pending = 0, referenceFirst = 0, adjustedFirst = 0;
        std::map<int,double> firstRates;
        for (auto const& [party,votes] : projection.pending) {
          auto found = account.referenceRates.find(party);
          double const rate = found == account.referenceRates.end() ? .5 : found->second;
          pending += votes;
          referenceFirst += votes * rate;
          firstRates[party] = transferRate(rate,rate,fit,0);
          adjustedFirst += votes * firstRates.at(party);
        }
        // One fraction per source in the category supplies every booth's
        // benchmark. Finalists keep their own FP votes. Other sources use
        // the same learned transfers as the category allocation above.
        for (auto const& [party,source] : pendingSources[code])
          row["pending_first_rates"][std::to_string(party)] = firstRates.at(source);
        row["fp_awaiting_tcp"] = pending;
        row["prior_first_votes_from_pending_fp"] = referenceFirst;
        row["adjusted_first_votes_from_pending_fp"] = adjustedFirst;
        if (local != pool->second.end() && local->second.contains(code)) {
          auto const& observed = local->second.at(code);
          row["local_matched_units"] = observed.units;
          row["local_matched_preference_votes"] = observed.preferenceVotes;
          if (code == Ordinary) {
            // Commentary can check the effect of holding this district's ordinary
            // evidence at its previous value. Save the actual inputs to the shared
            // estimate, including the weight given to this district's booths.
            row["ordinary_district_weight"] = fit.localWeight;
            row["ordinary_district_mean_offset"] = observed.mean();
          }
        }
        if (code == Ordinary) row["geographic_type"] = seatTypeByDistrict[s];
        auto retired = retiredUnits.find(pair);
        if (retired != retiredUnits.end() && retired->second.contains(s))
          row["local_retired_matched_units"] = retired->second.at(s);
        diagnostic.push_back(std::move(row));
      }
    }
  }
  learnedPreferences = std::make_shared<std::vector<LearnedDistrict> const>(std::move(prepared));
  preferenceLearningDiagnostic = std::make_shared<nlohmann::json const>(std::move(diagnostic));
}

// Freeze the election-wide population behind each public flow row once per live snapshot.
// The ballot establishes eligibility. Booths and declaration categories
// contribute their projected source voters whether or not the requested
// finalists are leading there. The same immutable account serves every draw.
void Election::prepareStatewidePreferences(Results2::Election const& previousElection,
  Results2::Election const& currentElection, LiveInputRecovery::PairPreferenceHistory const& history) {
  namespace Report = LiveStatewidePreferences;
  if (sim.getSettings().reportMode != Simulation::Settings::ReportMode::LiveForecast ||
      optionalPreferential || !run.preferenceModel ||
      !run.preferenceModel->isActive() || run.preferenceModel->isLiveTrial()) return;
  auto const& roles = run.preferenceModel->partyRoles();
  auto const rows = run.preferenceModel->liveReportFlows().value_or(Report::reportRows(roles,run.regionCode == "vic"));
  auto prepared = std::make_shared<Report::Election>();
  collectExclusionDistricts(*prepared,previousElection,currentElection);
  if (rows.empty() && prepared->exclusionDistricts.empty()) return;
  for (auto const& [party,rate] : preferenceFlowMap) prepared->classicReference[party] = rate*.01;
  // The joint TPP analysis learns these two errors from matched FP/TPP
  // counts. Convert its standardised errors to fractions of each party's
  // original ballots, retaining their covariance in the public estimate.
  auto const& calibration = tppTransferCalibration->factors;
  LiveTppIntegration::Matrix root;
  if (!LiveTppComposition::factor(calibration.covariance,root))
    throw std::logic_error("Invalid shared preference error covariance.");
  std::array const scales{LiveTppComposition::GreensTransferFlowSd*.01,LiveTppComposition::IndependentTransferFlowSd*.01};
  for (size_t i = 0; i < scales.size(); ++i) {
    prepared->classicErrorMean[i] = calibration.mean.at(i)*scales[i];
    for (size_t j = 0; j <= i; ++j) prepared->classicErrorRoot[i][j] = root.at(i).at(j)*scales[i];
  }
  std::map<std::string,std::set<int>> rosters;
  for (auto const& [id,rawSeat] : currentElection.seats) {
    auto& roster = rosters[rawSeat.name];
    auto add = [&](int candidate) { roster.insert(publishedPreferenceParty(candidate,previousElection,currentElection)); };
    auto found = currentElection.liveCandidateRosters.find(id);
    if (found != currentElection.liveCandidateRosters.end() && !found->second.empty())
      for (int candidate : found->second) add(candidate);
    else for (auto const& [candidate,votes] : rawSeat.fpVotes) add(candidate);
  }
  for (size_t s = 0; s < seats.size(); ++s) {
    addStatewidePreferenceDistrict(*prepared,s,rosters[seats[s].name],rows,previousElection,currentElection,history);
  }
  if (!prepared->districts.empty()) statewidePreferences = std::move(prepared);
}

// The official-result reader has already selected one revision per district at
// this forecast's evidence cutoff. Use its completed rounds in candidate order.
// An overview that gives only the final pair has no identifiable intermediate
// transfers. The original commission affiliation, even for parties displayed
// together as Others, determines which districts can borrow from each other.
void Election::collectExclusionDistricts(LiveStatewidePreferences::Election& prepared,
  Results2::Election const& previousElection, Results2::Election const& currentElection) const {
  bool const any=std::ranges::any_of(seats,[](Seat const& seat) {
    auto const& final=seat.finalResult;
    return final && !final->tcp.empty() && final->distribution &&
      (!final->distribution->stages.empty() || final->distribution->candidates.size() == 3);
  });
  if (!any) return;
  std::map<std::string,Seat const*> byName;
  for (auto const& seat:seats) byName.emplace(seat.name,&seat);
  auto const& roles=run.preferenceModel->partyRoles();
  for (auto const& [id,raw]:currentElection.seats) {
    auto found=byName.find(raw.name);
    if (found==byName.end()) continue;
    auto const& seat=*found->second;
    int const index=project.seats().indexByName(raw.name);
    auto& district=prepared.exclusionDistricts[index];
    district.contributedSharedCount = sharedCountSourceDistricts.contains(index);
    std::set<int> present;
    auto add=[&](int candidate,int votes) {
      int party=preferenceModelParty(publishedPreferenceParty(candidate,previousElection,currentElection),seat);
      bool const target=party>=0 && party<project.parties().count() && party!=roles.independent;
      std::string affiliation="candidate/"+std::to_string(id)+"/"+std::to_string(candidate);
      auto ec=currentElection.candidates.find(candidate);
      if (ec!=currentElection.candidates.end() && ec->second.party!=Results2::Candidate::Independent)
        affiliation="party/"+std::to_string(ec->second.party);
      district.candidates.push_back({candidate,party,votes,std::move(affiliation),target});
      present.insert(party);
    };
    auto const& final=seat.finalResult;
    if (final && final->distribution && !final->tcp.empty()) {
      auto const& official=*final->distribution;
      std::vector<int> tcp;
      for (auto const& c:official.candidates) {
        add(c.id,c.votes);
        tcp.push_back(final->tcp.contains(c.report) ? int(final->tcp.at(c.report)) : -1);
      }
      district.stages=official.stages;
      district.stages.push_back(std::move(tcp));
    } else {
      for (auto const& [candidate,counts]:raw.fpVotes) add(candidate,raw.totalVotesFpCandidate(candidate));
      // A district may still be waiting for its first booth when completed
      // distributions elsewhere become available. The roster identifies a
      // named party even when the feed does not yet give it an FP row.
      auto roster = currentElection.liveCandidateRosters.find(id);
      if (roster != currentElection.liveCandidateRosters.end()) {
        for (int candidate : roster->second) if (!raw.fpVotes.contains(candidate)) add(candidate,0);
      }
    }
    district.coalition=roles.national && present.contains(*roles.national) && !present.contains(roles.liberal)
      ? *roles.national : roles.liberal;
  }
}

// Count preparation has already assigned identities to the parties it uses.
// Publication reads those assignments, including official aliases. An
// unfamiliar ballot entry can contribute to Others without reserving a new
// party ID in the forecast. Keep independents distinct until the district
// identifies which candidate corresponds to its independent forecast.
int Election::publishedPreferenceParty(int candidateId, Results2::Election const& previousElection,
  Results2::Election const& currentElection) const {
  auto const affiliation = LivePartyMapping::candidateParty(candidateId,LivePartyMapping::SourceElection::Current,
    previousElection,currentElection);
  if (affiliation) {
    if (affiliation->partyId == Results2::Candidate::Independent) return candidateId + IndependentPartyIdOffset;
    auto const known = ecPartyToInternalParty.find({affiliation->source,affiliation->partyId});
    if (known != ecPartyToInternalParty.end()) return known->second;
    auto const alias = ecAbbreviationToInternalParty.find(affiliation->abbreviation);
    if (!affiliation->abbreviation.empty() && alias != ecAbbreviationToInternalParty.end()) return alias->second;
  }
  return run.preferenceModel->partyRoles().others;
}

// Attach a district's projected source ballots and the adjustments learned
// for its eligible contests. Every reporting unit contributes to these same
// accounts, including declaration categories and late or withdrawn pairs.
void Election::addStatewidePreferenceDistrict(LiveStatewidePreferences::Election& prepared, size_t s,
  std::set<int> roster, std::span<std::array<int,3> const> rows, Results2::Election const& previousElection,
  Results2::Election const& currentElection, LiveInputRecovery::PairPreferenceHistory const& history) const {
  namespace Report = LiveStatewidePreferences;
  auto const& roles = run.preferenceModel->partyRoles();
  auto const& seat = seats[s];
  Report::District district;
  district.index = project.seats().indexByName(seat.name);
  district.namedIndependentMatches = seat.namedIndependentMatches;
  if (roster.empty()) {
    // Some pre-results deliveries supply no official ballot. Use the
    // confirmed running-party list, which also distinguishes LIB from NAT.
    for (auto const& code : run.runningParties.at(district.index)) {
      auto id = project.parties().idByAbbreviation(code);
      if (id != Party::InvalidId) roster.insert(project.parties().idToIndex(id));
    }
  }
  auto mapped = [&](auto const& counts) {
    Report::Shares result;
    for (auto const& [party,votes] : counts) result[preferenceModelParty(party,seat)] += votes;
    return result;
  };
  auto projectedFp = [&](Booth const& booth) {
    auto projection = mapped(booth.node.fpVotesProjected);
    for (auto const& [party,votes] : mapped(booth.node.fpVotesCurrent))
      if (votes > 0) projection.try_emplace(party,votes);
    return projection;
  };
  Report::Shares districtFp;
  double total = 0;
  for (int index : seat.booths) for (auto const& [party,votes] : projectedFp(readBooths().at(index))) {
    if (votes <= 0) continue;
    districtFp[party] += votes;
    total += votes;
  }
  if (total <= 0) return;
  auto const eligible = Report::eligibleContests(rows,roster,districtFp);
  if (eligible.empty() && prepared.exclusionDistricts.empty()) return;
  for (auto const& [pair,donors] : eligible) {
    // A confirmed candidate can receive preferences even when this snapshot
    // projects zero first preferences for them. Keep them on the hypothetical
    // ballot with zero source weight so that other voters can rank them.
    for (int finalist : pair) districtFp.try_emplace(finalist,0.0);
    Report::Contest contest{};
    contest.pair = pair;
    contest.rows = donors;
    contest.classic = pair[0] == roles.labor && (pair[1] == roles.liberal || pair[1] == roles.national);
    if (contest.classic) {
      // When both Coalition parties stand, the other partner is itself a
      // source of transfers. Use the leakage in the live classic forecast.
      contest.reference[roles.liberal] = LiveCoalitionTcp::LeakageMean;
      if (roles.national) contest.reference[*roles.national] = LiveCoalitionTcp::LeakageMean;
    }
    else {
      district.nonClassicPairs.push_back(pair);
      if (learnedPreferences && learnedPreferences->at(s).contains(pair)) {
        auto const& account = learnedPreferences->at(s).at(pair);
        contest.reference = account.referenceRates;
        for (auto const& [code,projection] : account.categories) {
          contest.categories[code].adjustment = projection.adjustment;
          if (projection.adjustment.hasEvidence()) contest.learned = true;
        }
      }
    }
    district.contests.push_back(std::move(contest));
  }
  district.sources = preferenceSources(districtFp,seat,total,true);
  // The district stores a returning independent's measured TPP flow under
  // their commission candidate ID. Their ballots now have the ranking
  // model's independent ID. Carry the same estimate across that change of
  // name when apportioning a mixed booth's transfers.
  auto const returning = seat.partyPreferenceFlows.find(seat.liveIndependentPartyIndex);
  if (returning != seat.partyPreferenceFlows.end()) {
    for (auto& source : district.sources)
      if (source.id == roles.independent) source.classicRate = returning->second;
  }
  for (int index : seat.booths) {
    if (district.contests.empty()) break; // Only the candidate sources are needed for exclusion learning.
    auto const& booth = readBooths().at(index);
    auto const fp = mapped(booth.node.fpVotesCurrent);
    auto const tcp = mapped(booth.node.tcpVotesCurrent);
    auto const projected = projectedFp(booth);
    auto const bases = statewidePreferenceBatches(booth,seat,previousElection,currentElection,history);
    for (auto& contest : district.contests) {
      auto const pair = contest.pair;
      auto basis = bases.find(pair);
      double pendingOffset = 0, futureOffset = 0;
      if (contest.classic) {
        pendingOffset = LivePartialCount::evidenceOffset(preferencePriorOffset(booth),booth.tppPreferenceEvidence(),
          pair[0],pair[1]);
        futureOffset = futurePreferenceOffset(booth,pair[0],pair[1]);
      }
      Report::addUnit(contest,preferenceCategory(booth),projected,fp,tcp,
        basis == bases.end() ? nullptr : &basis->second,pendingOffset,futureOffset);
    }
  }
  prepared.districts.push_back(std::move(district));
}

// Historical records identify candidates by commission ID. Map each accepted
// batch once, keeping its original finalist pair and any measured transfers
// by source. The live history reader has already applied the replay cutoff.
std::map<PreferenceModel::Pair,LivePartialCount::TcpBasis> Election::statewidePreferenceBatches(
  Booth const& booth, Seat const& seat, Results2::Election const& previousElection,
  Results2::Election const& currentElection, LiveInputRecovery::PairPreferenceHistory const& history) const {
  namespace Report = LiveStatewidePreferences;
  std::string role = booth.voteType != Results2::VoteType::Ordinary ? "declaration" :
    booth.boothType == Results2::Booth::Type::Ppvc ? "ppvc" : "ordinary";
  auto observation = history.find(seat.name+"/"+role+"/"+booth.name);
  std::map<Report::Pair,LivePartialCount::TcpBasis> bases;
  if (observation != history.end()) for (auto const& [candidates,cohort] : observation->second) {
    auto party = [&](int id) { return preferenceModelParty(publishedPreferenceParty(id,previousElection,currentElection),seat); };
    LivePartialCount::TcpBasis basis;
    for (auto const& [id,votes] : cohort.fp) basis.fp[party(id)] += votes;
    for (auto const& [id,votes] : cohort.tcp) basis.tcp[party(id)] += votes;
    if (basis.tcp.size() != 2) continue;
    for (auto const& [id,received] : cohort.transfers) for (auto const& [finalist,votes] : received)
      basis.transfers[party(id)][party(finalist)] += votes;
    Report::Pair pair{basis.tcp.begin()->first,basis.tcp.rbegin()->first};
    bases.emplace(pair,std::move(basis));
  }
  return bases;
}

// Construct one central scenario for each live ranked pairing. The district
// simulation varies turnout, the primary mix and preference rates between
// draws. For reporting we use the published mean district primaries and the
// fitted central rates. Allocate each source party's future voters using
// the very same booth contributions that form the simulation's category
// totals. The resulting booth votes add up to this central scenario. A
// median over draws conditional on the pair occurring can of course differ.
std::map<int,nlohmann::json> Election::rankedBoothBenchmarks(size_t s, nlohmann::json& seatJson) const {
  using namespace LivePreferenceLearning;
  std::map<int,nlohmann::json> output;
  if (!learnedPreferences || optionalPreferential) return output;
  auto const& seat = seats[s];
  auto const& means = sim.getLatestReport().seatPartyMeanFpShare;
  int const district = project.seats().indexByName(seat.name);
  if (district < 0 || size_t(district) >= means.size() || seat.finalResult) return output;

  PreferenceModel::Shares meanFp;
  for (auto const& [party,percent] : means[district])
    meanFp[preferenceModelParty(party,seat)] += percent*.01;
  for (auto const& [pair,account] : learnedPreferences->at(s)) {
    if (std::none_of(account.categories.begin(),account.categories.end(),[](auto const& entry) {
      return entry.second.adjustment.hasEvidence();
    })) continue;
    // The simulator allocates the unreported share of each party's district
    // FP to the places where it expects that party's outstanding voters.
    // At a nearly completed count a mean can imply fewer votes than have
    // already been counted. Keep those ballots and rescale only the remainder.
    PreferenceModel::Shares futureByParty;
    for (auto const& [code,category] : account.categories)
      for (auto const& [party,votes] : category.future) futureByParty[party] += votes;
    double const totalFp = std::max(seat.node.totalFpVotesProjected(),LivePartialCount::total(account.reportedFp));
    auto const future = BenchmarkFuture::prepare(meanFp,account.reportedFp,futureByParty,totalFp);
    if (!future) continue;
    auto const pairKey = std::to_string(pair[0])+"/"+std::to_string(pair[1]);
    std::map<int,BoothBenchmark> rows;
    double first = 0, total = 0;
    for (int index : seat.booths) {
      auto const& booth = readBooths().at(index);
      auto const pools = rankedBoothPools(booth,seat,pair);
      auto const code = preferenceCategory(booth);
      auto const& adjustment = account.categories.at(code).adjustment;
      auto& rates = seatJson["ranked_benchmark_rates"][std::string(preferenceCategoryName(code))][pairKey];
      auto rateFor = [&](int source) {
        if (source == pair[0]) return 1.;
        if (source == pair[1]) return 0.;
        double const prior = getAt(account.referenceRates,source,.5);
        return transferRate(prior,prior,adjustment,0.);
      };
      auto recordRate = [&](int party) {
        int const source = preferenceModelParty(party,seat);
        double const rate = rateFor(source);
        int const display = party == seat.liveIndependentPartyIndex ? run.indPartyIndex : party;
        rates[std::to_string(display)] = rate;
        if (display != party) rates[std::to_string(party)] = rate;
        return rate;
      };
      auto& row = rows[index];
      row.known.first = pools.countedFirst;
      row.known.votes = pools.countedFirst+pools.countedSecond;
      for (auto const& [party,votes] : pools.pending)
        row.known.add(preferenceModelParty(party,seat),votes,pair,recordRate(party));
      double venueFuture = 0;
      for (auto const& [party,votes] : pools.future) {
        int const source = preferenceModelParty(party,seat);
        row.future.add(source,votes*getAt(future->byParty,source,0.),pair,recordRate(party));
        venueFuture += votes;
      }
      // As in getLearnedTcpShare, a party present in the district draw but
      // lacking its own booth pattern follows all outstanding voters.
      for (auto const& [source,scale] : future->byTurnout)
        row.future.add(source,venueFuture*scale,pair,rateFor(source));
      first += row.known.first+row.future.first;
      total += row.size();
    }
    if (total <= 0) continue;
    // A correction can leave the district turnout account with a different
    // number of usable TCP ballots to the sum we could identify by venue.
    // The simulation can resolve it at district level. Without a location
    // for the difference we cannot publish a reconciled booth benchmark.
    auto const districtCount = getSeatVoteCountAccount(seat.name,LiveData::CountKind::Tcp);
    if (districtCount && districtCount->projected->contains(pair[0]) && districtCount->projected->contains(pair[1])) {
      double const fixedFirst = getAt(*districtCount->counted,pair[0],0.);
      double const fixedSecond = getAt(*districtCount->counted,pair[1],0.);
      double const districtSize = std::max(fixedFirst+fixedSecond,
        districtCount->projected->at(pair[0])+districtCount->projected->at(pair[1]));
      if (std::abs(fixedFirst-account.countedFirst) > .01 || std::abs(fixedSecond-account.countedSecond) > .01 ||
          std::abs(total-districtSize) > .01) continue;
    }
    auto curve = pair == PreferenceModel::Pair{0,run.grnPartyIndex} ? sourceSeatTcp(district,run.grnPartyIndex) : nullptr;
    for (auto const& [index,row] : rows) {
      if (row.size() <= 0) continue;
      double change = 0.;
      if (curve) {
        auto found = curve->boothPoints.find(index);
        if (found != curve->boothPoints.end())
          change = LiveSourceSeatTcp::Curve::interpolate(found->second,100*first/total)*total*.01;
      }
      auto fraction = row.geographicFraction(change);
      auto& item = output[index][pairKey];
      if (!fraction) continue; // Explicit null: no defensible allocation here.
      double known = row.known.adjustedFirst(*fraction);
      item = {{"votes",row.size()},{"first",known+row.future.adjustedFirst(*fraction)}};
      if (row.known.votes > 0) {
        item["known_votes"] = row.known.votes;
        item["known_first"] = known;
      }
      if (*fraction != 0) item["geographic_fraction"] = *fraction;
    }
  }
  return output;
}

std::optional<double> Election::getLearnedTcpShare(std::string const& seatName, PreferenceModel::Pair pair,
  std::span<PreferenceModel::FinalSource const> sources) const {
  if (!learnedPreferences) return {};
  int const s = findSeatIndex(seatName);
  if (s == int(seats.size())) return {};
  auto const& district = learnedPreferences->at(s);
  auto found = district.find(pair);
  if (found == district.end()) return {};
  auto const& account = found->second;
  if (std::none_of(account.categories.begin(),account.categories.end(),[](auto const& item) {
    return item.second.adjustment.hasEvidence();
  })) return {};

  // The turnout draw sets the final size. The ranking draw supplies the FP
  // of voters who have yet to report. Use the prepared booth mix to allocate
  // each party's outstanding primaries among categories. Known FP awaiting
  // preferences keeps its measured mix, regardless of that turnout draw.
  auto const& n = seats.at(s).node;
  auto current = getSeatVoteCountAccount(seatName,LiveData::CountKind::Tcp);
  bool const matching = current && current->projected->contains(pair[0]) && current->projected->contains(pair[1]);
  double countedFirst = account.countedFirst, countedSecond = account.countedSecond;
  if (matching) {
    auto count = [&](int side) {
      auto row = current->counted->find(side);
      return row == current->counted->end() ? 0.0 : row->second;
    };
    countedFirst = count(pair[0]);
    countedSecond = count(pair[1]);
  }
  double const counted = countedFirst + countedSecond;
  double const fpTotal = LivePartialCount::total(account.reportedFp);
  double const finalFpTotal = std::max(n.totalFpVotesProjected(),fpTotal);
  // An extra reported ballot at one booth does not consume pending FP at
  // another booth. Use the existing scenario's revised pair total when it
  // is available, including any small discrepancy with the formal FP total.
  double total = std::max(counted,finalFpTotal + account.excessTcp);
  if (matching)
    total = std::max(counted,current->projected->at(pair[0]) + current->projected->at(pair[1]));
  if (total <= 0) return {};
  double const future = std::min(total-counted,finalFpTotal-fpTotal);
  double const pendingTarget = std::max(0.0,total - counted - future);
  using Shares = PreferenceModel::Shares;
  Shares futureByParty, rates;
  double pendingWeight = 0;
  for (auto const& [code,category] : account.categories) {
    for (auto const& [party,votes] : category.pending) pendingWeight += votes;
    for (auto const& [party,votes] : category.future) futureByParty[party] += votes;
  }
  Shares remainingPrimaries;
  double futureWeight = 0;
  bool const hasNamedIndependent = std::any_of(sources.begin(),sources.end(),[&](auto const& source) {
    return source.id == run.indPartyIndex && source.primary > 0;
  });
  for (auto const& source : sources) {
    rates[source.id] = source.firstRate;
    int const reportedParty = source.id == EmergingIndIndex && !hasNamedIndependent ? run.indPartyIndex : source.id;
    double const oldVotes = LivePartialCount::value(account.reportedFp,reportedParty);
    double const extra = std::max(0.0,source.primary * finalFpTotal - oldVotes);
    remainingPrimaries[source.id] += extra;
    futureWeight += extra;
  }
  if (future > 0 && futureWeight == 0) {
    // A turnout/count revision can temporarily consume the entire proposed
    // primary mix. In that case use the prepared distribution of additions.
    remainingPrimaries = futureByParty;
    for (auto const& [party,votes] : remainingPrimaries) futureWeight += votes;
  }
  if ((pendingTarget > 1e-7 && pendingWeight == 0) || (future > 1e-7 && futureWeight == 0)) return {};
  auto getRate = [&](int party, LivePreferenceLearning::Adjustment const& adjustment, double variation) {
    if (party == pair[0]) return 1.0;
    if (party == pair[1]) return 0.0;
    if (party == run.indPartyIndex && !rates.contains(party) && rates.contains(EmergingIndIndex))
      party = EmergingIndIndex;
    if (party == seats.at(s).secondaryIndependent && !rates.contains(party)) party = OthersIndex;
    auto prior = account.referenceRates.find(party);
    auto draw = rates.find(party);
    double const sampled = draw != rates.end() ? draw->second :
      prior != account.referenceRates.end() ? prior->second : .5;
    double const centre = prior != account.referenceRates.end() ? prior->second : sampled;
    return LivePreferenceLearning::transferRate(sampled,centre,adjustment,variation);
  };
  double totalFutureByCategory = 0;
  for (auto const& [party,votes] : futureByParty) totalFutureByCategory += votes;
  double first = countedFirst;
  for (auto const& [code,category] : account.categories) {
    // An early/late category can differ even if the ordinary relationship is
    // well known. Use a shared keyed draw for that pairing and category, plus
    // a district-specific draw for how far local preferences may depart.
    double variation = 0;
    if (code != LivePreferenceLearning::Ordinary) {
      auto const pairKey = RandomGenerator::combinePartyIds(pair[0],pair[1]);
      double const sharedSd = LivePreferenceLearning::sharedCategorySd(category.adjustment);
      variation = variabilityNormal(0,sharedSd,code,pairKey,
        uint32_t(VariabilityTag::SharedLearnedPreferenceCategory)) +
        variabilityNormal(0,.25/std::sqrt(1 + category.adjustment.localWeight),s,
          RandomGenerator::mixKey(pairKey,static_cast<std::uint64_t>(code)),
          uint32_t(VariabilityTag::DistrictLearnedPreferenceCategory));
    }
    if (pendingWeight > 0) for (auto const& [party,votes] : category.pending)
      first += pendingTarget * votes / pendingWeight * getRate(party,category.adjustment,variation);
    if (future <= 0 || futureWeight == 0) continue;
    double categoryTotal = 0;
    for (auto const& [party,votes] : category.future) categoryTotal += votes;
    for (auto const& [party,votes] : remainingPrimaries) {
      auto sum = futureByParty.find(party);
      double weight = totalFutureByCategory > 0 ? categoryTotal/totalFutureByCategory :
        1.0 / double(account.categories.size());
      if (sum != futureByParty.end() && sum->second > 0) {
        auto local = category.future.find(party);
        weight = local == category.future.end() ? 0.0 : local->second/sum->second;
      }
      first += future * votes / futureWeight * weight * getRate(party,category.adjustment,variation);
    }
  }
  // In a learned Labor-Greens contest the counts and unresolved primary
  // pools above identify exactly how many votes can still change sides.
  // Apply the source-seat evidence here so neither a counted preference
  // nor a finalist's own FP is transferred by the geographic adjustment.
  if (sourceSeatCurves && run.grnPartyIndex>0 && (pair==PreferenceModel::Pair{0,run.grnPartyIndex} ||
      pair==PreferenceModel::Pair{run.grnPartyIndex,0})) {
    if (auto curve = sourceSeatTcp(tppProjectSeatIndices.at(s),run.grnPartyIndex)) {
      auto floor = [&](int party,double fixed) {
        if (pendingWeight>0) for (auto const& [code,category] : account.categories)
          fixed += pendingTarget*getAt(category.pending,party,0.)/pendingWeight;
        if (futureWeight>0)
          fixed += future*getAt(remainingPrimaries,party,0.)/futureWeight;
        return fixed;
      };
      bool laborFirst = pair[0]==0;
      double move = curve->change(100*(laborFirst ? first : total-first)/total)*total*.01;
      first += std::clamp(laborFirst ? move : -move,
        -std::max(0.,first-floor(pair[0],countedFirst)),
        std::max(0.,total-first-floor(pair[1],countedSecond)));
    }
  }
  return std::clamp(first/total,0.0,1.0);
}

void Election::getNatPartyIndex() {
	natPartyIndex = project.parties().separateNationalsIndex();
	if (natPartyIndex == -1) natPartyIndex = InvalidPartyIndex;
}

void Election::loadEstimatedPreferenceFlows() {
  preferenceFlowMap.clear();
	preferenceExhaustMap.clear();
	prevPreferenceOverrides.clear();
	auto lines = extractElectionDataFromFile("analysis/Data/preference-estimates.csv", run.getTermCode());
	for (auto const& line : lines) {
		if (line.size() < 4) {
			throw std::runtime_error(
				"Preference estimate for " + run.getTermCode() + " has fewer than four columns.");
		}
		auto const partyValues = splitString(line[2], " ");
		if (partyValues.empty() || partyValues[0].empty()) {
			throw std::runtime_error(
				"Preference estimate for " + run.getTermCode() + " has no party code.");
		}
		std::string const& party = partyValues[0];
		int const partyIndex = party == OthersCode
			? PartyCollection::InvalidIndex
			: project.parties().indexByShortCode(party);
		// A named party absent from this project must not overwrite the generic
		// Others entry, which deliberately uses the invalid-party map key.
		if (partyIndex == PartyCollection::InvalidIndex && party != OthersCode) {
			continue;
		}
		if (preferenceFlowMap.contains(partyIndex)) {
			throw std::runtime_error(
				"Duplicate preference estimate for " + party + " in "
				+ run.getTermCode() + ".");
		}
		double const thisPreferenceFlow = std::stof(line[3]);
		if (!std::isfinite(thisPreferenceFlow)
			|| thisPreferenceFlow <= 0.0 || thisPreferenceFlow >= 100.0) {
			throw std::runtime_error(
				"Preference flow for " + party + " in " + run.getTermCode()
				+ " must be finite and strictly between 0 and 100.");
		}
		preferenceFlowMap[partyIndex] = thisPreferenceFlow;
		if (line.size() >= 5 && !line[4].empty() && line[4][0] != '#') {
			double const thisExhaustRate = std::stof(line[4]);
			if (!std::isfinite(thisExhaustRate)
				|| thisExhaustRate < 0.0 || thisExhaustRate >= 100.0) {
				throw std::runtime_error(
					"Exhaust rate for " + party + " in " + run.getTermCode()
					+ " must be finite and in [0, 100).");
			}
			preferenceExhaustMap[partyIndex] = thisExhaustRate;
		}
		else {
			preferenceExhaustMap[partyIndex] = 0.0;
		}
		// A changed preference relationship can require a different estimate
		// when interpreting the previous election's FP counts. Keep that input
		// alongside the current estimate rather than branching on election codes.
		if (line.size() >= 6 && !line[5].empty() && line[5][0] != '#') {
			double const previousFlow = std::stof(line[5]);
			if (!std::isfinite(previousFlow) || previousFlow <= 0 || previousFlow >= 100) {
				throw std::runtime_error("Previous preference flow for " + party + " in "
					+ run.getTermCode() + " must be finite and strictly between 0 and 100.");
			}
			prevPreferenceOverrides[partyIndex] = previousFlow;
		}
	}

	preferenceFlowMap[0] = 100.0;
	preferenceFlowMap[1] = 0.0;
	preferenceExhaustMap[0] = 0.0;
	preferenceExhaustMap[1] = 0.0;
	if (!preferenceFlowMap.contains(PartyCollection::InvalidIndex)) {
		throw std::runtime_error(
			"No generic Others preference estimate was supplied for "
			+ run.getTermCode() + ".");
	}
}

void Election::initializePartyMappings(
  Results2::Election const& previousElection,
  Results2::Election const& currentElection) {
  returningIndependentBallotIds = std::make_shared<const std::set<int>>(
    LiveIndependentMapping::returningBallotIds(previousElection.candidates, currentElection.candidates, IndependentPartyIdOffset));
  // Configured official codes retain the project's party/group choices. Keep
  // numeric feed IDs separate by election; their numbers do not identify the
  // same party across independently prepared current and historical inputs.
  // Abbreviations remain shared so genuine aliases still join those inputs.
  for (auto const& [id, party] : currentElection.parties) {
    if (party.shortCode.empty()) continue;
    int simIndex = project.parties().indexByShortCode(party.shortCode);
    if (simIndex != -1) {
      ecPartyToInternalParty[{LivePartyMapping::SourceElection::Current, id}] = simIndex;
      ecAbbreviationToInternalParty[party.shortCode] = simIndex;
    }
  }

  for (auto const& [id, party] : previousElection.parties) {
    if (party.shortCode.empty()) continue;
    int simIndex = project.parties().indexByShortCode(party.shortCode);
    if (simIndex != -1) {
      ecPartyToInternalParty[{LivePartyMapping::SourceElection::Previous, id}] = simIndex;
      ecAbbreviationToInternalParty[party.shortCode] = simIndex;
    }
  }
}

Election::IndependentTcpMatches Election::createNodesFromElectionData(
  Results2::Election const& previousElection,
  Results2::Election const& currentElection,
  LivePartyConversion::History const& history,
  LiveHistoricalPreferences::History const& notionalHistory) {
  IndependentTcpMatches independentTcpMatches;
  // The former district's whole ballot distinguishes an absent partner from
  // a booth zero. Its totals put each two-partner booth's result in context.
  std::map<std::string,LiveTransferredCoalition::FormerBallot> formerBallots;
  if (natPartyIndex > 1 && LiveResultsInput::transferredCoalitionAdjustmentEnabled(run.getSnapshotInput())) {
    for (auto const& entry : previousElection.seats) {
      auto const& district = entry.second;
      LiveTransferredCoalition::FormerBallot ballot;
      bool complete = true;
      // Reconstructed VEC historical seats can also contain the CURRENT
      // preload roster. Only the candidate keys on the old district's FP
      // result identify the ballot on which the historical votes were cast.
      for (auto const& candidateVotes : district.fpVotes) {
        auto const found = previousElection.candidates.find(candidateVotes.first);
        if (found == previousElection.candidates.end()) { complete = false; break; }
        if (found->second.party == Results2::Candidate::Independent) continue;
        auto const affiliation = previousElection.parties.find(found->second.party);
        if (affiliation == previousElection.parties.end()) { complete = false; break; }
        // Read configured codes without allocating new simulation IDs for
        // historical minor parties when identifying the two Coalition partners.
        int const party = project.parties().indexByShortCode(affiliation->second.shortCode);
        if (party == 1 || party == natPartyIndex) {
          auto& votes = party == 1 ? ballot.liberal : ballot.national;
          votes = votes.value_or(0) + district.totalVotesFpCandidate(candidateVotes.first);
        }
      }
      if (complete) formerBallots.emplace(district.name, ballot);
    }
  }
  for (auto const& [regionId, region] : project.regions()) {
    largeRegions.push_back(LargeRegion(region));
  }
  for (auto const& [id, seat] : currentElection.seats) {
    if (inactiveContests.contains(seat.name)) continue;
    int seatIndex = seats.size();
    auto const& projectSeat = project.seats().accessByName(seat.name).second;
    int const parentRegionIndex = project.regions().idToIndex(projectSeat.region);
    if (parentRegionIndex == RegionCollection::InvalidIndex) {
      throw std::runtime_error(
        "Seat '" + seat.name + "' refers to a region that is not present.");
    }
    seats.push_back(Seat(seat, parentRegionIndex));
    bool bothCoalitionPartnersStanding = false;
    if (natPartyIndex > 1 && (!optionalPreferential || !formerBallots.empty())) {
      // Use the FP roster, which arrives with the candidate list and is
      // independent of the commission's indicative preference count.
      std::set<int> roster;
      auto published = currentElection.liveCandidateRosters.find(id);
      auto add = [&](int candidate) {
        roster.insert(mapPartyId(candidate,false,previousElection,currentElection));
      };
      if (published != currentElection.liveCandidateRosters.end())
        for (int candidate : published->second) add(candidate);
      for (auto const& entry : seat.fpVotes) add(entry.first);
      bothCoalitionPartnersStanding = roster.contains(1) && roster.contains(natPartyIndex);
      // The ballot tells us whether a transferred booth's old Coalition FP
      // needs splitting under either voting system. The separate preference
      // calculation for two Coalition opponents assumes full preferences.
      seats.back().splitCoalitionCandidates = bothCoalitionPartnersStanding && !optionalPreferential;
      if (seats.back().splitCoalitionCandidates) {
        int projectIndex = project.seats().indexByName(seat.name);
        seats.back().nationalTppReference = run.pastSeatResults.at(projectIndex).nationalTppReference;
      }
    }
    largeRegions.at(parentRegionIndex).seats.push_back(seatIndex);
    for (auto const& boothId : seat.booths) {
      if (!currentElection.booths.contains(boothId)) {
        continue;
      }
      auto const& currentBooth = currentElection.booths.at(boothId);

      // Find matching booth in previous election if it exists
      std::optional<Results2::Booth const*> previousBoothPtr = std::nullopt;
      std::string previousSeatName = "";
      // IDs are the only unique identifier for booths, as names can change
      // between elections without the ID changing.
      auto const previousBoothIt = previousElection.booths.find(currentBooth.id);
      if (previousBoothIt != previousElection.booths.end()) {
        auto const& previousBooth = previousBoothIt->second;
        // The AEC sometimes reuses an ID for different PPVC booths between
        // elections. For example, ID 34056 referred to Brunswick WILLS PPVC
        // in 2025 but Pascoe Vale WILLS PPVC in 2022. Check the beginning of
        // the name before accepting an ID match for a PPVC.
        bool const mismatchedPpvc =
          currentBooth.type == Results2::Booth::Type::Ppvc
          && lowerCasePrefix(previousBooth.name, 4)
            != lowerCasePrefix(currentBooth.name, 4);
        if (!mismatchedPpvc) {
          previousBoothPtr = &previousBooth;
          previousSeatName = previousBooth.comparisonSeat.empty()
            ? previousElection.seats.at(previousBooth.parentSeat).name : previousBooth.comparisonSeat;
        }
      }
      bool const sameSeat = previousBoothPtr.has_value() && (
        previousSeatName == seat.name
        || (!projectSeat.previousName.empty()
          && previousSeatName == projectSeat.previousName));

      // Create new booth with mapping function
      preparationBooths().emplace_back(Booth(
          currentBooth, 
          previousBoothPtr,
          [this, &previousElection, &currentElection](int partyId, bool isPrevious) {
            return mapPartyId(
              partyId, isPrevious, previousElection, currentElection);
          },
          seatIndex,
          natPartyIndex,
          sameSeat
      ));
      auto& liveSeat = seats.at(seatIndex);
      preparationBooths().back().previousPreferenceSeat = previousSeatName;
      preparationBooths().back().syntheticPreviousCategory = previousBoothPtr && (*previousBoothPtr)->syntheticBaseline;
      preparationBooths().back().incrementalFp = currentBooth.incrementalFp;
      if (!sameSeat && bothCoalitionPartnersStanding && previousBoothPtr &&
          !(*previousBoothPtr)->syntheticBaseline && !currentBooth.incrementalFp &&
          (currentBooth.type == Results2::Booth::Type::Normal || currentBooth.type == Results2::Booth::Type::Ppvc)) {
        auto const source = formerBallots.find(previousSeatName);
        if (source != formerBallots.end()) {
          auto& booth = preparationBooths().back();
          auto const& oldFp = booth.node.fpVotesPrevious;
          booth.transferredCoalition = source->second.reference(getAt(oldFp,1,0), getAt(oldFp,natPartyIndex,0));
        }
      }
      if (previousBoothPtr && !(*previousBoothPtr)->syntheticBaseline) {
        // Match commission candidate counts BEFORE modelling-party grouping.
        // Equal totals alone cannot distinguish a revised or reconstructed FP
        // account. Do not replace the old TCP: it still describes its real pair.
        auto const& old = **previousBoothPtr;
        LivePartialCount::Counts raw(old.fpVotes.begin(),old.fpVotes.end());
        auto record = notionalHistory.find(previousSeatName,"booth",old.id,raw);
        if (record) preparationBooths().back().notionalTppPrevious = LiveHistoricalPreferences::mappedTpp(
          *record,preparationBooths().back().node.fpVotesPrevious,natPartyIndex);
      }
      // A reconstructed composition is useful but is not a new observed
      // historical sample. Quarter weight is a conservative working safeguard
      // for swing pooling, not a fitted WA coefficient. Absolute current votes
      // remain fully counted; the joint TPP path also retains its baseline SD.
      if (run.regionCode == "wa" && preparationBooths().back().syntheticPreviousCategory)
        preparationBooths().back().node.relevanceModifier *= .25;
      liveSeat.booths.push_back(int(readBooths().size()) - 1);
    }

    // Now make the booths for declaration votes
    // Find matching seat in previous election if it exists
    std::vector<std::string> previousSeatNames = {seat.name};
    if (projectSeat.previousName.size()) {
      previousSeatNames.push_back(projectSeat.previousName);
    }
    if (projectSeat.useFpResults.size()) {
      previousSeatNames.push_back(projectSeat.useFpResults);
    }
    std::optional<Results2::Seat const*> previousSeatPtr = std::nullopt;
    // The WA reporting bridge has already allocated old category accounts to
    // current districts. Prefer that exact prepared account: Oakford's fallback
    // name Jandakot must not select Jandakot's separate share of the old total.
    if (currentElection.termCode == "2025wa") {
      auto prepared = previousElection.seats.find(seat.id);
      if (prepared != previousElection.seats.end()) previousSeatPtr = &prepared->second;
    }
    for (auto const& [prevSeatId, prevSeat] : previousElection.seats) {
      if (previousSeatPtr) break;
      // IDs are the only unique identifier for seats
      // as names can be changed from one election to the next
      // without changing the ID
      for (auto const& previousSeatName : previousSeatNames) {
        if (prevSeat.name == previousSeatName) {
          previousSeatPtr = &prevSeat;
          break;
        }
      }
      if (previousSeatPtr.has_value()) {
        break;
      }
    }
    if (previousSeatPtr)
      prepareCategoryHistory(seatIndex, **previousSeatPtr, previousElection, currentElection, history, notionalHistory);
    // Keep only the verified ballot identities for the later booth-flow fit.
    // Use the same matched historical district as the declaration accounts,
    // including renamed seats. Optional voting needs a separate exhaustion
    // account to interpret the votes that did not reach either finalist.
    if (previousSeatPtr && !optionalPreferential) {
      auto pair = LiveIndependentFlow::match(previousElection, **previousSeatPtr, currentElection, seat,
        [&](std::string const& code) { return project.parties().indexByShortCode(code); }, IndependentPartyIdOffset);
      if (pair && pair->opponent != run.indPartyIndex) independentTcpMatches.emplace(seatIndex, *pair);
    }
    std::set<Results2::VoteType> declarationVoteTypes;
    for (auto const& [candidateId, votesByType] : seat.fpVotes) {
      for (auto const& [voteType, votes] : votesByType) {
        if (voteType != Results2::VoteType::Ordinary) {
          declarationVoteTypes.insert(voteType);
        }
      }
    }
    for (auto const voteType : declarationVoteTypes) {
      if (voteType == Results2::VoteType::Ordinary) continue;
      std::optional<Results2::Seat::VotesByType const*> prevFpVotes = std::nullopt;
      std::optional<Results2::Seat::VotesByType const*> prevTcpVotes = std::nullopt;

      if (previousSeatPtr.has_value()) {
        prevFpVotes.emplace(&previousSeatPtr.value()->fpVotes);
        prevTcpVotes.emplace(&previousSeatPtr.value()->tcpVotesCandidate);
      }

      preparationBooths().emplace_back(
        seat.fpVotes,
        seat.tcpVotesCandidate,
        prevFpVotes,
        prevTcpVotes,
        voteType,
        [this, &previousElection, &currentElection](int partyId, bool isPrevious) {
          return mapPartyId(
            partyId, isPrevious, previousElection, currentElection);
        },
        seatIndex,
        natPartyIndex,
        true
      );

      auto& liveSeat = seats.at(seatIndex);
      if (previousSeatPtr) {
        preparationBooths().back().previousPreferenceSeat = (*previousSeatPtr)->name;
        preparationBooths().back().syntheticPreviousCategory = (*previousSeatPtr)->syntheticBaselineTypes.contains(voteType);
        preparationBooths().back().measuredFpInSyntheticCategory = (*previousSeatPtr)->measuredFpInSyntheticTypes.contains(voteType);
        if (!preparationBooths().back().syntheticPreviousCategory) {
          LivePartialCount::Counts raw;
          for (auto const& [candidate,types] : (*previousSeatPtr)->fpVotes) {
            auto found = types.find(voteType);
            if (found != types.end()) raw[candidate] = found->second;
          }
          auto record = notionalHistory.find((*previousSeatPtr)->name,"declaration",int(voteType),raw);
          if (record) preparationBooths().back().notionalTppPrevious = LiveHistoricalPreferences::mappedTpp(
            *record,preparationBooths().back().node.fpVotesPrevious,natPartyIndex);
        }
        if (run.regionCode == "wa" && preparationBooths().back().syntheticPreviousCategory)
          preparationBooths().back().node.relevanceModifier *= .25;
      }
      liveSeat.booths.push_back(int(readBooths().size()) - 1);
    }
  }
  return independentTcpMatches;
}

template<typename T>
std::vector<Node const*> Election::getThisAndParents(T& child) const {
  // Read-only and mutable children use the same hierarchy. Const qualification
  // must not silently discard the containing seat, region or election evidence.
  std::vector<Node const*> parents;
  parents.push_back(&child.node);
  if constexpr (std::is_same_v<std::remove_cv_t<T>, Booth>) {
    parents.push_back(&seats.at(child.parentSeatId).node);
    parents.push_back(&largeRegions.at(seats.at(child.parentSeatId).parentRegionIndex).node);
    parents.push_back(&node);
  }
  else if constexpr (std::is_same_v<std::remove_cv_t<T>, Seat>) {
    parents.push_back(&largeRegions.at(child.parentRegionIndex).node);
    parents.push_back(&node);
  }
  else if constexpr (std::is_same_v<std::remove_cv_t<T>, LargeRegion>) {
    parents.push_back(&node);
  }
  return parents;
}

LiveHistoricalPreferences::History Election::readNotionalPreferenceHistory(
  Results2::Election const& previousElection, Results2::Election const& currentElection) const {
  if (optionalPreferential) return {}; // Continuing-vote/exhaustion populations need a separate treatment.
  std::ifstream input("analysis/Data/historical-notional-tpp.csv");
  if (!input) return {}; // Optional additional coverage; ordinary historical TCP remains available.
  return LiveHistoricalPreferences::readHistory(input,previousElection.termCode,currentElection.termCode);
}

LivePartialCount::Counts const& Election::historicalTppCounts(Booth const& booth) const {
  // The existing real TCP comparison wins. Independent notional TPP fills
  // only its missing Labor/Coalition account; it never changes that old TCP's
  // finalist identities or becomes evidence of a current-election count.
  if (booth.notionalPreferenceOffset) return booth.notionalTppPrevious;
  return booth.node.tcpVotesPrevious;
}

void Election::prepareNotionalPreferenceOffsets(LivePartyConversion::History const& history) {
  // Historical party priors have already been attached. Fit only their residual
  // against the additional count, once per matched reporting unit. The usual
  // historical TCP keeps its pooled arithmetic and takes precedence below.
  for (auto& booth : preparationBooths()) {
    booth.notionalPreferenceOffset.reset();
    if (booth.notionalTppPrevious.empty()) continue;
    if (preferenceRateOffset(booth,false)) {
      // The established comparison is already usable. Do not add another
      // correction, or change its arithmetic, merely because a duplicate old
      // count happens to be available through the additional source.
      booth.notionalTppPrevious.clear();
      continue;
    }
    int coalition = booth.notionalTppPrevious.contains(natPartyIndex) ? natPartyIndex : 1;
    auto rates = LivePartyConversion::notionalCalibrationFlows(
      classicPreferenceFlows(booth,coalition,true),history,booth.previousPreferenceSeat,run.grnPartyIndex);
    booth.notionalPreferenceOffset = LiveHistoricalPreferences::fitOffset(
      booth.node.fpVotesPrevious,booth.notionalTppPrevious,rates,0,coalition);
    if (!booth.notionalPreferenceOffset) booth.notionalTppPrevious.clear();
  }
}

LivePartyConversion::History Election::readPartyConversionHistory(Results2::Election const& previousElection,
  Results2::Election const& currentElection) const {
  // Historical candidate destinations are available for some compulsory-
  // preferential elections. Unsupported systems keep the existing conversion;
  // optional exhaustion needs its own denominator and is not fitted here.
  if (optionalPreferential) return {};
  std::ifstream input("analysis/Data/historical-party-tpp-flows.csv");
  if (!input) throw std::runtime_error("Cannot open historical party TPP flows.");
  return LivePartyConversion::readHistory(input, previousElection.termCode, currentElection.termCode);
}

void Election::preparePartyConversionPriors(LivePartyConversion::History const& history,
  Results2::Election const& previousElection, Results2::Election const& currentElection) {
  // Matched historical booths and configured district priors have separate
  // sources. A missing booth history still permits a local party prior.
  if (!history.records.empty()) prepareHistoricalBoothFlows(history, previousElection);
  prepareDistrictPartyFlows(history, currentElection);
}

LivePartialCount::Flows Election::historicalPartyPreferenceFlows(LivePartyConversion::History const& history,
  std::string const& previousSeatName, LivePartialCount::Counts const& primaries,
  Results2::Election const& previousElection) const {
  // Select only the historical party-specific rates actually available. Both
  // matched locations and aggregate categories use the source district's name,
  // so renamed/transferred booths do not acquire another district's history.
  // Independent IDs are decoded through the historical candidate roster; the
  // complete normalised name must match before that rate can be used.
  LivePartialCount::Flows flows;
  auto green = LivePartyConversion::historicalFlow(history,previousSeatName,"GRN");
  if (green) flows[run.grnPartyIndex] = *green;
  for (auto const& [party, votes] : primaries) {
    if (party < IndependentPartyIdOffset) continue;
    auto candidate = previousElection.candidates.find(party-IndependentPartyIdOffset);
    if (candidate == previousElection.candidates.end()) continue;
    auto flow = LivePartyConversion::historicalFlow(history,previousSeatName,"IND",
      LivePartyConversion::candidateKey(candidate->second.name));
    if (flow) flows[party] = *flow;
  }
  return flows;
}

void Election::prepareHistoricalBoothFlows(LivePartyConversion::History const& history,
  Results2::Election const& previousElection) {
  // Re-express old booth residuals against the shared historical party rule,
  // avoiding a second addition of the Greens district effect. A measured old
  // TPP remains unchanged; these priors estimate only missing old preferences.
  for (auto& booth : preparationBooths())
    booth.previousPartyPreferenceFlows = historicalPartyPreferenceFlows(history,
      booth.previousPreferenceSeat,booth.node.fpVotesPrevious,previousElection);
}

double Election::districtGreensStrength(Seat const& seat, int party) const {
  double total = 0, green = 0;
  for (int index : seat.booths) {
    total += readBooths()[index].node.totalFpVotesCurrent();
    green += LivePartialCount::value(readBooths()[index].node.fpVotesCurrent, party);
  }
  // Read the district baseline directly because party priors precede the
  // observed-swing hierarchy. No TPP estimate feeds back into this strength.
  double prior = .1;
  if (sim.getLiveBaselineReport()) {
    auto const& report = *sim.getLiveBaselineReport();
    auto found = std::find(report.seatName.begin(), report.seatName.end(), seat.name);
    if (found != report.seatName.end()) {
      auto const& bands = report.seatFpProbabilityBand.at(found-report.seatName.begin());
      if (bands.contains(party) && !bands.at(party).empty())
        prior = bands.at(party).at((bands.at(party).size()-1)/2)*.01;
    }
  }
  return LivePartyConversion::phasedStrength(prior, green, total);
}

double Election::districtGreensResidual(Seat const& seat, LivePartyConversion::History const& history) const {
  // Redistribution carries each matched booth's source-district offset into
  // the new district. Missing/new booth history adds no invented offset.
  // A campaign-specific residual can be discounted for forward reuse without
  // changing the historical booth flows used to reconstruct the older account.
  // Keep its votes in the denominator: exclusion must not amplify other sources.
  double weighted = 0, total = 0;
  for (int index : seat.booths) {
    auto const& booth = readBooths()[index];
    double votes = booth.node.totalVotesPrevious();
    total += votes;
    if (auto row = history.find(booth.previousPreferenceSeat, "GRN"))
      weighted += votes*history.forwardGreensResidual(*row);
  }
  return total > 0 ? weighted/total : 0;
}

void Election::prepareDistrictPartyFlows(LivePartyConversion::History const& history,
  Results2::Election const& currentElection) {
  for (auto& seat : seats) {
    if (history.hasGreens && preferenceFlowMap.contains(run.grnPartyIndex))
      seat.partyPreferenceFlows[run.grnPartyIndex] = LivePartyConversion::greensFlow(
        preferenceFlowMap.at(run.grnPartyIndex)*.01, districtGreensStrength(seat, run.grnPartyIndex),
        districtGreensResidual(seat, history), history);
    if (!history.records.empty()) prepareReturningIndependentFlows(seat, history, currentElection);
    if (run.preferenceModel && run.preferenceModel->isActive()) {
      int district = project.seats().indexByName(seat.name);
      if (district >= 0)
        for (auto [party,rate] : run.preferenceModel->districtClassicPriors(district))
          seat.partyPreferenceFlows[party] = rate;
    }
  }
}

void Election::prepareReturningIndependentFlows(Seat& seat, LivePartyConversion::History const& history,
  Results2::Election const& currentElection) {
  // Returning independents retain their own electorate. New candidates do
  // not inherit a predecessor's preferences, even in the same district.
  std::set<std::string> sources{seat.name};
  for (int index : seat.booths) sources.insert(readBooths()[index].previousPreferenceSeat);
  auto currentSeat = std::find_if(currentElection.seats.begin(), currentElection.seats.end(),
    [&](auto const& entry) { return entry.second.name == seat.name; });
  if (currentSeat == currentElection.seats.end()) return;
  for (auto const& [id, votes] : currentSeat->second.fpVotes) {
    auto candidate = currentElection.candidates.find(id);
    if (candidate == currentElection.candidates.end() || candidate->second.party != Results2::Candidate::Independent) continue;
    LivePartyConversion::Record const* matched = nullptr;
    bool ambiguous = false;
    auto key = LivePartyConversion::candidateKey(candidate->second.name);
    for (auto const& source : sources) if (auto row = history.find(source, "IND", key)) {
      if (matched) ambiguous = true;
      matched = row;
    }
    if (!matched || ambiguous) continue;
    double base = preferenceFlowMap.at(PartyCollection::InvalidIndex)*.01;
    double previous = prevPreferenceOverrides.contains(PartyCollection::InvalidIndex)
      ? prevPreferenceOverrides.at(PartyCollection::InvalidIndex)*.01 : base;
    seat.partyPreferenceFlows[id+IndependentPartyIdOffset] =
      LivePartyConversion::returningIndependentFlow(*matched, base, previous);
  }
}

LivePartialCount::Flows Election::classicPreferenceFlows(Booth const& booth,
  int coalitionParty, bool previous) const {
  LivePartialCount::Flows flows;
  auto const& counts = previous ? booth.node.fpVotesPrevious : booth.node.fpVotesCurrent;
  // The losing Coalition candidate transfers like another eliminated party;
  // retain that distinction when Liberals and Nationals both contest a seat.
  std::set<int> candidates;
  for (auto const& [party,votes] : counts) candidates.insert(party);
  if (!previous) candidates.insert(booth.node.runningParties.begin(),booth.node.runningParties.end());
  if (!previous) for (auto const& [party, share] : booth.node.fpShares) candidates.insert(party);
  for (int party : candidates) {
    double rate = 0;
    if (party == 0) rate = 1;
    else if (party == coalitionParty) rate = 0;
    else if (party == 1 || party == natPartyIndex) rate = LiveCoalitionTcp::LeakageMean;
    else if (previous && booth.previousPartyPreferenceFlows.contains(party))
      rate = booth.previousPartyPreferenceFlows.at(party);
    else if (!previous && seats.at(booth.parentSeatId).partyPreferenceFlows.contains(party))
      rate = seats.at(booth.parentSeatId).partyPreferenceFlows.at(party);
    else if (previous && prevPreferenceOverrides.contains(party)) rate = prevPreferenceOverrides.at(party)*.01;
    else if (preferenceFlowMap.contains(party)) rate = preferenceFlowMap.at(party)*.01;
    else rate = preferenceFlowMap.at(PartyCollection::InvalidIndex)*.01;
    flows.emplace(party,rate);
  }
  return flows;
}

std::optional<double> Election::preferenceRateOffset(Booth const& booth, bool current) const {
  // An unchanged TCP can describe an older primary batch. Only that batch may
  // train preference flows; the corrected estimate is never fresh evidence.
  auto const& tcp = current ? booth.tppCount(natPartyIndex) : booth.node.tcpVotesPrevious;
  auto const& fp = current ? booth.tppPreferencePrimaries() : booth.node.fpVotesPrevious;
  if (!isTppSet(tcp,natPartyIndex)) {
    if (!current && booth.notionalPreferenceOffset) return *booth.notionalPreferenceOffset*25;
    return {};
  }
  int coalition = tcp.contains(natPartyIndex) ? natPartyIndex : 1;
  if (current && booth.notionalPreferenceOffset) {
    // Movement must compare like calculations. Against a newly fitted exact
    // historical mixture, use that same mixture calculation for its current
    // measured counterpart. Subtracting the old exact fit from today's pooled
    // approximation could otherwise manufacture movement even from identical
    // FP/TPP counts. Existing historical TCP comparisons retain their old path.
    auto offset = LiveHistoricalPreferences::fitOffset(fp,tcp,classicPreferenceFlows(booth,coalition),0,coalition);
    return offset ? std::optional<double>(*offset*25) : std::nullopt;
  }
  auto evidence = LivePartialCount::measure(fp,tcp,classicPreferenceFlows(booth,coalition,!current),0,coalition);
  if (evidence) return double(evidence->offset*25);
  if (!current && booth.node.totalVotesPrevious() > 0 &&
    LivePartialCount::total(fp)-LivePartialCount::value(fp,0)-LivePartialCount::value(fp,coalition) == 0)
    return 0;
  if (!current && booth.notionalPreferenceOffset) return *booth.notionalPreferenceOffset*25;
  return {};
}

std::optional<LivePartialCount::PreferenceTransfer> Election::historicalPreferenceTransfer(Booth const& booth) const {
  auto const& tcp = historicalTppCounts(booth);
  if (!isTppSet(tcp,natPartyIndex)) return {};
  int coalition = tcp.contains(natPartyIndex) ? natPartyIndex : 1;
  return LivePartialCount::measureTransfer(booth.node.fpVotesPrevious,tcp,0,coalition);
}

void Election::calculatePreferenceFlowEvidence(Booth& booth) {
  auto current = preferenceRateOffset(booth,true);
  auto previous = preferenceRateOffset(booth,false);
  if (!current || !previous) return;
  if (!std::isfinite(*current) || !std::isfinite(*previous)) {
    logger << "Warning: Non-finite preference rate offset for booth " << booth.name << "\n";
    return;
  }
  // Usually both elections supply ordinary, comparable preference flows.
  // Retain their measured difference and the existing coverage rule. Only
  // an extreme historical rate discounts how much that difference trains
  // local/seat/regional extrapolation; current counted votes remain fixed.
  auto historical = historicalPreferenceTransfer(booth);
  double reliability = historical ? LivePartialCount::historicalFlowReliability(historical->share()) : 1;
  booth.node.preferenceFlowDeviation = *current-*previous;
  booth.node.preferenceFlowConfidence = double(reliability*std::min(
    booth.node.fpConfidence,booth.node.tppCompletion));
}

double Election::limitedHistoricalPreferenceImpact(Booth const& booth,
  LivePartialCount::PreferenceTransfer const& historical, double reliability) const {
  auto const& fp = booth.tppPreferencePrimaries();
  auto const& tcp = booth.tppCount(natPartyIndex);
  if (!isTppSet(tcp,natPartyIndex)) return 0;
  int coalition = tcp.contains(natPartyIndex) ? natPartyIndex : 1;
  auto current = LivePartialCount::measureTransfer(fp,tcp,0,coalition);
  auto previousOffset = preferenceRateOffset(booth,false);
  if (!current || !previousOffset) return 0;
  auto flows = classicPreferenceFlows(booth,coalition);
  double expected = (LivePartialCount::expectedFirst(fp,flows,0)-LivePartialCount::value(fp,0))/current->votes;
  double historicalPrediction = LivePartialCount::inverseLogOdds(
    LivePartialCount::logOdds(expected)+*previousOffset/25);
  // Rank notices by the smaller measured preference pool times the flow
  // disagreement and lost reliability. This is a vote-scale severity proxy,
  // not a claim that the forecast changed by this many votes. Party mix is
  // already accounted for in the current expected flow used here.
  return std::min(historical.votes,current->votes)*(1-reliability)*
    std::abs(historicalPrediction-current->share())*booth.node.relevanceModifier;
}

std::string Election::describePreferenceCounts(std::map<int,int> const& counts) const {
  std::ostringstream text;
  for (auto const& [party,votes] : counts) {
    if (text.tellp() > 0) text << ", ";
    if (party >= 0 && party < project.parties().count())
      text << project.parties().viewByIndex(party).abbreviation;
    else text << "historical party " << party;
    text << " " << votes;
  }
  return text.str();
}

void Election::recordLimitedHistoricalPreferenceIssue(Booth const& booth,
  LivePartialCount::PreferenceTransfer const& historical, double reliability,
  double impact, std::string const& sourceTime) {
  auto const& seat = seats.at(booth.parentSeatId);
  std::string role = booth.voteType != Results2::VoteType::Ordinary ? "declaration" :
    booth.boothType == Results2::Booth::Type::Ppvc ? "ppvc" : "ordinary";
  std::ostringstream explanation;
  explanation << std::fixed << std::setprecision(2)
    << "The previous count implies " << historical.share()*100
    << "% of non-finalist preferences reaching Labor after normalizing the FP/TCP totals. "
    << "Near-unanimous flows are sensitive to small count discrepancies; retaining "
    << reliability*100 << "% of this comparison's extrapolation weight.\n"
    << "Previous FP: " << describePreferenceCounts(booth.node.fpVotesPrevious)
    << " (total " << booth.node.totalVotesPrevious() << ").\n"
    << "Previous Labor/Coalition count: " << describePreferenceCounts(historicalTppCounts(booth))
    << " (total " << LivePartialCount::total(historicalTppCounts(booth)) << ").";
  run.inputIssues.add({"historical_preference_limited",seat.name+"/"+role+"/"+booth.name,
    seat.name,booth.name,explanation.str(),
    "Check the historical FP/TCP counts if available. Their extrapolation evidence has been discounted; counted TCP is retained.",
    sourceTime,impact,false,{},{}});
}

void Election::reportLimitedHistoricalPreferenceEvidence(std::string const& sourceTime) {
  // Preparation reports this once through the existing grouped registry.
  // Scenario generation never adds notices, and tiny unanimous pools remain
  // quiet even though their extrapolation weight is correctly reduced.
  for (auto const& booth : readBooths()) {
    if (!booth.node.preferenceFlowDeviation) continue;
    auto historical = historicalPreferenceTransfer(booth);
    if (!historical) continue;
    double reliability = LivePartialCount::historicalFlowReliability(historical->share());
    if (reliability == 1) continue;
    double impact = limitedHistoricalPreferenceImpact(booth,*historical,reliability);
    if (impact >= HistoricalPreferenceWarningVotes)
      recordLimitedHistoricalPreferenceIssue(booth,*historical,reliability,impact,sourceTime);
  }
}

LivePartialCount::Flows Election::pairPreferenceFlows(Booth const& booth, int first, int second) const {
  if (first == 0 && (second == 1 || second == natPartyIndex))
    return classicPreferenceFlows(booth,second);
  // Non-classic contests retain the existing seat-wide preference estimate.
  // The same cohort matching can still identify which primaries supplied its
  // counted pair, without imposing Labor/Coalition party flows on that contest.
  auto const& seat = seats.at(booth.parentSeatId);
  double rate = seat.tcpFocusPartyPrefFlow.value_or(50)*.01;
  if (seat.tcpFocusPartyIndex && *seat.tcpFocusPartyIndex != first) rate = 1-rate;
  LivePartialCount::Flows flows;
  for (int party : booth.node.runningParties)
    flows[party] = party == first ? 1 : party == second ? 0 : rate;
  return flows;
}

double Election::preferencePriorOffset(Booth const& booth, bool includeLocal) const {
  // Retain the normal historical and pooled preference assumptions when this
  // service has no suitable same-election cohort. Local cohort evidence then
  // displaces that prior in proportion to its non-finalist sample size.
  double offset = booth.evcDistrictAccount >= 0 ? 25*(booth.evcPreferenceOffset+booth.evcSiblingPreferenceShift)
    : preferenceRateOffset(booth,false).value_or(0);
  for (auto parent : getThisAndParents(booth)) {
    // Pending preferences retain the normal local prior. For new voters, the
    // same measured category flow enters once through the cohort weight below.
    if (!includeLocal && parent == &booth.node) continue;
    offset += parent->specificPreferenceFlowDeviation.value_or(0);
  }
  return offset/25;
}

int Election::coalitionFinalist(Booth const& booth) const {
  auto const& tcp = booth.tppCount(natPartyIndex);
  auto const& seat = seats.at(booth.parentSeatId);
  // A measured comparison belongs to the actual candidates counted. Where
  // that comparison is still missing, convert FP against the opponent in
  // the seat's starting TPP, even if the other partner leads on primaries.
  if (seat.splitCoalitionCandidates)
    return LiveCoalitionTcp::referenceOpponent(tcp,seat.nationalTppReference,natPartyIndex);
  if (isTppSet(tcp,natPartyIndex)) return tcp.contains(natPartyIndex) ? natPartyIndex : 1;
  if (isTppSet(seat.node.tcpVotesCurrent,natPartyIndex))
    return seat.node.tcpVotesCurrent.contains(natPartyIndex) ? natPartyIndex : 1;
  // Before any confirmed classic pair, retain the ordinary ballot-based
  // assumption. Separate Liberal/National ballots preserve the losing party's
  // configured leakage rather than treating both parties as the finalist.
  auto const& fp = booth.node.fpVotesCurrent;
  if (fp.contains(natPartyIndex) && (!fp.contains(1) || fp.at(natPartyIndex) > fp.at(1))) return natPartyIndex;
  return 1;
}

double Election::futurePreferenceOffset(Booth const& booth, int first, int second) const {
  return LivePartialCount::evidenceOffset(preferencePriorOffset(booth,false),booth.tppPreferenceEvidence(),first,second);
}

std::map<int,double> Election::projectDeclarationTpp(int boothIndex) {
  auto& booth = preparationBooths().at(boothIndex);
  auto const& fp = booth.node.fpVotesCurrent;
  auto const& tcp = booth.tppCount(natPartyIndex);
  int coalition = coalitionFinalist(booth);
  auto flows = classicPreferenceFlows(booth,coalition);
  double n = booth.node.totalFpVotesCurrent(), nt = LivePartialCount::total(tcp);
  bool countedPair = nt > 0;
  // In a non-classic contest this is a hypothetical Labor/Coalition account;
  // its observed non-classic TCP cannot supply counted TPP or TPP lower bounds.
  double pairTarget = countedPair ? LiveTurnoutMath::pairTarget(turnoutFpTarget(boothIndex),n,
    booth.hasTppRevision() ? n : nt) : turnoutFpTarget(boothIndex);
  double offset = futurePreferenceOffset(booth,0,coalition);
  double variation = 0;
  if (createRandomVariation) {
    auto tag = countedPair ? VariabilityTag::NonOrdinaryTpp : VariabilityTag::BoothProjectionTpp;
    variation = variabilityNormal(0,4.5+7*std::exp(-double(booth.node.totalVotesPrevious())*.0001),
      boothIndex,0,uint32_t(tag))/25;
  }
  // The future FP mixture already contains the postal arrival adjustment.
  // Applying an independent postal TPP shift here would count it a second time.
  double futureShare = LiveNewVotes::firstShare(booth.futureFpShares,flows,offset+variation);
  double estimatedKnown = LivePartialCount::expectedFirst(fp,flows,offset+variation);
  double known = countedPair ? tcp.at(0)+LivePartialCount::pendingFirst(fp,tcp,flows,
    preferencePriorOffset(booth),booth.tppPreferenceEvidence(),0,coalition,variation) : estimatedKnown;
  auto revised = countedPair ? revisedBoothTpp(booth,
    createRandomVariation ? variabilityNormal(0,1,boothIndex,0,uint32_t(VariabilityTag::RevisedTcpTransfers)) : 0) : std::nullopt;
  if (revised) known = revised->first;
  double newVotes = std::max(0.0,pairTarget-(countedPair && !revised ? std::max(n,nt) : n));
  double first = known+newVotes*futureShare;
  if (!createRandomVariation) {
    double measured = revised ? revised->votes-revised->uncertainVotes() : nt;
    booth.node.tppCompletion = countedPair ? double(std::clamp(measured/pairTarget,0.0,1.0)) : 0;
    booth.node.tppConfidence = countedPair ? booth.node.tppCompletion : booth.node.fpConfidence*.5;
    // Retain an FP-derived comparison for the existing non-classic bias audit.
    // Its denominator equals this projection's turnout/pair account.
    double estimate = estimatedKnown+std::max(0.0,pairTarget-n)*futureShare;
    booth.tppVotesEstimated = {{0,double(estimate)},{1,double(pairTarget-estimate)}};
  }
  return {{0,double(first)},{1,double(pairTarget-first)}};
}

void Election::preparePreferenceCohorts(Results2::Election const& previousElection,
  Results2::Election const& currentElection, LiveInputRecovery::PreferenceHistories const& history) {
  // Identity matching and chronological disk access have already happened at
  // input preparation. Map the two selected measured accounts to model parties
  // once; scenario generation only uses the resulting compact flow evidence.
  for (auto& booth : preparationBooths()) {
    if (booth.node.tcpVotesCurrent.size() != 2 || booth.node.totalTcpVotesCurrent() <= 0) continue;
    auto const& seat = seats.at(booth.parentSeatId);
    std::string role = booth.voteType != Results2::VoteType::Ordinary ? "declaration" :
      booth.boothType == Results2::Booth::Type::Ppvc ? "ppvc" : "ordinary";
    auto found = history.find(seat.name+"/"+role+"/"+booth.name);
    if (found == history.end()) continue;
    preparePreferenceCohort(booth,previousElection,currentElection,found->second);
  }
}

void Election::prepareUnreportedPreferenceCohorts(Results2::Election const& previousElection,
  Results2::Election const& currentElection, LiveInputRecovery::PreferenceHistories const& history) {
  // Normally FP-only booths use historical and pooled flows. After recovery
  // removes incompatible TCP, an earlier compatible classic pair can inform
  // the FP estimate without supplying counted TPP or fresh progress. Other
  // pairings wait for their seat-level preparation later in the normal flow.
  for (auto& booth : preparationBooths()) {
    if (booth.node.totalTcpVotesCurrent() > 0) continue;
    auto const& seat = seats.at(booth.parentSeatId);
    std::string role = booth.voteType != Results2::VoteType::Ordinary ? "declaration" :
      booth.boothType == Results2::Booth::Type::Ppvc ? "ppvc" : "ordinary";
    auto found = history.find(seat.name+"/"+role+"/"+booth.name);
    if (found == history.end() || !found->second.previousAligned) continue;
    preparePreferenceCohort(booth,previousElection,currentElection,found->second);
    if (booth.preferenceEvidence && (booth.preferenceEvidence->first != 0 ||
        (booth.preferenceEvidence->second != 1 && booth.preferenceEvidence->second != natPartyIndex)))
      booth.preferenceEvidence.reset();
  }
}

void Election::preparePreferenceCohort(Booth& booth, Results2::Election const& previousElection,
  Results2::Election const& currentElection, LiveInputRecovery::PreferenceHistory const& history) {
  auto const& selected = history.matchingCurrentTcp ? history.matchingCurrentTcp : history.previousAligned;
  if (!selected) return;
  auto mapCounts = [&](auto const& raw) {
    LivePartialCount::Counts mapped;
    for (auto const& [candidate,votes] : raw)
      mapped[mapPartyId(candidate,false,previousElection,currentElection)] += votes;
    return mapped;
  };
  auto fp = mapCounts(selected->fp), tcp = mapCounts(selected->tcp);
  if (tcp.size() != 2) return;
  int first = tcp.begin()->first, second = std::next(tcp.begin())->first;
  if (isMajorParty(first,natPartyIndex) && !isTppSet(tcp,natPartyIndex)) std::swap(first,second);
  auto flows = pairPreferenceFlows(booth,first,second);
  if (std::any_of(fp.begin(),fp.end(),[&](auto const& row) { return !flows.contains(row.first); })) return;
  booth.preferenceEvidence = LivePartialCount::measure(fp,tcp,flows,first,second,history.matchingCurrentTcp.has_value());
  if ((booth.notionalPreferenceOffset || booth.evcDistrictAccount >= 0) && booth.preferenceEvidence && first == 0
    && (second == 1 || second == natPartyIndex)) {
    // Historical notional TPP and named Victorian EVCs use party-specific
    // preference rates. Measure an aligned batch on that same scale or a precise
    // cohort could pull the estimate back towards the pooled approximation.
    // Other pairings and existing historical-TCP paths keep their usual rule.
    auto exact = LiveHistoricalPreferences::fitOffset(fp,tcp,flows,first,second);
    if (exact) booth.preferenceEvidence->offset = *exact;
  }
  if (booth.preferenceEvidence) {
    booth.preferenceEvidence->reliability = booth.preferenceReliability(fp,tcp);
    booth.preferenceEvidence->fpSourceTime = selected->fpTime;
    booth.preferenceEvidence->tcpSourceTime = selected->tcpTime;
  }
  if (auto revised = revisedBoothTcp(booth,first,second)) {
    // Non-classic TCP extrapolation reads these comparison shares as well as
    // projected votes. It must see the same revised account; published count
    // fields and the matched preference evidence above remain unchanged.
    for (int party : {first,second}) {
      double votes = party == first ? revised->first : revised->votes-revised->first;
      booth.node.tcpShares[party] = double(25*std::log((votes+.25)/(revised->votes-votes+.25)));
      auto const& previous = booth.node.tcpVotesPrevious;
      if (previous.contains(party) && booth.node.totalTcpVotesPrevious() > 0) {
        double before = previous.at(party), total = booth.node.totalTcpVotesPrevious();
        booth.node.tcpSwings[party] = booth.node.tcpShares[party]-double(25*std::log((before+.25)/(total-before+.25)));
      }
    }
  }
}

std::map<int,double> Election::projectCountedTpp(int boothIndex, double contextShare) {
  auto& booth = preparationBooths().at(boothIndex);
  auto const& fp = booth.node.fpVotesCurrent;
  auto const& tcp = booth.tppCount(natPartyIndex);
  int coalition = tcp.contains(natPartyIndex) ? natPartyIndex : 1;
  double countedFpVotes = booth.node.totalFpVotesCurrent();
  double countedTcpVotes = LivePartialCount::total(tcp);
  double expectedPairVotes = LiveTurnoutMath::pairTarget(turnoutFpTarget(boothIndex),countedFpVotes,
    booth.hasTppRevision() ? countedFpVotes : countedTcpVotes);
  double pendingPreferences = std::max(0.0,countedFpVotes-countedTcpVotes);
  double newFpVotes = std::max(0.0,expectedPairVotes-std::max(countedFpVotes,countedTcpVotes));
  double countedFirst = tcp.at(0);
  double deviation = createRandomVariation ? variabilityNormal(0,
    4.5+7*std::exp(-double(booth.node.totalVotesPrevious())*.0001),
    boothIndex,0,uint32_t(VariabilityTag::NonOrdinaryTpp))/25 : 0;
  // Missing preferences use the known FP cohort. New ordinary voters use the
  // surrounding composition; the retained OPV path uses its continuing-vote
  // share. Postal arrival bias affects new voters, not already reported FP.
  auto flows = classicPreferenceFlows(booth,coalition);
  double pendingFirst = optionalPreferential ? pendingPreferences*countedFirst/countedTcpVotes :
    LivePartialCount::pendingFirst(fp,tcp,flows,preferencePriorOffset(booth),
      booth.tppPreferenceEvidence(),0,coalition,deviation);
  // Complete ordinary booths normally have no new FP voters. The retained OPV
  // path uses its continuing-vote share; compulsory declaration services use
  // projectDeclarationTpp and the shared future-primary mixture instead.
  double futureShare = optionalPreferential ? countedFirst/countedTcpVotes : contextShare;
  double arrivalBias = optionalPreferential && booth.voteType == Results2::VoteType::Postal ? 2.0/25 : 0;
  futureShare = LivePartialCount::inverseLogOdds(LivePartialCount::logOdds(futureShare)+deviation+arrivalBias);
  double first = countedFirst+pendingFirst+newFpVotes*futureShare;
  if (auto revised = revisedBoothTpp(booth,
      createRandomVariation ? variabilityNormal(0,1,boothIndex,0,uint32_t(VariabilityTag::RevisedTcpTransfers)) : 0)) {
    first = revised->first+std::max(0.0,expectedPairVotes-revised->votes)*futureShare;
    countedTcpVotes = revised->votes-revised->uncertainVotes();
  }
  booth.node.tppCompletion = double(std::clamp(countedTcpVotes/expectedPairVotes,0.0,1.0));
  booth.node.tppConfidence = booth.node.tppCompletion;
  return {{0,double(first)},{1,double(expectedPairVotes-first)}};
}

double Election::estimateBoothTpp(Booth const& booth) const {
  // Use one set of party priors for observed-offset measurement, inferred TPP,
  // pending preferences and future declaration votes. Measured TCP is never
  // replaced by this estimate. The established OPV limitations are unchanged.
  int coalition = coalitionFinalist(booth);
  auto flows = classicPreferenceFlows(booth, coalition);
  double offset = booth.node.totalTcpVotesCurrent() == 0 && booth.preferenceEvidence ?
    futurePreferenceOffset(booth,0,coalition) : preferencePriorOffset(booth);
  double first = 0;
  for (auto const& [party, share] : booth.node.fpShares) {
    double flow = flows.at(party);
    if (flow > 0 && flow < 1)
      flow = LivePartialCount::inverseLogOdds(LivePartialCount::logOdds(flow)+offset);
    first += detransformVoteShare(share)*flow;
  }
  return first;
}

void Election::calculatePreviousTpp(Booth& booth) const {
  auto const& n = booth.node;
  auto const& previous = historicalTppCounts(booth);
  double previousTotal = LivePartialCount::total(previous);
  if (previousTotal > 0 && isTppSet(previous, natPartyIndex)) {
    // Use the same real old account for swing/reference comparisons and for
    // preference calibration. Keeping an estimated historical share here after
    // calibrating against actual TPP would make reference centering compensate
    // for that old preference error a second time.
    booth.node.tppSharePrevious = transformVoteShare(std::clamp(
      100.0*previous.at(0)/previousTotal, 1.0, 99.0));
  } else if (n.totalVotesPrevious() > 0) {
    int coalition = n.fpVotesPrevious.contains(natPartyIndex) &&
      LivePartialCount::value(n.fpVotesPrevious, natPartyIndex) > LivePartialCount::value(n.fpVotesPrevious, 1)
      ? natPartyIndex : 1;
    double first = LivePartialCount::expectedFirst(n.fpVotesPrevious,
      classicPreferenceFlows(booth, coalition, true), 0);
    booth.node.tppSharePrevious = transformVoteShare(double(std::clamp(
      100*first/n.totalVotesPrevious(), 1.0, 99.0)));
  }
}

void Election::calculateTppEstimates(bool withTpp) {
  for (auto& booth : preparationBooths()) {
    // Pass one handles only observed TPP booths and records preference-flow
    // evidence. After that evidence is aggregated, pass two handles only booths
    // without observed TPP and estimates their TPP from FP votes.
    if (booth.node.tppShare.has_value() != withTpp) continue;

    double partyOneShare = estimateBoothTpp(booth);
    calculatePreviousTpp(booth);

    if (partyOneShare > 0.0 && partyOneShare < 100.0) {
      calculatePreferenceFlowEvidence(booth);
      if (!withTpp) {
        booth.node.tppShare = transformVoteShare(partyOneShare);
        // An FP-derived TPP estimate is less informative than a direct count,
        // while still respecting how much of an incremental category exists.
        booth.node.tppConfidence = booth.node.fpConfidence * 0.5;
      }
    }
    // A TPP comparison needs current and previous shares, independently of
    // whether this booth can also train the preference-flow estimate. Normally
    // both are directly counted; a historical FP estimate can supply the older
    // share when its TCP is absent. Incomplete or differing FP/TCP accounts can
    // prevent preference-rate estimation without invalidating the TPP swing.
    booth.calculateTppSwing(natPartyIndex);
    if (auto revised = revisedBoothTpp(booth)) {
      // Keep published TCP in the raw count fields. Its comparison share now
      // describes the revised received FP account, with only changed transfers
      // estimated. Recompute the swing after the usual counted-share shortcut.
      booth.node.tppShare = double(25*std::log((revised->first+.25)/(revised->votes-revised->first+.25)));
      if (booth.node.tppSharePrevious)
        booth.node.tppSwing = *booth.node.tppShare-*booth.node.tppSharePrevious;
    }
    if (withTpp && booth.node.tppSwing && booth.voteType == Results2::VoteType::Ordinary &&
        !booth.retainedClassic) {
      // Ordinary TCP is a completed booth count. If its earlier TPP comparison
      // was supplied above from historical FP, it now has the same count
      // coverage as a booth whose historical TCP was available at creation.
      // Retained counts keep their measured fraction, since later FP batches
      // and rechecks may have changed the set of ballots they cover.
      booth.node.tppConfidence = 1.0;
    }
  }
}

void Election::calculatePreferenceFlowDeviations() {
  determineElectionPreferenceFlowDeviations();
  determineLargeRegionPreferenceFlowDeviations();
  determineSeatPreferenceFlowDeviations();
  determineBoothPreferenceFlowDeviations();
}

void Election::determineElectionPreferenceFlowDeviations() {
  node.specificPreferenceFlowDeviation = node.preferenceFlowDeviation.value_or(0.0) * obsWeight(node.preferenceFlowConfidence, PreferenceFlowObsWeightStrength);
}

void Election::determineLargeRegionPreferenceFlowDeviations() {
  for (auto& largeRegion : largeRegions) {
    double preferenceFlowObsWeight = obsWeight(largeRegion.node.preferenceFlowConfidence, PreferenceFlowObsWeightStrength);
    double parentPreferenceFlowDeviation = node.specificPreferenceFlowDeviation.value_or(0.0);
    double withoutElectionSpecific = largeRegion.node.preferenceFlowDeviation ? largeRegion.node.preferenceFlowDeviation.value() - parentPreferenceFlowDeviation : 0.0;
    largeRegion.node.specificPreferenceFlowDeviation = withoutElectionSpecific * preferenceFlowObsWeight;
  }
}

void Election::determineSeatPreferenceFlowDeviations() {
  for (auto& largeRegion : largeRegions) {
    for (int seatIndex : largeRegion.seats) {
      auto& seat = seats.at(seatIndex);
      double preferenceFlowObsWeight = obsWeight(seat.node.preferenceFlowConfidence, PreferenceFlowObsWeightStrength);
      double parentPreferenceFlowDeviation = largeRegion.node.specificPreferenceFlowDeviation.value_or(0.0);
      parentPreferenceFlowDeviation += node.specificPreferenceFlowDeviation.value_or(0.0);
      double withoutElectionSpecific = seat.node.preferenceFlowDeviation ? seat.node.preferenceFlowDeviation.value() - parentPreferenceFlowDeviation : 0.0;
      seat.node.specificPreferenceFlowDeviation = withoutElectionSpecific * preferenceFlowObsWeight;
    }
  }
}

void Election::determineBoothPreferenceFlowDeviations() {
  for (auto& seat : seats) {
    for (int boothIndex : seat.booths) {
      auto& booth = preparationBooths().at(boothIndex);
      double preferenceFlowObsWeight = obsWeight(booth.node.preferenceFlowConfidence, PreferenceFlowObsWeightStrength);
      double parentPreferenceFlowDeviation = seat.node.specificPreferenceFlowDeviation.value_or(0.0);
      auto const& largeRegion = largeRegions.at(seat.parentRegionIndex);
      parentPreferenceFlowDeviation += largeRegion.node.specificPreferenceFlowDeviation.value_or(0.0);
      parentPreferenceFlowDeviation += node.specificPreferenceFlowDeviation.value_or(0.0);
      double withoutElectionSpecific = booth.node.preferenceFlowDeviation ? booth.node.preferenceFlowDeviation.value() - parentPreferenceFlowDeviation : 0.0;
      booth.node.specificPreferenceFlowDeviation = withoutElectionSpecific * preferenceFlowObsWeight;
    }
  }
}

void Election::includeBaselineResults(
  Results2::Election const& previousElection, Results2::Election const& currentElection) {
  if (!sim.getLiveBaselineReport()) {
    return;
  }
  includeSeatBaselineResults(previousElection, currentElection);
  includeLargeRegionBaselineResults();
  includeElectionBaselineResults();
}

void Election::includeSeatBaselineResults(
  Results2::Election const& previousElection, Results2::Election const& currentElection) {
  auto const& baseline = sim.getLiveBaselineReport().value();
  for (int i = 0; i < int(baseline.seatName.size()); ++i) {
    auto const& name = baseline.seatName.at(i);
    auto seatIt = std::find_if(seats.begin(), seats.end(), [name](Seat const& s) { return s.name == name; });
    if (seatIt == seats.end()) {
      if (inactiveContests.contains(name)) continue;
      logger << "Warning: Seat " << name << " from baseline report not found in current election results\n";
      continue;
    }
    auto& seat = *seatIt;
    for (auto const& [partyId, probabilityBands] : baseline.seatFpProbabilityBand.at(i)) {
      double median = probabilityBands.at((probabilityBands.size() - 1) / 2);
      if (partyId == run.indPartyIndex) seat.independentPoolingBaselineShare = median*.01;
      // Some categories like emerging-ind will likely have a median of 0,
      // but we want to include them, so assign them a small baseline share
      // This won't affect significant parties or independents as their median will
      // be above 1% even in their worst seats.
      seat.node.fpSharesBaseline[partyId] = transformVoteShare(std::clamp(median, 1.0, 99.0));
    }

    if (seat.node.fpSharesBaseline.contains(EmergingIndIndex) && !seat.node.fpSharesBaseline.contains(run.indPartyIndex)) {
      // convert emerging-ind to independent for easier internal processing
      seat.node.fpSharesBaseline[run.indPartyIndex] = seat.node.fpSharesBaseline.at(EmergingIndIndex);
      seat.node.fpSharesBaseline.erase(EmergingIndIndex);
    }

    // Independents can't be matched by party ID, so match the baseline independent
    // candidate name against the current seat's independent candidates.
    std::string baselineIndependentName;
    if (baseline.seatCandidateNames.size() > size_t(i) && baseline.seatCandidateNames.at(i).contains(run.indPartyIndex)) {
      baselineIndependentName = baseline.seatCandidateNames.at(i).at(run.indPartyIndex);
    }

    int bestIndependentScore = 0;
    int bestIndependentId = InvalidPartyIndex;
    auto currentSeatIt = std::find_if(currentElection.seats.begin(), currentElection.seats.end(),
      [&seat](auto const& seatPair) { return seatPair.second.name == seat.name; });
    if (currentSeatIt != currentElection.seats.end()) {
      for (auto const& [candidateId, voteTypes] : currentSeatIt->second.fpVotes) {
        auto candidateIt = currentElection.candidates.find(candidateId);
        if (candidateIt == currentElection.candidates.end()) continue;
        if (candidateIt->second.party != Results2::Candidate::Independent) continue;
        int candidateInternalId = candidateId + IndependentPartyIdOffset;
        if (bestIndependentId == InvalidPartyIndex) {
          bestIndependentId = candidateInternalId;
        }
        if (baselineIndependentName.empty()) {
          continue;
        }
        int score = candidateNameMatchScore(candidateIt->second.name, baselineIndependentName);
        if (score > bestIndependentScore) {
          bestIndependentScore = score;
          bestIndependentId = candidateInternalId;
        }
      }
    }

    seat.independentPartyIndex = bestIndependentId;

    // The regular independent slot carries the pre-election candidate's
    // forecast. Keep it with an exact name match even when another person
    // leads the count. Without a matched name, the slot follows the largest
    // received independent count and has no candidate-specific prior.
    bool const hasMatchedIndependent = bestIndependentScore >= 1000;
    bestIndependentId = seat.independentPartyIndex;
    if (!hasMatchedIndependent) {
      double bestIndependentVotes = 0.0;
      for (auto const& [candidate, votes] : seat.node.fpVotesCurrent) {
        if (candidate < IndependentPartyIdOffset || votes <= bestIndependentVotes) continue;
        bestIndependentVotes = votes;
        bestIndependentId = candidate;
      }
    }
    seat.liveIndependentPartyIndex = bestIndependentId;
    // Candidate-specific historical transfers use the same identity as FP.
    seat.namedIndependentMatches = bestIndependentId == InvalidPartyIndex || hasMatchedIndependent;
    // A returning candidate can become the leading independent although the
    // opening forecast only had a generic emerging slot (or named someone
    // else). In that case their own previous booth results are a starting
    // share; the generic slot supplies no expected swing for this person.
    seat.liveIndependentUsesOwnHistory = returningIndependentBallotIds->contains(bestIndependentId)
      && (!hasMatchedIndependent || seat.independentPoolingBaselineShare <= 0.);
    // The live ballot can replace the named forecast candidate even when
    // their party is unchanged. Check the feed's candidate roster before
    // applying historical flows for an individual. Pre-count inputs with
    // no roster evidence continue to use the forecast's candidate list.
    int const district = project.seats().indexByName(name);
    if (run.preferenceModel && district >= 0 && currentSeatIt != currentElection.seats.end()) {
      auto const* incumbent = run.preferenceModel->incumbentForPairHistory(district);
      auto const roster = currentElection.liveCandidateRosters.find(currentSeatIt->first);
      // The incoming party index for an unmodelled affiliation can change
      // between feeds. Match the person AND affiliation on this ballot before
      // using their history. A zero count supplies no measured donor votes.
      if (auto donor = run.preferenceModel->groupedDonor(district)) {
        std::vector<int> matches;
        auto checkCandidate = [&](int id) {
          auto found = currentElection.candidates.find(id);
          if (found == currentElection.candidates.end() ||
              candidateNameMatchScore(found->second.name,donor->candidate) < 1000) return;
          auto affiliation = currentElection.parties.find(found->second.party);
          if (affiliation == currentElection.parties.end() || affiliation->second.name != donor->affiliation) return;
          int const mapped = mapPartyId(id,false,previousElection,currentElection);
          if (mapped >= project.parties().count() && mapped < IndependentPartyIdOffset) matches.push_back(mapped);
        };
        if (roster != currentElection.liveCandidateRosters.end() && !roster->second.empty()) {
          for (int id : roster->second) checkCandidate(id);
        } else {
          for (auto const& [id, counts] : currentSeatIt->second.fpVotes) checkCandidate(id);
        }
        if (matches.size() == 1) seat.groupedPreferenceDonor = matches.front();
        else run.recordWarning(SimulationRun::WarningCategory::MissingRankedPreferenceSettings,district,
          "Cannot identify grouped preference source " + donor->candidate + " (" + donor->affiliation +
          ") in " + seat.name + ". Using ordinary Others preferences.");
      }
      if (incumbent) {
        auto const matchesIncumbent = [&](int id) {
          auto const candidate = currentElection.candidates.find(id);
          if (candidate == currentElection.candidates.end() ||
              candidateNameMatchScore(candidate->second.name, incumbent->name) < 1000) return false;
          int const party = mapPartyId(id, false, previousElection, currentElection);
          if (incumbent->party != run.indPartyIndex) return party == incumbent->party;
          return party >= IndependentPartyIdOffset &&
            (seat.liveIndependentPartyIndex == InvalidPartyIndex || party == seat.liveIndependentPartyIndex);
        };
        if (roster != currentElection.liveCandidateRosters.end() && !roster->second.empty()) {
          seat.namedIncumbentMatches = std::ranges::any_of(roster->second, matchesIncumbent);
        }
        else if (!currentSeatIt->second.fpVotes.empty()) {
          seat.namedIncumbentMatches = std::ranges::any_of(currentSeatIt->second.fpVotes,
            [&](auto const& row) { return matchesIncumbent(row.first); });
        }
      }
    }
    seat.secondaryIndependent.reset();
    // Retain the leading additional independent once they have reported, so
    // their preferences can be modelled using their own group of ballots.
    double secondaryVotes = 0;
    for (auto const& [party, votes] : seat.node.fpVotesCurrent) {
      if (party < IndependentPartyIdOffset || party == bestIndependentId || votes <= secondaryVotes) continue;
      seat.secondaryIndependent = party;
      secondaryVotes = votes;
    }

    for (auto const& [partyId, swing] : seat.node.fpSharesBaseline) {
      if (partyId == run.indPartyIndex && seat.liveIndependentUsesOwnHistory) continue;
      if (seat.node.totalVotesPrevious() > 0) {
        double thisVotesPrevious = 0.0;
        if (partyId == run.indPartyIndex && seat.independentPartyIndex != InvalidPartyIndex) {
          // The expected swing for a named independent needs the same person's
          // district FP at the last election, just as the booth projection does.
          thisVotesPrevious = LiveIndependentMapping::previousFpVotes(seat.node.fpVotesPrevious,
            seat.independentPartyIndex, IndependentPartyIdOffset, *returningIndependentBallotIds).value_or(0);
        }
        else if (seat.node.fpVotesPrevious.contains(partyId)) {
          thisVotesPrevious = seat.node.fpVotesPrevious.at(partyId);
        }
        if (thisVotesPrevious > 0.0) {
          seat.node.fpSwingsBaseline[partyId] = seat.node.fpSharesBaseline[partyId] - 
            transformVoteShare(double(thisVotesPrevious) / double(seat.node.totalVotesPrevious()) * 100.0);
          // this ignores redistributions, might have to tweak it to handle some cases better
        }
      }
    }
    
    double tppMedian = baseline.seatTppProbabilityBand.at(i).at((baseline.seatTppProbabilityBand.at(i).size() - 1) / 2);
    if (tppMedian > 0 && tppMedian < 100) {
      seat.node.tppShareBaseline = transformVoteShare(tppMedian);
    }
    int projectSeatIndex = project.seats().indexByName(name);
    ::Seat const& projectSeat = project.seats().viewByIndex(projectSeatIndex);
    double tppExistingShare = transformVoteShare(projectSeat.tppMargin + 50.0);
    if (seat.node.tppShareBaseline) {
      seat.node.tppSwingBaseline = seat.node.tppShareBaseline.value() - tppExistingShare;
    }
  }
}

void Election::includeLargeRegionBaselineResults() {
  auto const& baseline = sim.getLiveBaselineReport().value();
  for (int i = 0; i < int(baseline.regionName.size()); ++i) {
    auto const& name = baseline.regionName.at(i);
    auto regionIt = std::find_if(largeRegions.begin(), largeRegions.end(), [name](LargeRegion const& r) { return r.name == name; });
    if (regionIt == largeRegions.end()) {
      logger << "Warning: Region " << name << " from baseline report not found in current election results\n";
      continue;
    }
    auto& region = *regionIt;
    for (auto const& [partyId, probabilityBands] : baseline.regionFpProbabilityBand.at(i)) {
      double median = probabilityBands.at((probabilityBands.size() - 1) / 2);
      if (median > 0 && median < 100) {
        region.node.fpSharesBaseline[partyId] = transformVoteShare(median);
      }
    }
    double tppMedian = baseline.regionTppProbabilityBand.at(i).at((baseline.regionTppProbabilityBand.at(i).size() - 1) / 2);
    if (tppMedian > 0 && tppMedian < 100) {
      region.node.tppShareBaseline = transformVoteShare(tppMedian);
    }
  }
}

void Election::includeElectionBaselineResults() {
  auto const& baseline = sim.getLiveBaselineReport().value();
  for (auto const& [partyId, probabilityBands] : baseline.electionFpProbabilityBand) {
    double median = probabilityBands.at((probabilityBands.size() - 1) / 2);
    if (median > 0 && median < 100) {
      node.fpSharesBaseline[partyId] = transformVoteShare(median);
    }
  }
  double tppMedian = baseline.electionTppProbabilityBand.at((baseline.electionTppProbabilityBand.size() - 1) / 2);
  if (tppMedian > 0 && tppMedian < 100) {
    node.tppShareBaseline = transformVoteShare(tppMedian);
  }
}

void Election::extrapolateBaselineSwings() {
  for (auto& seat : seats) {
    for (int boothIndex : seat.booths) {
      auto& booth = preparationBooths().at(boothIndex);
      for (auto const& [partyId, swing] : seat.node.fpSwingsBaseline) {
        booth.node.fpSwingsBaseline[partyId] = swing;
      }
      for (auto const& [partyId, share] : seat.node.fpSharesBaseline) {
        // If there isn't a swing baseline, use the share baseline instead
        // The separate federal booth reference, where configured, subsequently
        // accounts for One Nation's variation within this district.
        if (!booth.node.fpSwingsBaseline.contains(partyId)) {
          booth.node.fpSharesBaseline[partyId] = share;
        }
      }
      if (seat.liveIndependentUsesOwnHistory) {
        // Unreported booths start from this person's historical share. Learn
        // the local movement against that same share wherever it was measured.
        // At a new booth the counted votes still stand, but a generic IND
        // placeholder cannot tell us how this person's vote has changed.
        auto const prior = LiveIndependentMapping::previousFpPercent(booth.node.fpVotesPrevious,
          booth.node.totalVotesPrevious(),seat.liveIndependentPartyIndex,IndependentPartyIdOffset,
          *returningIndependentBallotIds);
        booth.node.fpSharesBaseline.erase(run.indPartyIndex);
        if (prior) booth.node.fpSharesBaseline[run.indPartyIndex] = transformVoteShare(*prior);
      }
      if (seat.node.tppSwingBaseline) {
        booth.node.tppSwingBaseline = seat.node.tppSwingBaseline.value();
      }
      if (booth.transferredCoalition) {
        // Start with the booth's historical combined Coalition strength.
        // Split it according to the receiving district, retaining a local
        // lean only where the former ballot measured a choice. Incoming votes
        // are compared with this same starting point.
        auto const& prior = seat.node.fpSharesBaseline;
        auto const destinationShare = [&](int party) {
          return prior.contains(party) ? detransformVoteShare(prior.at(party)) : 0.;
        };
        double const liberal = destinationShare(1), national = destinationShare(natPartyIndex);
        if (!(liberal > 0. && national > 0.)) {
          booth.transferredCoalition.reset();
          continue;
        }
        auto const& old = booth.node.fpVotesPrevious;
        double const combinedPercent = 100. * (getAt(old,1,0) + getAt(old,natPartyIndex,0)) /
          LivePartialCount::total(old);
        double const nationalFraction = booth.transferredCoalition->nationalFraction(liberal, national);
        for (int party : {1,natPartyIndex}) {
          double const percent = combinedPercent * (party == natPartyIndex ? nationalFraction : 1. - nationalFraction);
          booth.node.fpSwingsBaseline.erase(party);
          booth.node.fpSharesBaseline[party] = transformVoteShare(std::clamp(percent,.01,99.99));
        }
      }
    }
  }
}

void Election::calculateDeviationsFromBaseline() {
  for (auto& seat : seats) {
    for (int boothIndex : seat.booths) {
      auto& booth = preparationBooths().at(boothIndex);
      for (auto const& [partyId, baselineSwing] : booth.node.fpSwingsBaseline) {
        if (booth.node.fpSwings.contains(partyId)) {
          booth.node.fpDeviations[partyId] = booth.node.fpSwings.at(partyId) - baselineSwing;
        }
        else if (partyId == run.indPartyIndex && booth.node.fpSwings.contains(seat.liveIndependentPartyIndex)) {
          if (seat.liveIndependentPartyIndex == seat.independentPartyIndex && seat.liveIndependentPartyIndex != InvalidPartyIndex) {
            booth.node.fpDeviations[partyId] = booth.node.fpSwings.at(seat.liveIndependentPartyIndex) - baselineSwing;
          }
        }
      }
      for (auto const& [partyId, baselineShare] : booth.node.fpSharesBaseline) {
        // fp swings are preferred, so only use share baseline if there is no swing baseline
        if (booth.node.fpSwingsBaseline.contains(partyId)) continue;
        if (booth.node.fpShares.contains(partyId)) {
          booth.node.fpDeviations[partyId] = booth.node.fpShares.at(partyId) - baselineShare;
        }
        else if (partyId == run.indPartyIndex && booth.node.fpShares.contains(seat.liveIndependentPartyIndex)) {
          if (seat.liveIndependentPartyIndex != InvalidPartyIndex) {
            booth.node.fpDeviations[partyId] = booth.node.fpShares.at(seat.liveIndependentPartyIndex) - baselineShare;
          }
        }
      }
      
      if (seat.node.tppSwingBaseline) {
        if (booth.node.tppSwing) {
          booth.node.tppDeviation = booth.node.tppSwing.value() - seat.node.tppSwingBaseline.value();
        }
      }
      if (LiveCategoryReversion::group(booth.boothType,booth.voteType) == LiveCategoryReversion::Group::ElectionDay &&
          !booth.receivesFpBatches())
        booth.node.ordinaryTpp = {booth.node.tppDeviation,booth.node.tppConfidence};
    }
  }
}

void Election::measureFpBoothTypeBiases() {
  // TODO: Calibrate the observation blend and uncertainty formulas used here
  // and in measureTppBoothTypeBiases; they are currently pragmatic heuristics.
  { // biases for polling places (including PPVC)
    // map is party, then booth type
    std::map<int, std::map<Results2::Booth::Type, double>> fpBiasWeightedSums;
    std::map<int, std::map<Results2::Booth::Type, double>> fpWeightSums;
    std::map<int, std::map<Results2::Booth::Type, double>> fpSourceCount;
    // Register eligible services even when no district has reported both
    // kinds of vote. They start at the prior with zero comparable ballots.
    for (auto const& booth : readBooths()) {
      if (booth.voteType != Results2::VoteType::Ordinary || booth.boothType != Results2::Booth::Type::Ppvc) continue;
      for (int party : {0,1,natPartyIndex}) {
        if (party < 0) continue;
        fpBiasWeightedSums[party][booth.boothType] = 0.;
        fpWeightSums[party][booth.boothType] = 0.;
      }
    }
    for (auto& seat : seats) {
      std::map<int, std::map<Results2::Booth::Type, double>> seatFpDeviationWeightedSums;
      std::map<int, std::map<Results2::Booth::Type, double>> seatFpWeightSums;
      for (auto const& [partyId, _] : seat.node.fpVotesCurrent) {
        for (int boothIndex : seat.booths) {
          auto const& booth = readBooths().at(boothIndex);
          // Handle "other" booths (postals/absent/etc.) separately and ignore "invalid" booths (we don't know what they are)
          if (booth.voteType != Results2::VoteType::Ordinary ||
            booth.boothType == Results2::Booth::Type::Other || booth.boothType == Results2::Booth::Type::Invalid) {
            continue;
          }
          if (!booth.node.totalFpVotesCurrent() || !booth.node.fpDeviations.contains(partyId)) {
            // Keep known booth types represented for consistent downstream
            // handling, even when this party has no usable evidence yet.
            seatFpDeviationWeightedSums[partyId][booth.boothType] += 0.0;
            seatFpWeightSums[partyId][booth.boothType] += 0.0;
            continue;
          }

          double const weight = booth.node.totalFpVotesCurrent()
            * booth.node.relevanceModifier;
          seatFpDeviationWeightedSums[partyId][booth.boothType] +=
            booth.node.fpDeviations.at(partyId) * weight;
          seatFpWeightSums[partyId][booth.boothType] += weight;
        }
      }
      for (auto const& [partyId, deviationWeightedSums] : seatFpDeviationWeightedSums) {
        if (!deviationWeightedSums.contains(Results2::Booth::Type::Normal)) continue;
        double const normalWeight = seatFpWeightSums[partyId].at(
          Results2::Booth::Type::Normal);
        // A category bias is a within-seat comparison. Do not treat a missing
        // ordinary-booth reference as an observed deviation of zero.
        if (normalWeight <= 0.0) continue;
        double const normalDeviation = deviationWeightedSums.at(
          Results2::Booth::Type::Normal) / normalWeight;
        for (auto const& [boothType, deviationWeightedSum] : deviationWeightedSums) {
          if (boothType == Results2::Booth::Type::Normal) continue;
          if (seatFpWeightSums[partyId].at(boothType) == 0.0) {
            // avoid division by zero
            fpBiasWeightedSums[partyId][boothType] += 0.0;
            fpWeightSums[partyId][boothType] += 0.0;
            continue;
          }
          double deviation = deviationWeightedSum / seatFpWeightSums[partyId].at(boothType);
          double boothTypeBias = deviation - normalDeviation;
          double weight = seatFpWeightSums[partyId].at(boothType);
          fpBiasWeightedSums[partyId][boothType] += boothTypeBias * weight;
          fpWeightSums[partyId][boothType] += weight;
          ++fpSourceCount[partyId][boothType];
        }
      }
    }

    for (auto const& [partyId, biasWeightedSums] : fpBiasWeightedSums) {
      for (auto const& [boothType, bias] : biasWeightedSums) {
        double votes = fpWeightSums[partyId].at(boothType);
        double overallFpBias = votes ? bias / votes : 0.0;
        double const prior = categoryReversionEvidence.prior(LiveCategoryReversion::group(boothType,Results2::VoteType::Ordinary))
          * LiveCategoryReversion::majorDirection(partyId,natPartyIndex);
        boothTypeFpBiases[partyId][boothType] = LiveCategoryReversion::estimate(prior,overallFpBias,votes);
        double stdDev = 7.0 * std::exp(-std::pow(votes + 1000.0, 0.25) * 0.06);
        boothTypeFpBiasStdDev[partyId][boothType] = stdDev;
        boothTypeFpBiasesRaw[partyId][boothType] = overallFpBias;
        boothTypeFpSourceCount[partyId][boothType] = fpSourceCount[partyId][boothType];
        boothTypeFpVoteCount[partyId][boothType] = fpWeightSums[partyId][boothType];
      }
    }
  }

  { // biases for declaration votes
    std::map<int, std::map<Results2::VoteType, double>> fpBiasWeightedSums;
    std::map<int, std::map<Results2::VoteType, double>> fpWeightSums;
    std::map<int, std::map<Results2::VoteType, double>> fpSourceCount;
    // Register eligible services even when no district has reported both
    // kinds of vote. They start at the prior with zero comparable ballots.
    for (auto const& booth : readBooths()) {
      if (LiveCategoryReversion::group(booth.boothType,booth.voteType) == LiveCategoryReversion::Group::Other ||
          booth.voteType == Results2::VoteType::Ordinary) continue;
      for (int party : {0,1,natPartyIndex}) {
        if (party < 0) continue;
        fpBiasWeightedSums[party][booth.voteType] = 0.;
        fpWeightSums[party][booth.voteType] = 0.;
      }
    }
    for (auto& seat : seats) {
      std::map<int, std::map<Results2::VoteType, double>> seatFpDeviationWeightedSums;
      std::map<int, std::map<Results2::VoteType, double>> seatFpWeightSums;
      for (auto const& [partyId, _] : seat.node.fpVotesCurrent) {
        for (int boothIndex : seat.booths) {
          auto const& booth = readBooths().at(boothIndex);
          // An Ordinary-labelled PPVC is an early centre, so it cannot
          // supply the election-day comparison for a declaration service.
          if (booth.voteType == Results2::VoteType::Ordinary && booth.boothType != Results2::Booth::Type::Normal) continue;
          // Register the service even before it has reported votes.
          if (booth.voteType != Results2::VoteType::Ordinary) {
            fpBiasWeightedSums[partyId][booth.voteType] += 0.0;
            fpWeightSums[partyId][booth.voteType] += 0.0;
          }
          // ignore "invalid" booths (we don't know what they are)
          if (booth.voteType == Results2::VoteType::Invalid) {
            continue;
          }
          if (booth.node.totalFpVotesCurrent() == 0 || !booth.node.fpDeviations.contains(partyId)) {
            // As with booth types, retain known vote types without treating
            // missing deviations as observations.
            seatFpDeviationWeightedSums[partyId][booth.voteType] += 0.0;
            seatFpWeightSums[partyId][booth.voteType] += 0.0;
            continue;
          }

          double const weight = booth.node.totalFpVotesCurrent()
            * booth.node.relevanceModifier;
          seatFpDeviationWeightedSums[partyId][booth.voteType] +=
            booth.node.fpDeviations.at(partyId) * weight;
          seatFpWeightSums[partyId][booth.voteType] += weight;
        }
      }

      for (auto const& [partyId, deviationWeightedSums] : seatFpDeviationWeightedSums) {
        if (!seatFpDeviationWeightedSums[partyId].contains(Results2::VoteType::Ordinary)) continue;
        // zero weight sum can occur if a seat's count is being realigned and therefore no TCP results
        if (!seatFpWeightSums[partyId].contains(Results2::VoteType::Ordinary) || seatFpWeightSums[partyId].at(Results2::VoteType::Ordinary) == 0) continue;
        double normalDeviation = seatFpDeviationWeightedSums[partyId].at(Results2::VoteType::Ordinary) / seatFpWeightSums[partyId].at(Results2::VoteType::Ordinary);
        for (auto const& [voteType, deviationWeightedSum] : deviationWeightedSums) {
          if (voteType == Results2::VoteType::Ordinary) continue;
          if (seatFpWeightSums[partyId].at(voteType) == 0.0) {
            // avoid division by zero
            fpBiasWeightedSums[partyId][voteType] += 0.0;
            fpWeightSums[partyId][voteType] += 0.0;
            continue;
          }
          double deviation = deviationWeightedSum / seatFpWeightSums[partyId].at(voteType);
          double voteTypeBias = deviation - normalDeviation;
          double weight = seatFpWeightSums[partyId].at(voteType);
          fpBiasWeightedSums[partyId][voteType] += voteTypeBias * weight;
          fpWeightSums[partyId][voteType] += weight;
          ++fpSourceCount[partyId][voteType];
        }
      }
    }
    for (auto const& [partyId, biasWeightedSums] : fpBiasWeightedSums) {
      for (auto const& [voteType, bias] : biasWeightedSums) {
        double votes = fpWeightSums[partyId].at(voteType);
        double overallFpBias = votes ? bias / votes : 0.0;
        double const prior = categoryReversionEvidence.prior(LiveCategoryReversion::group(Results2::Booth::Type::Other,voteType))
          * LiveCategoryReversion::majorDirection(partyId,natPartyIndex);
        voteTypeFpBiases[partyId][voteType] = LiveCategoryReversion::estimate(prior,overallFpBias,votes);
        double stdDev = 7.0 * std::exp(-std::pow(votes + 1000.0, 0.25) * 0.06);
        voteTypeFpBiasStdDev[partyId][voteType] = stdDev;
        voteTypeFpBiasesRaw[partyId][voteType] = overallFpBias;
        voteTypeFpSourceCount[partyId][voteType] = fpSourceCount[partyId][voteType];
        voteTypeFpVoteCount[partyId][voteType] = fpWeightSums[partyId][voteType];
      }
    }
  }
  PA_LOG_VAR(boothTypeFpBiases);
  PA_LOG_VAR(boothTypeFpBiasStdDev);
  PA_LOG_VAR(voteTypeFpBiases);
  PA_LOG_VAR(voteTypeFpBiasStdDev);
}

// How much of the ordinary results is the forecast carrying into voters who
// have yet to report? Use the same election, region and district shrinkage
// as an unreported ordinary booth. In this comparison only ordinary returns
// supply evidence. Postal or PPVC returns can update their own contrast below.
void Election::measureOutstandingOrdinarySwing() {
  double const shared = node.ordinaryTpp.localContribution(0.,VoteObsWeightStrength*2.5);
  for (auto const& region : largeRegions) {
    double const regional = shared + region.node.ordinaryTpp.localContribution(shared,VoteObsWeightStrength);
    for (int s : region.seats) {
      auto const& seat = seats[s];
      double const carried = regional + seat.node.ordinaryTpp.localContribution(regional,VoteObsWeightStrength);
      for (int index : seat.booths) {
        auto const& booth = readBooths()[index];
        if (LiveCategoryReversion::group(booth.boothType,booth.voteType) != LiveCategoryReversion::Group::ElectionDay ||
            booth.receivesFpBatches()) continue;
        double const turnoutVotes = turnoutFpTarget(index);
        if (turnoutVotes <= 0.) continue;
        double const received = std::max(booth.node.totalFpVotesCurrent(),booth.node.totalTcpVotesCurrent());
        categoryReversionEvidence.addOrdinaryProjection(turnoutVotes,received,openingBoothTpp(booth),carried);
      }
    }
  }
}

void Election::measureTppBoothTypeBiases() {
  // Estimate how the Labor–Coalition swing in early or declaration votes
  // differs from election-day booths in the same district. Each observed
  // TPP ballot supplies one vote of comparison weight. Preferences inferred
  // from FP (including the unresolved part of a revised count) supply half,
  // matching the quality discount in the joint TPP comparison. The current
  // non-classic TCP neither supplies TPP votes nor sets their weight.
  auto evidenceWeight = [&](Booth const& booth) {
    auto const& n = booth.node;
    if (!n.tppDeviation) return 0.0;
    double const measured = LivePartialCount::total(booth.tppCount(natPartyIndex));
    double const fp = n.totalFpVotesCurrent();
    double guaranteed = measured;
    if (booth.hasTppRevision()) {
      auto const bounds = booth.tppLowerBounds(natPartyIndex);
      guaranteed = std::accumulate(bounds.begin(),bounds.end(),0.0,
        [](double sum, auto const& side) { return sum+side.second; });
    }
    // In optional preferential voting, the gap behind a reported TCP can be
    // exhaustion. Only use continuing votes once that count exists.
    double const received = optionalPreferential && measured > 0 ? measured : std::max(fp,guaranteed);
    double const inferred = std::max(0.0,received-guaranteed);
    return (guaranteed+LiveTppIntegration::InferredPreferenceComparisonWeight*inferred)*n.relevanceModifier;
  };
  std::vector<double> weights;
  weights.reserve(readBooths().size());
  auto& categoryCounts = categoryReversionEvidence;
  categoryCounts = {};
  measureOutstandingOrdinarySwing();
  for (auto const& booth : readBooths()) {
    auto const& n = booth.node;
    double const weight = evidenceWeight(booth);
    weights.push_back(weight);
    if (weight <= 0 || !n.tppShare || !n.tppDeviation) continue;
    double const expected = detransformVoteShare(*n.tppShare - *n.tppDeviation);
    double const differencePp = detransformVoteShare(*n.tppShare) - expected;
    categoryCounts.add(LiveCategoryReversion::group(booth.boothType,booth.voteType),weight,differencePp);
  }
  { // biases for polling places (including PPVC)
    std::map<Results2::Booth::Type, double> tppBiasWeightedSums;
    std::map<Results2::Booth::Type, double> tppWeightSums;
    std::map<Results2::Booth::Type, double> tppSourceCount;
    // Register eligible services even when no district has reported both
    // kinds of vote. They start at the prior with zero comparable ballots.
    for (auto const& booth : readBooths()) {
      if (booth.voteType != Results2::VoteType::Ordinary || booth.boothType != Results2::Booth::Type::Ppvc) continue;
      tppBiasWeightedSums[booth.boothType] = tppWeightSums[booth.boothType] = 0.;
    }
    for (auto& seat : seats) {
      std::map<Results2::Booth::Type, double> seatTppDeviationWeightedSums;
      std::map<Results2::Booth::Type, double> seatTppWeightSums;
      for (int boothIndex : seat.booths) {
        auto const& booth = readBooths().at(boothIndex);
        // Handle "other" booths (postals/absent/etc.) separately and ignore "invalid" booths (we don't know what they are)
        if (booth.voteType != Results2::VoteType::Ordinary ||
            booth.boothType == Results2::Booth::Type::Other || booth.boothType == Results2::Booth::Type::Invalid) {
          continue;
        }
        double const weight = weights.at(boothIndex);
        if (weight <= 0) {
          // An unreported category still has a projection and uncertainty,
          // although it supplies no measured contrast with election-day booths.
          seatTppDeviationWeightedSums[booth.boothType] += 0.0;
          seatTppWeightSums[booth.boothType] += 0.0;
          continue;
        }

        seatTppDeviationWeightedSums[booth.boothType] +=
          booth.node.tppDeviation.value() * weight;
        seatTppWeightSums[booth.boothType] += weight;
      }
      if (!seatTppDeviationWeightedSums.contains(Results2::Booth::Type::Normal)) continue;
      double const normalWeight = seatTppWeightSums.at(
        Results2::Booth::Type::Normal);
      // A category bias is a within-seat comparison. Do not treat a missing
      // ordinary-booth reference as an observed deviation of zero.
      if (normalWeight <= 0.0) continue;
      double const normalDeviation = seatTppDeviationWeightedSums.at(
        Results2::Booth::Type::Normal) / normalWeight;
      for (auto const& [boothType, deviationWeightedSum] : seatTppDeviationWeightedSums) {
        if (boothType == Results2::Booth::Type::Normal) continue;
        if (seatTppWeightSums.at(boothType) == 0.0) {
          // avoid division by zero
          tppBiasWeightedSums[boothType] += 0.0;
          tppWeightSums[boothType] += 0.0;
          continue;
        }
        double deviation = deviationWeightedSum / seatTppWeightSums.at(boothType);
        double boothTypeBias = deviation - normalDeviation;
        double weight = seatTppWeightSums.at(boothType);
        tppBiasWeightedSums[boothType] += boothTypeBias * weight;
        tppWeightSums[boothType] += weight;
        ++tppSourceCount[boothType];
      }
    }

    for (auto const& [boothType, bias] : tppBiasWeightedSums) {
      double votes = tppWeightSums.at(boothType);
      double overallTppBias = votes ? tppBiasWeightedSums.at(boothType) / votes : 0.0;
      double const prior = categoryCounts.prior(LiveCategoryReversion::group(boothType,Results2::VoteType::Ordinary));
      boothTypeTppBiases[boothType] = LiveCategoryReversion::estimate(prior,overallTppBias,votes);
      double stdDev = 7.0 * std::exp(-std::pow(votes + 1000.0, 0.25) * 0.06);
      boothTypeTppBiasStdDev[boothType] = stdDev;
      boothTypeTppBiasesRaw[boothType] = overallTppBias;
      boothTypeTppSourceCount[boothType] = tppSourceCount[boothType];
      boothTypeTppVoteCount[boothType] = tppWeightSums[boothType];
    }
  }

  { // biases for declaration votes
    std::map<Results2::VoteType, double> tppBiasWeightedSums;
    std::map<Results2::VoteType, double> tppWeightSums;
    std::map<Results2::VoteType, double> tppSourceCount;
    // Register eligible services even when no district has reported both
    // kinds of vote. They start at the prior with zero comparable ballots.
    for (auto const& booth : readBooths()) {
      if (LiveCategoryReversion::group(booth.boothType,booth.voteType) == LiveCategoryReversion::Group::Other ||
          booth.voteType == Results2::VoteType::Ordinary) continue;
      tppBiasWeightedSums[booth.voteType] = tppWeightSums[booth.voteType] = 0.;
    }
    for (auto& seat : seats) {
      std::map<Results2::VoteType, double> seatTppDeviationWeightedSums;
      std::map<Results2::VoteType, double> seatTppWeightSums;
      for (int boothIndex : seat.booths) {
        auto const& booth = readBooths().at(boothIndex);
        // An Ordinary-labelled PPVC is an early centre, so it cannot
        // supply the election-day comparison for a declaration service.
        if (booth.voteType == Results2::VoteType::Ordinary && booth.boothType != Results2::Booth::Type::Normal) continue;
        // Register the service even before it has reported votes.
        if (booth.voteType != Results2::VoteType::Ordinary) {
          tppBiasWeightedSums[booth.voteType] += 0.0;
          tppWeightSums[booth.voteType] += 0.0;
        }
        // ignore "invalid" booths (we don't know what they are)
        if (booth.voteType == Results2::VoteType::Invalid) {
          continue;
        }
        double const weight = weights.at(boothIndex);
        if (weight <= 0) {
          // Keep the category available for its uncertainty calculation.
          seatTppDeviationWeightedSums[booth.voteType] += 0.0;
          seatTppWeightSums[booth.voteType] += 0.0;
          continue;
        }
        seatTppDeviationWeightedSums[booth.voteType] +=
          booth.node.tppDeviation.value() * weight;
        seatTppWeightSums[booth.voteType] += weight;
      }

      if (!seatTppDeviationWeightedSums.contains(Results2::VoteType::Ordinary)) continue;
      // Without an election-day comparison, there is no within-seat difference.
      if (!seatTppWeightSums.contains(Results2::VoteType::Ordinary) || seatTppWeightSums.at(Results2::VoteType::Ordinary) == 0) continue;
      double normalDeviation = seatTppDeviationWeightedSums.at(Results2::VoteType::Ordinary) / seatTppWeightSums.at(Results2::VoteType::Ordinary);
      for (auto const& [voteType, deviationWeightedSum] : seatTppDeviationWeightedSums) {
        if (voteType == Results2::VoteType::Ordinary) continue;
        if (seatTppWeightSums.at(voteType) == 0.0) {
          // avoid division by zero
          tppBiasWeightedSums[voteType] += 0.0;
          tppWeightSums[voteType] += 0.0;
          continue;
        }
        double deviation = deviationWeightedSum / seatTppWeightSums.at(voteType);
        double voteTypeBias = deviation - normalDeviation;
        double weight = seatTppWeightSums.at(voteType);
        tppBiasWeightedSums[voteType] += voteTypeBias * weight;
        tppWeightSums[voteType] += weight;
        ++tppSourceCount[voteType];
      }
    }
    for (auto const& [voteType, bias] : tppBiasWeightedSums) {
      double votes = tppWeightSums.at(voteType);
      double overallTppBias = votes ? tppBiasWeightedSums.at(voteType) / votes : 0.0;
      double const prior = categoryCounts.prior(LiveCategoryReversion::group(Results2::Booth::Type::Other,voteType));
      voteTypeTppBiases[voteType] = LiveCategoryReversion::estimate(prior,overallTppBias,votes);
      double stdDev = 7.0 * std::exp(-std::pow(votes + 1000.0, 0.25) * 0.06);
      voteTypeTppBiasStdDev[voteType] = stdDev;
      voteTypeTppBiasesRaw[voteType] = overallTppBias;
      voteTypeTppSourceCount[voteType] = tppSourceCount[voteType];
      voteTypeTppVoteCount[voteType] = tppWeightSums[voteType];
    }
  }
  PA_LOG_VAR(boothTypeTppBiases);
  PA_LOG_VAR(boothTypeTppBiasStdDev);
  PA_LOG_VAR(voteTypeTppBiases);
  PA_LOG_VAR(voteTypeTppBiasStdDev);
}

void Election::aggregate() {
  for (auto& seat : seats) {
    aggregateToSeat(seat);
  }
  for (auto& largeRegion : largeRegions) {
    aggregateToLargeRegion(largeRegion);
  }
  aggregateToElection();
}

// Template method for aggregation
template<typename T, typename U>
void Election::aggregateCollection(T& parent, const std::vector<int>& childIndices, 
                                  const std::vector<U>& childNodes) const {
  std::vector<Node const*> nodesToAggregate;
  for (auto const& childIndex : childIndices) {
    nodesToAggregate.push_back(&childNodes.at(childIndex).node);
  }
  parent.node = aggregateFromChildren(nodesToAggregate, &parent.node);
}

void Election::aggregateToSeat(Seat& seat) {
  aggregateCollection(seat, seat.booths, readBooths());
  prepareSeatIndependentPooling(seat);
}

void Election::aggregateToLargeRegion(LargeRegion& largeRegion) {
  aggregateCollection(largeRegion, largeRegion.seats, seats);
}

void Election::aggregateToElection() {
  std::vector<int> indices(largeRegions.size());
  std::iota(indices.begin(), indices.end(), 0);
  aggregateCollection(*this, indices, largeRegions);
}

LiveNewVotes::FpEvidence Election::primaryEvidence(Node const& source) const {
  LiveNewVotes::FpEvidence result{expectedVotesForAggregation(source),double(source.totalFpVotesCurrent()),
    source.fpConfidence,source.relevanceModifier,source.fpDeviations,{},source.fpPoolingVotes};
  if (source.geographicPoolingDeviation)
    result.deviations[boothGeography->party] = *source.geographicPoolingDeviation;
  return result;
}

void Election::prepareIndependentPooling(LiveNewVotes::FpEvidence& evidence, Seat const& seat) const {
  // Most parties represent the same organisation in every district. The
  // independent slot instead represents a different principal candidate in
  // each seat. Use its baseline size to assess cross-seat comparability;
  // current counts still determine that candidate's own local estimate.
  // Only the separate principal-campaign baseline establishes source size.
  // Mapping a hypothetical emerging candidate into the local principal slot
  // later does not establish that this is a continuing/comparable campaign.
  // A matched candidate keeps their own baseline even if another independent
  // overtakes them. A different campaign can supply local votes without
  // borrowing the historical campaign's evidence for movement in other seats.
  double share = seat.independentPartyIndex != InvalidPartyIndex
    && seat.liveIndependentPartyIndex == seat.independentPartyIndex
    ? seat.independentPoolingBaselineShare : 0;
  LiveNewVotes::prepareIndependentPooling(evidence,run.indPartyIndex,share);
}

void Election::prepareSeatIndependentPooling(Seat& seat) const {
  auto evidence = primaryEvidence(seat.node);
  prepareIndependentPooling(evidence,seat);
  seat.node.fpPoolingVotes = std::move(evidence.poolingVotes);
}

double Election::fpPoolingObservationWeight(Node const& source, int party, double strength) const {
  // Region and election shrinkage must use the same discounted candidate
  // evidence as their means. Using all-party confidence here would give a
  // region with one weak independent comparison disproportionate influence.
  double confidence = source.fpPoolingVotes.contains(party)
    ? double(LiveNewVotes::poolingConfidence(primaryEvidence(source),party)) : source.fpConfidence;
  return obsWeight(confidence,strength);
}

std::map<int,double> Election::fpPoolingObservationWeights(
  LiveNewVotes::FpEvidence const& evidence, double strength) const {
  std::map<int,double> weights;
  for (auto const& [party,votes] : evidence.poolingVotes)
    weights[party] = obsWeight(double(LiveNewVotes::poolingConfidence(evidence,party)),strength);
  return weights;
}

Node Election::aggregateFromChildren(
  const std::vector<Node const*>& nodesToAggregate,
  Node const* parentNode) const {
  // Aggregation takes lower-level deviations and calculates a weighted average
  // for the parent. Decomposition later separates that average into specific
  // election, region, seat and booth components.
  // Raw tallies are also summed for weighting and downstream reporting; raw
  // shares and swings remain local because they are not directly composable.

  Node aggregatedNode = parentNode ? *parentNode : Node();

  // Aggregate previous election vote totals (used for weighting only)
  aggregatedNode.fpVotesPrevious = std::map<int, int>();
  for (auto const& thisNode : nodesToAggregate) {
    for (auto const& [partyId, votes] : thisNode->fpVotesPrevious) {
      aggregatedNode.fpVotesPrevious[partyId] += votes;
    }
  }

  // Evidence and completion are separate accounts. Cap primary-composition
  // evidence at actual received votes, but retain the expected-size denominator
  // for completion and confidence even for booths with no usable comparison.
  std::vector<LiveNewVotes::FpEvidence> childrenPrimaryEvidence;
  double completedVotes = 0, primaryExpectedVotes = 0;
  for (auto child : nodesToAggregate) {
    double size = expectedVotesForAggregation(*child);
    childrenPrimaryEvidence.push_back(primaryEvidence(*child));
    completedVotes += child->fpCompletion*size;
    primaryExpectedVotes += size;
  }
  auto primary = LiveNewVotes::aggregate(childrenPrimaryEvidence,primaryExpectedVotes);
  aggregatedNode.fpDeviations = std::move(primary.deviations);
  aggregatedNode.fpConfidence = double(primary.confidence);
  aggregatedNode.fpPoolingVotes = std::move(primary.poolingVotes);
  if (primaryExpectedVotes > 0) aggregatedNode.fpCompletion = double(completedVotes/primaryExpectedVotes);

  // Aggregate current election vote totals (used for weighting only)
  aggregatedNode.fpVotesCurrent = std::map<int, int>();
  aggregatedNode.tcpVotesCurrent = std::map<int, int>();
  for (auto const& thisNode : nodesToAggregate) {
    for (auto const& [partyId, votes] : thisNode->fpVotesCurrent) {
      aggregatedNode.fpVotesCurrent[partyId] += votes;
    }
    for (auto const& [partyId, votes] : thisNode->tcpVotesCurrent) {
      aggregatedNode.tcpVotesCurrent[partyId] += votes;
    }
  }

  // Note: for now we don't aggregate tcp swings because they cannot be
  // consistently extrapolated beyond the seat level
  // (except when they are equivalent to tpp swings, which are already covered
  // by the tpp swing calculation below)
  // Will eventually add some code for the seat-level tcp swings, but not a priority
  // for WA election

  // Aggregate tpp swing
  LiveCategoryReversion::SwingPool allTpp, ordinaryTpp;
  double tppCompletionSum = 0.0;
  double tppCompletionWeightSum = 0.0; // all expected votes
  for (auto const& thisNode : nodesToAggregate) {
    double const expectedVotes = expectedVotesForAggregation(*thisNode);
    allTpp.add(expectedVotes,thisNode->relevanceModifier,{thisNode->tppDeviation,thisNode->tppConfidence});
    ordinaryTpp.add(expectedVotes,thisNode->relevanceModifier,thisNode->ordinaryTpp);
    // Always count completion
    tppCompletionSum += thisNode->tppCompletion * expectedVotes;
    tppCompletionWeightSum += expectedVotes;
  }
  auto const combined = allTpp.result();
  aggregatedNode.tppDeviation = combined.deviation;
  aggregatedNode.tppConfidence = combined.confidence;
  aggregatedNode.ordinaryTpp = ordinaryTpp.result();
  if (tppCompletionWeightSum > 0) {
    aggregatedNode.tppCompletion = tppCompletionSum / tppCompletionWeightSum;
  }

  // Aggregate preference flow deviation
  double preferenceFlowDeviationWeightedSum = 0.0;
  double preferenceFlowWeightSum = 0.0;
  double preferenceFlowConfidenceSum = 0.0;
  double preferenceFlowConfidenceWeightSum = 0.0;
  for (auto const& thisNode : nodesToAggregate) {
    double const expectedVotes = expectedVotesForAggregation(*thisNode);
    double const evidenceWeight = expectedVotes * thisNode->relevanceModifier;
    double const weight = evidenceWeight * thisNode->preferenceFlowConfidence;
    if (thisNode->preferenceFlowDeviation) {
      preferenceFlowDeviationWeightedSum += thisNode->preferenceFlowDeviation.value() * weight;
      preferenceFlowWeightSum += weight;
      // Only count confidence when the deviation actually contributes to the calculations
      preferenceFlowConfidenceSum +=
        thisNode->preferenceFlowConfidence * evidenceWeight;
    }
    preferenceFlowConfidenceWeightSum += expectedVotes;
  }
  if (preferenceFlowWeightSum > 0) {
    aggregatedNode.preferenceFlowDeviation = preferenceFlowDeviationWeightedSum / preferenceFlowWeightSum;
  }
  if (preferenceFlowConfidenceWeightSum > 0) {
    aggregatedNode.preferenceFlowConfidence = preferenceFlowConfidenceSum / preferenceFlowConfidenceWeightSum;
  }

  return aggregatedNode;
}

void Election::determineSpecificDeviations() {
  // Work from broadest to narrowest. Each child removes the already-shrunk
  // parent components before its residual is shrunk by the child's confidence.
  // This is intentional rather than an exact algebraic decomposition: a raw
  // seat or booth deviation is additional local evidence that the broad swing
  // applies there, so it can restore some movement rejected by cautious parent
  // shrinkage. A child without its own evidence contributes nothing and simply
  // inherits the accepted parent components.
  determineElectionSpecificDeviations();
  determineLargeRegionSpecificDeviations();
  determineSeatSpecificDeviations();
  determineBoothSpecificDeviations();
}

void Election::determineElectionSpecificDeviations() {
  // Since elections are aggregating a greater total volume of data, a lower total proportion is
  // needed to reach the same level of true confidence. So we use a higher strength than for
  // other areas. In v3 of the model, we should treat this more as a sampling issue (base the
  // weight on sample size adjusted for representativeness, not % of total) but this will do for now
  for (auto const& [partyId, deviation] : node.fpDeviations) {
    node.specificFpDeviations[partyId] = deviation * fpPoolingObservationWeight(node,partyId,VoteObsWeightStrength*2.5);
  }
  node.specificTppDeviation = LiveCategoryReversion::Swing{node.tppDeviation,node.tppConfidence}
    .localContribution(0.,VoteObsWeightStrength*2.5);
}

void Election::determineLargeRegionSpecificDeviations() {
  for (auto& largeRegion : largeRegions) {
    for (auto const& [partyId, deviation] : largeRegion.node.fpDeviations) {
      double parentFpDeviation = node.specificFpDeviations.contains(partyId) ? node.specificFpDeviations.at(partyId) : 0.0;
      double excludingParents = deviation - parentFpDeviation;
      largeRegion.node.specificFpDeviations[partyId] = excludingParents
        * fpPoolingObservationWeight(largeRegion.node,partyId,VoteObsWeightStrength);
    }
    double parentTppDeviation = node.specificTppDeviation.value_or(0.0);
    largeRegion.node.specificTppDeviation = LiveCategoryReversion::Swing{largeRegion.node.tppDeviation,largeRegion.node.tppConfidence}
      .localContribution(parentTppDeviation,VoteObsWeightStrength);
  }
}

void Election::determineSeatSpecificDeviations() {
  for (auto& largeRegion : largeRegions) {
    for (int seatIndex : largeRegion.seats) {
      auto& seat = seats.at(seatIndex);
      double fpObsWeight = obsWeight(seat.node.fpConfidence);
      for (auto const& [partyId, deviation] : seat.node.fpDeviations) {
        double parentsFpDeviation = largeRegion.node.specificFpDeviations.contains(partyId) ? largeRegion.node.specificFpDeviations.at(partyId) : 0.0;
        parentsFpDeviation += node.specificFpDeviations.contains(partyId) ? node.specificFpDeviations.at(partyId) : 0.0;
        double excludingParents = deviation - parentsFpDeviation;
        double const weight = boothGeography && partyId == boothGeography->party
          ? fpPoolingObservationWeight(seat.node,partyId,VoteObsWeightStrength) : fpObsWeight;
        seat.node.specificFpDeviations[partyId] = excludingParents * weight;
      }
      double parentsTppDeviation = largeRegion.node.specificTppDeviation.value_or(0.0);
      parentsTppDeviation += node.specificTppDeviation.value_or(0.0);
      seat.node.specificTppDeviation = LiveCategoryReversion::Swing{seat.node.tppDeviation,seat.node.tppConfidence}
        .localContribution(parentsTppDeviation,VoteObsWeightStrength);
    }
  }
}

void Election::determineBoothSpecificDeviations() {
  for (auto& seat : seats) {
    auto const& largeRegion = largeRegions.at(seat.parentRegionIndex);
    for (int boothIndex : seat.booths) {
      auto& booth = preparationBooths().at(boothIndex);
      double fpObsWeight = obsWeight(booth.node.fpConfidence);
      for (auto const& [partyId, deviation] : booth.node.fpDeviations) {
        double parentsFpDeviation = seat.node.specificFpDeviations.contains(partyId) ? seat.node.specificFpDeviations.at(partyId) : 0.0;
        parentsFpDeviation += largeRegion.node.specificFpDeviations.contains(partyId) ? largeRegion.node.specificFpDeviations.at(partyId) : 0.0;
        parentsFpDeviation += node.specificFpDeviations.contains(partyId) ? node.specificFpDeviations.at(partyId) : 0.0;
        double excludingParents = deviation - parentsFpDeviation;
        booth.node.specificFpDeviations[partyId] = excludingParents * fpObsWeight;
      }
      double tppObsWeight = obsWeight(booth.node.tppConfidence);
      double parentsTppDeviation = seat.node.specificTppDeviation.value_or(0.0);
      parentsTppDeviation += largeRegion.node.specificTppDeviation.value_or(0.0);
      parentsTppDeviation += node.specificTppDeviation.value_or(0.0);
      double excludingParents = booth.node.tppDeviation ? booth.node.tppDeviation.value() - parentsTppDeviation : 0.0;
      booth.node.specificTppDeviation = excludingParents * tppObsWeight;
    }
  }
}

void Election::calculateNationalsProportions() {
  for (auto& seat : seats) {
    double totalFp = static_cast<double>(seat.node.totalFpVotesCurrent());
    if (totalFp == 0.0) {
      seat.nationalsProportion = std::nullopt;
      continue;
    }
    double nationalsVotes = static_cast<double>(seat.node.fpVotesCurrent.contains(natPartyIndex) ? seat.node.fpVotesCurrent.at(natPartyIndex) : 0);
    double partyOneVotes = static_cast<double>(seat.node.fpVotesCurrent.contains(1) ? seat.node.fpVotesCurrent.at(1) : 0);
    if (nationalsVotes + partyOneVotes == 0) {
      seat.nationalsProportion = std::nullopt;
      continue;
    }
    if (!nationalsVotes) {
      seat.nationalsProportion = 0;
      continue;
    }
    if (!partyOneVotes) {
      seat.nationalsProportion = 1;
      continue;
    }
    double nationalsShare = static_cast<double>(nationalsVotes) / totalFp;
    double partyOneShare = static_cast<double>(partyOneVotes) / totalFp;
    seat.nationalsProportion = nationalsShare / (nationalsShare + partyOneShare);
  }
}

// Estimate the district's non-classic preference split. Booths with both FP
// and TCP measure how the votes of excluded candidates divide. The resulting
// split and coverage help project booths still awaiting preferences. Classic
// Labor–Coalition comparisons use the separate TPP calculation.
void Election::calculateTcpPreferenceFlows() {
  for (auto& seat : seats) {
    if (seat.node.tcpVotesCurrent.size() != 2) continue;
    if (isTppSet(seat.node.tcpVotesCurrent, natPartyIndex)) continue;
    int partyOneIndex = seat.node.tcpVotesCurrent.begin()->first;
    int partyTwoIndex = std::next(seat.node.tcpVotesCurrent.begin())->first;
    double totalPrefs = 0.0;
    double totalPartyOnePrefs = 0.0;
    double focusPartyConfidence = 0.0;
    for (int boothIndex : seat.booths) {
      auto const& booth = readBooths().at(boothIndex);
      // An accepted earlier FP batch is a better match if a subsequent
      // recheck changed first preferences beneath an unchanged TCP.
      auto const& fp = booth.hasTcpRevision() ? booth.tcpBasis->fp : booth.node.fpVotesCurrent;
      double const totalFpVotes = LivePartialCount::total(fp);
      double const totalTcpVotes = booth.node.totalTcpVotesCurrent();
      if (!fp.contains(partyOneIndex) || !fp.contains(partyTwoIndex)) continue;
      if (!booth.node.tcpVotesCurrent.contains(partyOneIndex) || !booth.node.tcpVotesCurrent.contains(partyTwoIndex)) continue;
      if (totalTcpVotes == 0 || totalFpVotes == 0) continue;

      double const boothPrefs = totalFpVotes - fp.at(partyOneIndex) - fp.at(partyTwoIndex);
      if (!std::isfinite(boothPrefs) || boothPrefs <= 2.0) continue;
      // Put the TCP share on the FP denominator to estimate the number of
      // transfers. Exact matches retain the existing endpoint smoothing.
      double const fpTcpRatio = totalFpVotes / totalTcpVotes;
      double const boothPartyOnePrefs = booth.node.tcpVotesCurrent.at(partyOneIndex) * fpTcpRatio - fp.at(partyOneIndex);
      double weight = 1.0;
      double coverageVotes = totalTcpVotes;
      if (run.regionCode == "sa") {
        // SA savings provisions can create systematic discrepancies. Keep
        // the existing allowance for these counts.
        if (std::abs(totalTcpVotes - totalFpVotes) / totalFpVotes > MaxPreferenceVoteTotalDifference) continue;
      } else if (optionalPreferential) {
        // Missing TCP votes can be exhausted ballots. A count with exhaustion
        // needs its own preference account to estimate the split.
        if (totalTcpVotes != totalFpVotes) continue;
      } else {
        // A near match that implies impossible transfers cannot tell us how
        // the excluded candidates' votes split. Only shared coverage counts.
        if (totalFpVotes != totalTcpVotes && (boothPartyOnePrefs < 0.0 || boothPartyOnePrefs > boothPrefs)) continue;
        weight = LivePartialCount::tcpPreferenceMatchWeight(totalFpVotes, totalTcpVotes, boothPrefs);
        if (weight == 0.0) continue;
        coverageVotes = std::min(totalFpVotes, totalTcpVotes);
      }

      weight *= booth.ppvcTransferWeight * booth.preferenceReliability(fp,booth.node.tcpVotesCurrent);
      totalPartyOnePrefs += weight * std::clamp(boothPartyOnePrefs, 1.0, boothPrefs - 1.0);
      totalPrefs += weight * boothPrefs;
      focusPartyConfidence += weight * coverageVotes;
    }
    double const confidenceDenominator = static_cast<double>(
      std::max(seat.node.totalVotesPrevious(), seat.node.totalFpVotesCurrent()));
    if (totalPrefs <= 0.0 || confidenceDenominator <= 0.0) continue;
    seat.tcpFocusPartyIndex = partyOneIndex;
    seat.tcpFocusPartyPrefFlow = totalPartyOnePrefs / totalPrefs * 100.0;
    seat.tcpFocusPartyConfidence = std::clamp(
      focusPartyConfidence / confidenceDenominator, 0.0, 1.0);
  }
}

// Refine the live district transfer rate for booths still awaiting TCP.
// All draws for a capture share this central estimate. They retain the usual
// turnout, preference variation and separate estimate from the TCP swing.
void Election::prepareReturningIndependentFlows(IndependentTcpMatches const& matches) {
  for (auto const& [seatIndex, pair] : matches) {
    auto const& seat = seats.at(seatIndex);
    if (seat.liveIndependentPartyIndex != pair.independent || seat.independentPartyIndex != pair.independent ||
        !seat.tcpFocusPartyPrefFlow || !seat.tcpFocusPartyIndex ||
        !seat.node.tcpVotesCurrent.contains(pair.independent) || !seat.node.tcpVotesCurrent.contains(pair.opponent)) continue;
    std::vector<LiveIndependentFlow::BoothObservation> observations;
    for (int index : seat.booths) {
      auto const& booth = readBooths().at(index);
      auto const& counts = booth.node;
      // A reconstructed historical allocation is not a measured local flow.
      // Current TCPs affected by a later FP recheck still describe the FP
      // batch accepted with that count, as in calculateTcpPreferenceFlows.
      auto const previous = booth.syntheticPreviousCategory ? std::nullopt : LiveIndependentFlow::exactTransfer(
        counts.fpVotesPrevious, counts.tcpVotesPrevious, pair.previousIndependent, pair.opponent);
      auto const& fp = booth.hasTcpRevision() ? booth.tcpBasis->fp : counts.fpVotesCurrent;
      auto const current = LiveIndependentFlow::exactTransfer(fp, counts.tcpVotesCurrent, pair.independent, pair.opponent);
      observations.push_back({index, previous, current, counts.totalTcpVotesCurrent() == 0,
        booth.ppvcTransferWeight * booth.preferenceReliability(fp,counts.tcpVotesCurrent)});
    }
    bool const independentIsFocus = *seat.tcpFocusPartyIndex == pair.independent;
    double const pooled = *seat.tcpFocusPartyPrefFlow * .01;
    for (auto const& [index, rate] : LiveIndependentFlow::estimate(observations, independentIsFocus ? pooled : 1-pooled)) {
      preparationBooths().at(index).returningIndependentFocusFlow = 100 * (independentIsFocus ? rate : 1-rate);
    }
  }
}

Election::BlindFpProjections Election::recomposeVoteCounts() {
  // Rebuild party composition at the turnout model's count means. Blind and
  // current passes share those sizes, isolating observed share changes from
  // differences in the mix of reporting units.

  BlindFpProjections blind;
  if (!createRandomVariation) {
    // FP sensitivities are collected by this composition pass. TPP weights
    // are prepared separately after all FP-evidence projection refreshes.
    for (auto& seat : seats) {
      seat.fpBoothTypeSensitivity.clear();
      seat.fpVoteTypeSensitivity.clear();
    }
    refreshTurnoutFpProgress();

    blind.reserve(readBooths().size());
    for (int boothIndex : std::ranges::views::iota(0, int(readBooths().size()))) {
      recomposeBoothFpVotes(false, boothIndex);
      // Keep this venue's expected composition before its received ballots
      // replace it. Only the small district comparisons survive preparation.
      blind.push_back(readBooths()[boothIndex].node.fpVotesProjected);
      recomposeBoothTppVotes(false, boothIndex);
    }

    for (int seatIndex : std::ranges::views::iota(0, int(seats.size()))) {
      recomposeSeatFpVotes(seatIndex);
      recomposeSeatTppVotes(seatIndex);
    }
    for (int largeRegionIndex : std::ranges::views::iota(0, int(largeRegions.size()))) {
      recomposeLargeRegionFpVotes(largeRegionIndex);
      recomposeLargeRegionTppVotes(largeRegionIndex);
    }
    recomposeElectionFpVotes();
    recomposeElectionTppVotes();
    determineElectionFinalFpDeviations(false);
    determineElectionFinalTppDeviation(false);
    for (int largeRegionIndex : std::ranges::views::iota(0, int(largeRegions.size()))) {
      determineLargeRegionFinalFpDeviations(false, largeRegionIndex);
      determineLargeRegionFinalTppDeviation(false, largeRegionIndex);
    }
    for (int seatIndex : std::ranges::views::iota(0, int(seats.size()))) {
      determineSeatFinalFpDeviations(false, seatIndex);
      determineSeatFinalTppDeviation(false, seatIndex);
    }
  }

  for (int boothIndex : std::ranges::views::iota(0, int(readBooths().size()))) {
    recomposeBoothFpVotes(true, boothIndex);
    recomposeBoothTppVotes(true, boothIndex);
    recomposeBoothTcpVotes(boothIndex);
  }

  // Need this to use actual election data, but don't want to recalculate it every
  // time we generate random variation
  if (!createRandomVariation) {
    refreshTurnoutPairProgress();
    calculateTppEstimateBias();
  }

  refreshProjectedVoteAggregates();
  return blind;
}

void Election::refreshProjectedVoteAggregates() {
  for (int seatIndex : std::ranges::views::iota(0, int(seats.size()))) {
    recomposeSeatFpVotes(seatIndex);
    recomposeSeatTppVotes(seatIndex);
    recomposeSeatTcpVotes(seatIndex);
  }
  for (int largeRegionIndex : std::ranges::views::iota(0, int(largeRegions.size()))) {
    recomposeLargeRegionFpVotes(largeRegionIndex);
    recomposeLargeRegionTppVotes(largeRegionIndex);
  }
  recomposeElectionFpVotes();
  recomposeElectionTppVotes();

  determineElectionFinalFpDeviations(true);
  determineElectionFinalTppDeviation(true);
  for (int largeRegionIndex : std::ranges::views::iota(0, int(largeRegions.size()))) {
    determineLargeRegionFinalFpDeviations(true, largeRegionIndex);
    determineLargeRegionFinalTppDeviation(true, largeRegionIndex);
  }

  for (int seatIndex : std::ranges::views::iota(0, int(seats.size()))) {
    determineSeatFinalFpDeviations(true, seatIndex);
    determineSeatFinalTppDeviation(true, seatIndex);
  }
}

void Election::recomposeBoothFpVotes(bool allowCurrentData, int boothIndex) {
  auto& booth = preparationBooths().at(boothIndex);
  if (turnoutFpTarget(boothIndex) == 0) {
    clearFpProjection(boothIndex);
  } else if (allowCurrentData && booth.receivesFpBatches()) {
    projectDeclarationFp(boothIndex);
  } else if (allowCurrentData && booth.node.totalFpVotesCurrent() > 0) {
    // Reported ordinary booths normally have no new FP pool. Retain their
    // accepted candidate counts; partial preferences are handled independently.
    projectCountedOrdinaryFp(boothIndex);
  } else if (!allowCurrentData && booth.receivesFpBatches()) {
    // The reference account must use the same counts -> composition -> counts
    // arithmetic as the declaration calculation. Otherwise the extra division
    // and multiplication on the live side manufacture a tiny apparent swing,
    // even when no evidence changes the composition. Here only the reference
    // information is supplied; the live branch above still incorporates every
    // actual count and sampled change in the usual way.
    auto context = declarationFpContext(false,boothIndex);
    auto projected = LiveNewVotes::project({},context,turnoutFpTarget(boothIndex));
    storeFpProjection(boothIndex,mapFpProjection(boothIndex,projected,false));
  } else {
    storeFpProjection(boothIndex,projectUnreportedFp(allowCurrentData,boothIndex,turnoutFpTarget(boothIndex)));
    if (allowCurrentData) recordFpProjectionSensitivity(boothIndex,turnoutFpTarget(boothIndex));
  }
  if (allowCurrentData) applyFpEvidence(boothIndex);
}

void Election::clearFpProjection(int boothIndex) {
  preparationBooths().at(boothIndex).futureFpShares.clear();
  storeFpProjection(boothIndex,{});
}

std::map<int,double> Election::mapFpProjection(int boothIndex, LiveNewVotes::Shares const& raw,
  bool allowCurrentData) const {
  // Raw candidate identities remain available for FP/TCP cohort comparisons.
  // Only the simulator-facing projection maps the prominent Independent onto
  // its configured modelling party; other Independents remain separate.
  auto const& seat = seats.at(readBooths().at(boothIndex).parentSeatId);
  int independent = allowCurrentData ? seat.liveIndependentPartyIndex : seat.independentPartyIndex;
  std::map<int,double> mapped;
  for (auto const& [candidate,votes] : raw)
    mapped[candidate == independent ? run.indPartyIndex : candidate] += votes;
  return mapped;
}

void Election::projectCountedOrdinaryFp(int boothIndex) {
  auto const& fp = readBooths().at(boothIndex).node.fpVotesCurrent;
  auto observed = LiveNewVotes::project(fp,{},LivePartialCount::total(fp));
  storeFpProjection(boothIndex,mapFpProjection(boothIndex,observed));
}

void Election::storeFpProjection(int boothIndex, std::map<int,double> projection) {
  auto& boothNode = preparationBooths().at(boothIndex).node;
  if (createRandomVariation) boothNode.tempFpVotesProjected = std::move(projection);
  else boothNode.fpVotesProjected = std::move(projection);
}

void Election::recordFpProjectionSensitivity(int boothIndex, double additions) {
  if (createRandomVariation) return;
  auto const& booth = readBooths().at(boothIndex);
  auto& seat = seats.at(booth.parentSeatId);
  for (auto const& [party,votes] : booth.node.fpVotesProjected) {
    if (booth.boothType != Results2::Booth::Type::Normal && booth.boothType != Results2::Booth::Type::Invalid
      && booth.boothType != Results2::Booth::Type::Other)
      seat.fpBoothTypeSensitivity[party][booth.boothType] += additions;
    else if (booth.voteType != Results2::VoteType::Ordinary && booth.voteType != Results2::VoteType::Invalid)
      seat.fpVoteTypeSensitivity[party][booth.voteType] += additions;
  }
}

Election::OrdinaryFpHierarchy Election::collectOrdinaryFpEvidence() const {
  OrdinaryFpHierarchy hierarchy;
  hierarchy.seats.reserve(seats.size());
  hierarchy.seatCurrentVotes.reserve(seats.size());
  hierarchy.regions.resize(largeRegions.size());
  for (auto const& seat : seats) {
    LiveNewVotes::BackgroundFpSources sources;
    sources.movementSources.reserve(seat.booths.size());
    for (int index : seat.booths) {
      auto const& booth = readBooths().at(index);
      auto const& n = booth.node;
      // All locations contribute to the possible turnout. Only election-day
      // returns teach the common swing. A standalone PPVC supplies the early
      // contrast against that reference, and a partial service also updates
      // its own remaining voters when the forecast composes that category.
      auto evidence = primaryEvidence(n);
      if (boothGeography && boothGeography->units.at(index) && !boothGeography->units[index]->ordinary)
        evidence.poolingVotes[boothGeography->party] = 0;
      bool const ordinary = LiveCategoryReversion::group(booth.boothType,booth.voteType)
        == LiveCategoryReversion::Group::ElectionDay && !booth.receivesFpBatches();
      sources.add(std::move(evidence),n.fpVotesCurrent,!ordinary);
    }
    auto evidence = LiveNewVotes::aggregate(sources.movementSources,expectedVotesForAggregation(seat.node));
    prepareIndependentPooling(evidence,seat);
    hierarchy.seats.push_back(std::move(evidence));
    hierarchy.seatCurrentVotes.push_back(std::move(sources.currentVotes));
  }
  return hierarchy;
}

void Election::aggregateOrdinaryFpEvidence(OrdinaryFpHierarchy& hierarchy) const {
  for (std::size_t i = 0; i < largeRegions.size(); ++i) {
    std::vector<LiveNewVotes::FpEvidence> children;
    for (int seat : largeRegions[i].seats) children.push_back(hierarchy.seats.at(seat));
    hierarchy.regions[i] = LiveNewVotes::aggregate(children,expectedVotesForAggregation(largeRegions[i].node));
  }
  hierarchy.election = LiveNewVotes::aggregate(hierarchy.regions,expectedVotesForAggregation(node));
}

void Election::conditionOrdinaryFpEvidence(OrdinaryFpHierarchy& hierarchy) const {
  LiveNewVotes::condition(hierarchy.election,{},obsWeight(double(hierarchy.election.confidence),VoteObsWeightStrength*2.5),
    fpPoolingObservationWeights(hierarchy.election,VoteObsWeightStrength*2.5));
  for (auto& region : hierarchy.regions)
    LiveNewVotes::condition(region,{&hierarchy.election},obsWeight(double(region.confidence)),
      fpPoolingObservationWeights(region,VoteObsWeightStrength));
  for (std::size_t i = 0; i < seats.size(); ++i) {
    auto& evidence = hierarchy.seats[i];
    std::map<int,double> weights;
    if (boothGeography && evidence.poolingVotes.contains(boothGeography->party))
      weights[boothGeography->party] = obsWeight(LiveNewVotes::poolingConfidence(evidence,boothGeography->party));
    LiveNewVotes::condition(evidence,{&hierarchy.election,&hierarchy.regions.at(seats[i].parentRegionIndex)},
      obsWeight(double(evidence.confidence)),weights);
  }
}

void Election::prepareNewVoteContexts() {
  auto hierarchy = collectOrdinaryFpEvidence();
  aggregateOrdinaryFpEvidence(hierarchy);
  conditionOrdinaryFpEvidence(hierarchy);
  ordinaryFpHierarchy = std::make_shared<OrdinaryFpHierarchy const>(std::move(hierarchy));
  auto contexts = declarationFpContexts(*ordinaryFpHierarchy);
  shareVecCentreReturns(contexts);
  newVoteContexts = std::make_shared<std::vector<LiveNewVotes::Shares> const>(std::move(contexts));
}

std::vector<LiveNewVotes::Shares> Election::declarationFpContexts(OrdinaryFpHierarchy const& hierarchy) const {
  // Prepare once at mean turnout. Variability samples and simulation draws
  // reuse these small, immutable ballot-specific contexts without disk reads
  // or copying an extra election hierarchy into every scenario.
  std::vector<LiveNewVotes::Shares> contexts(readBooths().size());
  for (std::size_t i = 0; i < readBooths().size(); ++i) {
    auto const& booth = readBooths()[i];
    if (!booth.receivesFpBatches() || turnoutFpTarget(int(i)) == 0) continue;
    contexts[i] = declarationFpContext(true,int(i),&hierarchy);
  }
  return contexts;
}

// Express the projection for unreported voters as fractions for the actual
// candidates on this ballot. The reference and live accounts share this
// conversion and addition order. Only their available information differs:
// the live context can include measured ordinary-booth movement, while the
// reference uses historical composition and the pre-election baseline alone.
LiveNewVotes::Shares Election::declarationFpContext(bool allowCurrentData, int boothIndex,
  OrdinaryFpHierarchy const* hierarchy) const {
  auto const& booth = readBooths().at(boothIndex);
  auto const& seat = seats.at(booth.parentSeatId);
  auto projected = projectUnreportedFp(allowCurrentData,boothIndex,turnoutFpTarget(boothIndex),hierarchy);
  int independent = allowCurrentData ? seat.liveIndependentPartyIndex : seat.independentPartyIndex;
  LiveNewVotes::Shares context;
  for (int candidate : booth.node.runningParties) {
    int effective = candidate == independent ? run.indPartyIndex : candidate;
    context[candidate] = projected.at(effective);
  }
  return LiveNewVotes::normalize(std::move(context));
}

void Election::projectDeclarationFp(int boothIndex) {
  auto& booth = preparationBooths().at(boothIndex);
  booth.futureFpShares = composeDeclarationFp(boothIndex);
  auto projected = LiveNewVotes::project(booth.node.fpVotesCurrent,booth.futureFpShares,turnoutFpTarget(boothIndex));
  storeFpProjection(boothIndex,mapFpProjection(boothIndex,projected));
  if (!createRandomVariation) updateDeclarationFpProgress(boothIndex);
}

LiveNewVotes::Shares Election::composeDeclarationFp(int boothIndex) const {
  return composeDeclarationFp(boothIndex,newVoteContexts->at(boothIndex));
}

// Both the booth account and the district fit can supply the background for
// the still-uncounted voters. Apply the same service's counted mix, postal
// allowance and early-batch caution to whichever background is being updated.
LiveNewVotes::Shares Election::composeDeclarationFp(int boothIndex, LiveNewVotes::Shares const& context) const {
  auto const& booth = readBooths().at(boothIndex);
  auto const& seat = seats.at(booth.parentSeatId);
  auto category = LiveNewVotes::compositionCategory(booth.incrementalFp,
    LiveData::aggregatedEarly(booth.voteType));
  double target = turnoutFpTarget(boothIndex);
  LiveNewVotes::Shares shifts,variation;
  double const fpVariation = createRandomVariation ? LiveNewVotes::declarationFpLogOddsSd(booth.node.totalVotesPrevious()) : 0;
  for (auto const& [candidate,share] : context) {
    int effective = candidate == seat.liveIndependentPartyIndex ? run.indPartyIndex : candidate;
    if (booth.voteType == Results2::VoteType::Postal && (candidate == 1 || candidate == natPartyIndex))
      shifts[candidate] = LiveNewVotes::PostalCoalitionLogOddsShift;
    if (createRandomVariation) {
      // The same simulated election keeps its draw when the first FP batch
      // arrives. The new ballots change the expected composition and volume
      // outstanding without switching to a second, wider distribution.
      variation[candidate] = variabilityNormal(0,fpVariation,boothIndex,effective,uint32_t(VariabilityTag::BoothProjectionFp));
    }
  }
  return LiveNewVotes::composition(booth.node.fpVotesCurrent,context,target,category,shifts,variation);
}

void Election::updateDeclarationFpProgress(int boothIndex) {
  auto& booth = preparationBooths().at(boothIndex);
  double target = turnoutFpTarget(boothIndex);
  auto category = LiveNewVotes::compositionCategory(booth.incrementalFp,
    LiveData::aggregatedEarly(booth.voteType));
  booth.node.fpCompletion = booth.node.fpConfidence = double(std::clamp(booth.node.totalFpVotesCurrent()/target,0.0,1.0));
  // The pooled category bias enters on the context side, whose influence
  // declines as this service's own primary composition becomes informative.
  double contextWeight = 1-LiveNewVotes::observedWeight(booth.node.totalFpVotesCurrent(),target,category);
  recordFpProjectionSensitivity(boothIndex,double(std::max(0.0,target-booth.node.totalFpVotesCurrent())*contextWeight));
}

std::map<int,double> Election::projectUnreportedFp(bool allowCurrentData, int boothIndex, double currentVoteTarget,
  OrdinaryFpHierarchy const* hierarchy, Booth const* categorySource) const {
  // Historical composition, pooled category biases and ordinary movement form
  // the usual starting estimate. Existing new-candidate and missing-history
  // fallbacks still apply where that historical comparison is unavailable.
  auto const& booth = readBooths().at(boothIndex);
  auto const& seat = seats.at(booth.parentSeatId);
  int projectSeatIndex = project.seats().indexByName(seat.name);
  if (allowCurrentData && !hierarchy && booth.boothType != Results2::Booth::Type::Normal)
    hierarchy = ordinaryFpHierarchy.get();
  if (booth.evcDistrictAccount >= 0) {
    // The parent supplies the opening geography. The named centre supplies
    // the current category contrast, which may differ from the residual EVC count.
    auto district = projectUnreportedFp(allowCurrentData,booth.evcDistrictAccount,currentVoteTarget,hierarchy,&booth);
    return LiveVecCentreGeography::allocate(std::move(district),booth.evcPrimaryFactors,natPartyIndex,run.grnPartyIndex,
      boothGeography ? boothGeography->party : -1,booth.evcOneNationContrast);
  }
  int const previousFormal = booth.node.totalVotesPrevious();
  // Preparation also calls this with a fixed size before turnout is updated,
  // to obtain the existing relative composition of the other candidates.
  auto const* geographic = boothGeography && boothGeography->units.at(boothIndex)
    ? &*boothGeography->units.at(boothIndex) : nullptr;
  auto const* districtGeography = geographic ? &boothGeography->districts.at(booth.parentSeatId) : nullptr;
  auto const* olderPrimaries = districtGeography && districtGeography->olderPrimaries
    ? &*districtGeography->olderPrimaries : nullptr;
  std::optional<double> geographicShare;
  std::map<int, double> tempFpVotesProjected;
  double accountedOthersVotes = 0.0;
  std::vector<LiveNewVotes::UnprofiledCandidate> unprofiled;
  auto baselinePercent = [&](int party) -> std::optional<double> {
    auto const& report = sim.getLiveBaselineReport();
    if (!report) return {};
    auto const& seatBands = report->seatFpProbabilityBand[projectSeatIndex];
    auto const bands = seatBands.find(party);
    if (bands == seatBands.end()) return {};
    if (bands->second.empty()) throw std::runtime_error("Empty baseline FP distribution for party "
      + std::to_string(party) + " in seat " + seat.name + ".");
    return bands->second[(bands->second.size() - 1) / 2];
  };
  // A declaration/WA-early background must use the same source pool even when
  // this candidate lacks historical booth FP. The unrestricted district account
  // remains the existing fallback for ordinary unreported-booth projections,
  // which are not preparing a separate local-batch blend from this hierarchy.
  auto const& currentSeatFp = hierarchy
    ? hierarchy->seatCurrentVotes.at(booth.parentSeatId) : seat.node.fpVotesCurrent;
  double const currentSeatTotal = LivePartialCount::total(currentSeatFp);
  double const currentSeatConfidence = hierarchy
    ? hierarchy->seats.at(booth.parentSeatId).confidence : seat.node.fpConfidence;
  for (auto const& partyId : booth.node.runningParties) {
    double deviation = 0.0;
    int indIndex = allowCurrentData ? seat.liveIndependentPartyIndex : seat.independentPartyIndex;
    int effectivePartyId = partyId == indIndex ? run.indPartyIndex : partyId;
    bool const useGeography = geographic && effectivePartyId == boothGeography->party;
    bool const useOlderHistory = olderPrimaries && olderPrimaries->covers(effectivePartyId) &&
      olderPrimaries->counts.contains(boothIndex);
    if (allowCurrentData && (booth.node.totalVotesPrevious() || useGeography || useOlderHistory)) {
      if (hierarchy) {
        // Declaration services inherit movement measured in ordinary booths.
        // Their own partial batch enters later, once, through the FP blend.
        for (auto evidence : {&hierarchy->seats.at(booth.parentSeatId),
          &hierarchy->regions.at(seat.parentRegionIndex),&hierarchy->election})
          if (evidence->specific.contains(effectivePartyId)) deviation += evidence->specific.at(effectivePartyId);
      } else {
        for (auto parent : getThisAndParents(booth))
          if (parent->specificFpDeviations.contains(effectivePartyId)) deviation += parent->specificFpDeviations.at(effectivePartyId);
      }
    }
    double randomFactor = 0.0;
    if (createRandomVariation) {
      // Use a conservative composition error for an unfinished booth.
      // This varies its party shares; the turnout component owns its size.
      double stdDev = 6.0 + 10.0 * std::exp(-static_cast<double>(booth.node.totalVotesPrevious()) * 0.0001);
      randomFactor = variabilityNormal(0.0, stdDev, boothIndex, effectivePartyId, uint32_t(VariabilityTag::BoothProjectionFp));
    }
    double const categoryShift = allowCurrentData ? fpCategoryDeviation(categorySource ? *categorySource : booth,effectivePartyId) : 0.;
    deviation += categoryShift;
    if (useGeography) {
      // Pooled deviations are measured against these same booth expectations.
      // Only the future pool is projected here. A newly opened booth can
      // inherit movement even when it has no previous state count at all.
      geographicShare = LiveBoothGeography::shiftedShare(*geographic,
        boothGeography->districts.at(booth.parentSeatId),deviation/25);
      if (randomFactor != 0) geographicShare = LivePartialCount::inverseLogOdds(
        LivePartialCount::logOdds(*geographicShare)+randomFactor/25);
      tempFpVotesProjected[effectivePartyId] = *geographicShare*currentVoteTarget;
      continue;
    }
    auto const baselineShareUntransformed = baselinePercent(effectivePartyId);
    if (booth.transferredCoalition && (partyId == 1 || partyId == natPartyIndex)) {
      double const reference = booth.node.fpSharesBaseline.at(partyId);
      tempFpVotesProjected[partyId] = .01 * currentVoteTarget * detransformVoteShare(reference + deviation + randomFactor);
      continue;
    }
    // Read the old count with the ballot identity. The projection identity
    // instead selects the seat's expected swing and labels the output.
    auto previousPercent = LiveIndependentMapping::previousFpPercent(booth.node.fpVotesPrevious,
      previousFormal,partyId,IndependentPartyIdOffset,*returningIndependentBallotIds);
    if (previousPercent) {
      double prevShare = transformVoteShare(*previousPercent);
      // If the live IND slot changes hands, the incoming candidate may
      // have their own booth history, but the outgoing candidate's
      // expected district swing does not belong to them.
      bool const sameBaselineCandidate = effectivePartyId != run.indPartyIndex || partyId == seat.independentPartyIndex;
      double baselineSwing = sameBaselineCandidate && seat.node.fpSwingsBaseline.contains(effectivePartyId)
        ? seat.node.fpSwingsBaseline.at(effectivePartyId) : 0.0;
      double newShare = prevShare + baselineSwing + deviation + randomFactor;
      double newVotes = detransformVoteShare(newShare) * currentVoteTarget * 0.01;
      tempFpVotesProjected[effectivePartyId] = newVotes;
      if (!baselineShareUntransformed.has_value()) {
        accountedOthersVotes += newVotes;
      }
    } else if (!baselineShareUntransformed) {
      // Compute the shared starting allocation after all candidates with
      // history have been accounted for. Read votes under the ballot ID,
      // even when the forecast labels that independent with a different ID.
      std::optional<double> districtPercent;
      if (allowCurrentData && currentSeatTotal > 0 && currentSeatFp.contains(partyId)) {
        districtPercent = 100.0 * currentSeatFp.at(partyId) / currentSeatTotal;
      }
      unprofiled.push_back({effectivePartyId, districtPercent, randomFactor});
    } else if (
      allowCurrentData && !useOlderHistory &&
      currentSeatTotal > 0 &&
      currentSeatFp.contains(partyId)
     ) {
      // No previous candidate comparison, but eligible district booths provide
      // a current share. For incremental backgrounds, the account above excludes
      // all incremental services, so this cannot reuse the target's own batch.
      // This candidate has an individual seat forecast to update.
      double baselineShare = transformVoteShare(*baselineShareUntransformed);
      double weight = obsWeight(currentSeatConfidence, VoteObsWeightStrength);
      double currentPartyVotes = double(currentSeatFp.at(partyId));
      double seatShare = transformVoteShare(std::clamp(currentPartyVotes / currentSeatTotal * 100.0, 0.1, 99.9));
      double newShare = seatShare * weight + baselineShare * (1.0 - weight);
      // The current district mix substitutes for the missing booth swing.
      // Its ordinary voters still need the contrast for this particular category.
      double newVotes = detransformVoteShare(newShare + categoryShift + randomFactor) * currentVoteTarget * 0.01;
      tempFpVotesProjected[effectivePartyId] = newVotes;
    } else {
      // No previous data and no current data, but we have a baseline
      // (Typically occurs for independents, early on the night when no useful data at all has been recorded for this party yet)
      double transformedBaselineShare = transformVoteShare(std::clamp(baselineShareUntransformed.value(), 0.1, 99.9));
      if (booth.voteType == Results2::VoteType::Postal) {
        deviation -= 5.0; // Rough approximation to account for first-time third party candidates generally doing worse on postal votes
        // TODO: Applied like this will bias the results to the negative, some sort of compensation should be applied to other votes
      }
      double adjustedShare = transformedBaselineShare + deviation + randomFactor;
      double detransformedShare = detransformVoteShare(adjustedShare);
      double newVotes = detransformedShare * currentVoteTarget * 0.01;
      tempFpVotesProjected[effectivePartyId] = newVotes;
    }
  }

  if (!unprofiled.empty()) {
    LiveNewVotes::projectUnprofiledCandidates(tempFpVotesProjected, unprofiled, currentVoteTarget,
      baselinePercent(OthersIndex).value_or(0), accountedOthersVotes, obsWeight(currentSeatConfidence));
  }

  // normalize so that the sum of the votes is the same as the previous election (or other estimate)
  double totalVotes = 0.0;
  for (auto const& [partyId, votes] : tempFpVotesProjected) {
    if (!std::isfinite(votes) || votes < 0.0) {
      throw std::runtime_error(
        "Invalid FP projection for booth " + booth.name + ".");
    }
    totalVotes += votes;
  }
  if (!std::isfinite(totalVotes) || totalVotes <= 0.0) {
    throw std::runtime_error(
      "No positive FP projection was produced for booth " + booth.name + ".");
  }
  if (geographicShare) {
    auto const& district = boothGeography->districts.at(booth.parentSeatId);
    LiveBoothGeography::allocate(tempFpVotesProjected,boothGeography->party,*geographicShare,
      currentVoteTarget,district.factorsFor(boothIndex));
    return tempFpVotesProjected;
  }
  for (auto& [partyId, votes] : tempFpVotesProjected) {
    votes *= currentVoteTarget / totalVotes;
  }
  return tempFpVotesProjected;
}

void Election::recomposeBoothTcpVotes(int boothIndex) {
  auto& booth = preparationBooths().at(boothIndex);
  auto const& seat = seats.at(booth.parentSeatId);
  if (turnoutFpTarget(boothIndex) == 0) {
    if (createRandomVariation) booth.node.tempTcpVotesProjected.clear();
    else booth.node.tcpVotesProjected.clear();
    return;
  }
  // Not the expected TCP vote structure
  if (seat.node.tcpVotesCurrent.size() != 2) return;
  // This is for non-classic TCPs, if we have a classic TPP for the seat then we don't need to project anything
  if (isTppSet(seat.node.tcpVotesCurrent, natPartyIndex)) return;

  auto convertPartyId = [this, &seat](int partyId) {
    return partyId == seat.liveIndependentPartyIndex ? run.indPartyIndex : partyId;
  };

  auto it = seat.node.tcpVotesCurrent.begin();
  int firstPartyId = it->first;
  int secondPartyId = std::next(it)->first;
  if (isMajorParty(firstPartyId, natPartyIndex)) {
    std::swap(firstPartyId, secondPartyId);
  }
  bool fullComparisonAvailable = booth.node.totalTcpVotesPrevious() > 0
    && booth.node.tcpVotesPrevious.contains(firstPartyId)
    && booth.node.tcpVotesPrevious.contains(secondPartyId);
  int sharedPreviousPartyId = InvalidPartyIndex;
  if (!fullComparisonAvailable
    && booth.node.tcpVotesPrevious.size() == 2
    && booth.node.totalTcpVotesPrevious() > 0) {
    bool const firstPartyShared =
      booth.node.tcpVotesPrevious.contains(firstPartyId);
    bool const secondPartyShared =
      booth.node.tcpVotesPrevious.contains(secondPartyId);
    if (firstPartyShared != secondPartyShared) {
      sharedPreviousPartyId = firstPartyShared ? firstPartyId : secondPartyId;
    }
  }
  bool const partialComparisonAvailable =
    sharedPreviousPartyId != InvalidPartyIndex;

  bool cantProject = false;
  if (booth.node.totalTcpVotesCurrent()) {
    // map from party index to vote count (as a float)
    auto tcpVotesProjected = std::map<int, double>();
    for (auto const& [partyId, votes] : booth.node.tcpVotesCurrent) { 
      int effectivePartyId = convertPartyId(partyId);
      tcpVotesProjected[effectivePartyId] += static_cast<double>(votes);
    }
    int const effectiveFirstPartyId = convertPartyId(firstPartyId);
    int const effectiveSecondPartyId = convertPartyId(secondPartyId);
    if (effectiveFirstPartyId == effectiveSecondPartyId
      || !tcpVotesProjected.contains(effectiveFirstPartyId)
      || !tcpVotesProjected.contains(effectiveSecondPartyId)) {
      throw std::runtime_error(
        "Current TCP does not contain two distinct mapped candidates for booth "
        + booth.name + ".");
    }
    if (auto revised = revisedBoothTcp(booth,firstPartyId,secondPartyId,
        createRandomVariation ? variabilityNormal(0,1,boothIndex,0,uint32_t(VariabilityTag::RevisedTcpTransfers)) : 0)) {
      // The same original-batch correction applies to independent/minor TCPs.
      // New FP voters remain a separate pool, using the existing future-primary
      // mixture for declaration services and the booth share for ordinary votes.
      double target = turnoutPairTarget(boothIndex);
      double futureVariation = createRandomVariation ? variabilityNormal(0,
        double(7+12*std::exp(-revised->votes*.0001)),boothIndex,0,uint32_t(VariabilityTag::NonOrdinaryTcp))/25 : 0;
      // Declaration arrivals use the same preference-only variation as an
      // unrevised account below. Even a one-vote FP correction must not change
      // the uncertainty model for all future voters. The revision's own
      // uncertain transfers are already included in revised->first.
      double futureShare = revised->first/revised->votes;
      if (booth.receivesFpBatches())
        futureShare = LiveNewVotes::nonClassicFirstShare(booth.futureFpShares,
          pairPreferenceFlows(booth,firstPartyId,secondPartyId),
          booth.preferenceEvidence,firstPartyId,secondPartyId,futureVariation);
      else if (createRandomVariation)
        futureShare = LivePartialCount::inverseLogOdds(
          LivePartialCount::logOdds(futureShare)+futureVariation);
      double first = revised->first+std::max(0.0,target-revised->votes)*futureShare;
      tcpVotesProjected = {{effectiveFirstPartyId,double(first)},{effectiveSecondPartyId,double(target-first)}};
      booth.node.tcpCompletion = double(std::clamp((revised->votes-revised->uncertainVotes())/target,0.0,1.0));
      booth.node.tcpConfidence = booth.node.tcpCompletion;
      if (createRandomVariation) booth.node.tempTcpVotesProjected = std::move(tcpVotesProjected);
      else booth.node.tcpVotesProjected = std::move(tcpVotesProjected);
      return;
    }
    // Ordinary results are usually complete, but an accepted partial TCP still
    // needs preferences on the FP votes already reported. Complete ordinary
    // pairs keep the existing cheap path during reduced preparation.
    if (booth.receivesFpBatches()
      || (booth.node.totalTcpVotesCurrent() < booth.node.totalFpVotesCurrent())) {
      double const confidenceScale = booth.voteType == Results2::VoteType::Ordinary
        ? std::max(fullComparisonAvailable ? 1.0 : 0.2, booth.node.tcpConfidence) : 1.0;
      double currentTotalVotesProjected = std::accumulate(tcpVotesProjected.begin(), tcpVotesProjected.end(), 0.0,
        [](double sum, const auto& pair) { return sum + pair.second; });
      double const expectedTotalVotes = turnoutPairTarget(boothIndex);
      // The turnout target includes missing preferences on counted FP as well
      // as genuinely new FP votes. Allocate their estimates without changing
      // either candidate's published TCP count.
      double totalAdditionalVotes = std::max(0.0, expectedTotalVotes - currentTotalVotesProjected);
      double stdDev = 7.0 + 12.0 * std::exp(-static_cast<double>(currentTotalVotesProjected) * 0.0001);

      double random = variabilityNormal(0.0, stdDev, boothIndex, 0 /* no party id required */, uint32_t(VariabilityTag::NonOrdinaryTcp));
      double projectionDifference = createRandomVariation ? random : 0.0;
      int const rawFirst = firstPartyId, rawSecond = secondPartyId;
      if (firstPartyId == seat.liveIndependentPartyIndex) firstPartyId = run.indPartyIndex;
      if (secondPartyId == seat.liveIndependentPartyIndex) secondPartyId = run.indPartyIndex;
      if (optionalPreferential && booth.voteType == Results2::VoteType::Postal) {
        // The legacy continuing-vote extrapolation still needs this adjustment.
        // Compulsory declaration pairs receive it through future FP instead.
        double adjustment = 2.0; // late-arriving postals are generally less friendly to Coalition than early postals
        if (firstPartyId == natPartyIndex || firstPartyId == 1) {
          // But only if other party is less right than the Coalition themselves
          if (secondPartyId > 0 && project.parties().viewByIndex(secondPartyId).ideology < 3) {
            projectionDifference -= adjustment;
          }
        } else if (secondPartyId == natPartyIndex || secondPartyId == 1) {
          if (firstPartyId > 0 && project.parties().viewByIndex(firstPartyId).ideology < 3) {
            projectionDifference += adjustment;
          }
        }
      }
      // Normally the pair and FP report together. If preferences lag, keep
      // their already counted candidates fixed and infer only the unfinished
      // FP cohort using the seat's non-classic flow and local batch evidence.
      // Compulsory declaration arrivals use the shared future FP mixture;
      // continuing-vote extrapolation retains the existing OPV behaviour.
      double pending = std::max(0.0,double(booth.node.totalFpVotesCurrent())-currentTotalVotesProjected);
      double countedShare = tcpVotesProjected.at(firstPartyId)/currentTotalVotesProjected;
      double unfinishedFirst = optionalPreferential ? pending*countedShare :
        LivePartialCount::pendingFirst(booth.node.fpVotesCurrent,booth.node.tcpVotesCurrent,
          pairPreferenceFlows(booth,rawFirst,rawSecond),0,booth.preferenceEvidence,rawFirst,rawSecond,
          createRandomVariation ? random/25 : 0);
      double futureShare = LivePartialCount::inverseLogOdds(
        LivePartialCount::logOdds(countedShare)+projectionDifference/25);
      if (!optionalPreferential && booth.receivesFpBatches()) {
        // Non-classic finalists keep their existing seat preference prior,
        // but their new voters share the very same projected primary mix.
        // The retained cohort adjusts that prior once, with the standard small-
        // sample weight. Its pending-preference allocation above stays separate.
        futureShare = LiveNewVotes::nonClassicFirstShare(booth.futureFpShares,
          pairPreferenceFlows(booth,rawFirst,rawSecond),booth.preferenceEvidence,
          rawFirst,rawSecond,createRandomVariation ? random/25 : 0);
      }
      double additionalPartyOneVotes = double(unfinishedFirst+(totalAdditionalVotes-pending)*futureShare);
      tcpVotesProjected[firstPartyId] += additionalPartyOneVotes;
      tcpVotesProjected[secondPartyId] += totalAdditionalVotes - additionalPartyOneVotes;
      booth.node.tcpCompletion = std::clamp(currentTotalVotesProjected / expectedTotalVotes, 0.0, 1.0);
      booth.node.tcpConfidence = booth.node.tcpCompletion * confidenceScale;
    }
    else {
      booth.node.tcpConfidence = std::max(fullComparisonAvailable ? 1.0 : 0.2, booth.node.tcpConfidence);
    }
    if (createRandomVariation) {
      booth.node.tempTcpVotesProjected = tcpVotesProjected;
    } else {
      booth.node.tcpVotesProjected = tcpVotesProjected;
    }
  }
  else if (seat.node.totalTcpVotesCurrent()) {
    // Note this present code may have an issue if the results output
    // does not record TCP candidates for booths that don't have a TCP count yet
    // Not an issue for AEC, but needs to be checked for other elections
    // Make sure the major party is always in 2nd position
    // Do all methods of estimating the TCP and select the one with most confidence
    constexpr int NumMethods = 4;
    std::array<double, NumMethods> methodConfidence = { 0.0, 0.0, 0.0, 0.0 };
    std::array<double, NumMethods> tcpFirst = { 0.0, 0.0, 0.0, 0.0 };
    std::array<double, NumMethods> tcpSecond = { 0.0, 0.0, 0.0, 0.0 };
    // A large historical booth can help constrain preferences when its TCP
    // has the same pairing. A different pair cannot narrow the
    // spread of an estimate based on first preferences and the pooled current
    // flow. Treat it like missing history for the flow estimates here. The
    // separate shared-finalist swing method can still use it before FP arrives.
    double const comparableHistoryVotes =
      fullComparisonAvailable ? static_cast<double>(booth.node.totalVotesPrevious()) : 0.0;
    const double fpTotalCurrent = booth.node.totalFpVotesCurrent();
    auto const& projectedFp = createRandomVariation ? booth.node.tempFpVotesProjected : booth.node.fpVotesProjected;
    double const fpTotalProjected = std::accumulate(projectedFp.begin(),projectedFp.end(),0.0,
      [](double sum, auto const& row) { return sum+row.second; });
    double const currentVoteTarget = turnoutFpTarget(boothIndex);
    bool const currentFpPairAvailable = fpTotalCurrent > 0.0
      && booth.node.fpVotesCurrent.contains(firstPartyId)
      && booth.node.fpVotesCurrent.contains(secondPartyId);
    bool const projectedFpPairAvailable = fpTotalProjected > 0.0
      && projectedFp.contains(convertPartyId(firstPartyId))
      && projectedFp.contains(convertPartyId(secondPartyId));
    if (
      seat.tcpFocusPartyIndex.has_value() && seat.tcpFocusPartyPrefFlow.has_value()
      && seat.tcpFocusPartyConfidence.value_or(0.0) > 0.0
      && (projectedFpPairAvailable || (booth.voteType == Results2::VoteType::Ordinary && currentFpPairAvailable))
    ) {
      // We have a preference flow estimate for the seat, use that to project
      // from the known first preference votes or (with less confidence) projected first preference votes
      int focusParty = seat.tcpFocusPartyIndex.value() == firstPartyId ? firstPartyId : secondPartyId;
      int otherParty = focusParty == firstPartyId ? secondPartyId : firstPartyId;
      // A declaration service's projected FP includes its separately blended
      // additions. Using current FP and scaling it to turnout would reintroduce
      // immediate extrapolation of the first tiny batch.
      bool const useCurrentFp = currentFpPairAvailable && booth.voteType == Results2::VoteType::Ordinary;
      double boothPrefs = useCurrentFp ?
        fpTotalCurrent - booth.node.fpVotesCurrent.at(focusParty) - booth.node.fpVotesCurrent.at(otherParty) :
        fpTotalProjected - projectedFp.at(convertPartyId(focusParty)) - projectedFp.at(convertPartyId(otherParty));
      double preferenceFlow = booth.returningIndependentFocusFlow.value_or(*seat.tcpFocusPartyPrefFlow);
      if (createRandomVariation) {
        // Vary the fraction of the non-finalist preference pool flowing to
        // the focus party, in percentage points before the bounded transform.
        // The spread grows with weak seat-wide evidence and with a small or
        // missing comparable booth count. Turnout supplies the booth size.
        double const historicalUncertainty = 10.0 *
          std::min(std::exp(-comparableHistoryVotes * 0.002), 2.0);
        double const pooledFlowUncertainty =
          1.5 * std::clamp(1.0 / std::sqrt(seat.tcpFocusPartyConfidence.value()), 1.0, 20.0);
        double const stdDev = 4.0 + historicalUncertainty + pooledFlowUncertainty;
        double random = variabilityNormal(0.0, stdDev, boothIndex, RandomGenerator::combinePartyIds(firstPartyId, secondPartyId), uint32_t(VariabilityTag::PreferenceFlow));
        preferenceFlow = basicTransformedSwing(preferenceFlow, random);
      }
      double boothFocusPartyPrefs = boothPrefs * preferenceFlow * 0.01;
      double boothFocusPartyFpVotes = useCurrentFp ?
        static_cast<double>(booth.node.fpVotesCurrent.at(focusParty)) :
        projectedFp.at(convertPartyId(focusParty));
      double boothFocusPartyTcpVotes = boothFocusPartyFpVotes + boothFocusPartyPrefs;
      double boothOtherPartyTcpVotes = useCurrentFp ?
        fpTotalCurrent - boothFocusPartyTcpVotes : fpTotalProjected - boothFocusPartyTcpVotes;
      double firstTcp = focusParty == firstPartyId ? boothFocusPartyTcpVotes : boothOtherPartyTcpVotes;
      double secondTcp = focusParty == firstPartyId ? boothOtherPartyTcpVotes : boothFocusPartyTcpVotes;
      double const fpTotalUsed = useCurrentFp ? fpTotalCurrent : fpTotalProjected;
      double targetRatio = currentVoteTarget / fpTotalUsed;
      methodConfidence[0] = std::sqrt(seat.tcpFocusPartyConfidence.value())
        * (useCurrentFp ? 0.5 : 0.2);
      tcpFirst[0] = firstTcp * targetRatio;
      tcpSecond[0] = secondTcp * targetRatio;

    }
    if (fullComparisonAvailable) {
      // We either don't have first preference data for this booth yet, or we don't have a preference flow estimate for the seat
      // We  *do* have a match between the current TCP count for the seat and the previous TCP count for the booth
      // So we can calculate the existing swing across the seat and project to this booth
      // TODO: need to add extra checks if the booth was previously in a different seat
      // (won't affect independents since they're counted separately at this stage but could affect e.g. Wills)
      double weightedSwing = 0.0;
      double summedWeight = 0.0;
      double untaperedWeight = 0.0;
      bool prefFlowAvailable = seat.tcpFocusPartyIndex.has_value() && seat.tcpFocusPartyPrefFlow.has_value()
        && seat.tcpFocusPartyConfidence.value_or(0.0) > 0.0;
      for (auto const& otherBoothIndex : seat.booths) {
        // Need to find the existing TCP swing for the seat, average swings across the seat
        // and then project to the booth
        // TODO: for booths with an fp recorded, estimate a tcp from that instead based on preference flows
        // in confirmed booths and weight according to the confidence in each metric
        auto const& otherBooth = readBooths().at(otherBoothIndex);
        if (otherBooth.node.tcpSwings.contains(firstPartyId)
          && otherBooth.node.tcpSwings.contains(secondPartyId)
          && otherBooth.node.totalTcpVotesCurrent() > 0
        ) {
          // This booth is a valid comparison
          double swing = otherBooth.node.tcpSwings.at(firstPartyId);
          double weight = static_cast<double>(otherBooth.node.totalFpVotesCurrent());
          untaperedWeight += weight;
          weight *= otherBooth.ppvcTransferWeight;
          weightedSwing += swing * weight;
          summedWeight += weight;
        }
        else if (otherBooth.node.fpSwings.size() > 0 && prefFlowAvailable) {
          /* calculate estimate for tcp swing and add it at a lower weight */
          int focusParty = seat.tcpFocusPartyIndex.value();
          if (otherBooth.node.fpSwings.contains(firstPartyId) && otherBooth.node.fpSwings.contains(secondPartyId)) {
            double fpSwingFirst = otherBooth.node.fpSwings.at(firstPartyId);
            double fpSwingSecond = otherBooth.node.fpSwings.at(secondPartyId);
            double fpSwingPrefs = -fpSwingFirst - fpSwingSecond;
            double preferenceFlow = firstPartyId == focusParty ? seat.tcpFocusPartyPrefFlow.value() : 100.0 - seat.tcpFocusPartyPrefFlow.value();
            double estimatedTcpSwing = (fpSwingFirst - fpSwingSecond) * 0.5 + fpSwingPrefs * (preferenceFlow * 0.01 - 0.5);
            double topTwoProportion = 0.01 * ( otherBooth.node.fpSharesPercent().at(firstPartyId) + otherBooth.node.fpSharesPercent().at(secondPartyId));
            double weight = static_cast<double>(otherBooth.node.totalFpVotesCurrent()) * topTwoProportion * topTwoProportion;
            untaperedWeight += weight;
            weight *= otherBooth.ppvcTransferWeight;
            weightedSwing += estimatedTcpSwing * weight;
            summedWeight += weight;
          }
        }
      }

      if (summedWeight > 0.0) {
        double averageSwing = weightedSwing / summedWeight;
        if (createRandomVariation) {
          // Remaining preference composition is less certain when the
          // supporting booth is small. Its total stays in the turnout account.
          double stdDev = 5.0 + 9.0 * std::exp(-static_cast<double>(booth.node.totalVotesPrevious()) * 0.0001);
          double random = variabilityNormal(0.0, stdDev, boothIndex, RandomGenerator::combinePartyIds(firstPartyId, secondPartyId), uint32_t(VariabilityTag::TcpSwing));
          averageSwing += random;
        }
        double tcpTransformedSharePrevious = transformVoteShare(std::clamp(
          double(booth.node.tcpVotesPrevious.at(firstPartyId)) /
            double(booth.node.totalTcpVotesPrevious()) * 100.0,
          0.01, 99.99));
        double tcpTransformedEstimateCurrent = tcpTransformedSharePrevious + averageSwing;
        double tcpEstimateCurrent = detransformVoteShare(tcpTransformedEstimateCurrent) * currentVoteTarget * 0.01;
        // With only one reporting centre, its weight cancels in the mean.
        // Also discount how strongly this method competes with other ones.
        methodConfidence[1] = 0.01 * summedWeight / untaperedWeight;
        tcpFirst[1] = tcpEstimateCurrent;
        tcpSecond[1] = currentVoteTarget - tcpEstimateCurrent;
      } else {
        // As a last resort use project the vote shares directly (without any kind of swing)
        // Can happen if the only booths reporting TCP data had a different TCP last time or are new.
        // Example case: 2025 Grayndler at 18:50 on election night
        for (auto const& [partyId, votes] : seat.node.tcpVotesCurrent) {
          double tcpProportionCurrent = double(votes) / double(seat.node.totalTcpVotesCurrent());
          double tcpEstimateCurrent = tcpProportionCurrent * currentVoteTarget;
          methodConfidence[1] = 0.001;
          if (partyId == firstPartyId) tcpFirst[1] = tcpEstimateCurrent;
          else if (partyId == secondPartyId) tcpSecond[1] = tcpEstimateCurrent;
        }
      }
    }
    if (partialComparisonAvailable && !fpTotalCurrent) {
      // We have some TCP data for the seat but (a) no FP data for this booth yet and 
      // (b) exactly one current TCP party was also in this booth's previous TCP.
      // Anchor the comparison on that shared party; it need not be a major party.
      auto previousOpponent = std::find_if(
        booth.node.tcpVotesPrevious.begin(),
        booth.node.tcpVotesPrevious.end(),
        [sharedPreviousPartyId](auto const& partyVotes) {
          return partyVotes.first != sharedPreviousPartyId;
        });
      if (previousOpponent == booth.node.tcpVotesPrevious.end()) {
        throw std::runtime_error(
          "Could not identify the previous TCP opponent for booth "
          + booth.name + ".");
      }
      int const previousOpponentId = previousOpponent->first;
      LivePartialCount::SharedFinalistTcpEvidence comparison;

      for (auto const& otherBoothIndex : seat.booths) {
        // Compare the shared finalist against its previous opponent.
        auto const& otherBooth = readBooths().at(otherBoothIndex);
        double swing = 0.0;
        double weight = 0.0;
        if (otherBooth.node.tcpVotesCurrent.contains(firstPartyId)
          && otherBooth.node.tcpVotesCurrent.contains(secondPartyId)
          && otherBooth.node.tcpVotesPrevious.contains(sharedPreviousPartyId)
          && otherBooth.node.tcpVotesPrevious.contains(previousOpponentId)
          && otherBooth.node.totalTcpVotesCurrent() > 0
          && otherBooth.node.totalTcpVotesPrevious() > 0
        ) {
          // This booth is a valid comparison
          double previousSharedShare = transformVoteShare(std::clamp(
            double(otherBooth.node.tcpVotesPrevious.at(sharedPreviousPartyId)) /
              double(otherBooth.node.totalTcpVotesPrevious()) * 100.0,
            0.01, 99.99));
          double currentSharedShare = transformVoteShare(std::clamp(
            double(otherBooth.node.tcpVotesCurrent.at(sharedPreviousPartyId)) /
              double(otherBooth.node.totalTcpVotesCurrent()) * 100.0,
            0.01, 99.99));
          swing = currentSharedShare - previousSharedShare;
          weight = static_cast<double>(otherBooth.node.totalVotesPrevious()) * otherBooth.node.relevanceModifier;
        }
        // Include every location's expected size even when its TCP has not
        // arrived or its old pair cannot be compared. Restricting this total
        // to reporting booths makes one small result look like full coverage.
        comparison.addBooth(otherBooth.node.totalFpVotesProjected(), swing, weight);
      }
      if (comparison.available()) {
        double averageSwing = comparison.meanSwing();
        if (createRandomVariation) {
          // Remaining preference composition is less certain when the
          // supporting booth is small. Its total stays in the turnout account.
          double stdDev = 7.0 + 12.0 * std::exp(-static_cast<double>(booth.node.totalVotesPrevious()) * 0.0001);
          double random = variabilityNormal(0.0, stdDev, boothIndex, RandomGenerator::combinePartyIds(firstPartyId, secondPartyId), uint32_t(VariabilityTag::TcpSwingDifferentCandidate));
          averageSwing += random;
        }
        if (booth.voteType == Results2::VoteType::Postal
          && isMajorParty(sharedPreviousPartyId, natPartyIndex)) {
          // Rough approximation for a new non-major opponent generally doing
          // worse on postals. Do not impose it on two non-major finalists.
          averageSwing -= 5.0;
        }
        double tcpTransformedSharePrevious = transformVoteShare(std::clamp(
          double(booth.node.tcpVotesPrevious.at(sharedPreviousPartyId)) /
            double(booth.node.totalTcpVotesPrevious()) * 100.0,
          0.01, 99.99));
        double tcpTransformedEstimateCurrent = tcpTransformedSharePrevious + averageSwing;
        double tcpEstimateCurrent = detransformVoteShare(tcpTransformedEstimateCurrent) * currentVoteTarget * 0.01;
        methodConfidence[2] = comparison.confidence();
        if (sharedPreviousPartyId == firstPartyId) {
          tcpFirst[2] = tcpEstimateCurrent;
          tcpSecond[2] = currentVoteTarget - tcpEstimateCurrent;
        }
        else {
          tcpFirst[2] = currentVoteTarget - tcpEstimateCurrent;
          tcpSecond[2] = tcpEstimateCurrent;
        }
      }
    }
    if (currentVoteTarget > 0.0
      && (currentFpPairAvailable || projectedFpPairAvailable)) {
      // As a last resort, if we have FP data, use a 50% pref flow by default
      // Maybe refine this using preference guesses later
      // But for now it should prevent booth TCPs from being completely unassigned
      bool const useCurrentFp = currentFpPairAvailable;
      double boothPrefs = useCurrentFp ?
        fpTotalCurrent - booth.node.fpVotesCurrent.at(firstPartyId) - booth.node.fpVotesCurrent.at(secondPartyId) :
        fpTotalProjected - projectedFp.at(convertPartyId(firstPartyId)) - projectedFp.at(convertPartyId(secondPartyId));
      double preferenceFlow = 50.0;
      if (createRandomVariation) {
        // Use a conservative composition error for an unfinished booth.
        // This varies its party shares; the turnout component owns its size.
        double const stdDev = 32.0 + 10.0 * std::exp(-comparableHistoryVotes * 0.0001);
        double random = variabilityNormal(0.0, stdDev, boothIndex, RandomGenerator::combinePartyIds(firstPartyId, secondPartyId), uint32_t(VariabilityTag::PreferenceFlow));
        preferenceFlow = basicTransformedSwing(preferenceFlow, random);
      }
      double boothFirstPartyPrefs = boothPrefs * preferenceFlow * 0.01;
      double boothFirstPartyFpVotes = useCurrentFp ?
        static_cast<double>(booth.node.fpVotesCurrent.at(firstPartyId)) :
        projectedFp.at(convertPartyId(firstPartyId));
      double boothFirstPartyTcpVotes = boothFirstPartyFpVotes + boothFirstPartyPrefs;
      double boothSecondPartyTcpVotes = useCurrentFp ?
        fpTotalCurrent - boothFirstPartyTcpVotes : fpTotalProjected - boothFirstPartyTcpVotes;
      double targetRatio = currentVoteTarget / (useCurrentFp ? fpTotalCurrent : fpTotalProjected);
      methodConfidence[3] = 0.0001;
      tcpFirst[3] = boothFirstPartyTcpVotes * targetRatio;
      tcpSecond[3] = boothSecondPartyTcpVotes * targetRatio;
    }

    double firstPartyWeighted = 0.0;
    double secondPartyWeighted = 0.0;
    double totalWeight = 0.0;
    double highestConfidence = 0.0;
    // The weighted blend is intentional: disagreement can support an
    // intermediate estimate rather than automatically reducing confidence.
    // Revisit how confidence should reflect disagreement when this path is
    // calibrated against a wider set of non-classic contests.
    for (int method = 0; method < NumMethods; ++method) {
      firstPartyWeighted += tcpFirst[method] * methodConfidence[method];
      secondPartyWeighted += tcpSecond[method] * methodConfidence[method];
      totalWeight += methodConfidence[method];
      highestConfidence = std::max(highestConfidence, methodConfidence[method]);
    }

    if (totalWeight > 0.0 && highestConfidence > 0.0) {
      double estimatedFirstParty = firstPartyWeighted / totalWeight;
      double estimatedSecondParty = secondPartyWeighted / totalWeight;
      if (!std::isfinite(estimatedFirstParty)
        || !std::isfinite(estimatedSecondParty)
        || estimatedFirstParty < 0.0 || estimatedSecondParty < 0.0) {
        throw std::runtime_error(
          "Invalid TCP projection for booth " + booth.name + ".");
      }
      if (createRandomVariation) {
        booth.node.tempTcpVotesProjected[convertPartyId(firstPartyId)] = estimatedFirstParty;
        booth.node.tempTcpVotesProjected[convertPartyId(secondPartyId)] = estimatedSecondParty;
      }
      else {
        booth.node.tcpVotesProjected[convertPartyId(firstPartyId)] = estimatedFirstParty;
        booth.node.tcpVotesProjected[convertPartyId(secondPartyId)] = estimatedSecondParty;
        booth.node.tcpConfidence = highestConfidence;
      }

    }
    else {
      cantProject = true;
    }
  }
  else {
    // If we don't have any TCP data in the seat at all, don't project anything,
    // the simulation will default to fp-based estimates in any case.
  }

  if (cantProject) {
    // TODO: If we couldn't project anything because there were no matches,
    // then just use the TCP shares directly and assign low confidence
  }
}

bool Election::usesUnmatchedFpTpp(Booth const& booth) const {
  // Historical booths retain their existing swing-based projection. A new
  // physical booth (including PPVC) with neither measured nor inferred previous
  // TPP instead supplies an absolute estimate from its received primaries.
  // Declarations already use their separate received/future vote account;
  // actual classic TCP and OPV exhaustion keep their established paths.
  return !optionalPreferential && booth.voteType == Results2::VoteType::Ordinary
    && !booth.node.tppSharePrevious && booth.node.totalFpVotesCurrent() > 0
    && booth.tppCount(natPartyIndex).empty();
}

double Election::projectUnmatchedBoothTpp(int boothIndex, double futureShare,
  double preferenceVariation) const {
  auto const& booth = readBooths().at(boothIndex);
  int coalition = coalitionFinalist(booth);
  // Use the same flow corrections as estimateBoothTpp, but allocate the exact
  // FP counts rather than smoothed primary shares so major-party votes remain
  // hard lower bounds. Variation is a log-odds shift of preference rates only.
  double offset = booth.node.totalTcpVotesCurrent() == 0 && booth.preferenceEvidence
    ? futurePreferenceOffset(booth,0,coalition) : preferencePriorOffset(booth);
  return LivePartialCount::projectFpOnly(booth.node.fpVotesCurrent,
    classicPreferenceFlows(booth,coalition),offset+preferenceVariation,
    turnoutFpTarget(boothIndex),futureShare);
}

// Opening Labor TPP on the working log-odds scale. Use a matching historical
// TCP and the district's forecast swing wherever possible. Otherwise use the
// district opening estimate, or the centre-specific estimate for a named EVC.
double Election::openingBoothTpp(Booth const& booth) const {
  if (booth.evcDistrictAccount >= 0) return 25*LivePartialCount::logOdds(booth.evcOpeningTpp);
  double const previous = booth.node.totalTcpVotesPrevious();
  if (previous > 0. && isTppSet(booth.node.tcpVotesPrevious,natPartyIndex))
    return transformVoteShare(double(booth.node.tcpVotesPrevious.at(0))/previous*100.)
      + booth.node.tppSwingBaseline.value_or(0.);
  return seats[booth.parentSeatId].node.tppShareBaseline.value_or(0.);
}

void Election::recomposeBoothTppVotes(bool allowCurrentData, int boothIndex) {
  auto& booth = preparationBooths().at(boothIndex);
  if (turnoutFpTarget(boothIndex) == 0) {
    if (createRandomVariation) booth.node.tempTppVotesProjected = {{0, 0.0}, {1, 0.0}};
    else {
      booth.node.tppVotesProjected = {{0, 0.0}, {1, 0.0}};
      booth.tppVotesEstimated = {{0, 0.0}, {1, 0.0}};
    }
    return;
  }
  if (allowCurrentData && booth.receivesFpBatches() && !optionalPreferential) {
    auto projected = projectDeclarationTpp(boothIndex);
    if (createRandomVariation) booth.node.tempTppVotesProjected = std::move(projected);
    else booth.node.tppVotesProjected = std::move(projected);
    return;
  }
  bool dataExists = allowCurrentData && !booth.tppCount(natPartyIndex).empty();
  // Do this last section even if there is a known TPP count, so that we can compare and calculate a bias
  // If we don't have an actual TCP count, just make an estimate based on observed deviations
  // Even if the seat doesn't end up using TPP, this will still be used to estimate the fp votes
  // and the actual TCP will come from fp-based estimates in the simulation.
  double const currentVoteTarget = turnoutFpTarget(boothIndex);
  std::map<int, double> tempTppVotesProjected;
  double deviation = 0.0;
  if (allowCurrentData) {
    if (dataExists) {
      // When we have a non-classic TCP seat, there isn't a booth or seat TPP deviation
      // so when we want to calibrate them to the known-TPP data, we shouldn't use that either,
      // only the regional and election-level TPP
      auto const& seat = seats[booth.parentSeatId];
      auto const& region = largeRegions[seat.parentRegionIndex];
      auto const& thisAndParents = getThisAndParents(region);
      for (auto const& parent : thisAndParents) {
        deviation += parent->specificTppDeviation.value_or(0.0);
      }
    }
    else {
      auto const& thisAndParents = getThisAndParents(booth);
      for (auto const& parent : thisAndParents) {
        deviation += parent->specificTppDeviation.value_or(0.0);
      }
    }
  }
  double variation = 0.0;
  if (createRandomVariation) {
    // Allow greater composition uncertainty for smaller unfinished booths;
    // this response leaves their turnout targets unchanged.
    double stdDev = 4.5 + 7.0 * std::exp(-static_cast<double>(booth.node.totalVotesPrevious()) * 0.0001);
    variation = variabilityNormal(0.0, stdDev, boothIndex, 0, uint32_t(VariabilityTag::BoothProjectionTpp));
    deviation += variation;
  }
  // Apply biases for this booth type and vote type
  if (allowCurrentData && booth.voteType == Results2::VoteType::Ordinary && boothTypeTppBiases.contains(booth.boothType)) {
    deviation += boothTypeTppBiases.at(booth.boothType);
  }
  if (allowCurrentData && voteTypeTppBiases.contains(booth.voteType)) {
    deviation += voteTypeTppBiases.at(booth.voteType);
  }
  double newAlpShare = openingBoothTpp(booth) + deviation;
  // The turnout account varies continuously; reaching an arbitrary completion
  // percentage must not discard its remaining-vote allowance.
  double totalEstimate = currentVoteTarget;
  // Ordinary shares allocate the turnout target proportionally. A tiny
  // historical category can legitimately have all its votes for one party,
  // giving an exact 0% or 100% transformed-share endpoint. Convert the share
  // to a fraction first so rounding cannot allocate more than the target and
  // leave a negative Coalition remainder. This changes no preference or turnout
  // assumption; the validation below still rejects genuinely invalid counts.
  double newAlpVotes = votesFromPercentage(detransformVoteShare(newAlpShare),totalEstimate);
  if (allowCurrentData && usesUnmatchedFpTpp(booth)) {
    // The baseline/deviation share remains useful for genuinely unreported
    // voters. It must not replace the FP evidence from an unmatched booth:
    // once all its FP is in, the entire account comes from those primaries and
    // estimated preferences, even if that differs sharply from the seat prior.
    newAlpVotes = double(projectUnmatchedBoothTpp(boothIndex,
      newAlpVotes/totalEstimate,variation/25.0));
  }
  tempTppVotesProjected[0] = newAlpVotes;
  int coalitionPartyId = 1;
  tempTppVotesProjected[coalitionPartyId] = totalEstimate - newAlpVotes;

  for (auto const& [partyId, votes] : tempTppVotesProjected) {
    if (!std::isfinite(votes) || votes < 0.0) {
      std::ostringstream message;
      message << std::setprecision(17) << "Invalid TPP projection for "
        << seats.at(booth.parentSeatId).name << " / " << booth.name
        << ": party " << partyId << " has " << votes
        << " votes; expected total " << totalEstimate << ".";
      throw std::runtime_error(message.str());
    }
  }
  if (dataExists) {
    auto projected = projectCountedTpp(boothIndex,newAlpVotes/totalEstimate);
    if (createRandomVariation) booth.node.tempTppVotesProjected = std::move(projected);
    else booth.node.tppVotesProjected = std::move(projected);
  }
  if (createRandomVariation) {
    if (!dataExists) booth.node.tempTppVotesProjected = tempTppVotesProjected;
  } else {
    if (!dataExists) {
      booth.node.tppVotesProjected = tempTppVotesProjected;
    }
    else { // dataExists
      booth.tppVotesEstimated = tempTppVotesProjected;
    }
  }
}

void Election::prepareTppProjectionSensitivities() {
  // Composition can be refreshed more than once before variability is ready.
  // Collect category exposure once from the final accounts, outside that flow.
  for (int seatIndex = 0; seatIndex < int(seats.size()); ++seatIndex)
    prepareSeatTppProjectionSensitivities(seatIndex);
}

void Election::prepareSeatTppProjectionSensitivities(int seatIndex) {
  auto& seat = seats.at(seatIndex);
  std::vector<LiveTppSensitivity::Unit> units;
  units.reserve(seat.booths.size());
  for (int boothIndex : seat.booths) {
    auto const& booth = readBooths().at(boothIndex);
    bool const hasObservedTpp = !booth.tppCount(natPartyIndex).empty();
    // The unmatched booth's received FP estimate no longer moves with a PPVC
    // swing adjustment. Only any genuinely unreported votes retain that
    // category sensitivity; preference uncertainty remains separate.
    double exposedVotes = turnoutFpTarget(boothIndex);
    if (usesUnmatchedFpTpp(booth))
      exposedVotes = std::max(0.0,exposedVotes-double(booth.node.totalFpVotesCurrent()));
    units.push_back({booth.boothType, booth.voteType, exposedVotes, hasObservedTpp});
  }
  auto sensitivity = LiveTppSensitivity::prepare(units, optionalPreferential);
  seat.tppBoothTypeSensitivity = std::move(sensitivity.boothTypes);
  seat.tppVoteTypeSensitivity = std::move(sensitivity.voteTypes);
}

void Election::recomposeSeatFpVotes(int seatIndex) {
  auto const& district = seats[seatIndex];
  if (auto const& final = district.finalResult ? district.finalResult : district.distributionInProgress) {
    seats[seatIndex].node.fpVotesProjected = {final->fp.begin(),final->fp.end()};
    seats[seatIndex].node.fpCompletion = seats[seatIndex].node.fpConfidence = 1;
    return;
  }
  seats[seatIndex].node.fpVotesProjected = std::map<int, double>();
  for (auto const& boothIndex : seats[seatIndex].booths) {
    for (auto const& [partyId, votes] : readBooths()[boothIndex].node.fpVotesProjected) {
      seats[seatIndex].node.fpVotesProjected[partyId] += votes;
    }
  }

  // The turnout account has already assigned the counted ballots in the
  // regular IND slot to this person. Where a booth projection still uses
  // their candidate ID, map those projected votes to the same slot.
  auto& projected = seats[seatIndex].node.fpVotesProjected;
  int const independentId = seats[seatIndex].liveIndependentPartyIndex;
  if (independentId != InvalidPartyIndex && !projected.contains(run.indPartyIndex)) {
    auto independent = projected.find(independentId);
    if (independent != projected.end()) {
      projected.emplace(run.indPartyIndex, independent->second);
      projected.erase(independent);
    }
  }
}

void Election::recomposeSeatTcpVotes(int seatIndex) {
  if (auto const& final = seats[seatIndex].finalResult) {
    auto& n = seats[seatIndex].node;
    n.tcpVotesProjected = {final->tcp.begin(),final->tcp.end()};
    n.tcpShares.clear();
    // A quarter-vote equivalent keeps display log odds finite at a zero end
    // point; the final counted votes and reported percentages stay exact.
    for (auto const& [p,v] : n.tcpVotesProjected)
      n.tcpShares[p] = double(25*std::log((v+.25)/(n.totalTcpVotesProjected()-v+.25)));
    n.tcpCompletion = n.tcpConfidence = 1;
    return;
  }
  seats[seatIndex].node.tcpVotesProjected = std::map<int, double>();
  auto& seatNode = seats[seatIndex].node;
  seatNode.tcpShares.clear();
  seatNode.tcpCompletion = 0.0;
  seatNode.tcpConfidence = 0.0;
  double weightedCompletion = 0.0;
  double weightedConfidence = 0.0;
  double totalWeight = 0.0;
  for (auto const& boothIndex : seats[seatIndex].booths) {
    auto const& boothNode = readBooths()[boothIndex].node;
    double const boothWeight = boothNode.totalFpVotesProjected();
    if (!std::isfinite(boothWeight) || boothWeight < 0.0) {
      throw std::runtime_error(
        "Invalid TCP aggregation weight in seat " + seats[seatIndex].name + ".");
    }
    // Every booth contributes to the denominator. A booth without a usable TCP
    // projection therefore lowers seat completion/confidence rather than being
    // silently omitted from those metrics.
    weightedCompletion += boothNode.tcpCompletion * boothWeight;
    weightedConfidence += boothNode.tcpConfidence * boothWeight;
    totalWeight += boothWeight;
    if (boothNode.tcpVotesProjected.empty()) continue;
    for (auto const& [partyId, votes] : boothNode.tcpVotesProjected) {
      if (!std::isfinite(votes) || votes < 0.0) {
        throw std::runtime_error(
          "Invalid TCP projection in seat " + seats[seatIndex].name + ".");
      }
      seatNode.tcpVotesProjected[partyId] += votes;
    }
  }
  if (seatNode.totalTcpVotesProjected() == 0) return;
  if (totalWeight <= 0.0) {
    throw std::runtime_error(
      "No positive TCP aggregation weight in seat " + seats[seatIndex].name + ".");
  }
  if (seatNode.totalTcpVotesProjected() < seatNode.totalFpVotesProjected() * 0.95) {
    // In some cases (e.g. mismatched declaration vote counts and no ordinary vote counts,
    // such as Griffith 2025 at 2025-05-04 14:02), TCP projections are only done for some
    // booths. Since this can be very unrepresentative, we can't assign any confidence to such
    // cases, but should still record that the votes exist.
    // This fixed comparison assumes compulsory preferential voting. Under OPV,
    // legitimate exhaustion must be separated from genuinely missing booth TCP
    // projections before assigning confidence.
    seatNode.tcpCompletion = weightedCompletion / totalWeight;
    seatNode.tcpConfidence = 0.0;
    return;
  }
  for (auto const& [partyId, votes] : seatNode.tcpVotesProjected) {
    double const share = votes / seatNode.totalTcpVotesProjected() * 100.0;
    seatNode.tcpShares[partyId] = transformVoteShare(
      std::clamp(share, 0.1, 99.9));
  }
  seatNode.tcpCompletion = weightedCompletion / totalWeight;
  seatNode.tcpConfidence = weightedConfidence / totalWeight;
}

void Election::recomposeSeatTppVotes(int seatIndex) {
  if (auto const& final = seats[seatIndex].finalResult; final && !final->tpp.empty()) {
    seats[seatIndex].node.tppVotesProjected = {final->tpp.begin(),final->tpp.end()};
    return;
  }
  // Just collect all the tpp votes from the booths in the seat
  // then convert them in to shares

  seats[seatIndex].node.tppVotesProjected = std::map<int, double>();
  for (auto const& boothIndex : seats[seatIndex].booths) {
    for (auto const& [partyId, votes] : readBooths()[boothIndex].node.tppVotesProjected) {
      seats[seatIndex].node.tppVotesProjected[partyId] += votes;
    }
  }
}

void Election::recomposeLargeRegionFpVotes(int largeRegionIndex) {
  largeRegions[largeRegionIndex].node.fpVotesProjected = std::map<int, double>();
  for (auto const& seatIndex : largeRegions[largeRegionIndex].seats) {
    for (auto const& [partyId, votes] : seats[seatIndex].node.fpVotesProjected) {
      largeRegions[largeRegionIndex].node.fpVotesProjected[partyId] += votes;
    }
  }
}

void Election::recomposeLargeRegionTppVotes(int largeRegionIndex) {
  largeRegions[largeRegionIndex].node.tppVotesProjected = std::map<int, double>();
  for (auto const& seatIndex : largeRegions[largeRegionIndex].seats) {
    for (auto const& [partyId, votes] : seats[seatIndex].node.tppVotesProjected) {
      largeRegions[largeRegionIndex].node.tppVotesProjected[partyId] += votes;
    }
  }
}

void Election::recomposeElectionFpVotes() {
  node.fpVotesProjected = std::map<int, double>();
  for (auto const& largeRegion : largeRegions) {
    for (auto const& [partyId, votes] : largeRegion.node.fpVotesProjected) {
      node.fpVotesProjected[partyId] += votes;
    }
  }
}

void Election::recomposeElectionTppVotes() {
  node.tppVotesProjected = std::map<int, double>();
  for (auto const& largeRegion : largeRegions) {
    for (auto const& [partyId, votes] : largeRegion.node.tppVotesProjected) {
      node.tppVotesProjected[partyId] += votes;
    }
  }
}

static double offsetWeight(double completion, double confidence) {
  // This cubic fade is currently heuristic. It should ideally be calibrated
  // against historical counts once enough suitable snapshots are available.
  if (!std::isfinite(completion) || !std::isfinite(confidence)) {
    throw std::runtime_error("Cannot calculate an offset weight from non-finite evidence.");
  }
  double const evidence = std::clamp(
    std::max(completion, confidence), 0.0, 1.0);
  return std::pow(1.0 - evidence, 3.0);
}

static double offsetWeightFp(LiveV2::Node const& node) {
  return offsetWeight(node.fpCompletion, node.fpConfidence);
}

static double offsetWeightTpp(LiveV2::Node const& node) {
  return offsetWeight(node.tppCompletion, node.tppConfidence);
}

void Election::retainObservedIndependentPooling(Node const& source, std::map<int,double>& finalDeviations) const {
  // For ordinary parties the change in their total projected vote summarizes
  // the shared movement. Independent projections combine distinct campaigns,
  // including seats still inheriting the pooled estimate. Summing those
  // predictions would recycle that inheritance as fresh evidence and undo
  // candidate-specific source weights. Pass the accepted observed movement
  // instead; each seat's local account still uses all its actual counted votes.
  finalDeviations[run.indPartyIndex] = source.specificFpDeviations.contains(run.indPartyIndex)
    ? source.specificFpDeviations.at(run.indPartyIndex) : 0;
}

void Election::determineElectionFinalFpDeviations(bool allowCurrentData) {
  auto const shares = projectedVoteShares(
    node.fpVotesProjected, "Election");
  // now convert to deviations
  for (auto const& [partyId, share] : shares) {
    // TODO: this should be sourced from the simulation report
    double finalDeviation = node.fpSharesBaseline.contains(partyId)
      ? transformVoteShare(std::clamp(share * 100.0, 0.1, 99.9))
        - node.fpSharesBaseline.at(partyId)
      : 0.0;

    if (allowCurrentData) {
      double offset = offsetSpecificFpDeviations.contains(partyId)
        ? offsetSpecificFpDeviations.at(partyId) * offsetWeightFp(node)
        : 0.0;
      finalSpecificFpDeviations[partyId] = finalDeviation - offset;
    } else {
      offsetSpecificFpDeviations[partyId] = finalDeviation;
    }
  }
  if (allowCurrentData) retainObservedIndependentPooling(node,finalSpecificFpDeviations);
}

void Election::determineElectionFinalTppDeviation(bool allowCurrentData) {
  auto const alpShare = projectedTppAlpShare(
    node.tppVotesProjected, "Election");
  if (!alpShare) {
    // No tpp estimations, so don't modify anything at the seat level
    if (allowCurrentData) {
      finalSpecificTppDeviation = 0.0;
    } else {
      offsetSpecificTppDeviation = 0.0;
    }
    return;
  }
  double const finalDeviation = transformVoteShare(
    std::clamp(*alpShare * 100.0, 0.1, 99.9))
    - node.tppShareBaseline.value_or(0.0);
  if (allowCurrentData) {
    // This will eventually be replaced with something a lot more sophisticated,
    // but for now this is a simple way to account for factors that may bias
    // the area's TPP share away from the baseline, such as redistributions, new
    // booths, or expected shifts between vote types.
    // use completion rather than confidence to make sure that complete TPP results
    // in no offset, even if confidence is low due to inability to measure swings
    double offset = offsetSpecificTppDeviation.value_or(0.0) * offsetWeightTpp(node);
    finalSpecificTppDeviation = finalDeviation - offset;
  } else {
    offsetSpecificTppDeviation = finalDeviation;
  }
}

void Election::determineLargeRegionFinalFpDeviations(bool allowCurrentData, int largeRegionIndex) {
  auto const shares = projectedVoteShares(
    largeRegions[largeRegionIndex].node.fpVotesProjected,
    "Region " + largeRegions[largeRegionIndex].name);
  // now convert to deviations
  for (auto const& [partyId, share] : shares) {
    double inheritedDeviation = 0.0;
    if (allowCurrentData) {
      if (finalSpecificFpDeviations.contains(partyId)) {
        inheritedDeviation += finalSpecificFpDeviations.at(partyId);
      }
    }
    double finalDeviation = largeRegions[largeRegionIndex].node.fpSharesBaseline.contains(partyId)
      ? transformVoteShare(std::clamp(share * 100.0, 0.1, 99.9))
        - largeRegions[largeRegionIndex].node.fpSharesBaseline.at(partyId)
        - inheritedDeviation
      : 0.0;
    if (allowCurrentData) {
      double offset = largeRegions[largeRegionIndex].offsetSpecificFpDeviations.contains(partyId)
        ? largeRegions[largeRegionIndex].offsetSpecificFpDeviations.at(partyId) * offsetWeightFp(largeRegions[largeRegionIndex].node)
        : 0.0;
      largeRegions[largeRegionIndex].finalSpecificFpDeviations[partyId] =
        finalDeviation - offset;
    } else {
      largeRegions[largeRegionIndex].offsetSpecificFpDeviations[partyId] =
        finalDeviation;
    }
  }
  if (allowCurrentData) retainObservedIndependentPooling(largeRegions[largeRegionIndex].node,
    largeRegions[largeRegionIndex].finalSpecificFpDeviations);
}

void Election::determineLargeRegionFinalTppDeviation(bool allowCurrentData, int largeRegionIndex) {
  auto& region = largeRegions[largeRegionIndex];
  auto const alpShare = projectedTppAlpShare(
    region.node.tppVotesProjected, "Region " + region.name);
  if (!alpShare) {
    // No tpp estimations, so don't modify anything at the seat level
    if (allowCurrentData) {
      largeRegions[largeRegionIndex].finalSpecificTppDeviation = 0.0;
    } else {
      largeRegions[largeRegionIndex].offsetSpecificTppDeviation = 0.0;
    }
    return;
  }
  double deviation = 0.0;
  if (allowCurrentData) {
    deviation += finalSpecificTppDeviation.value_or(0.0);
  }
  double const finalDeviation = transformVoteShare(
    std::clamp(*alpShare * 100.0, 0.1, 99.9))
    - region.node.tppShareBaseline.value_or(0.0) - deviation;
  if (allowCurrentData) {
    // This will eventually be replaced with something a lot more sophisticated,
    // but for now this is a simple way to account for factors that may bias
    // the seat's TPP share away from the baseline, such as redistributions, new
    // booths, or expected shifts between vote types.
    // use completion rather than confidence to make sure that complete TPP results
    // in no offset, even if confidence is low due to inability to measure swings
    double offset = largeRegions[largeRegionIndex].offsetSpecificTppDeviation.value_or(0.0) * offsetWeightTpp(largeRegions[largeRegionIndex].node);
    largeRegions[largeRegionIndex].finalSpecificTppDeviation = finalDeviation - offset;
  } else {
    largeRegions[largeRegionIndex].offsetSpecificTppDeviation = finalDeviation;
  }
}

void Election::determineSeatFinalFpDeviations(bool allowCurrentData, int seatIndex) {
  auto const shares = projectedVoteShares(
    seats[seatIndex].node.fpVotesProjected,
    "Seat " + seats[seatIndex].name);
  // now convert to deviations
  for (auto const& [partyId, share] : shares) {
    double inheritedDeviation = 0.0;
    if (allowCurrentData) {
      auto const& parentRegion = largeRegions[seats[seatIndex].parentRegionIndex];
      if (parentRegion.finalSpecificFpDeviations.contains(partyId)) {
        inheritedDeviation += parentRegion.finalSpecificFpDeviations.at(partyId);
      }
      if (finalSpecificFpDeviations.contains(partyId)) {
        inheritedDeviation += finalSpecificFpDeviations.at(partyId);
      }
    }
    // Parties absent from the baseline currently receive no live deviation and
    // are filtered from seat information. This prevents unsupported activation,
    // but also means genuinely emerging parties need a separate future pathway.
    double finalDeviation = seats[seatIndex].node.fpSharesBaseline.contains(partyId)
      ? transformVoteShare(std::clamp(share * 100.0, 0.1, 99.9))
        - seats[seatIndex].node.fpSharesBaseline.at(partyId)
        - inheritedDeviation
      : 0.0;
    if (allowCurrentData) {
      double offset = seats[seatIndex].offsetSpecificFpDeviations.contains(partyId)
        ? seats[seatIndex].offsetSpecificFpDeviations.at(partyId) * offsetWeightFp(seats[seatIndex].node)
        : 0.0;
      seats[seatIndex].finalSpecificFpDeviations[partyId] =
        finalDeviation - offset;
    } else {
      seats[seatIndex].offsetSpecificFpDeviations[partyId] = finalDeviation;
    }
  }
}

void Election::determineSeatFinalTppDeviation(bool allowCurrentData, int seatIndex) {
  auto& seat = seats[seatIndex];
  auto const alpShare = projectedTppAlpShare(
    seat.node.tppVotesProjected, "Seat " + seat.name);
  if (!alpShare) {
    // No tpp estimations, so don't modify anything at the seat level
    if (allowCurrentData) {
      seats[seatIndex].finalSpecificTppDeviation = 0.0;
    } else {
      seats[seatIndex].offsetSpecificTppDeviation = 0.0;
    }
    return;
  }
  double inheritedDeviation = 0.0;
  if (allowCurrentData) {
    auto const& parentRegion = largeRegions[seats[seatIndex].parentRegionIndex];
    inheritedDeviation += parentRegion.finalSpecificTppDeviation.value_or(0.0);
    inheritedDeviation += finalSpecificTppDeviation.value_or(0.0);
  }
  double const finalDeviation = transformVoteShare(
    std::clamp(*alpShare * 100.0, 0.1, 99.9))
    - seat.node.tppShareBaseline.value_or(0.0) - inheritedDeviation;
  if (allowCurrentData) {
    // This will eventually be replaced with something a lot more sophisticated,
    // but for now this is a simple way to account for factors that may bias
    // the seat's TPP share away from the baseline, such as redistributions, new
    // booths, or expected shifts between vote types.
    // use completion rather than confidence to make sure that complete TPP results
    // in no offset, even if confidence is low due to inability to measure swings
    double offset = seats[seatIndex].offsetSpecificTppDeviation.value_or(0.0) * offsetWeightTpp(seats[seatIndex].node);
    seats[seatIndex].finalSpecificTppDeviation = finalDeviation - offset;
  } else {
    seats[seatIndex].offsetSpecificTppDeviation = finalDeviation;
  }
}

LiveEstimatedTpp::Unit Election::estimatedTppUnit(int boothIndex) const {
  auto const& booth = readBooths().at(boothIndex);
  auto const& n = booth.node;
  double measured = LivePartialCount::total(booth.tppCount(natPartyIndex));
  if (auto revised = revisedBoothTpp(booth))
    measured = revised->votes-revised->uncertainVotes();
  return {turnoutFpTarget(boothIndex), double(n.totalFpVotesCurrent()),
    measured,
    n.fpConfidence,n.tppCompletion,n.relevanceModifier,
    n.tppDeviation.has_value(),optionalPreferential};
}

void Election::prepareEstimatedTppEvidence() {
  // Freeze the received sources after turnout has supplied the common count
  // denominators. Scenarios vary their finite remaining pools, not whether a
  // feed declared the TCP candidates or which source counts supplied evidence.
  for (auto& seat : seats) {
    seat.estimatedTppEvidence = {};
    if (seat.finalResult && !seat.finalResult->tpp.empty()) {
      // All continuing ballots now have a measured major-party preference.
      // The district account replaces the booth-based evidence once, even
      // when the booths themselves only report a non-classic TCP.
      double const counted = seat.finalResult->tpp.at(0) + seat.finalResult->tpp.at(1);
      seat.estimatedTppEvidence.expectedVotes = counted;
      seat.estimatedTppEvidence.observedEvidenceVotes = counted;
    } else {
      for (int booth : seat.booths) seat.estimatedTppEvidence.add(estimatedTppUnit(booth));
    }
    seat.estimatedTppInfluence = double(seat.estimatedTppEvidence.influence());
  }
}

void LiveV2::Election::calculateTppEstimateBias()
{
  nonClassicTppBiasPercentagePoints = 0.0;
  nonClassicTppBiasConfidence = 0.0;

  std::map<int, double> recordedVotes;
  std::map<int, double> estimatedVotes;
  double totalProjectedTppVotes = 0.0;
  double completedClassicTppVotes = 0.0;
  double completedClassicTppVotesSquared = 0.0;
  for (auto const& booth : readBooths()) {
    for (auto const& [partyId, votes] : booth.node.tppVotesProjected) {
      if (!std::isfinite(votes) || votes < 0.0) {
        throw std::runtime_error(
          "Invalid projected TPP votes while estimating non-classic bias for booth "
          + booth.name + ".");
      }
      totalProjectedTppVotes += votes;
    }

    auto const& measured = booth.tppCount(natPartyIndex);
    if (booth.hasTppRevision() || booth.node.tppCompletion < 0.9 || measured.empty()) {
      continue;
    }
    if (!booth.tppVotesEstimated.contains(0)
      || !booth.tppVotesEstimated.contains(1)) {
      throw std::runtime_error(
        "Completed classic TPP booth lacks a comparable TPP estimate: "
        + booth.name + ".");
    }

    double boothRecordedVotes = 0.0;
    for (auto const& [partyId, votes] : measured) {
      int const mappedPartyId = partyId == natPartyIndex ? 1 : partyId;
      recordedVotes[mappedPartyId] += votes;
      if (mappedPartyId == 0 || mappedPartyId == 1) {
        boothRecordedVotes += votes;
      }
    }
    for (auto const& [partyId, votes] : booth.tppVotesEstimated) {
      estimatedVotes[partyId == natPartyIndex ? 1 : partyId] += votes;
    }
    completedClassicTppVotes += boothRecordedVotes;
    completedClassicTppVotesSquared += boothRecordedVotes * boothRecordedVotes;
  }
  PA_LOG_VAR(recordedVotes);
  PA_LOG_VAR(estimatedVotes);
  double recordedDenominator = recordedVotes[0] + recordedVotes[1];
  double estimatedDenominator = estimatedVotes[0] + estimatedVotes[1];
  if (recordedDenominator > 0 && estimatedDenominator > 0) {
    double recordedAlpShare = recordedVotes[0] / recordedDenominator;
    double estimatedAlpShare = estimatedVotes[0] / estimatedDenominator;
    nonClassicTppBiasPercentagePoints =
      (estimatedAlpShare - recordedAlpShare) * 100.0;

    double const voteCoverage = totalProjectedTppVotes > 0.0
      ? std::clamp(completedClassicTppVotes / totalProjectedTppVotes, 0.0, 1.0)
      : 0.0;
    double const effectiveBoothCount = completedClassicTppVotesSquared > 0.0
      ? completedClassicTppVotes * completedClassicTppVotes
        / completedClassicTppVotesSquared
      : 0.0;
    // Pragmatic first pass: require both broad vote coverage and several
    // independently completed booths. This curve and its scale should
    // eventually be calibrated, ideally using booth-level bias dispersion.
    double const boothBreadth = 1.0 - std::exp(
      -effectiveBoothCount / NonClassicBiasEffectiveBoothScale);
    nonClassicTppBiasConfidence = voteCoverage * boothBreadth;

    PA_LOG_VAR(recordedAlpShare);
    PA_LOG_VAR(estimatedAlpShare);
    PA_LOG_VAR(nonClassicTppBiasPercentagePoints);
    PA_LOG_VAR(nonClassicTppBiasConfidence);
  }

}

void Election::calculateLivePreferenceFlowDeviations() {
  // Retained as diagnostic/preparatory output. SimulationIteration does not
  // currently consume this value because recalculating major-party FPs from it
  // remains disabled pending validation of that interaction.
  for (auto& seat : seats) {
    // Basic idea: calculate preference flow based on "expected" (pre-election) flows
    // Then compare this to "actual" flows (i.e. what the projections say, which might not be quite the same as directly measured from booths)

    double expectedPartyOnePrefs = 0.0;
    double totalMinorPartyPrefs = 0.0;
    // Calculate estimate of party one's share of the TPP based on the FP votes
    double totalFpVotes = std::accumulate(
      seat.node.fpVotesProjected.begin(),
      seat.node.fpVotesProjected.end(),
      0.0,
      [](double sum, const auto& pair) { return sum + pair.second; }
    );
    if (!std::isfinite(totalFpVotes) || totalFpVotes <= 0.0
      || !seat.node.fpVotesProjected.contains(0)) {
      seat.livePreferenceFlowDeviation = 0.0;
      continue;
    }
    double alpPrimaryPlusCoalitionLeakage = seat.node.fpVotesProjected.at(0) / totalFpVotes;
    // Use the final FP projection consistently. Current counts can temporarily
    // favour the wrong Coalition candidate early in counting.
    int preferredCoalitionParty = 1;
    if (seat.node.fpVotesProjected.contains(natPartyIndex)
      && (!seat.node.fpVotesProjected.contains(1)
        || seat.node.fpVotesProjected.at(natPartyIndex)
          > seat.node.fpVotesProjected.at(1))) {
      preferredCoalitionParty = natPartyIndex;
    }
    for (auto const& [partyId, votes] : seat.node.fpVotesProjected) {
      double const share = votes / totalFpVotes;

      // now allocate preferences for non-major parties
      if (partyId == preferredCoalitionParty || partyId == 0) {
        // Major parties, don't include them in preference flow calculations
        continue;
      }
      else if (partyId == natPartyIndex || partyId == 1) {
        // Other coalition party's votes, assume some leakage to Labor
        alpPrimaryPlusCoalitionLeakage += share * LiveCoalitionTcp::LeakageMean;
      }
      else if (preferenceFlowMap.contains(partyId)) {
        expectedPartyOnePrefs += share * preferenceFlowMap.at(partyId) * 0.01;
        totalMinorPartyPrefs += share;
      }
      else {
        expectedPartyOnePrefs += share
          * preferenceFlowMap.at(PartyCollection::InvalidIndex) * 0.01;
        totalMinorPartyPrefs += share;
      }
    }
    // With no projected non-major vote there is no preference-flow evidence.
    // Keep the neutral prior rather than producing a non-finite transformed share.
    if (totalMinorPartyPrefs <= 0.0) {
      seat.livePreferenceFlowDeviation = 0.0;
      continue;
    }
    double expectedPreferenceFlow = transformVoteShare(std::clamp(
      expectedPartyOnePrefs / totalMinorPartyPrefs * 100.0,
      0.1, 99.9));

    if (!seat.node.tppVotesProjected.contains(0)
      || !seat.node.tppVotesProjected.contains(1)) {
      seat.livePreferenceFlowDeviation = 0.0;
      continue;
    }
    double const totalTppVotes = seat.node.tppVotesProjected.at(0)
      + seat.node.tppVotesProjected.at(1);
    if (!std::isfinite(totalTppVotes) || totalTppVotes <= 0.0) {
      seat.livePreferenceFlowDeviation = 0.0;
      continue;
    }
    double actualTpp = seat.node.tppVotesProjected.at(0) / totalTppVotes;
    double actualPartyOnePrefs = actualTpp - alpPrimaryPlusCoalitionLeakage;
    double actualPreferenceFlow = transformVoteShare(std::clamp(
      actualPartyOnePrefs / totalMinorPartyPrefs * 100.0,
      0.1, 99.9));

    double deviation = actualPreferenceFlow - expectedPreferenceFlow;
    seat.livePreferenceFlowDeviation = deviation;
  }
}

void Election::prepareVariability() {
  // The active FP/TCP scales retain all 288 deterministic samples. The old
  // TPP RMS is optional inspection data; the joint update owns TPP uncertainty.
  auto const started = std::chrono::steady_clock::now();
  resetPreparedVariability();
  auto const baselines = prepareVariabilityBaselines(project.config().getLiveLegacyTppDiagnostic());
  auto const samples = runVariabilitySamples(baselines);
  storePreparedVariability(samples);
  logger << "Live uncertainty preparation: "
    << std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count()
    << " seconds\n";
}

void Election::resetPreparedVariability() {
  for (auto& seat : seats) {
    seat.fpAllBoothsStdDev.clear();
    seat.tppAllBoothsStdDev.reset();
    seat.tcpAllBoothsStdDev.reset();
  }
}

std::vector<LiveVariability::Baseline> Election::prepareVariabilityBaselines(bool includeTpp) const {
  std::vector<LiveVariability::Baseline> baselines;
  baselines.reserve(seats.size());
  for (auto const& seat : seats) {
    LiveVariability::Counts fp, tcp;
    std::optional<LiveVariability::Counts> tpp;
    if (includeTpp) tpp.emplace();
    bool const useTcp = seat.node.totalTcpVotesProjected() > 0.0;
    std::string const context = "Variability baseline for seat " + seat.name;
    // Sum the original booth projections in exactly the existing order. Seat
    // projections can also include declaration adjustments, so substituting
    // their totals here would change the comparison and is not an optimisation.
    for (int boothIndex : seat.booths) {
      auto const& n = readBooths().at(boothIndex).node;
      LiveVariability::addProjectedVotes(fp, n.fpVotesProjected, context + " base FP projection");
      if (useTcp) LiveVariability::addProjectedVotes(tcp, n.tcpVotesProjected, context + " base TCP projection");
      if (tpp) LiveVariability::addProjectedVotes(*tpp, n.tppVotesProjected, context + " base TPP projection");
    }
    baselines.push_back(LiveVariability::prepareBaseline(std::move(fp), tcp, tpp, context));
  }
  return baselines;
}

void Election::resetVariabilitySample(Election& working, int sampleIndex) const {
  // Uncertainty preparation tries many possible allocations of the uncounted
  // votes to measure how uncertain each seat's projected FP/TCP shares are,
  // with an optional TPP diagnostic calculated alongside them.
  // sampleVariability calls this before each trial. working is a private copy
  // of this snapshot's prepared election, reused by one worker; sampleIndex
  // identifies the trial's random draws. Resetting it prevents one trial's
  // altered projections from becoming the next trial's starting evidence.
  //
  // Restore all writable booth fields before visiting any booth: a projection
  // can read another booth, so a partial reset during calculation would be unsafe.
  // Parent seat/region evidence and source counts remain fixed during sampling.
  auto& workingBooths = working.preparationBooths();
  auto const& preparedBooths = readBooths();
  for (std::size_t b = 0; b < preparedBooths.size(); ++b)
    LiveVariability::restoreBoothForSample(workingBooths.at(b), preparedBooths[b]);
  working.createRandomVariation = true;
  working.variabilitySampleIndex = sampleIndex;
}

LiveVariability::Sample Election::sampleVariability(int sampleIndex,
  std::vector<LiveVariability::Baseline> const& baselines, Election& sampleElection) const {
  // Perform one trial in runVariabilitySamples: vary booth projections, add
  // them to seat totals and compare their shares with the unvaried projections
  // in baselines. The returned differences are on the model's transformed
  // vote-share scale; storePreparedVariability combines trials to estimate the
  // local FP/TCP uncertainty later used when integrating counts with the
  // forecast. The optional TPP differences are for inspection; the separate
  // joint TPP calculation supplies the forecast's TPP uncertainty.
  //
  // sampleElection is private working storage, restored before each trial.
  // Reusing it saves copying and allocating memory; it must not alter which
  // seats or booths are included, the number of trials, or their random draws.
  // We also retain the order of vote additions and subsequent calculations:
  // floating-point rounding can depend on that order. These constraints let
  // the optimization preserve the previous calculation's numerical results.
  resetVariabilitySample(sampleElection, sampleIndex);
  LiveVariability::Sample result(seats.size());
  for (std::size_t seatIndex = 0; seatIndex < seats.size(); ++seatIndex) {
    auto const& seat = sampleElection.seats[seatIndex];
    auto const& baseline = baselines.at(seatIndex);
    LiveVariability::Counts fp, tcp, tpp;
    std::string const context = "Variability sample " + std::to_string(sampleIndex) + " for seat " + seat.name;
    for (int boothIndex : seat.booths) {
      sampleElection.recomposeBoothFpVotes(true, boothIndex);
      if (baseline.tpp) sampleElection.recomposeBoothTppVotes(true, boothIndex);
      sampleElection.recomposeBoothTcpVotes(boothIndex);
      auto const& n = sampleElection.readBooths().at(boothIndex).node;
      LiveVariability::addProjectedVotes(fp, n.tempFpVotesProjected, context + " varied FP projection");
      if (baseline.tcp) LiveVariability::addProjectedVotes(tcp, n.tempTcpVotesProjected, context + " varied TCP projection");
      if (baseline.tpp) LiveVariability::addProjectedVotes(tpp, n.tempTppVotesProjected, context + " varied TPP projection");
    }
    auto& output = result[seatIndex];
    output.fp = LiveVariability::fpDifferences(baseline, fp, context);
    if (baseline.tcp) output.tcp = LiveVariability::pairDifference(tcp,
      baseline.tcp->first, baseline.tcp->second, context + " varied TCP projection");
    if (baseline.tpp) output.tpp = LiveVariability::pairDifference(tpp,
      0, *baseline.tpp, context + " varied TPP projection");
  }
  return result;
}

std::vector<LiveVariability::Sample> Election::runVariabilitySamples(
  std::vector<LiveVariability::Baseline> const& baselines) const {
  run.reportProgress("Preparing live uncertainty: 0/"
    + std::to_string(VariabilityPreparationSamples) + " samples completed...");
  std::vector<LiveVariability::Sample> samples(VariabilityPreparationSamples);
  // Keep the same limit, sample identities and progress milestones. Each
  // worker writes one preallocated slot, so normal results need no mutex.
  int const preparationThreads = std::clamp(
    project.config().getSimulationThreads(), 1, VariabilityPreparationThreads);
  // Keep the existing batches and their join boundary. A slot is used by at
  // most one worker in a batch, and its next use starts only after joining all
  // workers. Lazily copy the prepared election on first use, then restore its
  // small writable portion for later samples. Immutable evidence stays shared;
  // source/booth data and temporary projections are private to each slot.
  // These copies die before preparation returns and never survive a snapshot.
  std::vector<std::unique_ptr<Election>> workingCopies(preparationThreads);
  int nextProgressSample = VariabilityPreparationSamples / 8;
  for (int batchStart = 0; batchStart < VariabilityPreparationSamples; batchStart += preparationThreads) {
    int const batchSize = std::min(preparationThreads, VariabilityPreparationSamples - batchStart);
    std::mutex failureMutex;
    std::exception_ptr failure;
    // jthread also joins any already-started workers if thread creation fails.
    // No worker can outlive its exception state or the snapshot's baselines.
    std::vector<std::jthread> threads;
    threads.reserve(batchSize);
    for (int index = 0; index < batchSize; ++index) {
      int const sampleIndex = batchStart + index;
      threads.emplace_back([&, sampleIndex, index]() {
        try {
          auto& working = workingCopies[index];
          if (!working) working.reset(new Election(copyForPreparation()));
          samples[sampleIndex] = sampleVariability(sampleIndex, baselines, *working);
        } catch (...) {
          std::lock_guard lock(failureMutex);
          if (!failure) failure = std::current_exception();
        }
      });
    }
    for (auto& thread : threads) thread.join();
    if (failure) std::rethrow_exception(failure);
    int const completed = batchStart + batchSize;
    if (completed >= nextProgressSample || completed == VariabilityPreparationSamples) {
      run.reportProgress("Preparing live uncertainty: " + std::to_string(completed)
        + "/" + std::to_string(VariabilityPreparationSamples) + " samples completed...");
      nextProgressSample = completed + VariabilityPreparationSamples / 8;
    }
  }
  return samples;
}

void Election::storePreparedVariability(std::vector<LiveVariability::Sample> const& samples) {
  for (std::size_t s = 0; s < seats.size(); ++s) {
    std::map<int, std::vector<double>> fp;
    std::vector<double> tcp, tpp;
    for (auto const& sample : samples) {
      for (auto const& [party, change] : sample.at(s).fp) fp[party].push_back(change);
      if (sample[s].tcp) tcp.push_back(*sample[s].tcp);
      if (sample[s].tpp) tpp.push_back(*sample[s].tpp);
    }
    // Preserve the existing zero-mean RMS and sorted float reduction. Skipping
    // the legacy TPP diagnostic changes neither active FP nor TCP samples.
    for (auto& [party, changes] : fp) seats[s].fpAllBoothsStdDev[party] =
      LiveVariability::deterministicRootMeanSquare(changes, "FP variability for seat " + seats[s].name);
    if (!tcp.empty()) seats[s].tcpAllBoothsStdDev =
      LiveVariability::deterministicRootMeanSquare(tcp, "TCP variability for seat " + seats[s].name);
    if (!tpp.empty()) seats[s].tppAllBoothsStdDev =
      LiveVariability::deterministicRootMeanSquare(tpp, "TPP variability for seat " + seats[s].name);
  }
}

void LiveV2::Election::generateSharedFpVariability() {
    // A category draw is shared between districts in the scenario. Its raw
    // uncertainty participates in the same precision calculation as local
    // uncertainty; applying a progress phase-in first would hide that width.
    boothTypeFpIterationVariation.clear();
    voteTypeFpIterationVariation.clear();
    for (auto const& [party,variations] : boothTypeFpBiasStdDev)
        for (auto const& [type,sd] : variations)
            boothTypeFpIterationVariation[party][type] = variabilityNormal(0.,sd,
                int(type),party,uint32_t(VariabilityTag::GenerateBoothTypeFpVariability));
    for (auto const& [party,variations] : voteTypeFpBiasStdDev)
        for (auto const& [type,sd] : variations)
            voteTypeFpIterationVariation[party][type] = variabilityNormal(0.,sd,
                int(type),party,uint32_t(VariabilityTag::GenerateVoteTypeFpVariability));
}

std::map<int,double> LiveV2::Election::drawSeatFpChanges(int seatIndex) const {
    auto const& seat = seats.at(seatIndex);
    // Once official primaries arrive there is no remaining FP composition
    // uncertainty, even if the preference distribution is still underway. Its
    // authoritative totals can group minor candidates into Others even though
    // booth-derived variability still names them separately. Main scenarios
    // already skip final seats, but preparation also calls this helper while
    // measuring FP moments: do not draw or validate obsolete booth identities
    // before the official account has a chance to hold its values fixed.
    // Districts still estimating primaries keep the candidate checks below.
    if (seat.finalResult || seat.distributionInProgress) return {};
    std::map<int,double> changes;
    auto sensitivity = [&](double votes) {
        if (!std::isfinite(votes) || votes < 0 || (votes > 0 && seat.node.totalVotesPrevious() <= 0))
            throw std::runtime_error("Invalid FP category sensitivity: "+seat.name);
        return votes > 0 ? votes/seat.node.totalVotesPrevious()*obsWeight(node.fpConfidence) : 0.;
    };
    for (auto const& [party,sd] : seat.fpAllBoothsStdDev) {
        int candidate = party;
        if (!seat.node.fpVotesProjected.contains(candidate)) {
            if (party < IndependentPartyIdOffset || !seat.node.fpVotesProjected.contains(run.indPartyIndex))
                throw std::runtime_error("FP variability references a missing candidate: "+seat.name);
            candidate = run.indPartyIndex;
        }
        if (changes.contains(candidate))
            throw std::runtime_error("Duplicate FP variability candidate: "+seat.name);
        double change = drawFpVariability(seatIndex,party,sd);
        if (boothTypeFpIterationVariation.contains(party) && seat.fpBoothTypeSensitivity.contains(party))
            for (auto const& [type,variation] : boothTypeFpIterationVariation.at(party))
                if (seat.fpBoothTypeSensitivity.at(party).contains(type))
                    change += variation*sensitivity(seat.fpBoothTypeSensitivity.at(party).at(type));
        if (voteTypeFpIterationVariation.contains(party) && seat.fpVoteTypeSensitivity.contains(party))
            for (auto const& [type,variation] : voteTypeFpIterationVariation.at(party))
                if (seat.fpVoteTypeSensitivity.at(party).contains(type))
                    change += variation*sensitivity(seat.fpVoteTypeSensitivity.at(party).at(type));
        changes[candidate] = change;
    }
    return changes;
}

void Election::generateVariability(int iterationIndex) {
  // generate seat-level variability using the parameters previously prepared
  // this simulates the variability caused by random booth results without
  // requiring a full recalculation of every booth

  if (iterationIndex < 0) {
    throw std::runtime_error(
      "Cannot generate live variability for a negative iteration index.");
  }
  variabilitySampleIndex = iterationIndex;
  boothTypeFpIterationVariation.clear();
  voteTypeFpIterationVariation.clear();

  // Draw FP and non-classic TCP here. The simulator calculates classic TPP
  // once it knows the accepted primaries, or uses the joint category estimate
  // for districts requiring separate accounting.
  generateSharedFpVariability();

  for (int seatIndex = 0; seatIndex < int(seats.size()); ++seatIndex) {
    auto& seat = seats[seatIndex];
    std::string const seatContext = "Seat " + seat.name;
    // Official final district results have no remaining FP/TCP share draw.
    // When no final TPP was supplied, the simulator still estimates it.
    if (seat.finalResult) continue;
    // Unphased FP draws are integrated by their measured precision at the
    // simulator boundary. Both preparation and scenarios use this same finite
    // outstanding-vote response; there is no second local progress weight.
    if (!seat.distributionInProgress)
      seat.node.fpVotesProjected = turnout->vary(LiveData::CountKind::Fp, seatIndex,
        seat.node.fpVotesProjected, drawSeatFpChanges(seatIndex));

    if (seat.tcpAllBoothsStdDev.has_value()) {
      if (seat.node.tcpVotesProjected.size() != 2) {
        throw std::runtime_error(
          seatContext + " has TCP variability without a two-party projection.");
      }
      double const totalTcpProjectedVotes = LiveVariability::positiveVoteTotal(
        seat.node.tcpVotesProjected, seatContext + " TCP projection");
      double randomTcpVariation = variabilityNormal(
        0.0, seat.tcpAllBoothsStdDev.value(), seatIndex, 0, uint32_t(VariabilityTag::GenerateTcpVariability)
      );
      randomTcpVariation *= variabilityProgressWeight(seat.node.tcpCompletion);
      if (randomTcpVariation == 0.0) continue;
      int const arbitraryPartyId = seat.node.tcpVotesProjected.begin()->first;
      seat.node.tcpVotesProjected = turnout->vary(LiveData::CountKind::Tcp, seatIndex,
        seat.node.tcpVotesProjected, {{arbitraryPartyId, randomTcpVariation}});
      for (auto const& [partyId, votes] : seat.node.tcpVotesProjected)
        seat.node.tcpShares[partyId] = double(25*std::log((double(votes)+.25)/(double(totalTcpProjectedVotes)-votes+.25)));
    }
  }

  // Rechecking transfers existing preferences, after the separate variations
  // in future-voter composition. It is not attenuated by votes remaining: a
  // completed count can still contain a substantial erroneous TCP allocation.
  applyPreferenceCorrections(iterationIndex);
  applyCountRevisions(iterationIndex);

  // Composition errors above use the mean preparation's evidence weights.
  // Now expose each sampled count's progress to the forecast handoff, so a
  // no-addition draw is complete and a large batch carries less confidence.
  refreshTurnoutScenarioProgress();

  // Recompose large-scale results
  for (int largeRegionIndex : std::ranges::views::iota(0, int(largeRegions.size()))) {
    recomposeLargeRegionFpVotes(largeRegionIndex);
    recomposeLargeRegionTppVotes(largeRegionIndex);
  }
  recomposeElectionFpVotes();
  recomposeElectionTppVotes();

  // Determine final deviations so that the simulation can actually use the varied data
  determineElectionFinalFpDeviations(true);
  determineElectionFinalTppDeviation(true);
  for (int largeRegionIndex : std::ranges::views::iota(0, int(largeRegions.size()))) {
    determineLargeRegionFinalFpDeviations(true, largeRegionIndex);
    determineLargeRegionFinalTppDeviation(true, largeRegionIndex);
  }

  for (int seatIndex : std::ranges::views::iota(0, int(seats.size()))) {
    determineSeatFinalFpDeviations(true, seatIndex);
    determineSeatFinalTppDeviation(true, seatIndex);
  }
}

int Election::mapPartyId(
  int ecCandidateId,
  bool isPrevious,
  Results2::Election const& previousElection,
  Results2::Election const& currentElection) {
  // All vote accounts (FP, TCP and historical comparisons) use this translation.
  // Resolve candidate affiliation, party description and cached numeric ID in
  // the same source election. Matching numbers in the other election must not
  // redirect votes to another party or change their preference assumptions.
  auto const party = LivePartyMapping::candidateParty(ecCandidateId,
    isPrevious ? LivePartyMapping::SourceElection::Previous : LivePartyMapping::SourceElection::Current,
    previousElection, currentElection);
  if (!party) {
    logger << "Warning: Candidate ID " << ecCandidateId << " not found in either current or previous election data\n";
    return -1;
  }

  // Independent candidates keep their existing individual identities, outside
  // the registered-party range. They do not share the registered-party cache.
  if (party->partyId == Results2::Candidate::Independent) {
    return ecCandidateId + IndependentPartyIdOffset;
  }

  LivePartyMapping::CommissionPartyId const identity{party->source, party->partyId};
  if (!party->hasPartyRecord && !ecPartyToInternalParty.contains(identity)) {
    logger << "Warning: Party ID " << party->partyId << " not found in "
      << (party->source == LivePartyMapping::SourceElection::Previous ? "previous" : "current")
      << " election data\n";
  }
  return LivePartyMapping::mapParty(identity, party->abbreviation,
    project.parties().count(), IndependentPartyIdOffset,
    ecPartyToInternalParty, ecAbbreviationToInternalParty);
}

std::uint64_t Election::variabilityKey(int itemIndex, std::uint64_t partyId, std::uint32_t tag) const {
  // Separate keyed streams make each candidate's draw reproducible regardless
  // of thread scheduling. The endpoint choice must not share the normal draw's
  // stream, or selecting an estimate would also select a particular local error.
  std::uint64_t key = variabilityBaseSeed;
  key = RandomGenerator::mixKey(key, LiveVariabilityDomain);
  key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(variabilitySampleIndex));
  key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(itemIndex));
  key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(partyId));
  key = RandomGenerator::mixKey(key, static_cast<std::uint64_t>(tag));
  return key;
}

double Election::variabilityNormal(double mean, double sd, int itemIndex, std::uint64_t partyId, std::uint32_t tag) const {
  if (!std::isfinite(mean) || !std::isfinite(sd) || sd < 0.0) {
    throw std::runtime_error(
      "Cannot generate live variability from invalid normal parameters.");
  }
  return RandomGenerator::normal_from_key(variabilityKey(itemIndex,partyId,tag), mean, sd);
}

double Election::drawFpVariability(int seatIndex, int partyId, double localStdDev) const {
  // Both contributions use the same whole-seat transformed scale. Their raw
  // width determines precision at the simulator boundary; do not phase it in.
  // Counted candidate votes remain fixed when that sampler changes composition.
  double normal = variabilityNormal(0.0,fpEvidenceNormalStdDev(seatIndex,partyId,localStdDev),
    seatIndex,partyId,uint32_t(VariabilityTag::GenerateFpVariability));
  double quantile = RandomGenerator::uniform01_from_key(
    variabilityKey(seatIndex,partyId,uint32_t(VariabilityTag::GenerateFpEvidenceEndpoint)));
  return normal+fpEvidenceDisagreement(seatIndex,partyId,quantile);
}

void Election::logPreparedSummary() const {
  // Routine snapshots already export detailed analysis. Keep the text log
  // compact; full node dumps remain available for targeted debugging.
  logger << "Live preparation completed: " << seats.size() << " seats, "
    << readBooths().size() << " booths; legacy TPP RMS diagnostic "
    << (project.config().getLiveLegacyTppDiagnostic() ? "enabled" : "disabled") << "\n";
  if (project.config().getLiveDetailedLogging()) log(true, true, true);
}

void Election::log(bool includeLargeRegions, bool includeSeats, bool includeBooths) const {
  logger << "\nElection:\n";
  logger << "Projected 2PP: " << node.tppVotesProjected.at(0) / (node.tppVotesProjected.at(0) + node.tppVotesProjected.at(1)) * 100.0 << "\n";
  PA_LOG_VAR(finalSpecificFpDeviations);
  PA_LOG_VAR(finalSpecificTppDeviation);
  PA_LOG_VAR(offsetSpecificFpDeviations);
  PA_LOG_VAR(offsetSpecificTppDeviation);
  node.log();
  if (includeLargeRegions) {
    for (auto const& largeRegion : largeRegions) {
      largeRegion.log(*this, includeSeats, includeBooths);
    }
  }
}
