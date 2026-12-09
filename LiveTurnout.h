#pragma once

#include "LiveData.h"
#include "TurnoutModelIO.h"
#include "LiveCountRevisions.h"
#include "LiveMinorCategory.h"

#include <memory>

// Owns the vote-count account used by LiveV2. Preparation fixes the original
// prior, current counts and remaining-voter composition once per source feed.
// Simulation copies share that work and draw only counts and composition.
namespace LiveTurnout {
using Counted = std::map<int, double>;
using Projected = std::map<int, double>;

struct UnitComposition {
    std::size_t booth = 0, seat = 0;
    Counted fp, tpp, tcp;
    Projected projectedFp, projectedTpp, projectedTcp;
    std::map<int,int> tppAliases; // E.g. the Nationals' FP joins Coalition TPP.
};
struct SeatComposition {
    std::string name;
    // An authoritative district result replaces all its booth-derived totals.
    // No additions, signed revisions or preference variation apply to it.
    bool finalised = false;
    Counted fp, tpp, tcp;
    Projected projectedFp, projectedTpp, projectedTcp;
    double fpConfidence = 0, tppConfidence = 0, tcpConfidence = 0;
    bool officialFp = false; // The distribution has settled FP while transfers can still change.
};
struct Projection {
    Projected fp, tpp, tcp;
};
struct ScenarioCounts {
    std::vector<Counted> fp, tpp, tcp;
};

class Prepared {
public:
    static std::shared_ptr<Prepared const> prepare(TurnoutModelIO::Artifact artifact,
        std::vector<TurnoutModel::Unit> units, std::vector<int> boothIndexes,
        std::size_t boothCount, std::vector<bool> const& finalised,
        std::vector<TurnoutModel::Observation> const& history, std::string const& sourceTime);

    // Attach the party model only after LiveV2 has prepared composition at the
    // count means. Routine count draws change only the uncounted pool; signed
    // revisions have a separate prepared response for already reported votes.
    std::shared_ptr<Prepared const> withComposition(std::vector<UnitComposition> const& units,
        std::vector<SeatComposition> const& seats) const;
    std::shared_ptr<Prepared const> withBorrowedSpreads(std::vector<LiveMinorCategory::RemainingSpread> rules) const;
    double fpTarget(std::size_t booth) const;
    std::vector<Projection> draw(unsigned long long seed) const;
    // Applied after ordinary composition variation and preference-only
    // corrections. Returns scenario accounts; accepted source votes stay fixed.
    ScenarioCounts scenarioCounts() const;
    void revise(unsigned long long seed, std::vector<Projection>& projected,
        ScenarioCounts& counted) const;
    Projected vary(LiveData::CountKind kind, std::size_t seat,
        Projected const& sampled, std::map<int, double> const& changes) const;
    Projected const& mean(LiveData::CountKind kind, std::size_t seat) const;
    Counted const& counted(LiveData::CountKind kind, std::size_t seat) const;
    double confidence(LiveData::CountKind kind, std::size_t seat) const;
    std::size_t seatIndex(std::string const& name) const;
    // The name index contains identities only and is shared by all scenarios.
    // Permissive live getters use findSeatIndex so unknown/inactive names keep
    // their existing empty results; strict count-account callers use seatIndex.
    bool hasComposition() const { return bool(composition); }
    std::optional<std::size_t> findSeatIndex(std::string const& name) const;
    nlohmann::json diagnostic() const;
    nlohmann::json revisionDiagnostic() const;

private:
    struct Counts {
        TurnoutModelIO::Artifact artifact;
        std::vector<TurnoutModel::Unit> units;
        std::vector<int> boothIndexes;
        TurnoutModel::Result result;
        TurnoutModel::DrawPlan drawPlan;
        std::vector<double> boothMeans;
        std::string sourceTime;

        void prepareDistribution(std::vector<bool> const& finalised,
            std::vector<TurnoutModel::Observation> const& history, std::string const& sourceTimestamp);
        void indexBoothMeans(std::size_t boothCount);
    };
    struct Response {
        std::size_t unit, seat;
        std::vector<std::pair<int, double>> fp, tpp, tcp;
    };
    struct Composition {
        std::vector<SeatComposition> seats;
        std::map<std::string, std::size_t> indexes;
        std::vector<Counted> baseFp, baseTpp, baseTcp;
        std::vector<Response> responses;
        struct Revision {
            std::size_t unit, seat;
            LiveCountRevisions::Prepared distribution;
        };
        std::vector<Revision> revisions;
        std::vector<double> enrolment;

        void prepareDistrictAccounts();
        void prepareUnitResponses(Counts const& countAccount,
            std::map<std::size_t, UnitComposition const*> const& byBooth);
        void validateMeanReconstruction(Counts const& countAccount) const;
    };
    std::shared_ptr<Counts const> counts;
    std::shared_ptr<Composition const> composition;
    std::shared_ptr<std::vector<LiveMinorCategory::RemainingSpread> const> borrowedSpreads;
};
}
