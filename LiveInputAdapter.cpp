#include "LiveInputAdapter.h"
#include <algorithm>
#include <cmath>
#include <set>
#include <stdexcept>

namespace {
using namespace LiveInputRecovery;
using VoteType = Results2::VoteType;

VoteType declarationType(std::string const& name) {
    for (int i = int(VoteType::Absent); i <= int(VoteType::OtherEarly); ++i)
        if (Results2::voteTypeName(VoteType(i)) == name) return VoteType(i);
    throw std::runtime_error("Unknown configured declaration service: " + name);
}

Results2::Seat const& districtByName(Results2::Election const& election, std::string const& name) {
    auto found = std::find_if(election.seats.begin(), election.seats.end(), [&](auto const& row) {
        return row.second.name == name;
    });
    if (found == election.seats.end()) throw std::runtime_error("Live source lacks district: " + name);
    return found->second;
}

Count declarationCount(Results2::Seat::VotesByType const& values, VoteType type) {
    Counts counts;
    for (auto const& [candidate, types] : values) {
        auto found = types.find(type);
        if (found != types.end()) counts.emplace(candidate, found->second);
    }
    // A category absent from the source has no measured count. Explicit zero
    // candidate vectors remain available and are distinguishable from absence.
    Count result;
    if (!counts.empty()) result.votes = std::move(counts);
    return result;
}

void attachParseError(Count& count, Results2::Election const& election, std::string const& key, bool tcp) {
    auto error = election.invalidLiveCounts.find({key,tcp});
    if (error == election.invalidLiveCounts.end()) return;
    // Parser placeholders must not become measured zeros in any calculation.
    count.votes.reset(); count.error = error->second;
}

Record identifyUnit(Results2::Election const& election, TurnoutModel::Prior const& prior,
    TurnoutModel::Unit const& unit) {
    auto const& seat = districtByName(election, prior.seats.at(unit.seat));
    Record record;
    record.district = seat.name; record.name = unit.name; record.role = unit.kind;
    record.closed = unit.closed;
    record.incremental = unit.incremental;
    record.key = seat.name + "/" + unit.kind + "/" + unit.name;
    std::set<int> roster;
    auto knownRoster = election.liveCandidateRosters.find(seat.id);
    if (knownRoster != election.liveCandidateRosters.end()) roster = knownRoster->second;
    if (roster.empty()) {
        for (auto const& [candidate, counts] : seat.fpVotes) roster.insert(candidate);
        for (int id : seat.booths) for (auto const& [candidate, count] : election.booths.at(id).fpVotes) roster.insert(candidate);
    }
    record.candidates.assign(roster.begin(),roster.end());
    if (record.candidates.empty()) throw std::runtime_error("Live source has no candidate identities for " + seat.name);
    // Include candidate names and affiliations as well as IDs. Reusing a local
    // numerical identifier for a changed contest cannot make old counts fit it.
    record.identity = std::to_string(election.id) + "/" + std::to_string(seat.id);
    for (int id : record.candidates) {
        auto const& candidate = election.candidates.at(id);
        record.identity += "/" + std::to_string(id) + ":" + candidate.name + ":" + std::to_string(candidate.party);
    }
    std::string rawKey;
    if (unit.kind == "declaration") {
        auto type = declarationType(unit.name);
        rawKey = Results2::Election::countKey(seat.id,0,type);
        record.identity += "/category:" + std::to_string(int(type));
        record.fp = declarationCount(seat.fpVotes,type);
        record.tcp = declarationCount(seat.tcpVotesCandidate,type);
    } else {
        Results2::Booth const* booth = nullptr;
        for (int id : seat.booths) if (election.booths.at(id).name == unit.name) {
            if (booth) throw std::runtime_error("Ambiguous live booth identity: " + record.key);
            booth = &election.booths.at(id);
        }
        if (!booth && !unit.closed) throw std::runtime_error("Missing live booth identity: " + record.key);
        if (booth) {
            bool ppvc = booth->type == Results2::Booth::Type::Ppvc;
            if (ppvc != (unit.kind == "ppvc")) throw std::runtime_error("Live booth role changed: " + record.key);
            record.identity += "/booth:" + std::to_string(booth->id) + ":" + std::to_string(int(booth->type));
            rawKey = Results2::Election::countKey(seat.id,booth->id,VoteType::Ordinary);
            if (!booth->fpVotes.empty()) record.fp.votes = Counts(booth->fpVotes.begin(),booth->fpVotes.end());
            if (!booth->tcpVotesCandidate.empty()) record.tcp.votes = Counts(booth->tcpVotesCandidate.begin(),booth->tcpVotesCandidate.end());
        }
    }
    attachParseError(record.fp,election,rawKey,false);
    attachParseError(record.tcp,election,rawKey,true);
    record.expectedTcpWithdrawal = election.expectedLiveTcpWithdrawals.contains(rawKey);
    if (auto basis = election.liveTcpBases.find(rawKey); basis != election.liveTcpBases.end())
        record.tcpBasis = basis->second;
    if (auto stage = election.liveCountStages.find({rawKey,false}); stage != election.liveCountStages.end())
        record.fp.stage = stage->second;
    if (auto stage = election.liveCountStages.find({rawKey,true}); stage != election.liveCountStages.end())
        record.tcp.stage = stage->second;
    if (election.liveCountsRead) {
        if (!election.presentLiveCounts.count({rawKey,false})) record.fp.votes.reset();
        if (!election.presentLiveCounts.count({rawKey,true})) record.tcp.votes.reset();
    }
    for (auto const& row : prior.counts)
        record.expected += row.at(unit.seat*prior.groups.size()+unit.group)*unit.weight/prior.counts.size();
    return record;
}

// Recovery supplies the FP record. The chosen TCP can be that same record's
// count or an earlier observation for the district's forecast pairing.
void applyRecord(Results2::Election& election, Results2::Seat& seat, Record const& record,
    Count const* modellingTcp) {
    auto type = record.role == "declaration" ? declarationType(record.name) : VoteType::Ordinary;
    Results2::Booth* booth = nullptr;
    if (record.role != "declaration") for (int id : seat.booths)
        if (election.booths.at(id).name == record.name) booth = &election.booths.at(id);
    if (booth) { booth->fpVotes.clear(); booth->tcpVotes.clear(); booth->tcpVotesCandidate.clear(); booth->tppVotes.clear(); }
    // The older share model needs the contest's candidate identities even when
    // a count is unavailable. Its zero placeholders carry no counted lower
    // bound; the separate availability tags preserve the missing-data meaning.
    Counts fp = record.fp.votes.value_or(Counts{});
    for (int candidate : record.candidates) if (!fp.count(candidate)) fp[candidate] = 0;
    for (auto const& [candidate,count] : fp) {
        seat.fpVotes[candidate][type] += count;
        if (booth) booth->fpVotes[candidate] = count;
    }
    if (modellingTcp && modellingTcp->votes) for (auto const& [candidate,count] : *modellingTcp->votes) {
        int party = election.candidates.at(candidate).party;
        seat.tcpVotesCandidate[candidate][type] += count;
        seat.tcpVotes[party][type] += count;
        if (booth) { booth->tcpVotesCandidate[candidate] = count; booth->tcpVotes[party] += count; }
    }
    auto const tcpStatus = modellingTcp ? modellingTcp->metadata() : CountMetadata{};
    election.liveCountStatus[seat.name + "/" + record.role + "/" + record.name] = {record.fp.metadata(),tcpStatus};
}

bool matchesPair(Counts const& counts, std::set<int> const& pair) {
    return counts.size() == 2 && pair.size() == 2 &&
        std::all_of(counts.begin(),counts.end(),[&](auto const& row) { return pair.contains(row.first); });
}

bool isEcsa(Results2::Election const& election) {
    return election.termCode.size() == 6 && election.termCode.ends_with("sa");
}

std::set<int> publishedPair(Results2::Seat const& seat, bool requirePositive = false) {
    std::set<int> pair;
    bool hasVotes = false;
    for (auto const& [candidate,counts] : seat.tcpVotesCandidate) {
        pair.insert(candidate);
        hasVotes = hasVotes || std::any_of(counts.begin(),counts.end(),
            [](auto const& row) { return row.second > 0; });
    }
    if (requirePositive && !hasVotes) return {};
    return pair;
}

std::map<std::string,Record> ecsaHandoverCounts(Results2::Election const& source,
    Snapshot const& effective, std::filesystem::path const& historyFolder) {
    if (historyFolder.empty()) return {};
    // Decide once for the whole district. A zero placeholder or a source
    // count rejected by recovery does not begin a new TCP count in the
    // forecast. A single accepted positive account for the published pair
    // ends the handover for every booth, including booths still awaiting TCP.
    std::map<std::string,std::set<int>> published;
    for (auto const& [id,seat] : source.seats)
        if (!seat.finalResult) published.emplace(seat.name,publishedPair(seat,true));
    std::set<std::string> hasFp, hasPublishedTcp;
    for (auto const& record : effective.records) {
        auto pair = published.find(record.district);
        if (pair == published.end() || record.closed) continue;
        if (total(record.fp.votes) > 0) hasFp.insert(record.district);
        if (record.tcp.votes && total(record.tcp.votes) > 0 && matchesPair(*record.tcp.votes,pair->second))
            hasPublishedTcp.insert(record.district);
    }
    for (auto const& district : hasPublishedTcp) hasFp.erase(district);
    return loadTcpHandoverCounts(historyFolder,effective,hasFp);
}

void validateElectionIdentity(Results2::Election const& election, TurnoutModelIO::Artifact const& artifact) {
    // Structural identity and source-clock checks precede local recovery. A
    // source that cannot identify its election/contests is not a new forecast.
    TurnoutModel::sourceHour(election.sourceTime);
    if (election.termCode != artifact.prior.election)
        throw std::runtime_error("Live source and turnout configuration identify different elections.");
    std::map<std::string,double> districts;
    for (auto const& [id,seat] : election.seats) {
        if (!districts.emplace(seat.name,double(seat.totalVotesFp()) + seat.totalVotesTcp({})).second)
            throw std::runtime_error("Duplicate live district identity: " + seat.name);
    }
    TurnoutModelIO::validateDistrictPopulation(artifact,districts);
}

void requireMappedCategories(Results2::Election const& election, Snapshot const& identified) {
    // The normal configured population covers all measured categories. A newly
    // named positive category cannot silently disappear when we rebuild totals:
    // it needs an explicit mapping before that source can be interpreted.
    std::set<std::string> mapped;
    for (auto const& record : identified.records) mapped.insert(record.key);
    for (auto const& [id,seat] : election.seats) {
        if (!identified.districts.count(seat.name)) continue;
        for (auto const* counts : {&seat.fpVotes,&seat.tcpVotesCandidate})
            for (auto const& [candidate,types] : *counts) for (auto const& [type,count] : types) {
                if (type == VoteType::Ordinary || count == 0) continue;
                if (!mapped.count(seat.name + "/declaration/" + Results2::voteTypeName(type)))
                    throw std::runtime_error("Measured live category has no configured turnout mapping: " + seat.name + "/" + Results2::voteTypeName(type));
            }
    }
}

// VEC gives both a district total and the location of some or all of those
// ballots. Subtract the *candidate vectors*, not just their sizes. A TCP
// for a different pair cannot be subtracted from the district's count.
// A malformed venue is left to normal recovery; its votes are still covered
// by the valid district account. Without a district total, named rows alone
// supply the observations and there is no identifiable residual to restore.
bool separateEarlyAccount(Record& parent, std::vector<Record*> const& venues, bool tcp, double enrolment) {
    auto field = tcp ? &Record::tcp : &Record::fp;
    auto covered = tcp ? &Record::tcpCoveredByTotal : &Record::fpCoveredByTotal;
    parent.*covered = true;
    auto& aggregate = parent.*field;
    if (!aggregate.votes || !aggregate.error.empty()) return true;
    auto valid = [&](Record const& record) {
        auto const& count = record.*field;
        if (!count.votes || !count.error.empty()) return false;
        if (!tcp) return fpFits(record,count,enrolment);
        return count.votes->size() == 2 && std::all_of(count.votes->begin(),count.votes->end(),
            [&](auto const& c) { return c.second >= 0 && std::find(record.candidates.begin(),record.candidates.end(),c.first) != record.candidates.end(); });
    };
    if (!valid(parent)) return true;
    auto remainder = *aggregate.votes;
    for (auto* venue : venues) {
        venue->*covered = true;
        if (!valid(*venue)) continue;
        for (auto [candidate,n] : *(venue->*field).votes) {
            auto it = remainder.find(candidate);
            if (it == remainder.end() || it->second < n) return false;
            it->second -= n;
        }
    }
    aggregate.votes = std::move(remainder);
    return true;
}

void partitionEarlyCentres(Results2::Election const& source, TurnoutModelIO::Artifact const& artifact, Snapshot& result) {
    if (artifact.earlyCentres.empty()) return;
    std::map<std::string,Record*> parents;
    std::map<std::string,std::vector<Record*>> venues;
    for (auto& r : result.records) {
        if (r.role == "declaration" && r.name == "EVC early") {
            r.identity += "/unlocated";
            parents.emplace(r.district,&r);
        } else if (r.role == "ppvc" && artifact.earlyCentres.at(r.district).contains(r.name)) {
            r.identity += "/vec-evc";
            venues[r.district].push_back(&r);
        }
    }
    for (auto const& [district,support] : artifact.earlyCentres) {
        auto const& seat = districtByName(source,district);
        auto& parent = *parents.at(district);
        auto& centres = venues.at(district);
        size_t mapped = 0;
        for (int id : seat.booths) {
            auto const& booth = source.booths.at(id);
            if (!booth.incrementalFp || booth.type != Results2::Booth::Type::Ppvc) continue;
            if (!support.contains(booth.name) || booth.vecCentreSourceId != support.at(booth.name).sourceId)
                throw std::runtime_error("Refresh VEC early-centre inputs for "+district+"/"+booth.name);
            ++mapped;
        }
        if (mapped != support.size()) throw std::runtime_error("VEC early-centre roster changed in "+district);
        // Complete absence differs from a reported zero. Preserve the last
        // coherent venue breakdown only when *no* current part is supplied.
        auto absent = [](Record const& record) {
            return !record.fp.votes && record.fp.error.empty() && !record.tcp.votes && record.tcp.error.empty();
        };
        if (absent(parent) && std::all_of(centres.begin(),centres.end(),[&](auto r){ return absent(*r); })) {
            parent.earlyAccountAbsent = parent.fpCoveredByTotal = parent.tcpCoveredByTotal = true;
            for (auto* r : centres) r->earlyAccountAbsent = r->fpCoveredByTotal = r->tcpCoveredByTotal = true;
            continue;
        }
        auto inclusiveFp = parent.fp, inclusiveTcp = parent.tcp;
        bool coherentDistrict = fpFits(parent,inclusiveFp,seat.enrolment) && tcpFits(parent,inclusiveTcp,false);
        bool fpFitsTotal = separateEarlyAccount(parent,centres,false,seat.enrolment);
        bool tcpFitsTotal = separateEarlyAccount(parent,centres,true,seat.enrolment);
        // With district-only TCP, some preferences can belong to already
        // located FP ballots. Keep both accounts together when their separate
        // remainders cannot describe a possible batch; never guess its venue.
        auto incompatibleBatch = [&](Record const& batch) {
            return total(batch.tcp.votes)>0 &&
                (!fpFits(batch,batch.fp,seat.enrolment) || !tcpFits(batch,batch.tcp,false));
        };
        bool poolBoth = coherentDistrict &&
            (!fpFitsTotal || !tcpFitsTotal || incompatibleBatch(parent) ||
                std::any_of(centres.begin(),centres.end(),[&](auto venue){ return incompatibleBatch(*venue); }));
        parent.earlyBreakdownConflict = poolBoth || !fpFitsTotal || !tcpFitsTotal;
        if (!tcpFitsTotal && !coherentDistrict) {
            // A district TCP that contradicts its venues and lacks a usable
            // joint FP/TCP account cannot displace a valid preference batch
            // at a known centre. Let recovery validate the venue itself.
            parent.tcp.votes.reset();
            parent.tcp.error = "District early-centre TCP cannot be reconciled with the located counts and district FP.";
            tcpFitsTotal = true;
        }
        for (bool tcp : {false,true}) {
            if (!poolBoth && (tcp ? tcpFitsTotal : fpFitsTotal)) continue;
            auto field = tcp ? &Record::tcp : &Record::fp;
            parent.*field = tcp ? inclusiveTcp : inclusiveFp;
            for (auto* venue : centres) {
                (venue->*field).votes.reset();
                (tcp ? venue->tcpCoveredByTotal : venue->fpCoveredByTotal) = true;
            }
        }
        // The residual can change population even if the district and candidate
        // IDs stay the same. Compare past preference evidence only when the
        // same named centres have been removed at the respective count stages.
        for (auto venue : centres) {
            bool fp = total(venue->fp.votes)>0, tcp = total(venue->tcp.votes)>0;
            if (fp || tcp) parent.identity += "/outside:"+std::to_string(support.at(venue->name).sourceId)
                +(fp ? "f" : "")+(tcp ? "t" : "");
        }
    }
}

void recordUnreadableSummaries(Results2::Election const& election, Result& result) {
    // Service vectors own the effective account. A malformed ordinary district
    // summary can therefore be rebuilt rather than replacing valid booth counts,
    // but the source error must still be visible to the operator.
    for (auto const& [id,seat] : election.seats) for (bool tcp : {false,true}) {
        auto error = election.invalidLiveCounts.find({Results2::Election::countKey(id,0,VoteType::Ordinary),tcp});
        if (error == election.invalidLiveCounts.end()) continue;
        Counts counts;
        for (auto const& record : result.snapshot.records) if (record.district == seat.name) {
            auto const& effective = tcp ? record.tcp : record.fp;
            if (effective.votes) for (auto const& [candidate,count] : *effective.votes) counts[candidate] += count;
        }
        auto name = tcp ? "TCP summary" : "FP summary";
        result.issues.add({"invalid_summary",seat.name + "/" + name,seat.name,name,error->second,
            "Rebuilt the summary from validated service records; inspect the source summary.","",
            double(total(counts)),false,{},std::move(counts)});
    }
}
}

namespace LiveInputAdapter {
LiveInputRecovery::Snapshot identify(Results2::Election const& election,
    TurnoutModelIO::Artifact const& artifact, std::string const& sourceHash) {
    validateElectionIdentity(election,artifact);
    Snapshot result;
    result.election = election.termCode; result.sourceTime = canonicalTime(election.sourceTime);
    result.sourceHash = sourceHash;
    result.optionalPreferential = artifact.optionalPreferential;
    for (std::size_t s = 0; s < artifact.prior.seats.size(); ++s) {
        auto const& seat = districtByName(election,artifact.prior.seats[s]);
        result.districts.emplace(seat.name,District{artifact.prior.enrolment[s],seat.fpFinalised});
    }
    for (auto const& unit : artifact.prior.units) result.records.push_back(identifyUnit(election,artifact.prior,unit));
    partitionEarlyCentres(election,artifact,result);
    requireMappedCategories(election,result);
    return result;
}

LiveData::CountProgress reportedCountProgress(Results2::Election const& source, Snapshot const& effective) {
    // Normally the source district summary identifies the same two candidates
    // as every booth. During a reset it instead identifies the new pair (even
    // with zero votes), or withdraws TCP altogether. Recovery can still retain
    // the old pair as useful modelling evidence, but it is no longer progress
    // towards the current count. Candidate IDs, not party IDs, distinguish two
    // independents or different candidates from the same party.
    std::map<std::string,std::set<int>> publishedPairs;
    std::set<std::string> finalDistricts;
    std::set<std::string> finalPrimaries;
    bool const ecsa = isEcsa(source);
    for (auto const& [id,seat] : source.seats) {
        if (seat.finalResult) finalDistricts.insert(seat.name);
        if (seat.distributionInProgress) finalPrimaries.insert(seat.name);
        // SA's explicit zero reset can retain the same names. Recovered
        // positive counts for those names are modelling evidence only.
        if (seat.distributionInProgress && seat.distributionInProgress->finalists) {
            auto const& pair = *seat.distributionInProgress->finalists;
            publishedPairs.emplace(seat.name,std::set<int>{pair.begin(),pair.end()});
        } else publishedPairs.emplace(seat.name,publishedPair(seat,ecsa));
    }
    LiveData::CountProgress result;
    for (auto const& record : effective.records) {
        if (finalDistricts.contains(record.district)) continue;
        if (record.fp.votes && !finalPrimaries.contains(record.district)) result.fpVotes += total(*record.fp.votes);
        if (!record.tcp.votes) continue;
        auto pair = publishedPairs.find(record.district);
        // A missing or ambiguous source pairing is not evidence that the old
        // count remains current. Wait for an identifiable published pair.
        if (pair != publishedPairs.end() && matchesPair(*record.tcp.votes,pair->second))
            result.tcpVotes += total(*record.tcp.votes);
    }
    for (auto const& [id,seat] : source.seats) if (seat.finalResult) {
        for (auto const& [c,v] : seat.finalResult->fp) result.fpVotes += v;
        for (auto const& [c,v] : seat.finalResult->tcp) result.tcpVotes += v;
    } else if (seat.distributionInProgress) {
        for (auto const& [c,v] : seat.distributionInProgress->fp) result.fpVotes += v;
    }
    return result;
}

std::map<std::string,Record> apply(Results2::Election& election, Snapshot const& effective,
    std::filesystem::path const& historyFolder) {
    election.reportedCountProgress = reportedCountProgress(election,effective);
    // Rebuild district and booth summaries together. During an SA handover,
    // the forecast TCP comes from history and the reported progress above
    // still describes the published pair. Final district summaries retain
    // their own authority.
    election.sourceTime = effective.sourceTime;
    bool const ecsa = isEcsa(election);
    std::map<std::string,Record> handover;
    if (ecsa) handover = ecsaHandoverCounts(election,effective,historyFolder);
    std::set<std::string> handoverDistricts;
    for (auto const& [key,record] : handover) handoverDistricts.insert(record.district);
    for (auto& [id,seat] : election.seats) {
        auto district = effective.districts.find(seat.name);
        if (district == effective.districts.end()) continue;
        // Read the published candidate IDs before rebuilding the district from
        // booth and declaration records, which can still include the old pair.
        auto const pair = ecsa ? publishedPair(seat) : std::set<int>{};
        auto const countedPair = ecsa ? publishedPair(seat,true) : std::set<int>{};
        seat.fpVotes.clear(); seat.tcpVotes.clear(); seat.tcpVotesCandidate.clear(); seat.tppVotes.clear();
        seat.fpFinalised = district->second.finalised;
        for (auto const& record : effective.records) {
            if (record.district != seat.name) continue;
            Count const* tcp = &record.tcp;
            if (handoverDistricts.contains(seat.name)) {
                auto earlier = handover.find(record.key);
                tcp = earlier != handover.end() ? &earlier->second.tcp : nullptr;
            }
            else if (ecsa && record.tcp.votes &&
                !matchesPair(*record.tcp.votes,total(record.tcp.votes) > 0 ? countedPair : pair)) {
                // A booth restored under the previous pair must stay out of
                // the district account once the replacement has begun.
                tcp = nullptr;
            }
            applyRecord(election,seat,record,tcp);
        }
        // Booth recovery remains inspectable, but a separately validated final
        // district summary has its own authority and closes this district.
        if (seat.finalResult || seat.distributionInProgress) seat.fpFinalised = true;
    }
    return handover;
}

Result recoverSource(Results2::Election const& election, TurnoutModelIO::Artifact const& artifact,
    std::filesystem::path const& root, std::filesystem::path const& source) {
    auto identified = identify(election,artifact,fingerprint(source));
    auto folder = directory(root,election.termCode);
    auto previous = loadAcceptedCompatiblePrevious(folder,identified);
    auto result = recover(std::move(identified),previous,[&](Snapshot const& effective, Snapshot const* old, HistoryAccount account) {
        return loadEarlierCounts(folder,effective,old,account);
    });
    recordUnreadableSummaries(election,result);
    return result;
}
}
