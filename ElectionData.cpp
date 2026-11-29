#include "ElectionData.h"

#include "General.h"
#include "Log.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cmath>
#include <limits>
#include <set>
#include <string_view>

std::map<std::string, Results2::VoteType> typeNameToVoteType = {
  {"Ordinary", Results2::VoteType::Ordinary},
  {"PP", Results2::VoteType::Ordinary},
  {"PR", Results2::VoteType::Ordinary},
  {"Absent", Results2::VoteType::Absent},
  {"Provisional", Results2::VoteType::Provisional},
  {"Enrolment/Provisional", Results2::VoteType::Provisional},
  {"PrePoll", Results2::VoteType::PrePoll},
  {"Postal", Results2::VoteType::Postal},
  {"Early", Results2::VoteType::Early},
  // VEC reports this declaration service separately. Preserve its counted
  // candidate votes rather than silently dropping an unrecognised category.
  {"MarkedAsVoted", Results2::VoteType::MarkedAsVoted},
  {"iVote", Results2::VoteType::IVote}
};

// WAEC doesn't give us any numerical IDs for the booths/seats, so we need to generate our own
// Create a simple hash function as a named lambda
int hashName(const std::string& name) {
  std::size_t hash = 0;
  for (char c : name) {
    hash = hash * 31 + c; // Multiply by prime number and add character value
  }
  return static_cast<int>(hash & 0x7FFFFFFF); // Ensure positive value by masking
};

namespace {

using CandidateMatchKey = std::pair<std::string, std::string>;

// Historical candidates without a current ballot match get private IDs.
// Leave room for the 100000 offset added by LiveV2 for independents: even
// after that addition an unmatched candidate must stay clear of party slots.
constexpr int FirstHistoricalCandidateId = -200000;

bool sameIndependentStatus(Results2::Candidate const& current, bool wasIndependent)
{
  return (current.party == Results2::Candidate::Independent) == wasIndependent;
}

Results2::VoteType qecVoteType(std::string const& name)
{
  // Physical ordinary/early/mobile venues are booth records. Statewide service
  // labels are category records, using the same classification in both years.
  // In particular, early absents must not be compared with election-day absents.
  using V = Results2::VoteType;
  if (name == "Absent Early Voting") return V::PrePoll;
  if (name == "Absent Election Day") return V::Absent;
  if (name == "Postal Declaration Votes") return V::Postal;
  if (name == "In Person Declaration Votes") return V::Provisional;
  if (name == "Telephone Voting" || name == "Telephone Voting - Early Voting") return V::Telephone;
  return V::Ordinary;
}

Results2::Booth::Type qecPhysicalBoothType(std::string const& name)
{
  // Queensland physical venues all belong to VoteType::Ordinary, but the live
  // forecast compares day, early and mobile voting separately within it. Use
  // the same name rules for the current roster and the historical results.
  // An old venue can be replaced or renamed without its votes changing channel:
  // a former Returning Officer early count must still inform the early-vote
  // comparison even when none of the current venues has that name.
  using B = Results2::Booth::Type;
  if (name == "Mobile Polling") return B::Hospital;
  if (name.find("Returning Officer") != std::string::npos ||
      name.find("Early Voting Centre") != std::string::npos) return B::Ppvc;
  return B::Normal;
}

[[noreturn]] void throwInvalidXml(
  std::string const& context,
  std::string const& problem)
{
  throw std::runtime_error("Invalid election XML at " + context + ": " + problem);
}

tinyxml2::XMLElement const& requiredChild(
  tinyxml2::XMLNode const& parent,
  char const* childName,
  std::string const& context)
{
  auto const* child = parent.FirstChildElement(childName);
  if (!child) throwInvalidXml(context, "missing <" + std::string(childName) + ">");
  return *child;
}

std::string requiredText(
  tinyxml2::XMLElement const& element,
  std::string const& context)
{
  auto const* text = element.GetText();
  if (!text || !*text) throwInvalidXml(context, "missing text");
  return text;
}

std::string requiredAttribute(
  tinyxml2::XMLElement const& element,
  char const* attributeName,
  std::string const& context)
{
  auto const* value = element.Attribute(attributeName);
  if (!value || !*value) {
    throwInvalidXml(context, "missing attribute '" + std::string(attributeName) + "'");
  }
  return value;
}

int checkedXmlInteger(
  tinyxml2::XMLError result,
  int value,
  std::string const& context,
  int minimum = std::numeric_limits<int>::min())
{
  if (result != tinyxml2::XML_SUCCESS) throwInvalidXml(context, "expected an integer");
  if (value < minimum) {
    throwInvalidXml(context, "integer " + std::to_string(value) +
      " is below the minimum " + std::to_string(minimum));
  }
  return value;
}

int requiredIntText(
  tinyxml2::XMLElement const& element,
  std::string const& context,
  int minimum = std::numeric_limits<int>::min())
{
  int value = 0;
  auto const result = element.QueryIntText(&value);
  return checkedXmlInteger(result, value, context, minimum);
}

int integerTextOrZero(
  tinyxml2::XMLElement const& element,
  std::string const& context)
{
  if (!element.GetText()) return 0;
  return requiredIntText(element, context, 0);
}

int requiredIntAttribute(
  tinyxml2::XMLElement const& element,
  char const* attributeName,
  std::string const& context,
  int minimum = std::numeric_limits<int>::min())
{
  int value = 0;
  auto const result = element.QueryIntAttribute(attributeName, &value);
  return checkedXmlInteger(
    result, value, context + "/@" + attributeName, minimum);
}

using QecBoothAccounts = std::map<int, tinyxml2::XMLElement const*>;
using QecCandidateCounts = std::map<std::string, int>;
std::optional<LiveInputRecovery::PreferenceCohort> qecTcpBasis(
  tinyxml2::XMLElement const& booth, std::map<int,int> const& tcp,
  std::function<int(std::string const&)> const& candidateId) {
  // ECQ's indicative details identify the primary batch actually distributed,
  // even after the separate FP round has been rechecked. Optional malformed
  // details cannot establish this association; normal count recovery still
  // handles the published vectors independently.
  auto details = booth.FirstChildElement("indicativeCountDetails");
  auto stamp = booth.Attribute("lastUpdated");
  if (!details || !stamp) return {};
  LiveInputRecovery::PreferenceCohort result;
  result.tcp = tcp;
  try { result.fpTime = result.tcpTime = LiveInputRecovery::canonicalTime(stamp); }
  catch (std::exception const&) { return {}; }
  auto read = [](tinyxml2::XMLElement const* element) -> std::optional<int> {
    int count = 0;
    if (!element || !element->GetText()) return {};
    std::string_view text(element->GetText());
    auto parsed = std::from_chars(text.data(),text.data()+text.size(),count);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data()+text.size() || count < 0) return {};
    return count;
  };
  auto identify = [&](tinyxml2::XMLElement const& element) {
    auto name = element.Attribute("ballotName");
    return name ? candidateId(name) : -1;
  };
  for (auto row = details->FirstChildElement("selectedCandidate"); row; row = row->NextSiblingElement("selectedCandidate")) {
    int candidate = identify(*row);
    auto primary = read(row->FirstChildElement("primaryVotes"));
    auto preferences = row->FirstChildElement("afterPreferences");
    auto after = read(preferences ? preferences->FirstChildElement("count") : nullptr);
    if (candidate < 0 || !primary || !after || !tcp.contains(candidate) || tcp.at(candidate) != *after ||
      !result.fp.emplace(candidate,*primary).second) return {};
  }
  for (auto row = details->FirstChildElement("otherCandidate"); row; row = row->NextSiblingElement("otherCandidate")) {
    int candidate = identify(*row);
    auto exhausted = read(row->FirstChildElement("exhausted"));
    if (candidate < 0 || !exhausted || *exhausted != 0 || !result.fp.emplace(candidate,0).second) return {};
    for (auto transfer = row->FirstChildElement("preferenceCount"); transfer; transfer = transfer->NextSiblingElement("preferenceCount")) {
      int finalist = identify(*transfer);
      auto count = read(transfer);
      if (!count || !tcp.contains(finalist) || !result.transfers[candidate].emplace(finalist,*count).second) return {};
      if (*count > std::numeric_limits<int>::max()-result.fp[candidate]) return {};
      result.fp[candidate] += *count;
    }
  }
  if (!LivePartialCount::validBasis({result.fp,result.tcp,result.transfers})) return {};
  return result;
}
struct QecAccounts {
  QecBoothAccounts fp, tcp;
  bool indicativeWithdrawn = false;
};

QecBoothAccounts qecRoundAccounts(tinyxml2::XMLElement const& district,
  char const* name, char const* field)
{
  // An empty round/booth placeholder carries no account. Published vectors of
  // zeros remain records; their suitability depends on the other count rounds.
  QecBoothAccounts accounts;
  for (auto round = district.FirstChildElement("countRound"); round; round = round->NextSiblingElement("countRound")) {
    auto label = round->Attribute("countName");
    if (!label || std::string_view(label) != name) continue;
    auto booths = round->FirstChildElement("booths");
    for (auto booth = booths ? booths->FirstChildElement("booth") : nullptr;
      booth; booth = booth->NextSiblingElement("booth")) {
      if (auto count = booth->FirstChildElement(field); count && count->FirstChildElement("candidate"))
        accounts[requiredIntAttribute(*booth, "id", "QEC count booth", 0)] = booth;
    }
  }
  return accounts;
}

std::optional<QecCandidateCounts> qecComparableCounts(
  tinyxml2::XMLElement const& booth, char const* field)
{
  // This read only decides which round is further through its count. Invalid
  // fields cannot establish a partial recheck or a reconciled correction; they
  // still go through the normal parser/recovery path rather than becoming zero.
  auto account = booth.FirstChildElement(field);
  if (!account) return std::nullopt;
  QecCandidateCounts counts;
  for (auto candidate = account->FirstChildElement("candidate"); candidate;
    candidate = candidate->NextSiblingElement("candidate")) {
    auto name = candidate->Attribute("ballotName");
    auto count = candidate->FirstChildElement("count");
    if (!name || !*name || !count || !count->GetText()) return std::nullopt;
    std::string_view value(count->GetText());
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) value.remove_prefix(1);
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) value.remove_suffix(1);
    int votes = 0;
    auto parsed = std::from_chars(value.data(), value.data() + value.size(), votes);
    if (value.empty() || parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() ||
      votes < 0 || !counts.emplace(name, votes).second) return std::nullopt;
  }
  return counts.empty() ? std::nullopt : std::optional{std::move(counts)};
}

double qecCountTotal(QecCandidateCounts const& counts)
{
  double total = 0;
  for (auto const& [name, votes] : counts) total += votes;
  return total;
}

bool qecSameCandidates(QecCandidateCounts const& first, QecCandidateCounts const& second)
{
  return first.size() == second.size() && std::equal(first.begin(), first.end(), second.begin(),
    [](auto const& a, auto const& b) { return a.first == b.first; });
}

bool qecClearlySmaller(double count, double comparison)
{
  // Use the same small-difference allowance as FP/TCP recovery: a few votes of
  // rechecking need not delay an official correction. A substantially smaller
  // recheck, however, may only cover some batches of the preliminary account.
  return comparison - count > std::max(LiveInputRecovery::AbsoluteTcpAllowance,
    LiveInputRecovery::RelativeTcpAllowance * count);
}

std::set<int> qecReconciledOfficialBooths(tinyxml2::XMLElement const& district,
  QecBoothAccounts const& officialFp, QecBoothAccounts const& officialTcp)
{
  // Normally official counts catch up with preliminary counts. A substantially
  // lower correction is also usable once official FP and TCP independently
  // account for the same votes. Require the complete FP ballot and two actual
  // finalists; partial vectors must not certify each other's smaller totals.
  std::set<std::string> roster;
  if (auto candidates = district.FirstChildElement("candidates")) {
    for (auto candidate = candidates->FirstChildElement("candidate"); candidate;
      candidate = candidate->NextSiblingElement("candidate"))
      roster.emplace(requiredAttribute(*candidate, "ballotName", "QEC candidates"));
  }
  std::set<int> reconciled;
  for (auto const& [id, booth] : officialFp) {
    if (!officialTcp.contains(id)) continue;
    auto fp = qecComparableCounts(*booth, "primaryVoteResults");
    auto tcp = qecComparableCounts(*officialTcp.at(id), "twoCandidateVotes");
    if (!fp || !tcp || tcp->size() != 2 || fp->size() != roster.size()) continue;
    bool compatible = true;
    for (auto const& name : roster) compatible = compatible && fp->contains(name);
    for (auto const& [name, votes] : *tcp)
      compatible = compatible && fp->contains(name) && !qecClearlySmaller(votes, fp->at(name));
    auto fpTotal = qecCountTotal(*fp), tcpTotal = qecCountTotal(*tcp);
    if (compatible && !qecClearlySmaller(fpTotal, tcpTotal) && !qecClearlySmaller(tcpTotal, fpTotal))
      reconciled.insert(id);
  }
  return reconciled;
}

QecBoothAccounts qecPreferCompletedRechecks(QecBoothAccounts preliminary,
  QecBoothAccounts const& official, std::set<int> const& reconciled, char const* field)
{
  // Selection uses the two accounts already in this source, so starting a replay
  // in the middle of rechecking does not depend on having seen earlier feeds.
  // Never add the two rounds: they describe overlapping ballots, not new votes.
  for (auto const& [id, booth] : official) {
    if (preliminary.contains(id) && !reconciled.contains(id)) {
      auto oldCount = qecComparableCounts(*preliminary.at(id), field);
      auto newCount = qecComparableCounts(*booth, field);
      // A changed TCP pairing is a different count, not a smaller recheck of
      // the same account. Incomplete/changed identities also need normal recovery.
      if (oldCount && newCount && qecSameCandidates(*oldCount, *newCount) &&
        qecClearlySmaller(qecCountTotal(*newCount), qecCountTotal(*oldCount))) continue;
    }
    preliminary[id] = booth;
  }
  return preliminary;
}

QecAccounts qecBoothAccounts(tinyxml2::XMLElement const& district)
{
  auto preliminaryFp = qecRoundAccounts(district, "Unofficial Preliminary Count", "primaryVoteResults");
  auto preliminaryTcp = qecRoundAccounts(district, "Unofficial Indicative Count", "twoCandidateVotes");
  auto officialFp = qecRoundAccounts(district, "Official First Preference Count", "primaryVoteResults");
  auto officialTcp = qecRoundAccounts(district, "Official Distribution of Preferences Count", "twoCandidateVotes");
  auto reconciled = qecReconciledOfficialBooths(district, officialFp, officialTcp);
  // During the normal initial count, missing TCP still means unreported data.
  // ECQ later withdraws the entire indicative round while official accounts
  // replace it booth by booth. Only that explicit recheck stage suppresses
  // warnings about an absent record; malformed/present TCP keeps normal checks.
  bool withdrawn = preliminaryTcp.empty() && !officialFp.empty();
  return {qecPreferCompletedRechecks(std::move(preliminaryFp), officialFp, reconciled, "primaryVoteResults"),
    qecPreferCompletedRechecks(std::move(preliminaryTcp), officialTcp, reconciled, "twoCandidateVotes"), withdrawn};
}

void noteQecTcpWithdrawals(Results2::Election& election, int seat, QecAccounts const& accounts) {
  if (!accounts.indicativeWithdrawn) return;
  for (auto const& [id, booth] : accounts.fp) {
    (void)booth;
    if (accounts.tcp.contains(id)) continue;
    int boothId = id + seat*100000;
    auto found = election.booths.find(boothId);
    if (found == election.booths.end()) continue; // Same preload boundary as count reading.
    election.expectedLiveTcpWithdrawals.insert(Results2::Election::countKey(
      seat,boothId,qecVoteType(found->second.name)));
  }
}

void noteQecCountStage(Results2::Election& election, tinyxml2::XMLElement const& booth,
  int seat, int boothId, Results2::VoteType type, bool tcp)
{
  // The selected round already passed the preliminary/partial-recheck choice.
  // Preserve that provenance for shared recovery; merely receiving a newer
  // export does not establish a more authoritative count. Aggregated services
  // inherit the least advanced of their contributing source rounds.
  auto round = booth.Parent()->Parent()->ToElement();
  auto name = std::string_view(round->Attribute("countName"));
  auto stage = name.starts_with("Official ") ? LiveInputRecovery::CountStage::Rechecked
    : LiveInputRecovery::CountStage::Preliminary;
  auto key = std::make_pair(Results2::Election::countKey(seat,boothId,type),tcp);
  auto [found, inserted] = election.liveCountStages.emplace(key,stage);
  if (!inserted) found->second = std::min(found->second,stage);
}

float requiredFloatText(
  tinyxml2::XMLElement const& element,
  std::string const& context,
  float minimum,
  float maximum)
{
  float value = 0.0f;
  if (element.QueryFloatText(&value) != tinyxml2::XML_SUCCESS ||
    !std::isfinite(value)) {
    throwInvalidXml(context, "expected a finite number");
  }
  if (value < minimum || value > maximum) {
    throwInvalidXml(context, "number " + std::to_string(value) +
      " is outside [" + std::to_string(minimum) + ", " +
      std::to_string(maximum) + "]");
  }
  return value;
}

int requiredIntegerString(
  std::string const& text,
  std::string const& context,
  size_t offset = 0,
  int minimum = std::numeric_limits<int>::min())
{
  if (offset >= text.size()) throwInvalidXml(context, "expected an integer");
  try {
    size_t consumed = 0;
    int const value = std::stoi(text.substr(offset), &consumed);
    if (consumed != text.size() - offset) throwInvalidXml(context, "expected an integer");
    if (value < minimum) {
      throwInvalidXml(context, "integer " + std::to_string(value) +
        " is below the minimum " + std::to_string(minimum));
    }
    return value;
  }
  catch (std::invalid_argument const&) {
    throwInvalidXml(context, "expected an integer");
  }
  catch (std::out_of_range const&) {
    throwInvalidXml(context, "integer is outside the supported range");
  }
}

struct SaDeclarationCategory {
  std::string boothName;
  Results2::VoteType voteType;
  double share;
  double laborTcpOffset;
  double laborFpOffset;
  double liberalFpOffset;
  double greensFpOffset;
  bool distributeAcrossPpvc = false;
};

const std::array<SaDeclarationCategory, 6> SaDeclarationBaseCategories = { {
  { "PPVCs", Results2::VoteType::Ordinary, 244615.0 / 467973.0, -0.001588, 0.003526, 0.003135, -0.006121, true },
  { "Polling Day Absent Ordinary Votes", Results2::VoteType::Absent, 36139.0 / 467973.0, 0.066084, -0.034877, -0.102218, 0.092173, false },
  { "Early Voting Absent Ordinary Votes", Results2::VoteType::PrePoll, 25988.0 / 467973.0, 0.019996, -0.025292, -0.039956, 0.039403, false },
  { "Postal Votes", Results2::VoteType::Postal, 157070.0 / 467973.0, -0.018724, 0.005745, 0.028383, -0.019439, false },
  { "Polling Day Declaration Votes", Results2::VoteType::Provisional, 0.5 * (4161.0 / 467973.0), 0.101303, 0.036724, -0.118374, 0.046955, false },
  { "Early Voting Declaration Votes", Results2::VoteType::EarlyProvisional, 0.5 * (4161.0 / 467973.0), 0.101303, 0.036724, -0.118374, 0.046955, false },
} };

const std::array<SaDeclarationCategory, 2> SaDeclarationExtraCategories = { {
  { "Electoral Visitor/Mobile Declaration Votes", Results2::VoteType::EVM, 0.005, 0.0, 0.0, 0.0, 0.0, false },
  { "Telephone/Interstate/Overseas Declaration Votes", Results2::VoteType::TIO, 0.005, 0.0, 0.0, 0.0, 0.0, false },
} };

double clampShare(double value)
{
  return std::clamp(value, 0.0, 1.0);
}

std::vector<int> allocateVotes(int totalVotes, std::vector<double> weights, int minimumEach = 0)
{
  if (weights.empty()) return {};
  int minimumTotal = int(weights.size()) * minimumEach;
  if (totalVotes < minimumTotal) totalVotes = minimumTotal;
  std::vector<int> votes(weights.size(), minimumEach);
  int remainingVotes = totalVotes - minimumTotal;
  if (remainingVotes <= 0) return votes;

  double weightSum = std::accumulate(weights.begin(), weights.end(), 0.0);
  if (weightSum <= 0.0) {
    std::fill(weights.begin(), weights.end(), 1.0);
    weightSum = double(weights.size());
  }

  std::vector<double> remainders(weights.size(), 0.0);
  int allocatedVotes = 0;
  for (size_t index = 0; index < weights.size(); ++index) {
    double exactVotes = remainingVotes * weights[index] / weightSum;
    int extraVotes = int(std::floor(exactVotes));
    votes[index] += extraVotes;
    allocatedVotes += extraVotes;
    remainders[index] = exactVotes - extraVotes;
  }

  int leftoverVotes = remainingVotes - allocatedVotes;
  std::vector<size_t> order(weights.size());
  std::iota(order.begin(), order.end(), 0);
  std::sort(order.begin(), order.end(),
    [&](size_t lhs, size_t rhs) { return remainders[lhs] > remainders[rhs]; });
  for (int vote = 0; vote < leftoverVotes; ++vote) {
    votes[order[vote % order.size()]] += 1;
  }

  return votes;
}

std::string ecsaCandidatePartyBucket(std::string const& partyCode)
{
  // A named independent can carry a personal booth vote forward. A former
  // minor-party candidacy under the same name is a separate historical result.
  static std::set<std::string> const distinctCodes = { "ALP", "LIB", "GRN", "ONP", "IND" };
  return distinctCodes.contains(partyCode) ? partyCode : "OTH";
}

CandidateMatchKey ecsaCandidateMatchKey(std::string const& candidateName, std::string const& partyCode)
{
  return { candidateName, ecsaCandidatePartyBucket(partyCode) };
}

std::string qecCandidateKey(int seatId, std::string_view candidateName)
{
  return std::to_string(seatId) + "\x1f" + std::string(candidateName);
}

std::string nswecCandidateKey(int seatId, std::string_view candidateName)
{
  return std::to_string(seatId) + "\x1e" + std::string(candidateName);
}

// WA's ballot names and venue numbers are unique within a district, rather
// than across the state. A shared school/early centre can host several seats;
// its physical VenueId must not merge their separate resident vote accounts.
std::string waecCandidateKey(int seatId, std::string_view candidateName)
{
  return std::to_string(seatId) + "\x1d" + std::string(candidateName);
}

int waecBoothId(int electionId, int seatId, std::string const& number)
{
  // Numbers identify source accounts only within an election. Cross-election
  // matches are prepared from physical venue/name evidence, never this number.
  return hashName(std::to_string(electionId) + "/" + std::to_string(seatId) + "/" + number);
}

using EcsaCandidateMatches = std::map<CandidateMatchKey, std::optional<int>>;

void registerEcsaCandidateMatch(EcsaCandidateMatches& candidateMatchToId,
  Results2::Candidate const& candidate, Results2::Party const& party)
{
  auto [entry, added] = candidateMatchToId.try_emplace(ecsaCandidateMatchKey(candidate.name, party.shortCode), candidate.id);
  if (!added && entry->second != candidate.id) entry->second.reset();
}

std::optional<int> findEcsaCandidateMatch(EcsaCandidateMatches const& candidateMatchToId,
  std::string const& candidateName, std::string const& partyCode)
{
  auto found = candidateMatchToId.find(ecsaCandidateMatchKey(candidateName, partyCode));
  if (found == candidateMatchToId.end()) return std::nullopt;
  return found->second;
}

bool isKnownCancelledEcsaBooth(
  std::string const& termCode,
  std::string const& seatName,
  std::string const& boothName)
{
  if (termCode != "2026sa" || seatName != "Giles") return false;

  // ECSA advised before polling day that these booths would not open because
  // of staffing illness, and redirected their electors to nearby booths.
  static std::set<std::string> const cancelledBooths = {
    "Whyalla Norrie North",
    "Whyalla Norrie North-West",
    "Willsden",
  };
  return cancelledBooths.contains(boothName);
}

int correctedEcsaUpdateBoothId(
  Results2::Election const& election,
  Results2::Seat const& seat,
  std::string const& boothName,
  int sourceBoothId)
{
  // The SA 2026 feed exchanges the IDs of Torrensville and Torrensville East
  // after the initial preload. Their names still agree with the final source.
  // Keep each current FP/TCP account attached to its named historical booth:
  // swapping both accounts preserves district totals but distorts booth swings
  // and the evidence used to estimate results at other booths.
  if (election.termCode == "2026sa" && seat.name == "West Torrens"
    && (boothName == "Torrensville" || boothName == "Torrensville East")) {
    for (auto const& [id, booth] : election.booths) {
      if (booth.parentSeat == seat.id && booth.name == boothName) return id;
    }
  }
  return sourceBoothId;
}

}

Results2::Election Results2::Election::createAec(tinyxml2::XMLDocument const& xml, std::string const& termCode)
{
  Election election(termCode);
  election.update(xml);
  return election;
}

Results2::Election Results2::Election::createVec(nlohmann::json const& results, tinyxml2::XMLDocument const& input_candidates, tinyxml2::XMLDocument const& input_booths, std::string const& termCode,
  std::map<std::string, std::string> const& previousSeatNames)
{
  Election election(termCode);
  election.update2022VicPrev(results, input_candidates, input_booths, previousSeatNames);
  return election;
}

Results2::Election Results2::Election::createVec(tinyxml2::XMLDocument const& input_candidates, tinyxml2::XMLDocument const& input_booths, std::string const& termCode)
{
  Election election(termCode);	
  election.preload2022Vic(input_candidates, input_booths, true);
  return election;
}

Results2::Election Results2::Election::createNswec(nlohmann::json const& results, tinyxml2::XMLDocument const& zeros, std::string const& termCode)
{
  Election election(termCode);
  election.preloadNswec(results, zeros, true);
  return election;
}

Results2::Election Results2::Election::createQec(nlohmann::json const& results, tinyxml2::XMLDocument const& zeros, std::string const& termCode)
{
  Election election(termCode);
  election.preloadQec(results, zeros);
  return election;
}

Results2::Election Results2::Election::createWaec(tinyxml2::XMLDocument const& candidatesXml, tinyxml2::XMLDocument const& resultsXml, std::string const& termCode)
{
  Election election(termCode);
  election.preloadWaec(candidatesXml, resultsXml);
  return election;
}

Results2::Election Results2::Election::createEcsa(nlohmann::json const& results, tinyxml2::XMLDocument const& zeros, std::string const& termCode)
{
  Election election(termCode);
  election.preloadEcsa(results, zeros);
  return election;
}

void Results2::Election::preload2022Vic(tinyxml2::XMLDocument const& input_candidates, tinyxml2::XMLDocument const& input_booths, bool includeSeatBooths)
{
  const std::map<std::string, std::string> shortCodes = {
    {"The Australian Greens - Victoria", "GRN"},
    {"Australian Greens Victoria", "GRN"},
    {"Victorian Socialists", "VS"},
    // The 2022 and 2026 ballots use different registered names for the
    // same party. Keep its first preferences identifiable in either replay.
    {"Pauline Hanson's One Nation", "ONP"},
    {"One Nation Victoria", "ONP"},
    {"Australian Democrats", "DEM"},
    {"Australian Labor Party - Victorian Branch", "ALP"},
    {"Liberal Party of Australia - Victorian Division", "LNP"},
    // Liberal and National candidates have separate identities. A project may
    // still combine them through its configured official-code aliases.
    {"National Party of Australia - Victoria", "NAT"}
  };
  auto const& eml = requiredChild(input_candidates, "EML", "VEC candidate preload");
  auto const& candidateList = requiredChild(eml, "CandidateList", "VEC candidate preload/EML");
  // The preload owns the election identity used to check replay captures.
  // Previously VEC retained the default zero until its first results update.
  id = requiredIntAttribute(requiredChild(candidateList, "EventIdentifier",
    "VEC candidate preload/EML/CandidateList"), "Id",
    "VEC candidate preload/EML/CandidateList/EventIdentifier", 0);
  auto const& election = requiredChild(candidateList, "Election", "VEC candidate preload/EML/CandidateList");
  auto currentContest = election.FirstChildElement("Contest");
  if (!currentContest) throwInvalidXml("VEC candidate preload/EML/CandidateList/Election", "missing <Contest>");
  while (currentContest) {
    Seat seat;
    auto const& contestIdentifier = requiredChild(*currentContest,
      "PollingDistrictIdentifier", "VEC candidate preload/Contest");
    seat.id = requiredIntAttribute(contestIdentifier, "Id",
      "VEC candidate preload/Contest/PollingDistrictIdentifier", 0);
    if (seats.contains(seat.id)) seat = seats[seat.id]; // maintain already existing data
    auto const& generalIdentifier = requiredChild(*currentContest,
      "ContestIdentifier", "VEC candidate preload/Contest");
    std::string contestName = requiredText(
      requiredChild(generalIdentifier, "ContestName",
        "VEC candidate preload/Contest/ContestIdentifier"),
      "VEC candidate preload/Contest/ContestIdentifier/ContestName");
    if (contestName.length() < 9) {
      throwInvalidXml("VEC candidate preload/Contest/ContestIdentifier/ContestName",
        "name is too short to contain the expected suffix");
    }
    seat.name = contestName.substr(0, contestName.length() - 9);
    auto const seatContext = "VEC candidate preload/Contest[" + seat.name + "]";
    seat.enrolment = requiredIntText(
      requiredChild(*currentContest, "Enrolment", seatContext),
      seatContext + "/Enrolment", 0);
    auto currentCandidate = currentContest->FirstChildElement("Candidate");
    while (currentCandidate) {
      Candidate candidate;
      auto const& candidateIdentifier = requiredChild(*currentCandidate,
        "CandidateIdentifier", seatContext + "/Candidate");
      candidate.id = requiredIntAttribute(candidateIdentifier, "Id",
        seatContext + "/Candidate/CandidateIdentifier", 0);
      candidate.name = requiredText(
        requiredChild(candidateIdentifier, "CandidateName",
          seatContext + "/Candidate/CandidateIdentifier"),
        seatContext + "/Candidate/CandidateIdentifier/CandidateName");
      auto affiliationEl = currentCandidate->FirstChildElement("Affiliation");
      if (affiliationEl) {
        auto const& affiliationIdentifier = requiredChild(*affiliationEl,
          "AffiliationIdentifier", seatContext + "/Candidate/Affiliation");
        candidate.party = requiredIntAttribute(affiliationIdentifier, "Id",
          seatContext + "/Candidate/Affiliation/AffiliationIdentifier", 0);
        if (!parties.contains(candidate.party)) {
          parties[candidate.party] = Party();
          parties[candidate.party].id = candidate.party;
          parties[candidate.party].name =
            requiredText(
              requiredChild(affiliationIdentifier, "RegisteredName",
                seatContext + "/Candidate/Affiliation/AffiliationIdentifier"),
              seatContext + "/Candidate/Affiliation/AffiliationIdentifier/RegisteredName");
          if (shortCodes.contains(parties[candidate.party].name)) {
            parties[candidate.party].shortCode = shortCodes.at(parties[candidate.party].name);
          }
        }
      }
      else {
        candidate.party = Candidate::Independent;
        parties[Candidate::Independent].id = Candidate::Independent;
        parties[Candidate::Independent].shortCode = "IND";
        parties[Candidate::Independent].name = "Independent";
      }
      candidates[candidate.id] = candidate;
      liveCandidateRosters[seat.id].insert(candidate.id);

      currentCandidate = currentCandidate->NextSiblingElement("Candidate");
    }

    seats[seat.id] = seat;
    currentContest = currentContest->NextSiblingElement("Contest");
  }
  auto const& pollingDistrictList = requiredChild(input_booths,
    "PollingDistrictList", "VEC booth preload");
  auto currentPollingDistrict = pollingDistrictList.FirstChildElement("PollingDistrict");
  if (!currentPollingDistrict) throwInvalidXml("VEC booth preload/PollingDistrictList", "missing <PollingDistrict>");
  while (currentPollingDistrict) {
    auto const& districtIdentifier = requiredChild(*currentPollingDistrict,
      "PollingDistrictIdentifier", "VEC booth preload/PollingDistrict");
    int seatId = requiredIntAttribute(districtIdentifier, "Id",
      "VEC booth preload/PollingDistrict/PollingDistrictIdentifier", 0);
    auto const districtContext = "VEC booth preload/PollingDistrict[" + std::to_string(seatId) + "]";
    auto const& pollingPlaces = requiredChild(*currentPollingDistrict, "PollingPlaces", districtContext);
    auto currentBooth = pollingPlaces.FirstChildElement("PollingPlace");
    while (currentBooth) {
      Booth booth;
      auto const& boothIdentifier = requiredChild(*currentBooth,
        "PollingPlaceIdentifier", districtContext + "/PollingPlaces/PollingPlace");
      booth.id = requiredIntAttribute(boothIdentifier, "Id",
        districtContext + "/PollingPlaces/PollingPlace/PollingPlaceIdentifier", 0);
      booth.name = requiredAttribute(boothIdentifier, "Name",
        districtContext + "/PollingPlaces/PollingPlace/PollingPlaceIdentifier");
      // Each V2 early centre can report several batches. Shared venues
      // count separate ballots for each district. Keep these IDs outside
      // the ordinary booth range so a reused number cannot acquire a
      // historical ordinary-booth comparison. Mobile remains a pooled count.
      std::string_view classification = boothIdentifier.Attribute("Classification") ?
        boothIdentifier.Attribute("Classification") : "";
      if (classification == "EarlyVotingCentre" || classification == "MobileVoting") {
        auto key = std::pair{seatId,booth.id};
        if (includeSeatBooths && termCode == "2026vic" && classification == "EarlyVotingCentre") {
          if (seatId <= 0 || seatId > 32767 || booth.id > 65535)
            throwInvalidXml(districtContext,"VEC centre identity outside the district/location ID range");
          booth.vecCentreSourceId = booth.id;
          booth.id = seatId * 65536 + booth.id;
          if (!vecNamedCentres.emplace(key,booth.id).second)
            throwInvalidXml(districtContext,"duplicate VEC centre identity");
          booth.type = Booth::Type::Ppvc;
          booth.incrementalFp = true;
        } else {
          vecPooledLocations.insert(key);
          currentBooth = currentBooth->NextSiblingElement("PollingPlace");
          continue;
        }
      }
      booth.parentSeat = seatId;
      booths[booth.id] = booth;
      currentBooth = currentBooth->NextSiblingElement("PollingPlace");
      if (includeSeatBooths) {
        seats[seatId].booths.push_back(booth.id);
      }
    }
    currentPollingDistrict = currentPollingDistrict->NextSiblingElement("PollingDistrict");
  }
}

// Prepare historical counts for live booth comparisons. The source JSON has
// historical district/candidate names; the current preload supplies the polling
// places and identifiers used by the new feed. Unique venue names normally link
// directly. Shared names need a district as well, including its configured old
// name after a rename. This attaches existing evidence, not an estimate of votes
// transferred by redistribution: keep each old district's totals and candidates
// intact for the later comparison and preference calculations.
void Results2::Election::update2022VicPrev(nlohmann::json const& results, tinyxml2::XMLDocument const& input_candidates, tinyxml2::XMLDocument const& input_booths,
  std::map<std::string, std::string> const& previousSeatNames)
{
  preload2022Vic(input_candidates, input_booths);
  std::map<std::string, int> seatNameToId;
  for (auto [seatId, seat] : seats) {
    if (seatNameToId.contains(seat.name)) {
      logger << "Warning: duplicate name for " << seat.name << "!\n";
    }
    else {
      seatNameToId[seat.name] = seatId;
    }
  }
  std::set<std::string> ambiguousCandidateNames;
  for (auto const& [candidateId, candidate] : candidates) {
    if (candidateNameToId.contains(candidate.name)) {
      ambiguousCandidateNames.insert(candidate.name);
      logger << "Warning: duplicate name for " << candidate.name << "!\n";
    }
    else {
      candidateNameToId[candidate.name] = candidateId;
    }
  }
  // The historical file supplies names instead of current ballot IDs. Two
  // different old entries must not both become the same returning independent.
  std::set<std::string> historicalNames;
  for (auto const& seat : results) {
    for (auto const& candidate : seat.at("candidates")) {
      auto const candidateName = candidate.at("name").get<std::string>();
      if (!historicalNames.insert(candidateName).second) ambiguousCandidateNames.insert(candidateName);
    }
  }
  std::set<std::string> seenBooths;
  std::set<std::string> ambiguousBooths;
  for (auto [boothId, booth] : booths) {
    if (seenBooths.contains(booth.name)) {
      ambiguousBooths.emplace(booth.name);
    }
    else {
      seenBooths.emplace(booth.name);
    }
  }
  std::map<std::string, int> boothNameToId;
  std::map<std::pair<std::string, std::string>, std::set<int>> ambiguousBoothNameToIds;
  for (auto [boothId, booth] : booths) {
    if (ambiguousBooths.contains(booth.name)) {
      auto const& currentSeatName = seats.at(booth.parentSeat).name;
      ambiguousBoothNameToIds[{booth.name, currentSeatName}].insert(boothId);
      auto previous = previousSeatNames.find(currentSeatName);
      if (previous != previousSeatNames.end() && !previous->second.empty()) {
        // For example, "School / Gembrook" can identify the current
        // "School / Berwick" record. Sets preserve ambiguity if two current
        // districts claim that predecessor or it is still a current name;
        // configuration order must not choose which district gets the votes.
        ambiguousBoothNameToIds[{booth.name, previous->second}].insert(boothId);
      }
    }
    else {
      boothNameToId[booth.name] = boothId;
    }
  }
  //PA_LOG_VAR(boothNameToId);
  int dummyCandidateId = FirstHistoricalCandidateId;
  int dummyBoothId = -100000; // Low numbers that will never be mistaken for an official id
  // Not worth soft-coding this
  const std::map<std::string, int> partyIds = {
    {"ANIMAL JUSTICE PARTY",  25},
    {"LIBERAL", 8},
    {"FIONA PATTEN'S REASON PARTY", 20},
    {"SUSTAINABLE AUSTRALIA", 91},
    {"AUSTRALIAN GREENS", 4},
    {"AUSTRALIAN LABOR PARTY", 5},
    {"AUSTRALIAN LABOR PARTY - VICTORIAN BRANCH", 5},
    {"PAULINE HANSON'S ONE NATION", 88},
    {"FAMILY FIRST VICTORIA", 101},
    {"LABOUR DLP", 7},
    {"SHOOTERS, FISHERS & FARMERS VIC", 28},
    {"VICTORIAN SOCIALISTS", 90},
    {"THE NATIONALS", 9},
    {"DERRYN HINCH'S JUSTICE PARTY", 89},
    {"LIBERAL DEMOCRATS", 30},
    {"TRANSPORT MATTERS", 87},
    {"AUSSIE BATTLER PARTY", -1},
    {"AUSTRALIAN COUNTRY PARTY", -1},
    {"AUSTRALIAN LIBERTY ALLIANCE", -1},
    {"INDEPENDENT", -1}
  };
  std::set<int> matchedIds;
  int dummySeatId = -200000;
  for (auto const& [seatName, seatValue] : results.items()) {
    int seatId = -1;
    if (seatNameToId.contains(seatName)) {
      seatId = seatNameToId[seatName];
    }
    else {
      // Redistributed or renamed historical districts still own their results.
      // Give each a separate identity so LiveV2 can resolve its configured
      // predecessor name. Reusing -1 merged unrelated districts and lost the
      // parent name of their matched booths.
      seatId = dummySeatId--;
      seats[seatId].id = seatId;
      seats[seatId].name = seatName;
    }
    std::map<int, int> indexToId;
    for (auto const& [candIndex, candValue] : seatValue["candidates"].items()) {
      int candIndexI = std::stoi(candIndex);
      auto candidateName = candValue.at("name").get<std::string>();
      auto party = candValue.at("party").get<std::string>();
      auto match = candidateNameToId.find(candidateName);
      bool reuseBallot = match != candidateNameToId.end();
      if (reuseBallot) {
        // An independent's booth vote belongs to their campaign. A previous
        // registered-party vote stays with that party even when the same
        // person subsequently stands as an independent (and vice versa).
        bool wasIndependent = party == "INDEPENDENT";
        reuseBallot = sameIndependentStatus(candidates.at(match->second), wasIndependent)
          && !(wasIndependent && ambiguousCandidateNames.contains(candidateName));
      }
      if (reuseBallot) {
        indexToId[candIndexI] = match->second;
      }
      else {
        indexToId[candIndexI] = dummyCandidateId;
        Candidate candidate;
        candidate.id = dummyCandidateId;
        candidate.name = candidateName;
        // Historical datasets can retain parties absent from the current
        // ballot. Keep their candidate votes using the existing unmapped
        // minor-candidate treatment rather than requiring a current party ID.
        auto knownParty = partyIds.find(party);
        candidate.party = knownParty != partyIds.end() ? knownParty->second : Candidate::Independent;
        candidates[candidate.id] = candidate;
        --dummyCandidateId;
      }
    }
    for (auto const& [boothName, boothValue] : seatValue["booths"].items()) {
      if (boothName.find("Votes") != std::string::npos) {
        VoteType voteType = VoteType::Invalid;
        if (boothName == "Postal Votes") voteType = VoteType::Postal;
        if (boothName == "Absent Votes") voteType = VoteType::Absent;
        if (boothName == "Early Votes") voteType = VoteType::Early;
        if (boothName == "EVC Early Votes") voteType = VoteType::EvcEarly;
        if (boothName == "Mobile Early Votes") voteType = VoteType::MobileEarly;
        if (boothName == "Other Early Votes") voteType = VoteType::OtherEarly;
        if (boothName == "Provisional Votes") voteType = VoteType::Provisional;
        if (boothName == "Marked As Voted Votes") voteType = VoteType::MarkedAsVoted;
        if (voteType == VoteType::Invalid) continue;
        // The 2022 VEC recheck measured home-centre FP separately in the
        // November districts. Even there the TCP split was reconstructed.
        if (boothValue.value("synthetic",false)) seats[seatId].syntheticBaselineTypes.insert(voteType);
        if (boothValue.value("measured_fp",false)) seats[seatId].measuredFpInSyntheticTypes.insert(voteType);
        auto fps = boothValue["fp"];
        for (auto const& [fpCandIndex, fpVotes] : fps.items()) {
          int fpCandIndexI = std::stoi(fpCandIndex);
          int fpCandId = indexToId[fpCandIndexI];
          seats[seatId].fpVotes[fpCandId][voteType] += fpVotes;
        }
        auto tcps = boothValue["tcp"];
        for (auto const& [tcpCandIndex, tcpVotes] : tcps.items()) {
          int tcpCandIndexI = std::stoi(tcpCandIndex);
          int tcpCandId = indexToId[tcpCandIndexI];
          int tcpAffiliation = candidates[tcpCandId].party;
          seats[seatId].tcpVotes[tcpAffiliation][voteType] += tcpVotes;
          // Live booth comparisons use candidate counts, while the older
          // results summaries use party counts. Preserve the same observed
          // historical TCP account in both representations.
          seats[seatId].tcpVotesCandidate[tcpCandId][voteType] += tcpVotes;
        }
        continue;
      }
      int boothId = dummyBoothId;
      if (boothNameToId.contains(boothName)) {
        boothId = boothNameToId[boothName];
      }
      else {
        auto matches = ambiguousBoothNameToIds.find({boothName, seatName});
        if (matches != ambiguousBoothNameToIds.end() && matches->second.size() == 1) {
          boothId = *matches->second.begin();
        }
        else {
          // Keep unlinked history under its own ID rather than inventing a
          // comparison or assigning one old account to several current booths.
          Booth booth;
          booth.name = boothName;
          booth.id = dummyBoothId;
          booths[booth.id] = booth;
          --dummyBoothId;
        }
      }
      if (matchedIds.contains(boothId)) {
        // If two "old" booths match to one "new" booth then we don't know
        // which "old" booth to actually compare to
        // so ... make new booths that won't match to either
        if (booths.contains(boothId)) {
          auto boothData = booths[boothId];
          boothData.id = dummyBoothId;
          booths.erase(boothId);
          booths[dummyBoothId] = boothData;
          auto& parent = seats[booths[dummyBoothId].parentSeat];
          //PA_LOG_VAR(parent.name);
          //PA_LOG_VAR(parent.booths);
          //PA_LOG_VAR(boothId);
          //PA_LOG_VAR(dummyBoothId);
          auto foundBoothId = std::find(parent.booths.begin(), parent.booths.end(), boothId);
          if (foundBoothId != parent.booths.end()) *foundBoothId = dummyBoothId;
          //PA_LOG_VAR(parent.booths);
          //logger << "Detached old ambiguous booth: " << booths[dummyBoothId].name << "\n";
          --dummyBoothId;
        }
        boothId = dummyBoothId;
        //logger << "Detached ambiguous booth: " << boothName << "\n";
        --dummyBoothId;
      }
      matchedIds.insert(boothId);
      Booth& booth = booths[boothId];
      // the parent seat refers to the seat this booth is in for the new election,
      // but it should the the one it is in for this (old) election
      booth.parentSeat = seatId;
      booth.id = boothId;
      booth.name = boothName;
      auto fps = boothValue["fp"];
      for (auto const& [fpCandIndex, fpVotes] : fps.items()) {
        int fpCandIndexI = std::stoi(fpCandIndex);
        int fpCandId = indexToId[fpCandIndexI];
        booth.fpVotes[fpCandId] = fpVotes;
        seats[seatId].fpVotes[fpCandId][VoteType::Ordinary] += fpVotes;
      }
      auto tcps = boothValue["tcp"];
      for (auto const& [tcpCandIndex, tcpVotes] : tcps.items()) {
        int tcpCandIndexI = std::stoi(tcpCandIndex);
        int tcpCandId = indexToId[tcpCandIndexI];
        int tcpAffiliation = candidates[tcpCandId].party;
        booth.tcpVotes[tcpAffiliation] = tcpVotes;
        booth.tcpVotesCandidate[tcpCandId] = tcpVotes;
        seats[seatId].tcpVotes[tcpAffiliation][VoteType::Ordinary] += tcpVotes;
        seats[seatId].tcpVotesCandidate[tcpCandId][VoteType::Ordinary] += tcpVotes;
      }
      seats[seatId].booths.push_back(booth.id);
    }
  }

  //logger << "==SEATS==\n";
  //for (auto const& [seatId, seat] : seats) {
  //	PA_LOG_VAR(seat.name);
  //	PA_LOG_VAR(seat.id);
  //	PA_LOG_VAR(seat.enrolment);
  //	PA_LOG_VAR(seat.fpVotes);
  //	PA_LOG_VAR(seat.tcpVotes);
  //	PA_LOG_VAR(seat.tppVotes);
  //	for (int boothId : seat.booths) {
  //		PA_LOG_VAR(boothId);
  //		auto const& booth = booths.at(boothId);
  //		PA_LOG_VAR(booth.id);
  //		PA_LOG_VAR(booth.name);
  //		PA_LOG_VAR(booth.fpVotes);
  //		PA_LOG_VAR(booth.tcpVotes);
  //		PA_LOG_VAR(booth.type);
  //	}
  //}
  //logger << "==CANDIDATES==\n";
  //for (auto const& candidate : candidates) {
  //	PA_LOG_VAR(candidate.second.id);
  //	PA_LOG_VAR(candidate.second.name);
  //	if (candidate.second.party != -1) {
  //		PA_LOG_VAR(parties[candidate.second.party].name);
  //	}
  //	else {
  //		logger << "Independent\n";
  //	}
  //}
  //logger << "==PARTIES==\n";
  //for (auto const& party : parties) {
  //	PA_LOG_VAR(party.second.id);
  //	PA_LOG_VAR(party.second.name);
  //	PA_LOG_VAR(party.second.shortCode);
  //}
  logger << "Appeared to successfully load past election data\n";
}

void Results2::Election::preloadNswec([[maybe_unused]] nlohmann::json const& results, tinyxml2::XMLDocument const& zeros, bool includeSeatBooths)
{
  const std::map<std::string, std::string> shortCodes = {
    {"Shooters, Fishers and Farmers Party (NSW) Incorporated", "SFF"},
    {"The Greens NSW", "GRN"},
    {"Australian Labor Party (NSW Branch)", "ALP"},
    {"Country Labor Party", "ALP"},
    {"The Liberal Party of Australia, New South Wales Division", "LNP"},
    {"National Party of Australia - NSW", "NAT"}
  };
  auto const& mediaFeed = requiredChild(zeros, "MediaFeed", "NSWEC preload");
  auto const& election = requiredChild(mediaFeed, "Election", "NSWEC preload/MediaFeed");
  auto const& house = requiredChild(election, "House", "NSWEC preload/MediaFeed/Election");
  auto const& contests = requiredChild(house, "Contests", "NSWEC preload/MediaFeed/Election/House");
  auto currentContest = contests.FirstChildElement("Contest");
  if (!currentContest) throwInvalidXml("NSWEC preload/MediaFeed/Election/House/Contests", "missing <Contest>");
  int seatIdCounter = 1;
  int candidateIdCounter = 1;
  std::map<std::string, std::vector<int>> candidateIdsByName;
  while (currentContest) {
    Seat seat;
    auto const& seatIdentifier = requiredChild(*currentContest,
      "PollingDistrictIdentifier", "NSWEC preload/Contest");
    seat.name = requiredAttribute(seatIdentifier, "Id", "NSWEC preload/Contest/PollingDistrictIdentifier");
    seat.id = seatIdCounter;
    ++seatIdCounter;
    if (seats.contains(seat.id)) seat = seats[seat.id]; // maintain already existing data
    auto const seatContext = "NSWEC preload/Contest[" + seat.name + "]";
    seat.enrolment = requiredIntText(
      requiredChild(*currentContest, "Enrolment", seatContext),
      seatContext + "/Enrolment", 0);
    auto const& firstPreferences = requiredChild(*currentContest, "FirstPreferences", seatContext);
    auto currentCandidate = firstPreferences.FirstChildElement("Candidate");
    while (currentCandidate) {
      Candidate candidate;
      auto const& candidateIdentifier = requiredChild(*currentCandidate,
        "CandidateIdentifier", seatContext + "/FirstPreferences/Candidate");
      candidate.name = requiredAttribute(candidateIdentifier, "Id",
        seatContext + "/FirstPreferences/Candidate/CandidateIdentifier");
      candidate.id = candidateIdCounter;
      ++candidateIdCounter;
      auto const* affiliationEl = currentCandidate->FirstChildElement("Affiliation");
      auto const* affiliationIdentifier = affiliationEl ?
        affiliationEl->FirstChildElement("AffiliationIdentifier") : nullptr;
      auto const* affiliationIdEl = affiliationIdentifier ?
        affiliationIdentifier->FindAttribute("Id") : nullptr;
      if (affiliationIdEl && *affiliationIdEl->Value()) {
        candidate.party = requiredIntAttribute(*affiliationIdentifier, "Id",
          seatContext + "/FirstPreferences/Candidate/Affiliation/AffiliationIdentifier", 0);
        if (!parties.contains(candidate.party)) {
          parties[candidate.party] = Party();
          parties[candidate.party].id = candidate.party;
          parties[candidate.party].name = requiredText(
            requiredChild(*affiliationIdentifier, "RegisteredName",
              seatContext + "/FirstPreferences/Candidate/Affiliation/AffiliationIdentifier"),
            seatContext + "/FirstPreferences/Candidate/Affiliation/AffiliationIdentifier/RegisteredName");
          if (shortCodes.contains(parties[candidate.party].name)) {
            parties[candidate.party].shortCode = shortCodes.at(parties[candidate.party].name);
          }
        }
      }
      else {
        candidate.party = Candidate::Independent;
        parties[Candidate::Independent].id = Candidate::Independent;
        parties[Candidate::Independent].shortCode = "IND";
        parties[Candidate::Independent].name = "Independent";
      }
      candidates[candidate.id] = candidate;
      liveCandidateRosters[seat.id].insert(candidate.id);
      candidateNameToId[nswecCandidateKey(seat.id, candidate.name)] = candidate.id;
      candidateIdsByName[candidate.name].push_back(candidate.id);

      currentCandidate = currentCandidate->NextSiblingElement("Candidate");
    }

    auto const& pollingPlaces = requiredChild(*currentContest, "PollingPlaces", seatContext);
    auto currentBooth = pollingPlaces.FirstChildElement("PollingPlace");
    while (currentBooth) {
      Booth booth;
      auto const& boothIdentifier = requiredChild(*currentBooth,
        "PollingPlaceIdentifier", seatContext + "/PollingPlaces/PollingPlace");
      booth.name = requiredAttribute(boothIdentifier, "Name",
        seatContext + "/PollingPlaces/PollingPlace/PollingPlaceIdentifier");
      if (booth.name == "Absent" || booth.name == "Enrolment/Provisional" ||
        booth.name == "Postal" || booth.name == "iVote") {
        currentBooth = currentBooth->NextSiblingElement("PollingPlace");
        continue;
      }
      booth.id = requiredIntAttribute(boothIdentifier, "Id",
        seatContext + "/PollingPlaces/PollingPlace/PollingPlaceIdentifier", 0);
      booth.id += seat.id * 100000; // create unique booth ID for booths with the same name in different seats
      booth.parentSeat = seat.id;
      booths[booth.id] = booth;
      currentBooth = currentBooth->NextSiblingElement("PollingPlace");
      if (includeSeatBooths) {
        seat.booths.push_back(booth.id);
      }
    }

    seats[seat.id] = seat;
    currentContest = currentContest->NextSiblingElement("Contest");
  }
  if (!results.is_null()) {
    // A lot of this is just a straight up copy of the Victorian Election
    // In summary, the purpose is to match past booth data to current booth data
    // The length of the code is primarily to deal with various types of ambiguities
    // that can result from booths with the same name under redistributions
    // (and can therefore take on vastly different character depening on the
    // boundary changes) so these are largely removed unless the booth
    // changed cleanly from one seat to another.
    std::map<std::string, int> seatNameToId;
    for (auto [seatId, seat] : seats) {
      if (seatNameToId.contains(seat.name)) {
        logger << "Warning: duplicate name for " << seat.name << "!\n";
      }
      else {
        seatNameToId[seat.name] = seatId;
      }
    }
    std::set<std::string> seenBooths;
    std::set<std::string> ambiguousBooths;
    for (auto [boothId, booth] : booths) {
      if (seenBooths.contains(booth.name)) {
        ambiguousBooths.emplace(booth.name);
      }
      else {
        seenBooths.emplace(booth.name);
      }
    }
    std::map<std::string, int> boothNameToId;
    std::map<std::pair<std::string, std::string>, int> ambiguousBoothNameToId;
    for (auto [boothId, booth] : booths) {
      if (ambiguousBooths.contains(booth.name)) {
        ambiguousBoothNameToId[{booth.name, seats[booth.parentSeat].name}] = boothId;
      }
      else {
        boothNameToId[booth.name] = boothId;
      }
    }
    //PA_LOG_VAR(boothNameToId);
    //PA_LOG_VAR(ambiguousBoothNameToId);
    int dummyCandidateId = FirstHistoricalCandidateId;
    int dummyBoothId = -100000; // Low numbers that will never be mistaken for an official id
    // Not worth soft-coding this
    const std::map<std::string, int> partyIds = {
      {"LAB", 2},
      {"CDP", 4},
      {"LIB", 7},
      {"GRN", 16},
      {"CLP", 5},
      {"NAT", 8},
      {"NP", 8},
      {"SFF", 17},
      {"SA", 14},
      {"KSO", 979},
      {"SAP", 857},
      {"AJP", 376},
      {"LDP", 310},
      {"AC", 837},
      {"PHON", 937},
      {"SBP", 957},
      {"UP", -1},
      {"ORP", -1},
      {"NLT", -1},
      {"ACP", -1},
      {"FLUX", -1},
      {"IND", -1}
    };
    std::set<int> matchedIds;
    for (auto const& [seatName, seatValue] : results.items()) {
      int seatId = -1;
      if (seatNameToId.contains(seatName)) {
        seatId = seatNameToId[seatName];
      }
      std::map<int, int> indexToId;
      for (auto const& [candIndex, candValue] : seatValue["candidates"].items()) {
        int candIndexI = std::stoi(candIndex);
        auto candidateName = candValue["name"];
        std::string const candidateNameText = candidateName;
        auto party = candValue["party"];
        // Historical JSON stores the full ballot name. Prefer an exact match
        // in the same seat, then a unique exact match across the election to
        // accommodate redistributions. Ambiguous/unmatched candidates receive
        // synthetic IDs below.
        auto const candidateKey = nswecCandidateKey(seatId, candidateNameText);
        if (seatId > 0 && candidateNameToId.contains(candidateKey)
          && sameIndependentStatus(candidates.at(candidateNameToId.at(candidateKey)), party == "IND")) {
          indexToId[candIndexI] = candidateNameToId[candidateKey];
        }
        else if (candidateIdsByName.contains(candidateNameText) &&
          candidateIdsByName.at(candidateNameText).size() == 1 &&
          sameIndependentStatus(candidates.at(candidateIdsByName.at(candidateNameText).front()), party == "IND")) {
          indexToId[candIndexI] = candidateIdsByName.at(candidateNameText).front();
        }
        else {
          indexToId[candIndexI] = dummyCandidateId;
          Candidate candidate;
          candidate.id = dummyCandidateId;
          candidate.name = candidateNameText;
          if (!partyIds.contains(party)) PA_LOG_VAR(seatName);
          if (!partyIds.contains(party)) PA_LOG_VAR(party);
          candidate.party = partyIds.at(party);
          candidates[candidate.id] = candidate;
          --dummyCandidateId;
        }
      }
      for (auto const& [boothName, boothValue] : seatValue["booths"].items()) {
        if (boothName.find("Votes") != std::string::npos) {
          VoteType voteType = VoteType::Invalid;
          if (boothName == "Postal Votes") voteType = VoteType::Postal;
          if (boothName == "Absent Votes") voteType = VoteType::Absent;
          if (boothName == "Provisional Votes") voteType = VoteType::Provisional;
          if (boothName == "iVote Votes") voteType = VoteType::IVote;
          if (voteType == VoteType::Invalid) continue;
          auto fps = boothValue["fp"];
          for (auto const& [fpCandIndex, fpVotes] : fps.items()) {
            int fpCandIndexI = std::stoi(fpCandIndex);
            int fpCandId = indexToId[fpCandIndexI];
            seats[seatId].fpVotes[fpCandId][voteType] += fpVotes;
          }
          auto tcps = boothValue["tcp"];
          for (auto const& [tcpCandIndex, tcpVotes] : tcps.items()) {
            int tcpCandIndexI = std::stoi(tcpCandIndex);
            int tcpCandId = indexToId[tcpCandIndexI];
            int tcpAffiliation = candidates[tcpCandId].party;
            seats[seatId].tcpVotes[tcpAffiliation][voteType] += tcpVotes;
            seats[seatId].tcpVotesCandidate[tcpCandId][voteType] += tcpVotes;
          }
          continue;
        }
        int boothId = dummyBoothId;
        if (boothNameToId.contains(boothName)) {
          boothId = boothNameToId[boothName];
        }
        else if (ambiguousBoothNameToId.contains({ boothName, seatName })) {
          boothId = ambiguousBoothNameToId[{ boothName, seatName }];
        }
        else {
          Booth booth;
          booth.name = boothName;
          booth.id = dummyBoothId;
          booths[booth.id] = booth;
          --dummyBoothId;
        }
        if (matchedIds.contains(boothId)) {
          // If two "old" booths match to one "new" booth then we don't know
          // which "old" booth to actually compare to
          // so ... make new booths that won't match to either
          if (booths.contains(boothId)) {
            auto boothData = booths[boothId];
            boothData.id = dummyBoothId;
            booths.erase(boothId);
            booths[dummyBoothId] = boothData;
            auto& parent = seats[booths[dummyBoothId].parentSeat];
            //PA_LOG_VAR(parent.name);
            //PA_LOG_VAR(parent.booths);
            //PA_LOG_VAR(boothId);
            //PA_LOG_VAR(dummyBoothId);
            auto foundBoothId = std::find(parent.booths.begin(), parent.booths.end(), boothId);
            if (foundBoothId != parent.booths.end()) *foundBoothId = dummyBoothId;
            //PA_LOG_VAR(parent.booths);
            //logger << "Detached old ambiguous booth: " << booths[dummyBoothId].name << "\n";
            --dummyBoothId;
          }
          boothId = dummyBoothId;
          //logger << "Detached ambiguous booth: " << boothName << "\n";
          --dummyBoothId;
        }
        matchedIds.insert(boothId);
        Booth& booth = booths[boothId];
        // the parent seat refers to the seat this booth is in for the new election,
        // but it should be the one it is in for this (old) election
        booth.parentSeat = seatId;
        booth.id = boothId;
        booth.name = boothName;
        auto fps = boothValue["fp"];
        for (auto const& [fpCandIndex, fpVotes] : fps.items()) {
          int fpCandIndexI = std::stoi(fpCandIndex);
          int fpCandId = indexToId[fpCandIndexI];
          booth.fpVotes[fpCandId] = fpVotes;
          if (seatId > 0) seats[seatId].fpVotes[fpCandId][VoteType::Ordinary] += fpVotes;
        }
        auto tcps = boothValue["tcp"];
        for (auto const& [tcpCandIndex, tcpVotes] : tcps.items()) {
          int tcpCandIndexI = std::stoi(tcpCandIndex);
          int tcpCandId = indexToId[tcpCandIndexI];
          int tcpAffiliation = candidates[tcpCandId].party;
          booth.tcpVotes[tcpAffiliation] = tcpVotes;
          // Keep ordinary historical TCP in the candidate representation used
          // for live swing comparisons, as declaration counts already do.
          booth.tcpVotesCandidate[tcpCandId] = tcpVotes;
          if (seatId > 0) seats[seatId].tcpVotes[tcpAffiliation][VoteType::Ordinary] += tcpVotes;
          if (seatId > 0) seats[seatId].tcpVotesCandidate[tcpCandId][VoteType::Ordinary] += tcpVotes;
        }
        auto tpps = boothValue["tpp"];
        for (auto const& [tppCandIndex, tppVotes] : tpps.items()) {
          int tppCandIndexI = std::stoi(tppCandIndex);
          int tppCandId = indexToId[tppCandIndexI];
          int tppAffiliation = candidates[tppCandId].party;
          booth.tppVotes[tppAffiliation] = tppVotes;
          if (seatId > 0) seats[seatId].tppVotes[tppAffiliation][VoteType::Ordinary] += tppVotes;
        }
        if (seatId > 0) {
          seats[seatId].booths.push_back(booth.id);
        }
      }
    }

    // logger << "==SEATS==\n";
    // for (auto const& [seatId, seat] : seats) {
    // 	PA_LOG_VAR(seat.name);
    // 	PA_LOG_VAR(seat.id);
    // 	PA_LOG_VAR(seat.enrolment);
    // 	PA_LOG_VAR(seat.fpVotes);
    // 	PA_LOG_VAR(seat.tcpVotes);
    // 	PA_LOG_VAR(seat.tppVotes);
    // 	for (int boothId : seat.booths) {
    // 		PA_LOG_VAR(boothId);
    // 		auto const& booth = booths.at(boothId);
    // 		PA_LOG_VAR(booth.id);
    // 		PA_LOG_VAR(booth.name);
    // 		PA_LOG_VAR(booth.fpVotes);
    // 		PA_LOG_VAR(booth.tcpVotes);
    // 		PA_LOG_VAR(booth.type);
    // 	}
    // }
    // logger << "==CANDIDATES==\n";
    // for (auto const& candidate : candidates) {
    // 	PA_LOG_VAR(candidate.second.id);
    // 	PA_LOG_VAR(candidate.second.name);
    // 	if (candidate.second.party != -1) {
    // 		PA_LOG_VAR(parties[candidate.second.party].name);
    // 	}
    // 	else {
    // 		logger << "Independent\n";
    // 	}
    // }
    // logger << "==PARTIES==\n";
    // for (auto const& party : parties) {
    // 	PA_LOG_VAR(party.second.id);
    // 	PA_LOG_VAR(party.second.name);
    // 	PA_LOG_VAR(party.second.shortCode);
    // }
    logger << "Appeared to successfully load past election data\n";
  }
}

void Results2::Election::preloadQec([[maybe_unused]] nlohmann::json const& results, tinyxml2::XMLDocument const& zeros)
{
  const std::map<std::string, std::string> shortCodes = {
    {"Queensland Greens", "GRN"},
    {"Australian Labor Party (State of Queensland)", "ALP"},
    {"Liberal National Party of Queensland", "LNP"},
    {"Pauline Hanson's One Nation Queensland Division", "ON"},
    {"Katter's Australian Party (KAP)", "KAP"},
    {"Family First Queensland", "FF"},
    {"Clive Palmer's United Australia Party", "UAP"},
    {"United Australia Party", "UAP"},
    {"Independent", "IND"}
  };
  auto const& ecq = requiredChild(zeros, "ecq", "QEC preload");
  auto const& election = requiredChild(ecq, "election", "QEC preload/ecq");
  // Current-election rosters establish the identity before the first snapshot.
  // Historical JSON uses this roster only for matching, not as its election ID.
  if (results.is_null()) id = requiredIntAttribute(election, "id", "QEC preload/ecq/election", 1);
  auto const& districts = requiredChild(election, "districts", "QEC preload/ecq/election");
  auto currentDistrict = districts.FirstChildElement("district");
  if (!currentDistrict) throwInvalidXml("QEC preload/ecq/election/districts", "missing <district>");
  int candidateIdCounter = 1;
  int partyIdCounter = 1;
  std::map<std::string, int> partyNameToPartyId;
  partyNameToPartyId["Independent"] = -1;
  while (currentDistrict) {
    Seat seat;
    seat.name = requiredAttribute(*currentDistrict, "districtName", "QEC preload/district");
    seat.id = requiredIntAttribute(*currentDistrict, "number", "QEC preload/district", 0);
    if (seats.contains(seat.id)) seat = seats[seat.id]; // maintain already existing data
    auto const seatContext = "QEC preload/district[" + seat.name + "]";
    seat.enrolment = requiredIntAttribute(*currentDistrict, "enrolment", seatContext, 0);
    auto const& candidateList = requiredChild(*currentDistrict, "candidates", seatContext);
    auto currentCandidate = candidateList.FirstChildElement("candidate");
    if (!currentCandidate) throwInvalidXml(seatContext + "/candidates", "missing <candidate>");
    while (currentCandidate) {
      Candidate candidate;
      candidate.name = requiredAttribute(*currentCandidate, "ballotName",
        seatContext + "/candidates/candidate");
      candidate.id = candidateIdCounter;
      ++candidateIdCounter;
      auto const partyName = requiredAttribute(*currentCandidate, "party",
        seatContext + "/candidates/candidate");
      if (!partyNameToPartyId.contains(partyName)) {
        partyNameToPartyId[partyName] = partyIdCounter;
        ++partyIdCounter;
      }
      candidate.party = partyNameToPartyId[partyName];
      if (!parties.contains(candidate.party)) {
        parties[candidate.party] = Party();
        parties[candidate.party].id = candidate.party;
        parties[candidate.party].name = partyName;
        if (shortCodes.contains(parties[candidate.party].name)) {
          parties[candidate.party].shortCode = shortCodes.at(parties[candidate.party].name);
        }
      }
      candidates[candidate.id] = candidate;
      liveCandidateRosters[seat.id].insert(candidate.id);
      if (candidateNameToId.contains(candidate.name)) {
        logger << "WARNING: Identical candidate names found: " << candidate.name << "\n";
      }
      candidateNameToId[candidate.name] = candidate.id;
      candidateNameToId[qecCandidateKey(seat.id, candidate.name)] = candidate.id;

      currentCandidate = currentCandidate->NextSiblingElement("candidate");
    }

    auto const& countRound = requiredChild(*currentDistrict, "countRound", seatContext);
    auto const& boothList = requiredChild(countRound, "booths", seatContext + "/countRound");
    auto currentBooth = boothList.FirstChildElement("booth");
    while (currentBooth) {
      Booth booth;
      booth.id = requiredIntAttribute(*currentBooth, "id",
        seatContext + "/countRound/booths/booth", 0);
      booth.id += seat.id * 100000; // create unique booth ID for booths with the same name in different seats
      booth.name = requiredAttribute(*currentBooth, "name",
        seatContext + "/countRound/booths/booth");
      booth.type = qecPhysicalBoothType(booth.name);
      booth.parentSeat = seat.id;
      booths[booth.id] = booth;
      currentBooth = currentBooth->NextSiblingElement("booth");
      if (results.is_null() && qecVoteType(booth.name) == VoteType::Ordinary) {
        // Current physical booths are ready for direct use. Declaration labels
        // remain in the source lookup but belong to category accounts, not this
        // list: including them here as well would count their votes twice.
        seat.booths.push_back(booth.id);
      }
    }

    seats[seat.id] = seat;
    currentDistrict = currentDistrict->NextSiblingElement("district");
  }

  if (!results.is_null()) {
    // A lot of this is just a straight up copy of the Victorian Election
    // In summary, the purpose is to match past booth data to currents booth data
    // The length of the code is primarily to deal with various types of ambiguities
    // that can result from booths with the same name under redistributions
    // (and can therefore take on vastly different character depending on the
    // boundary changes) so these are largely removed unless the booth
    // changed cleanly from one seat to another.
    std::map<std::string, int> seatNameToId;
    for (auto [seatId, seat] : seats) {
      if (seatNameToId.contains(seat.name)) {
        logger << "Warning: duplicate name for " << seat.name << "!\n";
      }
      else {
        seatNameToId[seat.name] = seatId;
      }
    }
    std::set<std::string> seenBooths;
    std::set<std::string> ambiguousBooths;
    for (auto [boothId, booth] : booths) {
      if (seenBooths.contains(booth.name)) {
        ambiguousBooths.emplace(booth.name);
      }
      else {
        seenBooths.emplace(booth.name);
      }
    }
    std::map<std::string, int> boothNameToId;
    std::map<std::pair<std::string, std::string>, int> ambiguousBoothNameToId;
    for (auto [boothId, booth] : booths) {
      if (ambiguousBooths.contains(booth.name)) {
        ambiguousBoothNameToId[{booth.name, seats[booth.parentSeat].name}] = boothId;
      }
      else {
        boothNameToId[booth.name] = boothId;
      }
    }
    int dummyCandidateId = FirstHistoricalCandidateId;
    int dummyBoothId = -100000; // Low numbers that will never be mistaken for an official id
    //PA_LOG_VAR(boothNameToId);
    //PA_LOG_VAR(ambiguousBoothNameToId);
    std::set<int> matchedIds;
    for (auto const& [seatName, seatValue] : results.items()) {
      int seatId = -1;
      if (seatNameToId.contains(seatName)) {
        seatId = seatNameToId[seatName];
      }
      std::map<int, int> indexToId;
      for (auto const& [candIndex, candValue] : seatValue["candidates"].items()) {
        int candIndexI = std::stoi(candIndex);
        auto candidateName = candValue["name"];
        auto party = candValue["party"];
        auto const candidateKey = qecCandidateKey(seatId, std::string(candidateName));
        if (candidateNameToId.contains(candidateKey) &&
          sameIndependentStatus(candidates.at(candidateNameToId.at(candidateKey)), party == "Independent")) {
          indexToId[candIndexI] = candidateNameToId[candidateKey];
        }
        else {
          indexToId[candIndexI] = dummyCandidateId;
          Candidate candidate;
          candidate.id = dummyCandidateId;
          candidate.name = candidateName;
          // Usually the party also stands at this election. If it does not,
          // retain its affiliation: a withdrawn minor party is not an independent.
          if (!partyNameToPartyId.contains(party)) {
            int historicalId = partyIdCounter++;
            partyNameToPartyId[party] = historicalId;
            parties[historicalId] = Party{historicalId, party, shortCodes.contains(party) ? shortCodes.at(party) : ""};
          }
          candidate.party = partyNameToPartyId.at(party);
          candidates[candidate.id] = candidate;
          --dummyCandidateId;
        }
      }
      for (auto const& [boothName, boothValue] : seatValue["booths"].items()) {
        VoteType voteType = qecVoteType(boothName);
        if (voteType != VoteType::Ordinary) {
          auto fps = boothValue["fp"];
          for (auto const& [fpCandIndex, fpVotes] : fps.items()) {
            int fpCandIndexI = std::stoi(fpCandIndex);
            int fpCandId = indexToId[fpCandIndexI];
            seats[seatId].fpVotes[fpCandId][voteType] += fpVotes;
          }
          auto tcps = boothValue["tcp"];
          for (auto const& [tcpCandIndex, tcpVotes] : tcps.items()) {
            int tcpCandIndexI = std::stoi(tcpCandIndex);
            int tcpCandId = indexToId[tcpCandIndexI];
            int tcpAffiliation = candidates[tcpCandId].party;
            seats[seatId].tcpVotes[tcpAffiliation][voteType] += tcpVotes;
            seats[seatId].tcpVotesCandidate[tcpCandId][voteType] += tcpVotes;
          }
          continue;
        }
        int boothId = dummyBoothId;
        if (boothNameToId.contains(boothName)) {
          boothId = boothNameToId[boothName];
        }
        else if (ambiguousBoothNameToId.contains({ boothName, seatName })) {
          boothId = ambiguousBoothNameToId[{ boothName, seatName }];
        }
        else {
          Booth booth;
          booth.name = boothName;
          booth.id = dummyBoothId;
          booths[booth.id] = booth;
          --dummyBoothId;
        }
        if (matchedIds.contains(boothId)) {
          // If two "old" booths match to one "new" booth then we don't know
          // which "old" booth to actually compare to
          // so ... make new booths that won't match to either
          if (booths.contains(boothId)) {
            auto boothData = booths[boothId];
            boothData.id = dummyBoothId;
            booths.erase(boothId);
            booths[dummyBoothId] = boothData;
            auto& parent = seats[booths[dummyBoothId].parentSeat];
            //PA_LOG_VAR(parent.name);
            //PA_LOG_VAR(parent.booths);
            //PA_LOG_VAR(boothId);
            //PA_LOG_VAR(dummyBoothId);
            auto foundBoothId = std::find(parent.booths.begin(), parent.booths.end(), boothId);
            if (foundBoothId != parent.booths.end()) *foundBoothId = dummyBoothId;
            //PA_LOG_VAR(parent.booths);
            logger << "Detached old ambiguous booth: " << booths[dummyBoothId].name << "\n";
            --dummyBoothId;
          }
          boothId = dummyBoothId;
          logger << "Detached ambiguous booth: " << boothName << "\n";
          --dummyBoothId;
        }
        matchedIds.insert(boothId);
        Booth& booth = booths[boothId];
        // the parent seat refers to the seat this booth is in for the new election,
        // but it should be the one it is in for this (old) election
        booth.parentSeat = seatId;
        booth.id = boothId;
        booth.name = boothName;
        // Identity matching decides which historical count belongs to a venue;
        // it must not decide the voting channel. Classify after matching so
        // unmatched and detached ambiguous records retain their old channel too.
        booth.type = qecPhysicalBoothType(booth.name);
        auto fps = boothValue["fp"];
        for (auto const& [fpCandIndex, fpVotes] : fps.items()) {
          int fpCandIndexI = std::stoi(fpCandIndex);
          int fpCandId = indexToId[fpCandIndexI];
          booth.fpVotes[fpCandId] = fpVotes;
          if (seatId > 0) seats[seatId].fpVotes[fpCandId][VoteType::Ordinary] += fpVotes;
        }
        auto tcps = boothValue["tcp"];
        for (auto const& [tcpCandIndex, tcpVotes] : tcps.items()) {
          int tcpCandIndexI = std::stoi(tcpCandIndex);
          int tcpCandId = indexToId[tcpCandIndexI];
          int tcpAffiliation = candidates[tcpCandId].party;
          booth.tcpVotes[tcpAffiliation] = tcpVotes;
          booth.tcpVotesCandidate[tcpCandId] = tcpVotes;
          if (seatId > 0) seats[seatId].tcpVotes[tcpAffiliation][VoteType::Ordinary] += tcpVotes;
          if (seatId > 0) seats[seatId].tcpVotesCandidate[tcpCandId][VoteType::Ordinary] += tcpVotes;
        }
        if (seatId > 0) {
          seats[seatId].booths.push_back(booth.id);
        }
      }
    }
  }

  // logger << "Qec Preload\n";
  // PA_LOG_VAR(booths.size());
  // logger << "==SEATS==\n";
  // for (auto const& [seatId, seat] : seats) {
  // 	PA_LOG_VAR(seat.name);
  // 	PA_LOG_VAR(seat.id);
  // 	PA_LOG_VAR(seat.enrolment);
  // 	PA_LOG_VAR(seat.fpVotes);
  // 	PA_LOG_VAR(seat.tcpVotes);
  // 	PA_LOG_VAR(seat.tppVotes);
  // 	PA_LOG_VAR(seat.booths);
  // 	for (int boothId : seat.booths) {
  // 		PA_LOG_VAR(boothId);
  // 		auto const& booth = booths.at(boothId);
  // 		PA_LOG_VAR(booth.id);
  // 		PA_LOG_VAR(booth.name);
  // 		PA_LOG_VAR(booth.fpVotes);
  // 		PA_LOG_VAR(booth.tcpVotes);
  // 		PA_LOG_VAR(booth.type);
  // 	}
  // }
  // logger << "==CANDIDATES==\n";
  // for (auto const& candidate : candidates) {
  // 	PA_LOG_VAR(candidate.second.id);
  // 	PA_LOG_VAR(candidate.second.name);
  // 	if (candidate.second.party != -1) {
  // 		PA_LOG_VAR(parties[candidate.second.party].name);
  // 	}
  // 	else {
  // 		logger << "Independent\n";
  // 	}
  // }
  // logger << "==PARTIES==\n";
  // for (auto const& party : parties) {
  // 	PA_LOG_VAR(party.second.id);
  // 	PA_LOG_VAR(party.second.name);
  // 	PA_LOG_VAR(party.second.shortCode);
  // }
  logger << "Appeared to successfully load past election data\n";
}

void Results2::Election::loadWaecBaseline(nlohmann::json const& baseline)
{
  // The published 2021 report supplies final counts; the preparation script
  // partitions them into the new reporting categories without duplicating any
  // candidate's ballots. Real and reconstructed comparisons are distinguished
  // here so the live model can retain uncertainty about synthetic comparisons.
  // A linked booth receives its CURRENT identity; historical-only accounts
  // contribute category composition but can never accidentally match a venue.
  if (baseline.at("schema_version") != 1 || baseline.at("previous_election") != termCode)
    throw std::runtime_error("Incompatible WA historical baseline.");
  int currentId = hashName(baseline.at("election_date").get<std::string>());
  seats.clear(); booths.clear(); candidates.clear(); parties.clear();
  std::map<std::string,int> partyIds, candidateIds;
  auto readCounts = [&](auto const& source, auto& destination, auto const& districtCandidates) {
    for (auto const& [key, value] : source.items()) {
      int count = value.template get<int>();
      if (count < 0 || !districtCandidates.contains(key))
        throw std::runtime_error("Invalid prepared WA historical candidate count.");
      destination[candidateIds.at(key)] += count;
    }
  };
  for (auto const& [districtName, row] : baseline.at("districts").items()) {
    Seat seat; seat.name = districtName; seat.id = hashName(districtName); seat.enrolment = row.at("enrolment");
    auto const& roster = row.at("candidates");
    for (auto const& [key, candidate] : roster.items()) {
      std::string code = candidate.at("party");
      if (!partyIds.contains(code)) {
        // Independent candidates need their reserved affiliation so the live
        // model keeps each person's vote separate, as it does in other feeds.
        int party = code == "IND" ? Candidate::Independent : int(partyIds.size())+1;
        partyIds[code] = party; parties[party] = {party,code,code};
      }
      if (!candidateIds.contains(key)) {
        int candidateId = int(candidateIds.size())+1;
        candidateIds[key] = candidateId;
        candidates[candidateId] = {candidateId,candidate.at("name"),partyIds.at(code)};
      }
    }
    int unlinked = 0;
    for (auto const& record : row.at("booths")) {
      Booth booth;
      booth.id = record.at("number").is_null()
        ? hashName("WA historical only/"+districtName+"/"+std::to_string(unlinked++))
        : waecBoothId(currentId,seat.id,record.at("number"));
      if (booths.contains(booth.id)) throw std::runtime_error("Duplicate prepared WA venue link.");
      booth.name = record.at("name"); booth.parentSeat = seat.id;
      booth.comparisonSeat = record.at("comparison_seat");
      booth.type = record.at("kind") == "ppvc" ? Booth::Type::Ppvc : Booth::Type::Normal;
      booth.syntheticBaseline = record.at("synthetic");
      readCounts(record.at("fp"),booth.fpVotes,roster);
      readCounts(record.at("tcp"),booth.tcpVotesCandidate,roster);
      for (auto const& [candidate,count] : booth.tcpVotesCandidate)
        booth.tcpVotes[candidates.at(candidate).party] += count;
      seat.booths.push_back(booth.id); booths.emplace(booth.id,std::move(booth));
    }
    std::map<std::string,VoteType> types{{"Absent",VoteType::Absent},{"Postal",VoteType::Postal},
      {"SIR",VoteType::SIR},{"Provisional",VoteType::Provisional}};
    for (auto const& [categoryName, record] : row.at("declarations").items()) {
      auto type = types.at(categoryName);
      if (record.at("synthetic")) seat.syntheticBaselineTypes.insert(type);
      std::map<int,int> fp,tcp;
      readCounts(record.at("fp"),fp,roster); readCounts(record.at("tcp"),tcp,roster);
      for (auto const& [candidate,count] : fp) seat.fpVotes[candidate][type] += count;
      for (auto const& [candidate,count] : tcp) {
        seat.tcpVotesCandidate[candidate][type] += count;
        seat.tcpVotes[candidates.at(candidate).party][type] += count;
      }
    }
    seats.emplace(seat.id,std::move(seat));
  }
}

void Results2::Election::preloadWaec(tinyxml2::XMLDocument const& candidatesXml, tinyxml2::XMLDocument const& boothsXml)
{
  // The pre-election rosters define resident-count identities, not results.
  // Venue GUIDs describe buildings shared by seats; district + booth number
  // identifies the particular ballot account within that election only.
  auto const& event = requiredChild(boothsXml, "ElectionEvent", "WAEC booth preload");
  id = hashName(requiredAttribute(event, "ElectionDate", "WAEC booth preload"));
  auto const& candidatesEvent = requiredChild(candidatesXml, "ElectionEvent", "WAEC candidate preload");
  if (hashName(requiredAttribute(candidatesEvent, "ElectionDate", "WAEC candidate preload")) != id)
    throwInvalidXml("WAEC preload", "candidate and booth elections differ");
  auto currentRegion = boothsXml.FirstChildElement()->FirstChildElement("ElectionRegion");
  while (currentRegion) {

    auto currentDistrict = currentRegion->FirstChildElement("ElectionDistrict");
    while (currentDistrict) {

      Seat seat;
      seat.name = currentDistrict->Attribute("Name");
      seat.id = hashName(seat.name);
      if (seats.contains(seat.id)) seat = seats[seat.id];
      seat.enrolment = currentDistrict->IntAttribute("Enrolment");

      auto currentBooth = currentDistrict->FirstChildElement("OrdinaryPollingPlace");
      while (currentBooth) {
        Booth booth;
        booth.id = waecBoothId(id, seat.id, requiredAttribute(*currentBooth, "Number", "WAEC booth preload"));
        if (booths.contains(booth.id)) throwInvalidXml("WAEC booth preload", "duplicate booth identity");
        booth.name = currentBooth->Attribute("Name");
        booth.type = booth.name.find("Early Polling Place") != std::string::npos ? Booth::Type::Ppvc : Booth::Type::Normal;
        booth.incrementalFp = booth.type == Booth::Type::Ppvc;
        booth.parentSeat = seat.id;
        booths[booth.id] = booth;
        seat.booths.push_back(booth.id);

        currentBooth = currentBooth->NextSiblingElement("OrdinaryPollingPlace");
      }

      seats[seat.id] = seat;
      currentDistrict = currentDistrict->NextSiblingElement("ElectionDistrict");
    }

    currentRegion = currentRegion->NextSiblingElement("ElectionRegion");
  }

  int candidateIdCounter = 1;
  int partyIdCounter = 1;
  std::map<std::string, int> partyShortCodeToPartyId;

  currentRegion = candidatesXml.FirstChildElement()->FirstChildElement("ElectionRegion");
  while (currentRegion) {
    auto currentDistrict = currentRegion->FirstChildElement("ElectionDistrict");
    while (currentDistrict) {
      auto seatId = hashName(currentDistrict->Attribute("Name"));
      Seat& seat = seats.at(seatId);

      auto currentCandidate = currentDistrict->FirstChildElement("LA")->FirstChildElement("Candidate");
      while (currentCandidate) {
        Candidate candidate;
        candidate.name = currentCandidate->Attribute("BallotPaperName");
        candidate.id = candidateIdCounter;
        ++candidateIdCounter;
        std::string partyShortCode = currentCandidate->Attribute("RegisteredPartyAbbreviation");
        // Unendorsed ballot entries need an explicit Other identity. A blank
        // party code is not evidence that the person is an independent.
        if (partyShortCode.empty()) partyShortCode = "OTH";
        if (!partyShortCodeToPartyId.contains(partyShortCode)) {
          partyShortCodeToPartyId[partyShortCode] = partyIdCounter;
          ++partyIdCounter;
        }
        // IND is an affiliation marker, not one pooled candidate. The reserved
        // value makes mapPartyId retain each independent's separate identity.
        candidate.party = partyShortCode == "IND" ? Candidate::Independent : partyShortCodeToPartyId[partyShortCode];
        if (!parties.contains(candidate.party)) {
          parties[candidate.party] = Party();
          parties[candidate.party].id = candidate.party;
          parties[candidate.party].name = currentCandidate->Attribute("RegisteredPartyBallotPaperName");
          parties[candidate.party].shortCode = partyShortCode;
        }
        candidates[candidate.id] = candidate;
        auto key = waecCandidateKey(seat.id, candidate.name);
        if (candidateNameToId.contains(key)) throwInvalidXml("WAEC candidate preload", "duplicate district candidate");
        candidateNameToId[key] = candidate.id;
        liveCandidateRosters[seat.id].insert(candidate.id);

        // Initialise the votes for this candidate in all booths in the seat
        for (auto const& boothId : seat.booths) {
          booths[boothId].fpVotes[candidate.id] = 0;
        }
      
        currentCandidate = currentCandidate->NextSiblingElement("Candidate");
      }

      currentDistrict = currentDistrict->NextSiblingElement("ElectionDistrict");
    }

    currentRegion = currentRegion->NextSiblingElement("ElectionRegion");
  }

  // logger << "Waec Preload\n";
  // PA_LOG_VAR(booths.size());
  // logger << "==SEATS==\n";
  // for (auto const& [seatId, seat] : seats) {
  // 	PA_LOG_VAR(seat.name);
  // 	PA_LOG_VAR(seat.id);
  // 	PA_LOG_VAR(seat.enrolment);
  // 	PA_LOG_VAR(seat.booths);
  // 	for (int boothId : seat.booths) {
  // 		PA_LOG_VAR(boothId);
  // 		auto const& booth = booths.at(boothId);
  // 		PA_LOG_VAR(booth.id);
  // 		PA_LOG_VAR(booth.name);
  // 		PA_LOG_VAR(booth.type);
  // 	}
  // }
  // logger << "==CANDIDATES==\n";
  // for (auto const& candidate : candidates) {
  // 	PA_LOG_VAR(candidate.second.id);
  // 	PA_LOG_VAR(candidate.second.name);
  // 	if (candidate.second.party != -1) {
  // 		PA_LOG_VAR(parties[candidate.second.party].name);
  // 	}
  // 	else {
  // 		logger << "Independent\n";
  // 	}
  // }
  // logger << "==PARTIES==\n";
  // for (auto const& party : parties) {
  // 	PA_LOG_VAR(party.second.id);
  // 	PA_LOG_VAR(party.second.name);
  // 	PA_LOG_VAR(party.second.shortCode);
  // }
  logger << "Appeared to successfully load past election data\n";
}



Results2::VoteType getBoothVoteTypeEcsa(std::string boothName) {
  if (boothName == "Early Voting Absent Ordinary Votes") return Results2::VoteType::PrePoll;
  if (boothName == "Polling Day Absent Ordinary Votes") return Results2::VoteType::Absent;
  if (boothName == "Postal Votes") return Results2::VoteType::Postal;
  if (boothName == "Polling Day Declaration Votes") return Results2::VoteType::Provisional;
  if (boothName == "Early Voting Declaration Votes") return Results2::VoteType::EarlyProvisional;
  if (boothName == "Electoral Visitor/Mobile Declaration Votes") return Results2::VoteType::EVM;
  if (boothName == "Telephone/Interstate/Overseas Declaration Votes") return Results2::VoteType::TIO;
  return Results2::VoteType::Ordinary;
};

int generateBoothIdEcsa(int seatId, std::string boothName) {
	// Booths with ID of zero are declaration/absent votes
	// create a unique ID for this booth
	return seatId * 1000 + int(getBoothVoteTypeEcsa(boothName));
}

std::string get2026SeatNameFor2022SaResults(std::string const& seatName)
{
	if (seatName == "Frome") return "Ngadjuri";
	return seatName;
}

bool Results2::Election::allocate2022saDeclarationVotes(int seatId, std::string const& seatName,
  nlohmann::json& seatValue, std::map<int, int> const& indexToId)
{
  if (!seatValue.contains("booths")) return false;
  auto& seatBooths = seatValue["booths"];
  if (!seatBooths.contains("Declaration Votes")) return false;
  if (seatId <= 0) {
    logger << "WARNING: Could not resolve seat for ECSA declaration vote split in seat " << seatName << "\n";
    return false;
  }
  auto declarationBooth = seatBooths["Declaration Votes"];

  auto partyCodeForCandidateIndex = [&](int candidateIndex) {
    auto candidateIndexString = std::to_string(candidateIndex);
    if (seatValue.contains("candidates") && seatValue["candidates"].contains(candidateIndexString)) {
      auto const& candidateValue = seatValue["candidates"][candidateIndexString];
      if (candidateValue.contains("party") && candidateValue["party"].is_string()) {
        return std::string(candidateValue["party"]);
      }
    }
    if (!indexToId.contains(candidateIndex)) return std::string("IND");
    int candidateId = indexToId.at(candidateIndex);
    if (!candidates.contains(candidateId)) return std::string("IND");
    int partyId = candidates[candidateId].party;
    if (partyId < 0 || !parties.contains(partyId)) return std::string("IND");
    return parties[partyId].shortCode;
  };

  std::vector<int> orderedCandidateIndices;
  for (auto const& [fpCandIndex, _] : declarationBooth["fp"].items()) {
    orderedCandidateIndices.push_back(std::stoi(fpCandIndex));
  }
  std::sort(orderedCandidateIndices.begin(), orderedCandidateIndices.end());

  std::vector<int> candidateIds;
  std::vector<int> originalFpVotes;
  std::vector<double> originalMinorWeights;
  int laborCandidatePos = -1;
  int liberalCandidatePos = -1;
  int greensCandidatePos = -1;
  int oneNationCandidatePos = -1;
  int totalOriginalFpVotes = 0;
  for (int candidateIndex : orderedCandidateIndices) {
    int candidateId = indexToId.at(candidateIndex);
    candidateIds.push_back(candidateId);
    int votes = int(declarationBooth["fp"][std::to_string(candidateIndex)]);
    originalFpVotes.push_back(votes);
    totalOriginalFpVotes += votes;
    std::string partyCode = partyCodeForCandidateIndex(candidateIndex);
    if (partyCode == "ALP") laborCandidatePos = int(candidateIds.size()) - 1;
    else if (partyCode == "LIB") liberalCandidatePos = int(candidateIds.size()) - 1;
    else if (partyCode == "GRN") greensCandidatePos = int(candidateIds.size()) - 1;
    else if (partyCode == "ONP") oneNationCandidatePos = int(candidateIds.size()) - 1;
  }

  std::vector<int> tcpCandidateIndices;
  for (auto const& [tcpCandIndex, _] : declarationBooth["tcp"].items()) {
    tcpCandidateIndices.push_back(std::stoi(tcpCandIndex));
  }
  std::sort(tcpCandidateIndices.begin(), tcpCandidateIndices.end());
  if (tcpCandidateIndices.size() != 2) {
    logger << "Unexpected TCP structure for ECSA declaration vote in seat: " << seatName << "\n";
    return true;
  }

  std::array<int, 2> tcpCandidateIds = {
    indexToId.at(tcpCandidateIndices[0]),
    indexToId.at(tcpCandidateIndices[1])
  };
  std::array<int, 2> originalTcpVotes = {
    int(declarationBooth["tcp"][std::to_string(tcpCandidateIndices[0])]),
    int(declarationBooth["tcp"][std::to_string(tcpCandidateIndices[1])])
  };
  int totalOriginalTcpVotes = originalTcpVotes[0] + originalTcpVotes[1];

  auto originalFpShare = [&](int candidatePos) -> double {
    if (candidatePos < 0 || totalOriginalFpVotes == 0) return 0.0;
    return double(originalFpVotes[candidatePos]) / double(totalOriginalFpVotes);
  };

  double laborBaseShare = originalFpShare(laborCandidatePos);
  double liberalBaseShare = originalFpShare(liberalCandidatePos);
  double greensBaseShare = originalFpShare(greensCandidatePos);
  double oneNationBaseShare = originalFpShare(oneNationCandidatePos);

  double minorBaseShare = 1.0 - laborBaseShare - liberalBaseShare - greensBaseShare;
  if (minorBaseShare < 0.0) minorBaseShare = 0.0;
  int totalOriginalMinorVotes = 0;
  int totalOriginalNonOnpMinorVotes = 0;
  for (size_t candidatePos = 0; candidatePos < candidateIds.size(); ++candidatePos) {
    if (int(candidatePos) == laborCandidatePos ||
      int(candidatePos) == liberalCandidatePos ||
      int(candidatePos) == greensCandidatePos) {
      originalMinorWeights.push_back(0.0);
      continue;
    }
    originalMinorWeights.push_back(originalFpVotes[candidatePos]);
    totalOriginalMinorVotes += originalFpVotes[candidatePos];
    if (int(candidatePos) != oneNationCandidatePos) {
      totalOriginalNonOnpMinorVotes += originalFpVotes[candidatePos];
    }
  }

  auto buildFpVotes = [&](SaDeclarationCategory const& category, int totalCategoryVotes) {
    double laborShare = clampShare(laborBaseShare + category.laborFpOffset);
    double liberalShare = clampShare(liberalBaseShare + category.liberalFpOffset);
    double greensShare = clampShare(greensBaseShare + category.greensFpOffset);
    double majorShareSum = laborShare + liberalShare + greensShare;
    if (majorShareSum > 0.97) {
      double scale = 0.97 / majorShareSum;
      laborShare *= scale;
      liberalShare *= scale;
      greensShare *= scale;
      majorShareSum = laborShare + liberalShare + greensShare;
    }
    double remainderShare = std::max(0.0, 1.0 - majorShareSum);
    double oneNationShare = 0.0;
    if (oneNationCandidatePos >= 0) {
      oneNationShare = std::min(remainderShare, oneNationBaseShare);
      remainderShare -= oneNationShare;
    }

    std::vector<double> weights(candidateIds.size(), 0.0);
    for (size_t candidatePos = 0; candidatePos < candidateIds.size(); ++candidatePos) {
      if (int(candidatePos) == laborCandidatePos) weights[candidatePos] = laborShare;
      else if (int(candidatePos) == liberalCandidatePos) weights[candidatePos] = liberalShare;
      else if (int(candidatePos) == greensCandidatePos) weights[candidatePos] = greensShare;
      else if (int(candidatePos) == oneNationCandidatePos) weights[candidatePos] = oneNationShare;
      else if (totalOriginalNonOnpMinorVotes > 0) weights[candidatePos] = remainderShare * originalMinorWeights[candidatePos] / double(totalOriginalNonOnpMinorVotes);
      else weights[candidatePos] = remainderShare / double(std::max<size_t>(1, candidateIds.size() - size_t(laborCandidatePos >= 0) - size_t(liberalCandidatePos >= 0) - size_t(greensCandidatePos >= 0) - size_t(oneNationCandidatePos >= 0)));
    }
    return allocateVotes(totalCategoryVotes, weights, 1);
  };

  auto buildTcpVotes = [&](SaDeclarationCategory const& category, int totalCategoryVotes) {
    std::array<double, 2> weights = { 0.5, 0.5 };
    int laborTcpPos = -1;
    int liberalTcpPos = -1;
    int thirdTcpPos = -1;
    for (int pos = 0; pos < 2; ++pos) {
      std::string partyCode = partyCodeForCandidateIndex(tcpCandidateIndices[pos]);
      if (partyCode == "ALP") laborTcpPos = pos;
      else if (partyCode == "LIB") liberalTcpPos = pos;
      else thirdTcpPos = pos;
    }
    if (totalOriginalTcpVotes > 0) {
      double laborTcpShare = laborTcpPos >= 0 ? double(originalTcpVotes[laborTcpPos]) / double(totalOriginalTcpVotes) : 0.0;
      if (laborTcpPos >= 0) {
        laborTcpShare = clampShare(laborTcpShare + category.laborTcpOffset);
        if (liberalTcpPos >= 0) {
          weights[laborTcpPos] = laborTcpShare;
          weights[liberalTcpPos] = 1.0 - laborTcpShare;
        }
        else if (thirdTcpPos >= 0) {
          weights[laborTcpPos] = laborTcpShare;
          weights[thirdTcpPos] = 1.0 - laborTcpShare;
        }
      }
      else if (liberalTcpPos >= 0 && thirdTcpPos >= 0) {
        double thirdShare = double(originalTcpVotes[thirdTcpPos]) / double(totalOriginalTcpVotes);
        thirdShare = clampShare(thirdShare + category.laborTcpOffset);
        weights[thirdTcpPos] = thirdShare;
        weights[liberalTcpPos] = 1.0 - thirdShare;
      }
    }
    return allocateVotes(totalCategoryVotes, { weights[0], weights[1] }, 1);
  };

  auto makeBoothJson = [&](std::vector<int> const& fpVotes, std::array<int, 2> const& tcpVotes) {
    nlohmann::json boothJson;
    boothJson["synthetic_category_baseline"] = true;
    for (size_t candidatePos = 0; candidatePos < candidateIds.size(); ++candidatePos) {
      boothJson["fp"][std::to_string(orderedCandidateIndices[candidatePos])] = fpVotes[candidatePos];
    }
    for (int tcpPos = 0; tcpPos < 2; ++tcpPos) {
      boothJson["tcp"][std::to_string(tcpCandidateIndices[tcpPos])] = tcpVotes[tcpPos];
    }
    return boothJson;
  };

  auto addOrMergeBooth = [&](std::string const& boothName, std::vector<int> const& fpVotes, std::array<int, 2> const& tcpVotes) {
    nlohmann::json boothJson = makeBoothJson(fpVotes, tcpVotes);
    if (!seatBooths.contains(boothName)) {
      seatBooths[boothName] = boothJson;
      return;
    }
    seatBooths[boothName]["synthetic_category_baseline"] = true;
    for (auto const& [fpCandIndex, fpVotesValue] : boothJson["fp"].items()) {
      seatBooths[boothName]["fp"][fpCandIndex] = int(seatBooths[boothName]["fp"].value(fpCandIndex, 0)) + int(fpVotesValue);
    }
    for (auto const& [tcpCandIndex, tcpVotesValue] : boothJson["tcp"].items()) {
      seatBooths[boothName]["tcp"][tcpCandIndex] = int(seatBooths[boothName]["tcp"].value(tcpCandIndex, 0)) + int(tcpVotesValue);
    }
  };

  std::vector<int> ppvcBoothIds;
  for (auto const& [existingBoothId, existingBooth] : booths) {
    if (existingBooth.parentSeat == seatId && existingBooth.type == Booth::Type::Ppvc) {
      ppvcBoothIds.push_back(existingBoothId);
    }
  }
  std::sort(ppvcBoothIds.begin(), ppvcBoothIds.end());

  auto ppvcSplitWeights = [&]() {
    std::vector<double> weights(ppvcBoothIds.size(), 1.0);
    if (seatName != "Stuart" || ppvcBoothIds.size() != 2) return weights;

    int portPiriePos = -1;
    int portAugustaPos = -1;
    for (size_t boothPos = 0; boothPos < ppvcBoothIds.size(); ++boothPos) {
      std::string const& boothName = booths[ppvcBoothIds[boothPos]].name;
      if (boothName == "Port Pirie Early Voting Centre") portPiriePos = int(boothPos);
      else if (boothName == "Port Augusta Early Voting Centre") portAugustaPos = int(boothPos);
    }

    if (portPiriePos >= 0 && portAugustaPos >= 0) {
      weights[portPiriePos] = 0.8;
      weights[portAugustaPos] = 0.2;
    }
    return weights;
  };

  std::vector<double> baseWeights;
  for (auto const& category : SaDeclarationBaseCategories) {
    baseWeights.push_back(category.share);
  }
  auto baseFpTotals = allocateVotes(totalOriginalFpVotes, baseWeights, 0);
  auto baseTcpTotals = allocateVotes(totalOriginalTcpVotes, baseWeights, 0);

  for (size_t categoryIndex = 0; categoryIndex < SaDeclarationBaseCategories.size(); ++categoryIndex) {
    auto const& category = SaDeclarationBaseCategories[categoryIndex];
    int categoryFpTotal = baseFpTotals[categoryIndex];
    int categoryTcpTotal = baseTcpTotals[categoryIndex];
    auto categoryFpVotes = buildFpVotes(category, categoryFpTotal);
    auto categoryTcpVector = buildTcpVotes(category, categoryTcpTotal);
    std::array<int, 2> categoryTcpVotes = { categoryTcpVector[0], categoryTcpVector[1] };

    if (category.distributeAcrossPpvc) {
      if (ppvcBoothIds.empty()) {
        logger << "WARNING: No PPVC booths found for seat " << seatName << " when splitting declaration vote\n";
        addOrMergeBooth("Early Voting Absent Ordinary Votes", categoryFpVotes, categoryTcpVotes);
        continue;
      }
      auto boothWeights = ppvcSplitWeights();
      auto boothFpTotals = allocateVotes(categoryFpTotal, boothWeights, 0);
      auto boothTcpTotals = allocateVotes(categoryTcpTotal, boothWeights, 0);
      for (size_t boothPos = 0; boothPos < ppvcBoothIds.size(); ++boothPos) {
        int boothId = ppvcBoothIds[boothPos];
        auto boothFpVotes = allocateVotes(boothFpTotals[boothPos],
          std::vector<double>(categoryFpVotes.begin(), categoryFpVotes.end()), 0);
        auto boothTcpVector = allocateVotes(boothTcpTotals[boothPos],
          { double(categoryTcpVotes[0]), double(categoryTcpVotes[1]) }, 0);
        addOrMergeBooth(booths[boothId].name, boothFpVotes, { boothTcpVector[0], boothTcpVector[1] });
      }
    }
    else {
      addOrMergeBooth(category.boothName, categoryFpVotes, categoryTcpVotes);
    }
  }

  for (auto const& category : SaDeclarationExtraCategories) {
    int categoryFpTotal = std::max(1, int(std::round(totalOriginalFpVotes * category.share)));
    int categoryTcpTotal = std::max(1, int(std::round(totalOriginalTcpVotes * category.share)));
    auto categoryFpVotes = buildFpVotes(category, categoryFpTotal);
    auto categoryTcpVector = buildTcpVotes(category, categoryTcpTotal);
    addOrMergeBooth(category.boothName, categoryFpVotes, { categoryTcpVector[0], categoryTcpVector[1] });
  }

  seatBooths.erase("Declaration Votes");
  return true;
}


void Results2::Election::preloadEcsa([[maybe_unused]] nlohmann::json const& results, tinyxml2::XMLDocument const& zeros)
{
	auto const& detail = requiredChild(zeros, "HouseOfAssemblyDetail", "ECSA preload");
	auto const& districts = requiredChild(detail, "districts", "ECSA preload/HouseOfAssemblyDetail");
	auto currentDistrict = districts.FirstChildElement("district");
  if (!currentDistrict) {
    throwInvalidXml("ECSA preload/HouseOfAssemblyDetail/districts", "missing <district>");
  }
	int partyIdCounter = 1;
	std::map<std::string, int> partyNameToPartyId;
  std::map<int, std::vector<int>> seatCandidateIds;
  // Only current ballot entries can establish a cross-election link.
  EcsaCandidateMatches ecsaCandidateMatchToId;
	partyNameToPartyId["IND"] = -1;
	while (currentDistrict) {
		Seat seat;
    seat.name = requiredText(
      requiredChild(*currentDistrict, "district_name", "ECSA preload/district"),
      "ECSA preload/district/district_name");
    seat.id = requiredIntText(
      requiredChild(*currentDistrict, "district_id", "ECSA preload/district"),
      "ECSA preload/district/district_id", 0);
    if (seats.contains(seat.id)) seat = seats[seat.id]; // maintain already existing data
    auto const seatContext = "ECSA preload/district[" + seat.name + "]";
    auto const& firstPreferences = requiredChild(*currentDistrict, "first_preferences", seatContext);
    auto currentCandidate = firstPreferences.FirstChildElement("candidate");
    if (!currentCandidate) throwInvalidXml(seatContext + "/first_preferences", "missing <candidate>");
    while (currentCandidate) {
      Candidate candidate;
      candidate.name = requiredText(
        requiredChild(*currentCandidate, "candidate_name",
          seatContext + "/first_preferences/candidate"),
        seatContext + "/first_preferences/candidate/candidate_name");
      candidate.id = requiredIntText(
        requiredChild(*currentCandidate, "candidate_id",
          seatContext + "/first_preferences/candidate"),
        seatContext + "/first_preferences/candidate/candidate_id", 0);
      auto const partyName = requiredText(
        requiredChild(*currentCandidate, "affiliation",
          seatContext + "/first_preferences/candidate"),
        seatContext + "/first_preferences/candidate/affiliation");
      if (!partyNameToPartyId.contains(partyName)) {
        partyNameToPartyId[partyName] = partyIdCounter;
        ++partyIdCounter;
      }
      candidate.party = partyNameToPartyId[partyName];
      if (!parties.contains(candidate.party)) {
        parties[candidate.party] = Party();
        parties[candidate.party].id = candidate.party;
        parties[candidate.party].name = partyName;
        parties[candidate.party].shortCode = partyName;
      }
			candidates[candidate.id] = candidate;
      registerEcsaCandidateMatch(ecsaCandidateMatchToId, candidate, parties.at(candidate.party));
      seatCandidateIds[seat.id].push_back(candidate.id);
			if (candidateNameToId.contains(candidate.name)) {
				logger << "WARNING: Identical candidate names found: " << candidate.name << "\n";
			}
      candidateNameToId[candidate.name] = candidate.id;

      auto const& pollingPlaces = requiredChild(*currentCandidate, "polling_places",
        seatContext + "/first_preferences/candidate");
      auto currentBooth = pollingPlaces.FirstChildElement("polling_place");
      while (currentBooth) {
        int boothId = integerTextOrZero(
          requiredChild(*currentBooth, "polling_place_id",
            seatContext + "/first_preferences/candidate/polling_places/polling_place"),
          seatContext + "/first_preferences/candidate/polling_places/polling_place/polling_place_id");
        std::string boothName = requiredText(
          requiredChild(*currentBooth, "polling_place_name",
            seatContext + "/first_preferences/candidate/polling_places/polling_place"),
          seatContext + "/first_preferences/candidate/polling_places/polling_place/polling_place_name");
        if (isKnownCancelledEcsaBooth(termCode, seat.name, boothName)) {
          currentBooth = currentBooth->NextSiblingElement("polling_place");
          continue;
        }
        auto voteType = getBoothVoteTypeEcsa(boothName);
        if (voteType != VoteType::Ordinary) {
          currentBooth = currentBooth->NextSiblingElement("polling_place");
          continue; // Don't actually create booths for declaration votes
        }
        if (boothId == 0) boothId = generateBoothIdEcsa(seat.id, boothName);
        if (!booths.contains(boothId)) {
          booths[boothId] = Booth();
          booths[boothId].id = boothId;
          booths[boothId].name = boothName;
          booths[boothId].parentSeat = seat.id;
          // If the booth name contains "Early Voting Centre" then mark it as a PPVC
          if (booths[boothId].name.find("Early Voting Centre") != std::string::npos
            || booths[boothId].name.find("Early voting Centre") != std::string::npos) {
            booths[boothId].type = Booth::Type::Ppvc;
          }
          if (results.is_null()) {
            // If there are no results - we're doing the current election,
            // we won't need to do a booth alignment so adding booths to seats
            // need to happen here
            seat.booths.push_back(boothId);
          }
        }
        currentBooth = currentBooth->NextSiblingElement("polling_place");
      }

      currentCandidate = currentCandidate->NextSiblingElement("candidate");
    }

    seats[seat.id] = seat;
    currentDistrict = currentDistrict->NextSiblingElement("district");
  }

  if (!results.is_null()) {
    // A lot of this is just a straight up copy of the Victorian Election
    // In summary, the purpose is to match past booth data to currents booth data
    // The length of the code is primarily to deal with various types of ambiguities
    // that can result from booths with the same name under redistributions
    // (and can therefore take on vastly different character depending on the
    // boundary changes) so these are largely removed unless the booth
    // changed cleanly from one seat to another.
    std::map<std::string, int> seatNameToId;
    for (auto [seatId, seat] : seats) {
      if (seatNameToId.contains(seat.name)) {
        logger << "Warning: duplicate name for " << seat.name << "!\n";
      }
      else {
        seatNameToId[seat.name] = seatId;
      }
    }
    std::set<std::string> seenBooths;
    std::set<std::string> ambiguousBooths;
    for (auto [boothId, booth] : booths) {
      if (seenBooths.contains(booth.name)) {
        ambiguousBooths.emplace(booth.name);
      }
      else {
        seenBooths.emplace(booth.name);
      }
    }
    std::map<std::string, int> boothNameToId;
    std::map<std::pair<std::string, std::string>, int> ambiguousBoothNameToId;
    for (auto [boothId, booth] : booths) {
      if (ambiguousBooths.contains(booth.name)) {
        ambiguousBoothNameToId[{booth.name, seats[booth.parentSeat].name}] = boothId;
      }
      else {
        boothNameToId[booth.name] = boothId;
      }
    }
    int dummyCandidateId = FirstHistoricalCandidateId;
    int dummyBoothId = -100000; // Low numbers that will never be mistaken for an official id
		std::set<int> matchedIds;
		for (auto const& [seatName, seatValue] : results.items()) {
			int seatId = -1;
      std::string mappedSeatName = get2026SeatNameFor2022SaResults(seatName);
			if (seatNameToId.contains(mappedSeatName)) {
				seatId = seatNameToId[mappedSeatName];
			}
      auto adjustedSeatValue = seatValue;
			std::map<int, int> indexToId;
			for (auto const& [candIndex, candValue] : adjustedSeatValue["candidates"].items()) {
				int candIndexI = std::stoi(candIndex);
				auto candidateName = candValue["name"];
				auto party = candValue["party"];
				if (auto matchedCandidateId = findEcsaCandidateMatch(ecsaCandidateMatchToId, candidateName, party)) {
					indexToId[candIndexI] = matchedCandidateId.value();
				}
        // Party history survives a change of nominee. Two successive sole
        // independents in a district can have entirely different booth support.
        else if (seatId > 0 && partyNameToPartyId.contains(party) && party != "IND") {
          std::vector<int> matchingCurrentCandidates;
          for (int currentCandidateId : seatCandidateIds[seatId]) {
            if (candidates[currentCandidateId].party == partyNameToPartyId[party]) {
              matchingCurrentCandidates.push_back(currentCandidateId);
            }
          }
          if (matchingCurrentCandidates.size() == 1) {
            indexToId[candIndexI] = matchingCurrentCandidates.front();
          }
          else {
            indexToId[candIndexI] = dummyCandidateId;
            Candidate candidate;
            candidate.id = dummyCandidateId;
            candidate.name = candidateName;
            candidate.party = partyNameToPartyId[party];
            candidates[candidate.id] = candidate;
            --dummyCandidateId;
          }
        }
				else {
					indexToId[candIndexI] = dummyCandidateId;
					Candidate candidate;
          candidate.id = dummyCandidateId;
          candidate.name = candidateName;
          if (partyNameToPartyId.contains(party)) {
            candidate.party = partyNameToPartyId[party];
          }
          else {
            candidate.party = -1;
          }
          candidates[candidate.id] = candidate;
          --dummyCandidateId;
        }
       }
      allocate2022saDeclarationVotes(seatId, seatName, adjustedSeatValue, indexToId);
      for (auto const& [boothName, boothValue] : adjustedSeatValue["booths"].items()) {
        auto voteType = getBoothVoteTypeEcsa(boothName);
        if (boothValue.value("synthetic_category_baseline", false) && voteType != VoteType::Ordinary)
          seats[seatId].syntheticBaselineTypes.insert(voteType);
        if (voteType != VoteType::Ordinary) {
          auto fps = boothValue["fp"];
          for (auto const& [fpCandIndex, fpVotes] : fps.items()) {
            int fpCandIndexI = std::stoi(fpCandIndex);
            int fpCandId = indexToId[fpCandIndexI];
            seats[seatId].fpVotes[fpCandId][voteType] += fpVotes;
          }
          auto tcps = boothValue["tcp"];
          for (auto const& [tcpCandIndex, tcpVotes] : tcps.items()) {
            int tcpCandIndexI = std::stoi(tcpCandIndex);
            int tcpCandId = indexToId[tcpCandIndexI];
            int tcpAffiliation = candidates[tcpCandId].party;
            seats[seatId].tcpVotesCandidate[tcpCandId][voteType] += tcpVotes;
            seats[seatId].tcpVotes[tcpAffiliation][voteType] += tcpVotes;
          }
          continue;
        }
        int boothId = dummyBoothId;
        if (boothNameToId.contains(boothName)) {
          boothId = boothNameToId[boothName];
        }
        else if (ambiguousBoothNameToId.contains({ boothName, mappedSeatName })) {
          boothId = ambiguousBoothNameToId[{ boothName, mappedSeatName }];
        }
        else {
          Booth booth;
          booth.name = boothName;
          booth.id = dummyBoothId;
          booths[booth.id] = booth;
          --dummyBoothId;
        }
        if (matchedIds.contains(boothId)) {
          // If two "old" booths match to one "new" booth then we don't know
          // which "old" booth to actually compare to
          // so ... make new booths that won't match to either
          if (booths.contains(boothId)) {
            auto boothData = booths[boothId];
            boothData.id = dummyBoothId;
            booths.erase(boothId);
            booths[dummyBoothId] = boothData;
            auto& parent = seats[booths[dummyBoothId].parentSeat];
            auto foundBoothId = std::find(parent.booths.begin(), parent.booths.end(), boothId);
            if (foundBoothId != parent.booths.end()) *foundBoothId = dummyBoothId;
            logger << "Detached old ambiguous booth: " << booths[dummyBoothId].name << "\n";
            --dummyBoothId;
          }
          boothId = dummyBoothId;
          logger << "Detached ambiguous booth: " << boothName << "\n";
          --dummyBoothId;
        }
        matchedIds.insert(boothId);
        Booth& booth = booths[boothId];
        // the parent seat refers to the seat this booth is in for the new election,
        // but it should be the one it is in for this (old) election
        booth.parentSeat = seatId;
        booth.id = boothId;
        booth.name = boothName;
        booth.syntheticBaseline = boothValue.value("synthetic_category_baseline", false);
        auto fps = boothValue["fp"];
        for (auto const& [fpCandIndex, fpVotes] : fps.items()) {
          int fpCandIndexI = std::stoi(fpCandIndex);
          int fpCandId = indexToId[fpCandIndexI];
          booth.fpVotes[fpCandId] = fpVotes;
          if (seatId > 0) seats[seatId].fpVotes[fpCandId][VoteType::Ordinary] += fpVotes;
        }
        auto tcps = boothValue["tcp"];
        for (auto const& [tcpCandIndex, tcpVotes] : tcps.items()) {
          int tcpCandIndexI = std::stoi(tcpCandIndex);
          int tcpCandId = indexToId[tcpCandIndexI];
          int tcpAffiliation = candidates[tcpCandId].party;
          booth.tcpVotes[tcpAffiliation] = tcpVotes;
          booth.tcpVotesCandidate[tcpCandId] = tcpVotes;
          if (seatId > 0) seats[seatId].tcpVotes[tcpAffiliation][VoteType::Ordinary] += tcpVotes;
          if (seatId > 0) seats[seatId].tcpVotesCandidate[tcpCandId][VoteType::Ordinary] += tcpVotes;
        }
        if (seatId > 0) {
          seats[seatId].booths.push_back(booth.id);
        }
      }
    }
  }

  // logger << "Ecsa Past Election Data\n";
  // PA_LOG_VAR(booths.size());
  // PA_LOG_VAR(partyNameToPartyId);
  // logger << "==SEATS==\n";
  // for (auto const& [seatId, seat] : seats) {
  //  PA_LOG_VAR(seat.name);
  //  PA_LOG_VAR(seat.id);
  //  PA_LOG_VAR(seat.fpVotes);
  //  PA_LOG_VAR(seat.tcpVotes);
  //  PA_LOG_VAR(seat.tcpVotesCandidate);
  //  PA_LOG_VAR(seat.tppVotes);
  //  PA_LOG_VAR(seat.booths);
  //  for (int boothId : seat.booths) {
  //    PA_LOG_VAR(boothId);
  //    auto const& booth = booths.at(boothId);
  //    PA_LOG_VAR(booth.id);
  //    PA_LOG_VAR(booth.name);
  //    PA_LOG_VAR(booth.fpVotes);
  //    PA_LOG_VAR(booth.tcpVotes);
  //    PA_LOG_VAR(booth.tcpVotesCandidate);
  //    PA_LOG_VAR(booth.type);
  //  }
  // }
  // logger << "==CANDIDATES==\n";
  // for (auto const& candidate : candidates) {
  //  PA_LOG_VAR(candidate.second.id);
  //  PA_LOG_VAR(candidate.second.name);
  //  if (candidate.second.party != -1) {
  //    PA_LOG_VAR(parties[candidate.second.party].name);
  //  }
  //  else {
  //    logger << "Independent\n";
  //  }
  // }
  // logger << "==PARTIES==\n";
  // for (auto const& party : parties) {
  //  PA_LOG_VAR(party.second.id);
  //  PA_LOG_VAR(party.second.name);
  //  PA_LOG_VAR(party.second.shortCode);
  // }
  //logger << "Appeared to successfully load past election data\n";
}

std::string Results2::Election::countKey(int seatId, int boothId, VoteType type) {
  return std::to_string(seatId) + "/" + (type == VoteType::Ordinary
    ? "b:" + std::to_string(boothId) : "d:" + std::to_string(int(type)));
}

int Results2::Election::readCount(tinyxml2::XMLElement const* element, std::string const& context,
  int seatId, int boothId, VoteType type, bool tcp, char const* attribute) {
  // Identifiers and enclosing XML structure are still read strictly. Only a
  // count in an already identified service can take this local recovery path.
  if (!readingLiveCounts) {
    if (!element) throwInvalidXml(context, "missing vote count");
    return attribute ? requiredIntAttribute(*element, attribute, context, 0) : integerTextOrZero(*element, context);
  }
  presentLiveCounts.emplace(countKey(seatId,boothId,type),tcp);
  int votes = 0;
  char const* text = element ? (attribute ? element->Attribute(attribute) : element->GetText()) : nullptr;
  std::string_view value = text ? text : "";
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) value.remove_prefix(1);
  while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) value.remove_suffix(1);
  auto parsed = std::from_chars(value.data(),value.data()+value.size(),votes);
  if (value.empty() || parsed.ec != std::errc{} || parsed.ptr != value.data()+value.size() || votes < 0) {
    invalidLiveCounts[{countKey(seatId,boothId,type),tcp}] = context + ": invalid non-negative integer count '" +
      std::string(value.substr(0,80)) + "'.";
    return 0; // Placeholder only: recovery discards this entire tagged vector.
  }
  return votes;
}

void Results2::Election::captureLiveCandidateRosters() {
  // Preload identities define who can stand in each district. Do not infer a
  // roster from a malformed current candidate vector and thereby legitimize it.
  // Candidate-only preloads can have no count maps at all, especially before
  // Victoria's first reported booths. Preserve their declared rosters and
  // supplement them only for loaders that embed identities in vote records.
  for (auto const& [districtId,seat] : seats) {
    auto& roster = liveCandidateRosters[districtId];
    for (auto const& [candidate,counts] : seat.fpVotes) roster.insert(candidate);
    for (int boothId : seat.booths) for (auto const& [candidate,count] : booths.at(boothId).fpVotes) roster.insert(candidate);
  }
}

namespace {
void readAecFinalDistrict(tinyxml2::XMLElement const& contest, bool finalPhase,
  Results2::Election const& election, Results2::Seat& seat) {
  // Most AEC TPP entries are progressive duplicates of a classic TCP count;
  // even the pre-count feed contains zero placeholders. They are not completion
  // signals. FinalResults is the AEC's explicit election-wide final marker
  // (Media Feed User Guide v4.3, section 9.9). A declared non-classic contest
  // can also publish a separate, fully reconciled Labor/Coalition scrutiny.
  // That scrutiny can itself be partial: Melbourne on 31 July 2016 published
  // 12,809 TPP against 94,579 FP. Requiring all district totals to reconcile
  // avoids treating the first positive notional TPP batch as the final result.
  // Treat that district's FP/TCP/TPP as final without closing other districts.
  // Declared alone says only that a winner was declared and is insufficient.
  seat.finalResult.reset(); seat.publishedTpp.clear();
  auto const context = "AEC final district [" + seat.name + "]";
  if (auto tpp = contest.FirstChildElement("TwoPartyPreferred")) {
    for (auto coalition = tpp->FirstChildElement("Coalition"); coalition;
      coalition = coalition->NextSiblingElement("Coalition")) {
      int id = requiredIntAttribute(requiredChild(*coalition,"CoalitionIdentifier",context),"Id",context,1);
      int votes = requiredIntText(requiredChild(*coalition,"Votes",context),context,0);
      if ((id != 1 && id != 2) || !seat.publishedTpp.emplace(id,votes).second)
        throwInvalidXml(context,"invalid or repeated TPP coalition identity");
    }
  }
  auto sum = [](auto const& values) {
    long long n = 0; for (auto const& [id,votes] : values) n += votes; return n;
  };
  bool positiveTpp = seat.publishedTpp.size() == 2 && sum(seat.publishedTpp) > 0;
  auto declared = contest.Attribute("Declared");
  if (!finalPhase && (!positiveTpp || !declared || !*declared)) return;

  Results2::Seat::FinalResult result;
  auto candidateTotals = [&](char const* section, auto& counts) {
    auto parent = contest.FirstChildElement(section);
    if (!parent) return;
    for (auto candidate = parent->FirstChildElement("Candidate"); candidate;
      candidate = candidate->NextSiblingElement("Candidate")) {
      int id = requiredIntAttribute(requiredChild(*candidate,"eml:CandidateIdentifier",context),"Id",context,0);
      int votes = requiredIntText(requiredChild(*candidate,"Votes",context),context,0);
      if (!election.candidates.contains(id) || !counts.emplace(id,votes).second)
        throwInvalidXml(context,"unknown or repeated final candidate identity");
      if (auto roster = election.liveCandidateRosters.find(seat.id);
        roster != election.liveCandidateRosters.end() && !roster->second.empty()
        && !roster->second.contains(id))
        throwInvalidXml(context,"final candidate is not on this district's ballot");
      if (std::string_view(section) == "TwoCandidatePreferred")
        if (auto elected = candidate->FirstChildElement("Elected"); elected && elected->GetText()
          && std::string_view(elected->GetText()) == "true") {
          if (result.winner) throwInvalidXml(context,"multiple elected final candidates");
          result.winner = id;
        }
    }
  };
  candidateTotals("FirstPreferences",result.fp);
  candidateTotals("TwoCandidatePreferred",result.tcp);
  // Recognise an actual Labor/Coalition pairing from current candidate party
  // identities, not from this district's eventual pairing or historical result.
  bool labor = false, coalition = false;
  for (auto const& [candidate,votes] : result.tcp) {
    int partyId = election.candidates.at(candidate).party;
    auto party = election.parties.find(partyId);
    if (party == election.parties.end()) continue;
    auto const& code = party->second.shortCode;
    labor = labor || code == "ALP" || code == "CLR"; // Country Labor in older NSW federal feeds.
    coalition = coalition || code == "LP" || code == "LIB" || code == "LNP"
      || code == "NP" || code == "NAT" || code == "CLP";
  }
  if (!finalPhase && labor && coalition) return;

  long long formal = sum(result.fp);
  bool reconciled = formal > 0 && formal <= seat.enrolment && result.tcp.size() == 2
    && sum(result.tcp) == formal && (!positiveTpp || sum(seat.publishedTpp) == formal);
  for (auto const& [candidate,votes] : result.tcp)
    reconciled = reconciled && result.fp.contains(candidate) && votes >= result.fp.at(candidate);
  if (!reconciled) {
    if (finalPhase) throwInvalidXml(context,"final FP/TCP/TPP district totals do not reconcile");
    return; // A partial non-classic TPP publication does not close its district.
  }
  if (positiveTpp) result.tpp = seat.publishedTpp;
  else if (labor && coalition) {
    // A final classic TCP is itself the Labor/Coalition count, even if the
    // optional aggregate TPP section was omitted or left as zero placeholders.
    for (auto const& [candidate,votes] : result.tcp) {
      auto const& code = election.parties.at(election.candidates.at(candidate).party).shortCode;
      result.tpp[code == "ALP" || code == "CLR" ? 1 : 2] += votes;
    }
  }
  result.basis = finalPhase ? "AEC FinalResults" : "AEC declared non-classic TPP";
  seat.finalResult = std::move(result);
  seat.fpFinalised = true;
}
}

void Results2::Election::clearLiveCountRecords() {
  // Identities come from the preload; measurements belong to this source only.
  // Clear them before reading so omitted records cannot silently retain preload
  // counts and repeated updates cannot add to an old district aggregate.
  for (auto& [districtId,seat] : seats) {
    seat.fpVotes.clear(); seat.tcpVotes.clear(); seat.tcpVotesCandidate.clear(); seat.tppVotes.clear();
    seat.fpFinalised = false;
    seat.finalResult.reset(); seat.publishedTpp.clear();
  }
  for (auto& [boothId,booth] : booths) {
    booth.fpVotes.clear(); booth.tcpVotes.clear(); booth.tcpVotesCandidate.clear(); booth.tppVotes.clear();
  }
  invalidLiveCounts.clear(); liveCountStatus.clear(); presentLiveCounts.clear(); liveCountStages.clear();
  expectedLiveTcpWithdrawals.clear();
  liveTcpBases.clear();
  sourceTime.clear();
}

void Results2::Election::beginLiveCountRead() {
  captureLiveCandidateRosters();
  clearLiveCountRecords();
  liveCountsRead = true;
  readingLiveCounts = true;
}

void Results2::Election::updateLive(tinyxml2::XMLDocument const& xml, Format format) {
  beginLiveCountRead();
  try { update(xml,format); }
  catch (...) { readingLiveCounts = false; throw; }
  readingLiveCounts = false;
}

void Results2::Election::update(tinyxml2::XMLDocument const& xml, Format format)
{
  if (format == Format::QEC) {
    // QEC format is different enough to just have a separate procedure
    updateQec(xml);
    return;
  }
  else if (format == Format::WAEC) {
    updateWaec(xml);
    return;
  } 
  else if (format == Format::ECSA) {
    updateEcsa(xml);
    return;
  }
  std::string const feedContext = format == Format::NSWEC ? "NSWEC results" :
    format == Format::VEC ? "VEC results" : "AEC results";
  auto const* documentRoot = xml.FirstChildElement();
  if (!documentRoot) throwInvalidXml(feedContext, "document contains no root element");
  PA_LOG_VAR(documentRoot->Name());
  auto const& mediaFeed = requiredChild(xml, "MediaFeed", feedContext);
  sourceTime.clear();
  // All MediaFeed variants carry their source clock here, including VEC and
  // NSWEC. Retain it independently of the jurisdiction's results layout.
  if (auto stamp = mediaFeed.Attribute("Created")) sourceTime = stamp;
  auto resultsFinder = [&]() -> tinyxml2::XMLElement const* {
    switch (format) {
    case Format::AEC: return &requiredChild(mediaFeed, "Results", feedContext + "/MediaFeed");
    case Format::VEC: return &mediaFeed;
    case Format::NSWEC: return &mediaFeed;
    default: return &requiredChild(mediaFeed, "Results", feedContext + "/MediaFeed");
    }
  };
  auto const* results = resultsFinder();
  auto getElectionInfo = [&]() {
    switch (format) {
    case Format::NSWEC:
      {
        auto const& electionEl = requiredChild(*results, "EventIdentifier", feedContext);
        id = requiredIntegerString(
          requiredAttribute(electionEl, "Id", feedContext + "/EventIdentifier"),
          feedContext + "/EventIdentifier/@Id", 2, 0);
        name = requiredText(
          requiredChild(electionEl, "EventName", feedContext + "/EventIdentifier"),
          feedContext + "/EventIdentifier/EventName");
        break;
      }
    default:
      {
        auto const& electionEl = requiredChild(*results, "eml:EventIdentifier", feedContext);
        id = requiredIntAttribute(electionEl, "Id", feedContext + "/eml:EventIdentifier", 0);
        name = requiredText(
          requiredChild(electionEl, "eml:EventName", feedContext + "/eml:EventIdentifier"),
          feedContext + "/eml:EventIdentifier/eml:EventName");
      }
    }
  };
  getElectionInfo();
  auto const& election = requiredChild(*results, "Election", feedContext);
  auto const& house = requiredChild(election, "House", feedContext + "/Election");
  auto const& contests = requiredChild(house, "Contests", feedContext + "/Election/House");
  auto currentContest = contests.FirstChildElement("Contest");
  if (!currentContest) throwInvalidXml(feedContext + "/Election/House/Contests", "missing <Contest>");

  // For elections (like NSW) where seats and candidates aren't given their own id numbers
  int seatIdCounter = 1;
  std::string candidateIdElName = format == Format::NSWEC ? "CandidateIdentifier" : "eml:CandidateIdentifier";

  std::set<int> boothIdsPresent;

  auto districtVoteType = [&](std::string const& name) {
    // V1 used Early for all early voters. The 2026 file gives three
    // disjoint totals, even when the location breakdown is suppressed.
    // Distinct identities also prevent recovery of a pooled V1 count as a
    // residual V2 count when a later capture omits its breakdown.
    if (format == Format::VEC) {
      if (name == "EVCEarly") return VoteType::EvcEarly;
      if (name == "MobileVotingEarly") return VoteType::MobileEarly;
      if (name == "Early" && (termCode == "2026vic" || !vecPooledLocations.empty())) return VoteType::OtherEarly;
    }
    auto found = typeNameToVoteType.find(name);
    return found == typeNameToVoteType.end() ? VoteType::Invalid : found->second;
  };

  while (currentContest) {
    Seat seat;
    auto contestIdFinder = [&]() -> tinyxml2::XMLElement const* {
      switch (format) {
      case Format::AEC: return &requiredChild(*currentContest, "eml:ContestIdentifier", feedContext + "/Contest");
      case Format::VEC: return &requiredChild(*currentContest, "PollingDistrictIdentifier", feedContext + "/Contest");
      case Format::NSWEC: return &requiredChild(*currentContest, "PollingDistrictIdentifier", feedContext + "/Contest");
      default: return &requiredChild(*currentContest, "eml:ContestIdentifier", feedContext + "/Contest");
      }
    };

    auto contestIdEl = contestIdFinder();
    if (format == Format::NSWEC) {
      seat.id = seatIdCounter;
      ++seatIdCounter;
    }
    else {
      seat.id = requiredIntAttribute(*contestIdEl, "Id", feedContext + "/Contest/ContestIdentifier", 0);
    }
    if (seats.contains(seat.id)) seat = seats[seat.id]; // maintain already existing data

    auto nameFinder = [&]() -> std::string {
      switch (format) {
      case Format::AEC: return requiredText(
        requiredChild(*contestIdEl, "eml:ContestName", feedContext + "/Contest/ContestIdentifier"),
        feedContext + "/Contest/ContestIdentifier/eml:ContestName");
      case Format::VEC: {
        std::string prelimText = requiredText(
          requiredChild(*contestIdEl, "Name", feedContext + "/Contest/PollingDistrictIdentifier"),
          feedContext + "/Contest/PollingDistrictIdentifier/Name");
        if (prelimText.length() < 9) {
          throwInvalidXml(feedContext + "/Contest/PollingDistrictIdentifier/Name",
            "name is too short to contain the expected suffix");
        }
        return prelimText.substr(0, prelimText.length() - 9);
      }
      case Format::NSWEC: return requiredAttribute(*contestIdEl, "Id",
        feedContext + "/Contest/PollingDistrictIdentifier");
      default: return requiredText(
        requiredChild(*contestIdEl, "eml:ContestName", feedContext + "/Contest/ContestIdentifier"),
        feedContext + "/Contest/ContestIdentifier/eml:ContestName");
      }
    };

    seat.name = nameFinder();
    auto const seatContext = feedContext + "/Contest[" + seat.name + "]";
    seat.enrolment = requiredIntText(
      requiredChild(*currentContest, "Enrolment", seatContext),
      seatContext + "/Enrolment", 0);

    auto const& firstPrefs = requiredChild(*currentContest, "FirstPreferences", seatContext);
    // In the normal lower-house feed the candidate totals are broken down
    // by vote type and the ordinary booths are listed. VEC's late V2 samples
    // also contain contests with only district-wide candidate totals, both
    // before and after declaration.
    // Those totals cannot be attributed to services. Leave their current
    // records absent so recovery can retain earlier detailed counts while
    // other districts continue updating from this same capture.
    bool const vecWithoutLocations = format == Format::VEC && !currentContest->FirstChildElement("PollingPlaces");
    auto firstVoteType = [&](tinyxml2::XMLElement const& candidate, std::string const& group)
      -> tinyxml2::XMLElement const* {
      if (vecWithoutLocations && candidate.FirstChildElement("Votes") && !candidate.FirstChildElement("VotesByType"))
        return nullptr;
      return requiredChild(candidate, "VotesByType", seatContext + "/" + group + "/Candidate").FirstChildElement("Votes");
    };
    auto currentCandidate = firstPrefs.FirstChildElement("Candidate");
    while (currentCandidate) {
      Candidate candidate;
      auto const& candidateIdEl = requiredChild(*currentCandidate,
        candidateIdElName.c_str(), seatContext + "/FirstPreferences/Candidate");

      if (format == Format::NSWEC) {
        std::string const candidateName = requiredText(
          requiredChild(candidateIdEl, "CandidateName",
            seatContext + "/FirstPreferences/Candidate/CandidateIdentifier"),
          seatContext + "/FirstPreferences/Candidate/CandidateIdentifier/CandidateName");
        auto const candidateKey = nswecCandidateKey(seat.id, candidateName);
        auto const foundCandidate = candidateNameToId.find(candidateKey);
        if (foundCandidate == candidateNameToId.end()) {
          throwInvalidXml(seatContext + "/FirstPreferences/Candidate/CandidateIdentifier",
            "candidate '" + candidateName + "' was not present in the preload");
        }
        candidate.id = foundCandidate->second;
      } else {
        candidate.id = requiredIntAttribute(candidateIdEl, "Id",
          seatContext + "/FirstPreferences/Candidate/" + candidateIdElName, 0);
      }

      // Any candidate/party data should already be preloaded for NSWEC
      if (format != Format::NSWEC && candidateIdEl.FirstChildElement("eml:CandidateName")) {
        candidate.name = requiredText(
          requiredChild(candidateIdEl, "eml:CandidateName",
            seatContext + "/FirstPreferences/Candidate/" + candidateIdElName),
          seatContext + "/FirstPreferences/Candidate/" + candidateIdElName + "/eml:CandidateName");
        auto affiliationEl = currentCandidate->FirstChildElement("eml:AffiliationIdentifier");
        if (affiliationEl) {
          candidate.party = requiredIntAttribute(*affiliationEl, "Id",
            seatContext + "/FirstPreferences/Candidate/eml:AffiliationIdentifier", 0);
          if (!parties.contains(candidate.party)) {
            parties[candidate.party] = Party();
            parties[candidate.party].id = candidate.party;
            parties[candidate.party].name = requiredText(
              requiredChild(*affiliationEl, "eml:RegisteredName",
                seatContext + "/FirstPreferences/Candidate/eml:AffiliationIdentifier"),
              seatContext + "/FirstPreferences/Candidate/eml:AffiliationIdentifier/eml:RegisteredName");
            parties[candidate.party].shortCode = requiredAttribute(*affiliationEl, "ShortCode",
              seatContext + "/FirstPreferences/Candidate/eml:AffiliationIdentifier");
          }
        }
        else candidate.party = Candidate::Independent;
        parties[Candidate::Independent].id = Candidate::Independent;
        parties[Candidate::Independent].shortCode = "IND";
        parties[Candidate::Independent].name = "Independent";
        candidates[candidate.id] = candidate;
      }
      auto fpVoteType = firstVoteType(*currentCandidate, "FirstPreferences");
      while (fpVoteType) {
        std::string typeName = requiredAttribute(*fpVoteType, "Type",
          seatContext + "/FirstPreferences/Candidate/VotesByType/Votes");
        auto const category = districtVoteType(typeName);
        int fpCount = readCount(fpVoteType,
          seatContext + "/FirstPreferences/Candidate/VotesByType/Votes", seat.id, 0,
          category, false);
        if (category != VoteType::Invalid) seat.fpVotes[candidate.id][category] += fpCount;
        fpVoteType = fpVoteType->NextSiblingElement("Votes");
      }

      currentCandidate = currentCandidate->NextSiblingElement("Candidate");
    }

    auto candidateIdFinder = [&]() {
      switch (format) {
      case Format::NSWEC:
      {
        auto const& candidateIdEl = requiredChild(*currentCandidate,
          "CandidateIdentifier", seatContext + "/Candidate");
        auto const candidateName = requiredAttribute(candidateIdEl, "Id",
          seatContext + "/Candidate/CandidateIdentifier");
        auto const candidateKey = nswecCandidateKey(seat.id, candidateName);
        auto const foundCandidate = candidateNameToId.find(candidateKey);
        if (foundCandidate == candidateNameToId.end()) {
          throwInvalidXml(seatContext + "/Candidate/CandidateIdentifier",
            "candidate '" + candidateName + "' was not present in the preload");
        }
        return foundCandidate->second;
      }
      default:
      {
        auto const& candidateIdEl = requiredChild(*currentCandidate,
          "eml:CandidateIdentifier", seatContext + "/Candidate");
        return requiredIntAttribute(candidateIdEl, "Id",
          seatContext + "/Candidate/eml:CandidateIdentifier", 0);
      }
      }
    };

    auto tcps = currentContest->FirstChildElement("TwoCandidatePreferred");
    if (tcps) {
      currentCandidate = tcps->FirstChildElement("Candidate");
      while (currentCandidate) {
        
        auto candidateId = candidateIdFinder();
        int partyId = candidates.at(candidateId).party;
        auto tcpVoteType = firstVoteType(*currentCandidate, "TwoCandidatePreferred");
        while (tcpVoteType) {
          std::string typeName = requiredAttribute(*tcpVoteType, "Type",
            seatContext + "/TwoCandidatePreferred/Candidate/VotesByType/Votes");
          auto const category = districtVoteType(typeName);
          int tcpCount = readCount(tcpVoteType,
            seatContext + "/TwoCandidatePreferred/Candidate/VotesByType/Votes", seat.id, 0,
            category, true);
          // Note: for NSWEC the PP/PR categories are always zero - will need to extract them from the booth data
          if (category != VoteType::Invalid) {
            seat.tcpVotes[partyId][category] = tcpCount;
            seat.tcpVotesCandidate[candidateId][category] = tcpCount;
          }

          tcpVoteType = tcpVoteType->NextSiblingElement("Votes");
        }

        currentCandidate = currentCandidate->NextSiblingElement("Candidate");
      }
    }

    auto currentBooth = vecWithoutLocations ? nullptr :
      requiredChild(*currentContest, "PollingPlaces", seatContext).FirstChildElement("PollingPlace");
    while (currentBooth) {
      auto const& boothIdEl = requiredChild(*currentBooth,
        "PollingPlaceIdentifier", seatContext + "/PollingPlaces/PollingPlace");
      Booth booth;
      auto const boothName = boothIdEl.FindAttribute("Name") ?
        requiredAttribute(boothIdEl, "Name",
          seatContext + "/PollingPlaces/PollingPlace/PollingPlaceIdentifier") : "";
      if (boothName == "Absent" || boothName == "Enrolment/Provisional" ||
        boothName == "Postal" || boothName == "iVote") {
        currentBooth = currentBooth->NextSiblingElement("PollingPlace");
        continue;
      }
      booth.id = requiredIntAttribute(boothIdEl, "Id",
        seatContext + "/PollingPlaces/PollingPlace/PollingPlaceIdentifier", 0);
      bool namedCentre = false;
      if (format == Format::VEC) {
        auto key = std::pair{seat.id,booth.id};
        if (vecPooledLocations.contains(key)) {
          currentBooth = currentBooth->NextSiblingElement("PollingPlace");
          continue;
        }
        if (auto centre = vecNamedCentres.find(key); centre != vecNamedCentres.end()) {
          booth.id = centre->second;
          namedCentre = true;
        } else if (boothIdEl.Attribute("Classification","EarlyVotingCentre") && termCode=="2026vic") {
          throwInvalidXml(seatContext,"unrecognised early voting centre; refresh the VEC polling-location setup");
        }
      }
      if (format == Format::NSWEC) booth.id += seat.id * 100000; // create unique booth ID for booths with the same name in different seats
      boothIdsPresent.emplace(booth.id);
      if (booths.contains(booth.id)) booth = booths[booth.id]; // maintain already existing data
      if (boothIdEl.FindAttribute("Name")) {
        booth.parentSeat = seat.id;
        booth.name = boothName;
        if (booth.name == "Declared Facility" || booth.name == "Sydney Town Hall") {
          booth.name += " (" + seat.name + ")";
        }

        auto classifierEl = boothIdEl.FindAttribute("Classification");
        if (classifierEl) {
          std::string classifier = classifierEl->Value();
          if (classifier == "PrePollVotingCentre") booth.type = Booth::Type::Ppvc;
          if (classifier == "PrisonMobile") booth.type = Booth::Type::Prison;
          if (classifier == "SpecialHospital") booth.type = Booth::Type::Hospital;
          if (classifier == "RemoteMobile") booth.type = Booth::Type::Remote;
          // These are technically PPVCs but they're very volatile and shouldn't be used as a proxy for normal PPVCs.
          if (booth.name.find("Divisional Office") != std::string::npos) booth.type = Booth::Type::Other;
          if (booth.name.find("BLV") != std::string::npos) booth.type = Booth::Type::Other;
        }

        // Don't add the same booth multiple times
        if (std::find(seat.booths.begin(), seat.booths.end(), booth.id) == seat.booths.end()) {
          seat.booths.push_back(booth.id);
        }
      }

      auto fps = namedCentre ? currentBooth->FirstChildElement("FirstPreferences") :
        &requiredChild(*currentBooth, "FirstPreferences", seatContext + "/PollingPlaces/PollingPlace");
      currentCandidate = fps ? fps->FirstChildElement("Candidate") : nullptr;
      while (currentCandidate) {
        int candidateId = candidateIdFinder();
        int votes = readCount(currentCandidate->FirstChildElement("Votes"),
          seatContext + "/PollingPlaces/PollingPlace/FirstPreferences/Candidate/Votes",
          seat.id, booth.id, VoteType::Ordinary, false);
        booth.fpVotes[candidateId] = votes;

        currentCandidate = currentCandidate->NextSiblingElement("Candidate");
      }

      tcps = currentBooth->FirstChildElement("TwoCandidatePreferred");
      if (tcps) {
        currentCandidate = tcps->FirstChildElement("Candidate");
        while (currentCandidate) {
          int candidateId = candidateIdFinder();
          int partyId = candidates.at(candidateId).party;
          int votes = readCount(currentCandidate->FirstChildElement("Votes"),
            seatContext + "/PollingPlaces/PollingPlace/TwoCandidatePreferred/Candidate/Votes",
            seat.id, booth.id, VoteType::Ordinary, true);
          booth.tcpVotes[partyId] = votes;
          booth.tcpVotesCandidate[candidateId] = votes;

          currentCandidate = currentCandidate->NextSiblingElement("Candidate");
        }
      }

      booths[booth.id] = booth;

      currentBooth = currentBooth->NextSiblingElement("PollingPlace");
    }

    if (format == Format::AEC)
      readAecFinalDistrict(*currentContest, results->Attribute("Phase","FinalResults") != nullptr, *this, seat);
    seats[seat.id] = seat;

    currentContest = currentContest->NextSiblingElement("Contest");
  }

  // A live preload supplies known service identities. Omission from a received
  // capture is not a closure: recovery marks its counts unavailable or restores
  // them, and the prior still needs the booth for projecting remaining votes.
  // Historical imports retain their population reconciliation; VEC already
  // retains unreported ordinary booths in that path too.
  if (!readingLiveCounts && format != Format::VEC) for (auto& [seatId, seat] : seats) {
    std::vector<int> boothsToErase;
    for (int boothId : seat.booths) {
      if (!boothIdsPresent.contains(boothId)) {
        auto const& booth = booths.at(boothId);
        logger << "Removing booth " << booth.name << " (" << booth.id << ") from " << seat.name << " as it is not present.\n";
        boothsToErase.push_back(boothId);
      }
    }
    for (int boothToErase : boothsToErase) {
      seat.booths.erase(std::remove(seat.booths.begin(), seat.booths.end(), boothToErase), seat.booths.end());
    }
  }

  applyResultOverrides();

  // logger << "==SEATS==\n";
  //   for (auto const& [seatId, seat] : seats) {
  // 	PA_LOG_VAR(seat.name);
  // 	PA_LOG_VAR(seat.id);
  // 	PA_LOG_VAR(seat.enrolment);
  // 	PA_LOG_VAR(seat.fpVotes);
  // 	PA_LOG_VAR(seat.tcpVotes);
  // 	PA_LOG_VAR(seat.tppVotes);
  // 	PA_LOG_VAR(seat.booths);
  //  	for (int boothId : seat.booths) {
  //  		auto const& booth = booths.at(boothId);
  //  		PA_LOG_VAR(booth.id);
  //  		PA_LOG_VAR(booth.name);
  // 		PA_LOG_VAR(booth.fpVotes);
  // 		PA_LOG_VAR(booth.tcpVotes);
  // 		PA_LOG_VAR(booth.tcpVotesCandidate);
  // 		PA_LOG_VAR(booth.tppVotes);
  // 		PA_LOG_VAR(booth.type);
  // 	}
  // }
  // logger << "==CANDIDATES==\n";
  // for (auto const& candidate : candidates) {
  // 	PA_LOG_VAR(candidate.second.id);
  // 	PA_LOG_VAR(candidate.second.name);
  // 	if (candidate.second.party != -1) {
  // 		PA_LOG_VAR(parties[candidate.second.party].name);
  // 	}
  // 	else {
  // 		logger << "Independent\n";
  // 	}
  // }
  // logger << "==PARTIES==\n";
  // for (auto const& party : parties) {
  // 	PA_LOG_VAR(party.second.id);
  // 	PA_LOG_VAR(party.second.name);
  // 	PA_LOG_VAR(party.second.shortCode);
  // }
  // logger << "==COALITIONS==\n";
  // for (auto const& coalition : coalitions) {
  // 	PA_LOG_VAR(coalition.second.id);
  // 	PA_LOG_VAR(coalition.second.name);
  // 	PA_LOG_VAR(coalition.second.shortCode);
  // }
  // logger << "==ELECTION==\n";
  // PA_LOG_VAR(name);
  // PA_LOG_VAR(id);
}

bool Results2::Election::matchesSnapshotElection(tinyxml2::XMLDocument const& xml, Format format) const
{
  if (format == Format::WAEC) {
    auto root = xml.FirstChildElement("ElectionEvent");
    auto date = root ? root->Attribute("ElectionDate") : nullptr;
    return date && hashName(date) == id;
  }
  tinyxml2::XMLElement const* event = nullptr;
  char const* attribute = "Id";
  if (format == Format::QEC) {
    // Check the same first election that the QEC count reader consumes. A
    // matching council election elsewhere in the bundle cannot authorize it.
    auto root = xml.FirstChildElement("ecq");
    event = root ? root->FirstChildElement("election") : nullptr;
    attribute = "id";
  }
  else if (format == Format::AEC || format == Format::VEC) {
    auto root = xml.FirstChildElement("MediaFeed");
    auto results = format == Format::VEC ? root : (root ? root->FirstChildElement("Results") : nullptr);
    event = results ? results->FirstChildElement("eml:EventIdentifier") : nullptr;
  }
  int sourceId = -1;
  return event && event->QueryIntAttribute(attribute, &sourceId) == tinyxml2::XML_SUCCESS && sourceId == id;
}

void Results2::Election::updateQec(tinyxml2::XMLDocument const& xml)
{
  // This is a pure update, assumes you've already used the preload
  auto const& ecq = requiredChild(xml, "ecq", "QEC results");
  sourceTime.clear();
  if (auto stamp = ecq.FirstChildElement("generationDateTime"); stamp && stamp->GetText())
    sourceTime = stamp->GetText();
  auto const& election = requiredChild(ecq, "election", "QEC results/ecq");
  id = requiredIntAttribute(election, "id", "QEC results/ecq/election", 0);
  auto const* electionName = election.Attribute("electionName");
  name = electionName ? electionName : "";
  auto const& districts = requiredChild(election, "districts", "QEC results/ecq/election");
  auto currentDistrict = districts.FirstChildElement("district");
  if (!currentDistrict) throwInvalidXml("QEC results/ecq/election/districts", "missing <district>");
  std::map<std::string, int> partyNameToPartyId;
  while (currentDistrict) {
    Seat seat;
    seat.id = requiredIntAttribute(*currentDistrict, "number",
      "QEC results/ecq/election/districts/district", 0);
    if (seats.contains(seat.id)) seat = seats[seat.id]; // maintain already existing data
    auto const seatContext = "QEC results/district[" + std::to_string(seat.id) + "]";
    seat.enrolment = requiredIntAttribute(*currentDistrict, "enrolment", seatContext, 0);

    // Choose complete source records first, then read each chosen candidate
    // vector once. Recovery subsequently reconciles FP and TCP independently.
    auto const accounts = qecBoothAccounts(*currentDistrict);
    noteQecTcpWithdrawals(*this,seat.id,accounts);
    for (auto const& [sourceId, currentFpBooth] : accounts.fp) {
      (void)sourceId;
      auto boothId = requiredIntAttribute(*currentFpBooth, "id",
        seatContext + "/preliminary/booths/booth", 0) + seat.id * 100000;
      if (!booths.contains(boothId)) continue; // ignore booths not in preload
      Booth& booth = booths[boothId];
      auto currentCandidate = currentFpBooth->FirstChildElement("primaryVoteResults")->FirstChildElement("candidate");
      noteQecCountStage(*this,*currentFpBooth,seat.id,booth.id,qecVoteType(booth.name),false);
      for (; currentCandidate; currentCandidate = currentCandidate->NextSiblingElement("candidate")) {
        auto candidateName = requiredAttribute(*currentCandidate, "ballotName",
          seatContext + "/preliminary/booths/booth/primaryVoteResults/candidate");
        auto const candidateKey = qecCandidateKey(seat.id, candidateName);
        if (!candidateNameToId.contains(candidateKey)) continue;
        auto candidateId = candidateNameToId[candidateKey];
        auto votes = readCount(currentCandidate->FirstChildElement("count"),
          seatContext + "/preliminary/booths/booth/primaryVoteResults/candidate/count",
          seat.id, booth.id, qecVoteType(booth.name), false);
        booth.fpVotes[candidateId] = votes;
        seat.fpVotes[candidateId][qecVoteType(booth.name)] += votes;
      }
    }

    for (auto const& [sourceId, currentTcpBooth] : accounts.tcp) {
      (void)sourceId;
      auto boothId = requiredIntAttribute(*currentTcpBooth, "id",
        seatContext + "/indicative/booths/booth", 0) + seat.id * 100000;
      if (!booths.contains(boothId)) continue; // ignore booths not in preload
      Booth& booth = booths[boothId];
      auto currentCandidate = currentTcpBooth->FirstChildElement("twoCandidateVotes")->FirstChildElement("candidate");
      noteQecCountStage(*this,*currentTcpBooth,seat.id,booth.id,qecVoteType(booth.name),true);
      for (; currentCandidate; currentCandidate = currentCandidate->NextSiblingElement("candidate")) {
        auto candidateName = requiredAttribute(*currentCandidate, "ballotName",
          seatContext + "/indicative/booths/booth/twoCandidateVotes/candidate");
        auto const candidateKey = qecCandidateKey(seat.id, candidateName);
        if (!candidateNameToId.contains(candidateKey)) continue;
        auto candidateId = candidateNameToId[candidateKey];
        int partyId = candidates.at(candidateId).party;
        auto votes = readCount(currentCandidate->FirstChildElement("count"),
          seatContext + "/indicative/booths/booth/twoCandidateVotes/candidate/count",
          seat.id, booth.id, qecVoteType(booth.name), true);
        booth.tcpVotes[partyId] = votes;
        // Recovery and later party mapping share candidate-level accounts.
        // Keep these alongside the older party totals in the QEC adapter.
        booth.tcpVotesCandidate[candidateId] = votes;
        seat.tcpVotes[partyId][qecVoteType(booth.name)] += votes;
        seat.tcpVotesCandidate[candidateId][qecVoteType(booth.name)] += votes;
      }
      auto basis = qecTcpBasis(*currentTcpBooth,
        std::map<int,int>(booth.tcpVotesCandidate.begin(),booth.tcpVotesCandidate.end()),[&](std::string const& candidateName) {
        auto found = candidateNameToId.find(qecCandidateKey(seat.id,candidateName));
        return found == candidateNameToId.end() ? -1 : found->second;
      });
      if (basis && basis->tcpTime <= LiveInputRecovery::canonicalTime(sourceTime))
        liveTcpBases[countKey(seat.id,booth.id,qecVoteType(booth.name))] = std::move(*basis);
    }

    seats[seat.id] = seat;
    currentDistrict = currentDistrict->NextSiblingElement("district");
  }

  // logger << "Qec Update\n";
  // PA_LOG_VAR(booths.size());
  // logger << "==SEATS==\n";
  // for (auto const& [seatId, seat] : seats) {
  // 	PA_LOG_VAR(seat.name);
  // 	PA_LOG_VAR(seat.id);
  // 	PA_LOG_VAR(seat.enrolment);
  // 	PA_LOG_VAR(seat.fpVotes);
  // 	PA_LOG_VAR(seat.tcpVotes);
  // 	PA_LOG_VAR(seat.tppVotes);
  // 	PA_LOG_VAR(seat.booths);
  // 	for (int boothId : seat.booths) {
  // 		PA_LOG_VAR(boothId);
  // 		auto const& booth = booths.at(boothId);
  // 		PA_LOG_VAR(booth.id);
  // 		PA_LOG_VAR(booth.name);
  // 		PA_LOG_VAR(booth.fpVotes);
  // 		PA_LOG_VAR(booth.tcpVotes);
  // 		PA_LOG_VAR(booth.type);
  // 	}
  // }
  // logger << "==CANDIDATES==\n";
  // for (auto const& candidate : candidates) {
  // 	PA_LOG_VAR(candidate.second.id);
  // 	PA_LOG_VAR(candidate.second.name);
  // 	if (candidate.second.party != -1) {
  // 		PA_LOG_VAR(parties[candidate.second.party].name);
  // 	}
  // 	else {
  // 		logger << "Independent\n";
  // 	}
  // }
  // logger << "==PARTIES==\n";
  // for (auto const& party : parties) {
  // 	PA_LOG_VAR(party.second.id);
  // 	PA_LOG_VAR(party.second.name);
  // 	PA_LOG_VAR(party.second.shortCode);
  // }
  logger << "Appeared to successfully load election data update\n";
}

void Results2::Election::updateWaec(tinyxml2::XMLDocument const& xml)
{
  // A WA export contains separate primary (LAPC) and two-candidate (LAND)
  // accounts. Their order and presence can change during counting. Read each
  // independently, preserving missing accounts as unavailable for recovery.
  // Candidate counts are resident votes for this district, even when several
  // districts use the same physical venue.
  auto const& root = requiredChild(xml, "ElectionEvent", "WAEC results");
  auto eventId = hashName(requiredAttribute(root, "ElectionDate", "WAEC results"));
  if (eventId != id) throwInvalidXml("WAEC results", "election differs from preload");
  for (auto region = root.FirstChildElement("ElectionRegion"); region;
       region = region->NextSiblingElement("ElectionRegion")) {
    for (auto district = region->FirstChildElement("ElectionDistrict"); district;
         district = district->NextSiblingElement("ElectionDistrict")) {
      int seatId = hashName(requiredAttribute(*district, "Name", "WAEC results district"));
      if (!seats.contains(seatId)) throwInvalidXml("WAEC results", "unknown district");
      Seat& seat = seats.at(seatId);
      auto const& assembly = requiredChild(*district, "LA", "WAEC results district");
      // A declared result supplies explicit completion, unlike "Final for the
      // Night" or "Awaiting Declaration". In the 2025 archive no FP total
      // changes after declaration. Later official corrections can still replace
      // the count through normal recovery; this does not freeze source values.
      seat.fpFinalised = assembly.Attribute("ElectionStatus", "Results Declared") != nullptr;
      std::set<std::string> seenRounds;
      for (auto round = assembly.FirstChildElement("DistrictVotes"); round;
           round = round->NextSiblingElement("DistrictVotes")) {
        std::string definition = round->Attribute("CountDefinitionCode") ? round->Attribute("CountDefinitionCode") : "";
        // Before any results, WAEC publishes a district-only zero placeholder
        // without a count definition. It provides no booth observation.
        if (definition.empty()) continue;
        if (definition != "LAPC" && definition != "LAND")
          throwInvalidXml("WAEC results", "unknown count definition " + definition);
        if (!seenRounds.insert(definition).second) throwInvalidXml("WAEC results", "duplicate count round");
        bool tcp = definition == "LAND";

        auto readCandidates = [&](tinyxml2::XMLElement const& account, int boothId, VoteType type) {
          // Preload names, scoped to this seat, are the ballot identities.
          // A previously unseen name is a source/setup mismatch, rather than
          // a candidate whose votes can safely be dropped from the forecast.
          std::set<int> seenCandidates;
          long long candidateTotal = 0;
          for (auto row = account.FirstChildElement("CandidateVotes"); row;
               row = row->NextSiblingElement("CandidateVotes")) {
            auto name = requiredAttribute(*row, "CandidateBallotPaperName", "WAEC count");
            auto found = candidateNameToId.find(waecCandidateKey(seatId, name));
            if (found == candidateNameToId.end()) throwInvalidXml("WAEC count", "unknown district candidate " + name);
            int candidateId = found->second;
            if (!seenCandidates.insert(candidateId).second) throwInvalidXml("WAEC count", "duplicate candidate");
            int votes = readCount(row, "WAEC candidate Votes", seatId, boothId, type, tcp, "Votes");
            candidateTotal += votes;
            int partyId = candidates.at(candidateId).party;
            if (type == VoteType::Ordinary) {
              auto& booth = booths.at(boothId);
              if (!tcp) booth.fpVotes[candidateId] = votes;
              else { booth.tcpVotesCandidate[candidateId] = votes; booth.tcpVotes[partyId] += votes; }
            }
            else if (!tcp) seat.fpVotes[candidateId][type] = votes;
            else { seat.tcpVotesCandidate[candidateId][type] = votes; seat.tcpVotes[partyId][type] += votes; }
          }

          // Normally WA reports every candidate, including measured zeros.
          // During counting an omitted candidate remains unknown: Miling Town
          // Hall in 2025 briefly reported one vote before another 71 appeared
          // for omitted candidates, with FormalVotes also initially just one.
          // A matching sum therefore does not establish a complete FP account.
          //
          // After explicit Results Declared, treat omitted candidates as zero
          // only in a nonempty, valid FP account whose published formal total
          // is fully allocated to the listed candidates. Joondalup's final
          // 33-vote mobile account is such a case. Declaration supplies the
          // completion evidence; the total check guards against lost counts.
          // Absent accounts, unfinished districts, malformed values and TCP
          // retain normal recovery. This convention belongs to the WA reader.
          if (tcp || !seat.fpFinalised || seenCandidates.empty()) return;
          auto const& roster = liveCandidateRosters.at(seatId);
          if (seenCandidates.size() == roster.size()
              || invalidLiveCounts.contains({countKey(seatId,boothId,type),false})) return;
          auto formalText = account.Attribute("FormalVotes");
          if (!formalText) return;
          std::string_view formalValue(formalText);
          long long formalTotal = 0;
          auto parsed = std::from_chars(formalValue.data(),formalValue.data()+formalValue.size(),formalTotal);
          if (parsed.ec != std::errc{} || parsed.ptr != formalValue.data()+formalValue.size()
              || formalTotal < 0 || formalTotal != candidateTotal) return;
          for (int candidateId : roster) if (!seenCandidates.contains(candidateId)) {
            if (type == VoteType::Ordinary) booths.at(boothId).fpVotes[candidateId] = 0;
            else seat.fpVotes[candidateId][type] = 0;
          }
        };

        std::set<int> seenBooths;
        for (auto account = round->FirstChildElement("OrdinaryPollingPlaceVotes"); account;
             account = account->NextSiblingElement("OrdinaryPollingPlaceVotes")) {
          auto number = requiredAttribute(*account, "OrdinaryPollingPlaceNumber", "WAEC booth count");
          int boothId = waecBoothId(id, seatId, number);
          if (!booths.contains(boothId)) throwInvalidXml("WAEC booth count", "unknown polling place number " + number);
          if (!seenBooths.insert(boothId).second) throwInvalidXml("WAEC booth count", "duplicate booth account");
          readCandidates(*account, boothId, VoteType::Ordinary);
        }
        std::set<VoteType> seenTypes;
        for (auto account = round->FirstChildElement("CategoryVotes"); account;
             account = account->NextSiblingElement("CategoryVotes")) {
          // Codes survive the 2025 renaming of postal and mobile services.
          // Early Votes (In Person), published as PPV in 2021, stays separate
          // from 2025's physical early booths: it is not an observed match.
          auto code = requiredAttribute(*account, "CategoryCode", "WAEC category count");
          VoteType type = code == "SIR" ? VoteType::SIR : code == "AV" ? VoteType::Absent :
            code == "POV" ? VoteType::Postal : code == "PPV" ? VoteType::PrePoll :
            code == "PRV" ? VoteType::Provisional : VoteType::Invalid;
          if (type == VoteType::Invalid) throwInvalidXml("WAEC category count", "unknown service " + code);
          if (!seenTypes.insert(type).second) throwInvalidXml("WAEC category count", "duplicate service account");
          readCandidates(*account, 0, type);
        }
      }
    }
  }
  logger << "Appeared to successfully load WA election data update\n";
}

void Results2::Election::updateEcsa(tinyxml2::XMLDocument const& xml)
{
  // This is a pure update, assumes the preload has already been used

  auto const& detail = requiredChild(xml, "HouseOfAssemblyDetail", "ECSA results");
  sourceTime.clear();
  if (auto stamp = detail.FirstChildElement("last_updated"); stamp && stamp->GetText()) {
    sourceTime = stamp->GetText();
    if (sourceTime.size() > 10 && sourceTime[10] == ' ') sourceTime[10] = 'T';
  }
  auto const& districts = requiredChild(detail, "districts", "ECSA results/HouseOfAssemblyDetail");
  auto currentDistrict = districts.FirstChildElement("district");
  if (!currentDistrict) {
    throwInvalidXml("ECSA results/HouseOfAssemblyDetail/districts", "missing <district>");
  }
  while (currentDistrict) {
    int seatId = requiredIntText(
      requiredChild(*currentDistrict, "district_id", "ECSA results/district"),
      "ECSA results/district/district_id", 0);
    if (!seats.contains(seatId)) {
      if (readingLiveCounts) throwInvalidXml("ECSA results/district", "district identity is absent from the preload");
      currentDistrict = currentDistrict->NextSiblingElement("district");
      continue;
    }
    Seat& seat = seats[seatId]; // maintain already existing data
    auto const seatContext = "ECSA results/district[" + seat.name + "]";
    auto const* finalised = currentDistrict->FirstChildElement("first_preferences_finalised");
    seat.fpFinalised = finalised && finalised->GetText()
      && std::string_view(finalised->GetText()) == "true";

    auto const& firstPreferences = requiredChild(*currentDistrict, "first_preferences", seatContext);
    auto currentCandidate = firstPreferences.FirstChildElement("candidate");
    while (currentCandidate) {
      int candidateId = requiredIntText(
        requiredChild(*currentCandidate, "candidate_id",
          seatContext + "/first_preferences/candidate"),
        seatContext + "/first_preferences/candidate/candidate_id", 0);
      if (!candidates.contains(candidateId)) {
        currentCandidate = currentCandidate->NextSiblingElement("candidate");
        continue; // ignore candidates not in preload
      }
      auto const& pollingPlaces = requiredChild(*currentCandidate, "polling_places",
        seatContext + "/first_preferences/candidate");
      auto currentBooth = pollingPlaces.FirstChildElement("polling_place");
      while (currentBooth) {
        int boothId = integerTextOrZero(
          requiredChild(*currentBooth, "polling_place_id",
            seatContext + "/first_preferences/candidate/polling_places/polling_place"),
          seatContext + "/first_preferences/candidate/polling_places/polling_place/polling_place_id");
        std::string boothName = requiredText(
          requiredChild(*currentBooth, "polling_place_name",
            seatContext + "/first_preferences/candidate/polling_places/polling_place"),
          seatContext + "/first_preferences/candidate/polling_places/polling_place/polling_place_name");
        auto voteType = getBoothVoteTypeEcsa(boothName);
        if (voteType == VoteType::Ordinary) {
          if (boothId == 0) boothId = generateBoothIdEcsa(seatId, boothName);
          boothId = correctedEcsaUpdateBoothId(*this, seat, boothName, boothId);
        }
        int votes = readCount(currentBooth->FirstChildElement("ballot_papers"),
          seatContext + "/first_preferences/candidate/polling_places/polling_place/ballot_papers",
          seat.id, boothId, voteType, false);
        if (voteType != VoteType::Ordinary) {
          seat.fpVotes[candidateId][getBoothVoteTypeEcsa(boothName)] += votes;
          currentBooth = currentBooth->NextSiblingElement("polling_place");
          continue; // Don't actually create booths for declaration votes
        }
        if (!booths.contains(boothId)) {
          currentBooth = currentBooth->NextSiblingElement("polling_place");
          continue; // ignore booths not in preload
        }
        Booth& booth = booths[boothId];
        booth.fpVotes[candidateId] = votes;
        seat.fpVotes[candidateId][getBoothVoteTypeEcsa(booth.name)] += votes;
        currentBooth = currentBooth->NextSiblingElement("polling_place");
      }

      currentCandidate = currentCandidate->NextSiblingElement("candidate");
    }

    auto twoCandidatePreferred = currentDistrict->FirstChildElement("two_candidate_preferred");
    currentCandidate = twoCandidatePreferred ?
      twoCandidatePreferred->FirstChildElement("preferred_candidate") : nullptr;

    while (currentCandidate) {
      int candidateId = requiredIntText(
        requiredChild(*currentCandidate, "candidate_id",
          seatContext + "/two_candidate_preferred/preferred_candidate"),
        seatContext + "/two_candidate_preferred/preferred_candidate/candidate_id", 0);
      if (!candidates.contains(candidateId)) {
        currentCandidate = currentCandidate->NextSiblingElement("preferred_candidate");
        continue; // ignore candidates not in preload
      }
      int partyId = candidates.at(candidateId).party;
      auto const& pollingPlaces = requiredChild(*currentCandidate, "polling_places",
        seatContext + "/two_candidate_preferred/preferred_candidate");
      auto currentBooth = pollingPlaces.FirstChildElement("PreferredPollingPlace");
      while (currentBooth) {
        int boothId = integerTextOrZero(
          requiredChild(*currentBooth, "polling_place_id",
            seatContext + "/two_candidate_preferred/preferred_candidate/polling_places/PreferredPollingPlace"),
          seatContext + "/two_candidate_preferred/preferred_candidate/polling_places/PreferredPollingPlace/polling_place_id");
        std::string boothName = requiredText(
          requiredChild(*currentBooth, "polling_place_name",
            seatContext + "/two_candidate_preferred/preferred_candidate/polling_places/PreferredPollingPlace"),
          seatContext + "/two_candidate_preferred/preferred_candidate/polling_places/PreferredPollingPlace/polling_place_name");
        auto voteType = getBoothVoteTypeEcsa(boothName);
        if (voteType == VoteType::Ordinary) {
          if (boothId == 0) boothId = generateBoothIdEcsa(seatId, boothName);
          boothId = correctedEcsaUpdateBoothId(*this, seat, boothName, boothId);
        }
        int votes = readCount(currentBooth->FirstChildElement("ballot_papers"),
          seatContext + "/two_candidate_preferred/preferred_candidate/polling_places/PreferredPollingPlace/ballot_papers",
          seat.id, boothId, voteType, true);
        if (voteType != VoteType::Ordinary) {
          seat.tcpVotes[partyId][getBoothVoteTypeEcsa(boothName)] += votes;
          seat.tcpVotesCandidate[candidateId][getBoothVoteTypeEcsa(boothName)] += votes;
          currentBooth = currentBooth->NextSiblingElement("PreferredPollingPlace");
          continue; // Don't actually create booths for declaration votes
        }
        if (!booths.contains(boothId)) {
          currentBooth = currentBooth->NextSiblingElement("PreferredPollingPlace");
          continue; // ignore booths not in preload
        }
        Booth& booth = booths[boothId];
        booth.tcpVotes[partyId] = votes;
        booth.tcpVotesCandidate[candidateId] = votes;
        seat.tcpVotes[partyId][voteType] += votes;
        seat.tcpVotesCandidate[candidateId][voteType] += votes;
        currentBooth = currentBooth->NextSiblingElement("PreferredPollingPlace");
      }

      currentCandidate = currentCandidate->NextSiblingElement("preferred_candidate");
    }

    currentDistrict = currentDistrict->NextSiblingElement("district");
  }

  // temporary fix for "Greenwith West" TCP apparently flipped
  for (auto& [_, booth] : booths) {
    if (booth.name == "Greenwith West" && booth.tcpVotes.contains(2) && booth.tcpVotes[2] == 1026) {
      for (auto& [party, votes] : booth.tcpVotes) {
        if (votes == 1026) votes = 677;
        else if (votes == 677) votes = 1026;
      }
      for (auto& [party, votes] : booth.tcpVotesCandidate) {
        if (votes == 1026) votes = 677;
        else if (votes == 677) votes = 1026;
      }
    }
  }
  for (auto& [_, seat] : seats) {
    if (seat.name == "Narungga") {
      if (seat.fpVotes.contains(133004) && seat.fpVotes.at(133004).contains(VoteType::PrePoll) && seat.fpVotes.at(133004).at(VoteType::PrePoll) == 189) {
        // This crucial line in Narungga post-count is entered for the wrong parties, which messes up the projection
        // In future we should have a check for obviously-wrong entries, but for now just override it specifically
        // Some of these might not be in quite the right order, but it should avoid the massive error
        seat.fpVotes[133001][VoteType::PrePoll] = 189;
        seat.fpVotes[133002][VoteType::PrePoll] = 9;
        seat.fpVotes[133003][VoteType::PrePoll] = 95;
        seat.fpVotes[133004][VoteType::PrePoll] = 13;
        seat.fpVotes[133005][VoteType::PrePoll] = 153;
        seat.fpVotes[133006][VoteType::PrePoll] = 11;
        seat.fpVotes[133007][VoteType::PrePoll] = 311;
        seat.fpVotes[133008][VoteType::PrePoll] = 8;
        seat.fpVotes[133009][VoteType::PrePoll] = 13;
        seat.fpVotes[133010][VoteType::PrePoll] = 46;
      }
    }
  }

   //logger << "Ecsa Update for South Australia\n";
   //PA_LOG_VAR(booths.size());
   //logger << "==SEATS==\n";
   //for (auto const& [seatId, seat] : seats) {
   // PA_LOG_VAR(seat.name);
   // PA_LOG_VAR(seat.id);
   // PA_LOG_VAR(seat.enrolment);
   // PA_LOG_VAR(seat.fpVotes);
   // PA_LOG_VAR(seat.tcpVotes);
   // PA_LOG_VAR(seat.tcpVotesCandidate);
   // PA_LOG_VAR(seat.tppVotes);
   // PA_LOG_VAR(seat.booths);
   // for (int boothId : seat.booths) {
   //   PA_LOG_VAR(boothId);
   //   auto const& booth = booths.at(boothId);
   //   PA_LOG_VAR(booth.id);
   //   PA_LOG_VAR(booth.name);
   //   PA_LOG_VAR(booth.fpVotes);
   //   PA_LOG_VAR(booth.tcpVotes);
   //   PA_LOG_VAR(booth.tcpVotesCandidate);
   //   PA_LOG_VAR(booth.type);
   // }
   //}
   //logger << "==CANDIDATES==\n";
   //for (auto const& candidate : candidates) {
   // PA_LOG_VAR(candidate.second.id);
   // PA_LOG_VAR(candidate.second.name);
   // if (candidate.second.party != -1) {
   //   PA_LOG_VAR(parties[candidate.second.party].name);
   // }
   // else {
   //   logger << "Independent\n";
   // }
   //}
   //logger << "==PARTIES==\n";
   //for (auto const& party : parties) {
   // PA_LOG_VAR(party.second.id);
   // PA_LOG_VAR(party.second.name);
   // PA_LOG_VAR(party.second.shortCode);
   //}
  logger << "Appeared to successfully load election data update\n";
}

void Results2::Election::updateAecPollingPlaces(tinyxml2::XMLDocument const& xml)
{
  auto const& mediaFeed = requiredChild(xml, "MediaFeed", "AEC polling-place data");
  auto const& districtList = requiredChild(mediaFeed, "PollingDistrictList",
    "AEC polling-place data/MediaFeed");
  auto currentDistrict = districtList.FirstChildElement("PollingDistrict");
  if (!currentDistrict) {
    throwInvalidXml("AEC polling-place data/MediaFeed/PollingDistrictList",
      "missing <PollingDistrict>");
  }
  while (currentDistrict) {
    auto const& pollingPlaces = requiredChild(*currentDistrict, "PollingPlaces",
      "AEC polling-place data/PollingDistrict");
    auto currentPollingPlace = pollingPlaces.FirstChildElement("PollingPlace");
    while (currentPollingPlace) {
      auto locationEl = currentPollingPlace->FirstChildElement("eml:PhysicalLocation");
      auto locationId = locationEl ? locationEl->FindAttribute("Id") : nullptr;
      auto addressEl = locationEl ? locationEl->FirstChildElement("eml:Address") : nullptr;
      auto coordsEl = addressEl ? addressEl->FirstChildElement("xal:PostalServiceElements") : nullptr;
      auto latitudeEl = coordsEl ? coordsEl->FirstChildElement("xal:AddressLatitude") : nullptr;
      auto longitudeEl = coordsEl ? coordsEl->FirstChildElement("xal:AddressLongitude") : nullptr;
      // The AEC includes empty coordinate elements for mobile teams and other
      // services without one published location. Coordinates are optional
      // metadata, so retain an unknown location for these records. Nonempty
      // values still need to be valid before geographic booth matching uses
      // them; substituting (0, 0) would invent a location and distort matching.
      if (locationId && latitudeEl && latitudeEl->GetText() &&
          longitudeEl && longitudeEl->GetText()) {
        int boothId = requiredIntAttribute(*locationEl, "Id",
          "AEC polling-place data/PollingDistrict/PollingPlaces/PollingPlace/eml:PhysicalLocation", 0);
        if (booths.contains(boothId)) {
          booths[boothId].coords.emplace(
            requiredFloatText(*latitudeEl,
              "AEC polling-place data/PollingDistrict/PollingPlaces/PollingPlace/latitude",
              -90.0f, 90.0f),
            requiredFloatText(*longitudeEl,
              "AEC polling-place data/PollingDistrict/PollingPlaces/PollingPlace/longitude",
              -180.0f, 180.0f)
          );
        }
      }
      currentPollingPlace = currentPollingPlace->NextSiblingElement("PollingPlace");
    }
    currentDistrict = currentDistrict->NextSiblingElement("PollingDistrict");
  }

}

void Results2::Election::applyResultOverrides() {
  std::string fileName = "analysis/Live Overrides/" + termCode + ".csv";
  auto file = std::ifstream(fileName);
  if (!file) {
    // Not finding a file is fine, but log a message in case this isn't intended behaviour
    logger << "Info: Could not find file " + fileName + " - original results will be used\n";
    return;
  }
  do {
    std::string line;
    std::getline(file, line);
    if (!file) break;
    auto values = splitString(line, ",");
    if (values.size() <= 1) break;
    if (values[0] == "tcp") {
      if (values.size() < 7) {
        logger << "Warning: Invalid line in " + fileName + ": " + line + "\n";
        continue;
      }
      std::string seatName = values[1];
      std::string boothName = values[2];
      std::string partyOneCode = values[3];
      std::string partyTwoCode = values[4];
      int partyOneVotes = std::stoi(values[5]);
      int partyTwoVotes = std::stoi(values[6]);
      auto booth = std::find_if(booths.begin(), booths.end(), [this, &seatName, &boothName](decltype(booths)::value_type const& b) {
        return b.second.name == boothName && seats.at(b.second.parentSeat).name == seatName;
      });
      if (booth == booths.end()) {
        logger << "Warning: Could not find booth " + boothName + " in seat " + seatName + " in " + fileName + "\n";

        std::vector<std::string> boothNames;
        for (auto const& b : booths) {
          if (seats.at(b.second.parentSeat).name == seatName) {
            boothNames.push_back(b.second.name);
          }
        }
        continue;	
      }
      auto candidateOne = std::find_if(booth->second.fpVotes.begin(), booth->second.fpVotes.end(),
        [this, &partyOneCode](decltype(booth->second.fpVotes)::value_type const& c) {
          return parties.at(candidates.at(c.first).party).shortCode == partyOneCode;
        }
      );
      auto candidateTwo = std::find_if(booth->second.fpVotes.begin(), booth->second.fpVotes.end(),
        [this, &partyTwoCode](decltype(booth->second.fpVotes)::value_type const& c) {
          return parties.at(candidates.at(c.first).party).shortCode == partyTwoCode;
        }
      );
      if (candidateOne == booth->second.fpVotes.end() || candidateTwo == booth->second.fpVotes.end()) {
        logger << "Warning: Could not find candidates for " + partyOneCode + " or " + partyTwoCode + " in " + fileName + "\n";
        continue;
      }
      booths.at(booth->first).tcpVotes[candidates.at(candidateOne->first).party] = partyOneVotes;
      booths.at(booth->first).tcpVotes[candidates.at(candidateTwo->first).party] = partyTwoVotes;
      booths.at(booth->first).tcpVotesCandidate[candidateOne->first] = partyOneVotes;
      booths.at(booth->first).tcpVotesCandidate[candidateTwo->first] = partyTwoVotes;
      logger << "Applied override for " + seatName + " " + boothName + " - " + partyOneCode + " "  + std::to_string(partyOneVotes) + " " + partyTwoCode + " " + std::to_string(partyTwoVotes) + "\n";
    }
  } while (true);
}
