#pragma once

#include "LiveData.h"
#include "LiveSimulationMath.h"
#include "General.h"
#include <algorithm>
#include <cmath>
#include <optional>

// Election-day booths can overstate the movement that will persist in early
// and postal votes. Estimate that difference in Labor percentage points, then
// use it as the starting contrast for the booth and vote type estimates.
namespace LiveCategoryReversion {
enum class Group { ElectionDay, Early, Postal, Other };

inline Group group(LiveData::BoothType booth, LiveData::VoteType vote) {
    if (vote == LiveData::VoteType::Postal) return Group::Postal;
    if (LiveData::aggregatedEarly(vote) ||
        (vote == LiveData::VoteType::Ordinary && booth == LiveData::BoothType::Ppvc)) return Group::Early;
    if (vote == LiveData::VoteType::Ordinary && booth == LiveData::BoothType::Normal) return Group::ElectionDay;
    return Group::Other;
}

// Use the existing count model's working reliability curve for a national
// category comparison. This allows a few atypical booths to contribute
// gradually. These constants are modelling choices, not measured frequencies.
inline double observedFraction(double ballots) {
    double const evidence = std::pow(ballots,.9);
    return evidence/(20000.+evidence);
}

// The audit measures ordinary errors in actual Labor TPP points. A one-point
// category contrast is calibrated at a 50:50 vote. Applying its log-odds
// change to a booth with a very small party share moves fewer actual points.
inline double transformedPoints(double pp) {
    return 25.*(std::log1p(pp/50.)-std::log1p(-pp/50.));
}

// TPP evidence at a booth, district, region or election. The deviation is
// the observed swing beyond the opening forecast on the model's log-odds
// scale. An unreported district inherits the broader forecast. A reporting
// district can move it towards its own results as its evidence grows.
struct Swing {
    std::optional<double> deviation;
    double confidence = 0.;

    double localContribution(double inherited, double strength) const {
        if (!deviation) return 0.;
        return (*deviation-inherited)*LiveSimulationMath::observationWeight(confidence,strength);
    }
};

// The ordinary-only comparison and the usual all-count booth projection
// use identical pooling. Missing comparisons still contribute their expected
// turnout to the coverage denominator, so three reporting booths cannot be
// mistaken for a complete electorate.
struct SwingPool {
    double expected = 0., evidence = 0., weightedSwing = 0.;

    void add(double turnout, double relevance, Swing const& child) {
        expected += turnout;
        if (!child.deviation) return;
        double const weight = turnout*relevance*child.confidence;
        evidence += weight;
        weightedSwing += weight * *child.deviation;
    }

    Swing result() const {
        if (evidence <= 0.) return {};
        return {weightedSwing/evidence,evidence/expected};
    }
};

struct Evidence {
    double ordinaryBallots = 0, weightedOrdinaryDifference = 0;
    double outstanding = 0., weightedOutstandingMovement = 0.;
    double ordinaryTurnout = 0., weightedFullMovement = 0.;

    void add(Group category, double weight, double differencePp) {
        if (category != Group::ElectionDay || weight <= 0.) return;
        ordinaryBallots += weight;
        weightedOrdinaryDifference += weight*differencePp;
    }

    // Project the same voters twice, at their opening share and with the
    // ordinary swing the booth model carries into their district. This keeps
    // a change in the geographic mix of remaining booths out of the swing.
    // At the end of election-day counting use the same projection over all
    // ordinary locations, since there are then no outstanding ordinary voters.
    void addOrdinaryProjection(double turnout, double received, double opening, double carried) {
        double const remaining = std::max(0.,turnout-received);
        double const movement = detransformVoteShare(opening+carried)-detransformVoteShare(opening);
        outstanding += remaining;
        weightedOutstandingMovement += remaining*movement;
        ordinaryTurnout += turnout;
        weightedFullMovement += turnout*movement;
    }

    double projectedOrdinaryPp() const {
        if (outstanding > 0.) return weightedOutstandingMovement/outstanding;
        return ordinaryTurnout > 0. ? weightedFullMovement/ordinaryTurnout : 0.;
    }

    double baselinePp() const {
        return -std::clamp(.6*projectedOrdinaryPp(),-1.,1.);
    }

    // Ordinary booths provide the reference. Early and postal categories
    // start with a partial reversal of the ordinary error. The assumed rate
    // (60%) and maximum (one point) apply only to the starting estimate.
    // A measured within-district contrast can go further or the other way.
    double prior(Group category) const {
        return category == Group::Early || category == Group::Postal ? transformedPoints(baselinePp()) : 0.;
    }
};

// The FP assumption tilts the two major sides in opposite directions.
// Each minor party can still learn its own measured category contrast.
inline int majorDirection(int party, int national) {
    return party == 0 ? 1 : (party == 1 || (national > 1 && party == national) ? -1 : 0);
}

inline double estimate(double prior, double measured, double comparableBallots) {
    return std::lerp(prior,measured,observedFraction(comparableBallots));
}
}
