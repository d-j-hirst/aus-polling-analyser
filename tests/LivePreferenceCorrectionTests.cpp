#include "../LivePreferenceCorrections.h"
#include "../LiveIndependentFlow.h"
#include "../LiveTurnoutMath.h"

#include <cassert>
#include <cmath>
#include <iostream>
#include <map>

namespace {
double logistic(double x) { return 1 / (1 + std::exp(-x)); }

void checkReturningIndependentIdentity() {
    // The independent and the opposing candidate both have new ballot IDs.
    // A stale zero-valued candidate entry must not change the active pair.
    struct Candidate { std::string name; int party; enum { Independent = -1 }; };
    struct Party { std::string shortCode; };
    struct Source { std::map<int, Candidate> candidates; std::map<int, Party> parties; };
    struct Seat { std::map<int, std::map<int, int>> fpVotes, tcpVotesCandidate; };
    Source previous{{{11, {"LE, Dai", -1}}, {12, {"Earlier Liberal", 1}}}, {{1, {"LP"}}}};
    Source current{{{21, {"Dai Le", -1}}, {22, {"Current Liberal", 5}}, {23, {"National", 6}}},
        {{5, {"LIB"}}, {6, {"NAT"}}}};
    Seat before{}, now{};
    before.fpVotes = before.tcpVotesCandidate = {{11, {{0, 30}}}, {12, {{0, 40}}}};
    now.fpVotes = now.tcpVotesCandidate = {{21, {{0, 20}}}, {22, {{0, 45}}}};
    now.tcpVotesCandidate[23][0] = 0;
    // This fixture deliberately models both Coalition parties in one slot.
    auto lookup = [](std::string const&) { return 1; };
    auto match = [&] { return LiveIndependentFlow::match(previous, before, current, now, lookup, 100000); };
    auto verified = match();
    assert(verified && verified->independent == 100021 && verified->previousIndependent == 100011 && verified->opponent == 1);
    now.fpVotes[23][0] = 15;
    assert(!match()); // Grouped FP cannot distinguish Liberal from National.
    now.fpVotes.erase(23);
    now.tcpVotesCandidate[23][0] = 2;
    assert(!match()); // Three positive candidates.
    now.tcpVotesCandidate[22][0] = 0;
    assert(!match()); // Different Coalition party.
    current.candidates[11] = {"Someone Else", -1};
    now.tcpVotesCandidate = {{11, {{0, 20}}}, {22, {{0, 45}}}};
    assert(!match()); // Reuse of the historical independent's number.
}

void checkReturningIndependentFlows() {
    using namespace LiveIndependentFlow;
    Counts fp{{8, 30}, {1, 20}, {2, 50}};
    auto counted = exactTransfer(fp, {{8, 55}, {1, 45}}, 8, 1);
    assert(counted && counted->votes == 50 && counted->received == 25);
    assert(!exactTransfer(fp, {{8, 56}, {1, 45}}, 8, 1));
    assert(!exactTransfer(fp, {{9, 55}, {1, 45}}, 8, 1));
    assert(!exactTransfer({{1, 50}, {2, 50}}, {{8, 25}, {1, 75}}, 8, 1));
    assert(exactTransfer(fp, {{8, 30}, {1, 70}}, 8, 1)->received == 0);
    // The low-flow booth still produces its historical 25% and the district
    // historical average is 50%. After the 50-ballot allowance the two old
    // rates are 30% and 70%. Fit the odds change from 30% to the observed
    // 25% and apply it to the 70% booth before blending back to the pool.
    PreferenceTransfer low{200, 50}, high{200, 150};
    std::vector<BoothObservation> booths{
        {0, low, low, false}, {1, high, {}, true}, {2, {}, {}, true},
        {3, {}, PreferenceTransfer{100, 25}, false}, {4, {}, {}, false}};
    auto rates = estimate(booths, .25);
    double const adjusted = (7./3 * (1./3) / (3./7)) / (1 + 7./3 * (1./3) / (3./7));
    assert(rates.size() == 1 && std::abs(rates.at(1) - (.25 + .25*(adjusted-.25))) < 1e-10);
    // A small matched PPVC still measures the same local transfer fraction.
    // Giving its 200 transfer ballots quarter weight leaves 50 effective
    // comparisons alongside 100 unmatched ballots and the 100-ballot allowance.
    booths[0].transferWeight = .25;
    assert(std::abs(estimate(booths,.25).at(1) - (.25 + .1*(adjusted-.25))) < 1e-10);
    booths[1].awaitingTcp = false; // A positive but unmatched TCP is also protected.
    assert(estimate(booths, .25).empty());
    booths[1].awaitingTcp = true;
    booths[0].current.reset();
    assert(estimate(booths, .25).empty()); // All current transfers now lack matched history.
}

std::vector<LivePreferenceCorrections::Observation> exampleSeat() {
    // Known primary/composition relationship with small genuine booth scatter.
    // The final large PPVC is deliberately reported far from that relationship.
    std::vector<LivePreferenceCorrections::Observation> rows;
    for (std::size_t i = 0; i < 24; ++i) {
        double const formal = 700 + 120 * i;
        double const fpA = formal * (.27 + .013 * i), fpB = formal * .22;
        double const pool = formal - fpA - fpB, other = pool * (.45 + .009 * i);
        double const prediction = .6 + .3 * std::log((fpA + .25) / (formal - fpA + .25))
            + .4 * std::log((other + .25) / (pool - other + .25)) + .025 * std::sin(double(i));
        rows.push_back({i, formal, fpA, fpB, other, pool * logistic(prediction), i % 4 == 0});
    }
    rows.push_back({24, 18000, 8000, 6000, 2600, 200, true});
    return rows;
}

void checkRetainedPairProtection() {
    using namespace LivePreferenceCorrections;
    using namespace LivePartialCount;
    // Cooper's 26 October 2024 23:01 matched accounts. The PPVC later gained
    // only 25 FP votes while retaining its erroneous TCP. Previously that
    // small revision removed its roughly 1,400-vote outlier correction.
    std::vector<Observation> rows{
        {520,6927,2508,2529,1729,180,true}, // Returning Officer Cooper
        {521,1141,410,357,334,323,false}, {522,1070,447,303,278,268,false},
        {523,1061,429,378,224,206,false}, {524,595,219,191,168,155,false},
        {526,934,328,289,297,280,false}, {527,1184,519,346,276,264,false},
        {528,903,352,272,265,247,false}, {529,339,125,71,122,127,false},
        {530,5184,2017,1908,1057,1007,true}, {531,378,178,112,77,72,false},
        {532,847,259,316,251,232,false}, {533,1268,493,344,385,366,false},
        {534,595,222,174,188,181,false}, {535,1233,521,328,344,325,false}};
    TcpBasis basis{{{0,2508},{1,2529},{2,1729},{4,102},{7,59}},{{0,2688},{1,4239}},{}};
    Counts revisedFp{{0,2516},{1,2542},{2,1733},{4,102},{7,59}};
    auto before = prepare(rows).front();
    assert(before.broadProbability > .999 && before.peers == 14);
    assert(before.expectedRevision > 1400 && before.expectedRevision < 1450);
    auto matched = matchedCounts(basis.fp,basis.tcp,nullptr,false);
    assert(matched && !matched->retainedBasis && !matched->limits(0,1,basis.fp));
    // A current official label must not certify the retained preliminary pair.
    auto retained = matchedCounts(revisedFp,basis.tcp,&basis,true);
    assert(retained && retained->retainedBasis && !retained->recheckedReconciledPair);
    assert(retained->fp == basis.fp && retained->tcp == basis.tcp);
    auto& row = rows.front();
    row.formal = total(retained->fp); row.fpA = retained->fp.at(0); row.fpB = retained->fp.at(1);
    row.otherParty = retained->fp.at(2); row.gainA = retained->tcp.at(0)-row.fpA;
    row.recheckedReconciledPair = retained->recheckedReconciledPair;
    row.revisionLimits = retained->limits(0,1,revisedFp);
    auto after = prepare(rows).front();
    assert(after.expectedRevision == before.expectedRevision);
    assert(after.broadProbability == before.broadProbability);
    assert(after.revisionLower == -180 && after.revisionUpper == 1710);

    // The correction must reach both scenario accounts. The four changed
    // non-finalist votes still have their independent revision uncertainty;
    // a preference correction neither adds voters nor changes that allowance.
    Flows flows{{0,1},{1,0},{2,.85},{4,.4},{7,.5}};
    auto distribution = compress({after},123);
    for (std::uint64_t seed=0; seed<200; ++seed) {
        auto revised = reviseTcp(revisedFp,basis.tcp,basis,flows,0,0,1,double(seed%7)-3);
        assert(revised && revised->uncertainVotes() == 4);
        auto counted = retained->guaranteed;
        std::map<int,double> projected{{0,revised->first},{1,revised->votes-revised->first}};
        auto additionsA = projected.at(0)-counted.at(0), additionsB = projected.at(1)-counted.at(1);
        transfer(counted,projected,0,1,draw(distribution,seed));
        assert(counted.at(0) >= revisedFp.at(0) && counted.at(1) >= revisedFp.at(1));
        assert(std::abs(projected.at(0)+projected.at(1)-6952) < 1e-8);
        assert(std::abs(projected.at(0)-counted.at(0)-additionsA) < 1e-8);
        assert(std::abs(projected.at(1)-counted.at(1)-additionsB) < 1e-8);
    }
    assert(basis.tcp.at(0) == 2688 && revisedFp.at(0) == 2516);

    // Candidate revisions can preserve the total yet invalidate the current
    // pairing. Continue to use the original mix; a corrected new TCP supersedes it.
    auto equalTotal = basis.fp; equalTotal.at(0) += 300; equalTotal.at(1) -= 300;
    auto sameSize = matchedCounts(equalTotal,basis.tcp,&basis,false);
    assert(sameSize && sameSize->fp.at(0) == 2508);
    Counts newTcp{{0,4144},{1,2808}};
    assert(!matchedCounts(revisedFp,newTcp,&basis,false));
    auto official = matchedCounts(revisedFp,newTcp,nullptr,true);
    assert(official && official->recheckedReconciledPair && !official->retainedBasis);
    assert(!matchedCounts(revisedFp,basis.tcp,nullptr,false));
    auto changedRoster = revisedFp; changedRoster.erase(7);
    assert(!matchedCounts(changedRoster,basis.tcp,&basis,false));

    // Large removals cannot leave the old pool free to move votes that have
    // disappeared. Clip moments and actual draws identically to the surviving
    // guaranteed preferences; bounds are symmetric when finalists are reversed.
    auto reducedFp = revisedFp; reducedFp.at(2) -= 500;
    auto reduced = matchedCounts(reducedFp,basis.tcp,&basis,false);
    assert(reduced);
    row.revisionLimits = reduced->limits(0,1,reducedFp);
    auto reverse = reduced->limits(1,0,reducedFp);
    assert(reverse->lower == -row.revisionLimits->upper && reverse->upper == -row.revisionLimits->lower);
    auto limited = prepare(rows).front();
    assert(limited.expectedRevision < after.expectedRevision);
    auto limitedDistribution = compress({limited},234);
    for (std::uint64_t seed=0; seed<200; ++seed) {
        double change = draw(limitedDistribution,seed);
        assert(change >= row.revisionLimits->lower && change <= row.revisionLimits->upper);
    }
    reducedFp.at(2) = reducedFp.at(4) = reducedFp.at(7) = 0;
    auto emptyPool = matchedCounts(reducedFp,basis.tcp,&basis,false);
    assert(emptyPool);
    row.revisionLimits = emptyPool->limits(0,1,reducedFp);
    auto none = prepare(rows).front();
    assert(none.expectedRevision == 0 && none.revisionSecondMoment == 0);
    assert(draw(compress({none},345),1) == 0);

    // A previously verified pair keeps its own recheck protection through a
    // subsequent revision, even when the current metadata lacks that status.
    basis.recheckedReconciledPair = true;
    auto verified = matchedCounts(revisedFp,basis.tcp,&basis,false);
    assert(verified && verified->recheckedReconciledPair);
    row.revisionLimits = verified->limits(0,1,revisedFp);
    row.recheckedReconciledPair = verified->recheckedReconciledPair;
    assert(prepare(rows).front().broadProbability == 0);
}

void checkBenambraEarlyCentres() {
    using namespace LivePreferenceCorrections;
    // Matched Benambra reports at 13:45 AEDT on 2 December 2026. Each row
    // gives formal votes, McKeeman FP, Martin FP, ON FP and transfers to
    // McKeeman. Wodonga revised its TCP while West Wodonga's tally held.
    int const ordinary[][5] = {
        {1089,388,238,316,217},{493,133,127,188,86},{1231,656,183,165,254},{363,106,98,109,72},
        {350,106,108,96,50},{638,198,146,212,129},{762,153,240,278,142},{160,36,51,62,18},
        {278,71,97,94,38},{116,31,42,35,23},{976,306,265,274,179},{278,153,44,33,54},
        {647,159,188,225,105},{61,17,22,18,4},{628,219,157,212,84},{643,150,164,238,117},
        {165,33,51,63,31},{893,254,197,258,209},{274,67,55,113,73},{1295,430,242,376,318},
        {1284,417,252,354,307},{287,169,48,53,36},{906,477,147,176,164}
    };
    std::vector<Observation> rows;
    for (auto const& v : ordinary)
        rows.push_back({rows.size(),double(v[0]),double(v[1]),double(v[2]),double(v[3]),double(v[4]),false});
    rows.push_back({23,11542,3739,3396,2906,1985,true}); // West Wodonga
    auto const before = prepare(rows).back();
    rows.push_back({24,9531,2921,2982,2680,2099,true}); // Wodonga
    auto const after = prepare(rows);
    assert(std::abs(logistic(before.prediction) - logistic(after[23].prediction)) < .01);
    assert(after[23].broadProbability < .01);
    assert(after[24].broadProbability > after[23].broadProbability && after[24].broadProbability < .8);

    // In a seat with a common primary mix, several early centres consistently
    // returning the same higher flow can establish an early-voting difference.
    rows.clear();
    for (std::size_t i = 0; i < 24; ++i)
        rows.push_back({i,1000,300,300,200,200. + 8 * (i % 5),false});
    rows.push_back({24,1000,300,300,200,250,true});
    auto const ordinaryPrediction = logistic(prepare(rows).back().prediction);
    for (std::size_t i = 0; i < 8; ++i) rows.push_back({rows.size(),1000,300,300,200,250,true});
    auto const earlyPrediction = logistic(prepare(rows).back().prediction);
    assert(earlyPrediction > ordinaryPrediction + .03 && earlyPrediction < .625);
}

void checkBenambraPostal() {
    using namespace LivePreferenceCorrections;
    // The 22 matched election-day reports available at 14:15 on 30 November.
    // Columns are formal, McKeeman FP, Martin FP, ON FP and transfers to
    // McKeeman. Each postal report is scored separately against these peers.
    int const counts[][5] = {
        {1086,386,237,316,218},{1231,656,183,165,254},{363,106,98,109,72},{347,105,107,95,49},
        {638,198,146,212,129},{766,154,240,280,143},{162,36,52,63,19},{281,73,100,92,40},
        {116,31,42,35,23},{976,306,265,274,179},{273,149,45,32,53},{647,159,188,225,105},
        {61,17,22,18,4},{628,219,157,212,84},{643,150,164,238,117},{165,33,51,63,31},
        {893,254,197,258,209},{277,66,57,114,72},{1292,429,242,375,316},{1290,417,257,352,308},
        {289,170,49,53,36},{906,477,147,176,164}
    };
    std::vector<Observation> peers;
    for (auto const& v : counts)
        peers.push_back({peers.size(),double(v[0]),double(v[1]),double(v[2]),double(v[3]),double(v[4]),false});
    auto const earlier = prepareCategory(peers,{22,1707,473,689,348,253,false}).value();
    auto const revised = prepareCategory(peers,{22,1696,471,686,344,444,false}).value();
    assert(earlier.broadProbability < .001);
    assert(revised.broadProbability > .90 && revised.broadProbability < .98);
    assert(revised.expectedRevision < -170 && revised.expectedRevision > -185);

    CategoryFlowCheck check{{{0,471},{1,686},{4,539}},{{0,915},{1,781}},revised.broadProbability};
    auto cohort = LivePartialCount::measure(check.fp,check.tcp,{{0,1},{1,0},{4,.45}},0,1);
    double const regularOffset = LivePartialCount::evidenceOffset(0,cohort,0,1);
    cohort->reliability = check.reliability(check.fp,check.tcp);
    assert(LivePartialCount::evidenceOffset(0,cohort,0,1) < regularOffset * .10);
    assert(check.reliability(check.fp,{{0,726},{1,981}}) == 1.);
    assert(check.reliability({{0,472},{1,685},{4,539}},check.tcp) == 1.);
}
}

int main() {
    using namespace LivePreferenceCorrections;
    checkReturningIndependentIdentity();
    checkReturningIndependentFlows();
    checkRetainedPairProtection();
    checkBenambraEarlyCentres();
    checkBenambraPostal();
    assert(prepare({}).empty());
    assert(draw(compress({}, 1), 2) == 0);
    auto rows = exampleSeat();
    auto const originalGain = rows.back().gainA;
    auto mixtures = prepare(rows);
    assert(rows.back().gainA == originalGain);
    auto const& outlier = mixtures.back();
    assert(outlier.peers == 24 && outlier.discrepancy > 5);
    assert(outlier.broadProbability > .95 && outlier.fraction > .95);
    assert(outlier.expectedRevision > 1500);
    // A category's first matched report can be anomalous. Its reported count
    // is the same whatever earlier updates the operator chose to simulate.
    std::vector<Observation> peers(rows.begin(),rows.end()-1);
    auto const category = prepareCategory(peers,rows.back());
    assert(category && category->peers == peers.size() && category->broadProbability > .9);
    assert(category->backgroundProbability == 0 && category->routineProbability == 0);
    assert(category->revisionLower == -category->gain && category->revisionUpper == category->pool-category->gain);
    assert(!prepareCategory({},rows.back()));
    auto confirmedCategory = rows.back();
    confirmedCategory.recheckedReconciledPair = true;
    assert(!prepareCategory(peers,confirmedCategory));
    assert(prepareCategory(peers,peers.front())->broadProbability < .01);
    assert(prepareCategory({{0,3,1,1,1,1,false}},rows.back())->broadProbability < .5);
    // An explicit reconciled recheck keeps its measured flow even when the
    // regression strongly disagrees. It still trains every other booth's fit.
    auto recheckedRows = rows;
    recheckedRows.back().recheckedReconciledPair = true;
    auto rechecked = prepare(recheckedRows);
    assert(rechecked.back().directedCorrectionSuppressed);
    assert(rechecked.back().broadProbability == 0);
    assert(rechecked.back().routineProbability > 0 && rechecked.back().backgroundProbability > 0);
    assert(rechecked.back().routineScale == outlier.routineScale);
    assert(rechecked.back().backgroundScale == outlier.backgroundScale);
    assert(std::abs(rechecked.back().expectedRevision) < outlier.expectedRevision / 10);
    for (std::size_t i=0; i+1<rows.size(); ++i) {
        assert(rechecked[i].prediction == mixtures[i].prediction);
        assert(rechecked[i].broadProbability == mixtures[i].broadProbability);
    }
    recheckedRows.back().recheckedReconciledPair = false;
    assert(prepare(recheckedRows).back().expectedRevision == outlier.expectedRevision);
    for (auto const& mixture : mixtures) {
        assert(mixture.broadProbability >= 0 && mixture.routineProbability >= 0 && mixture.backgroundProbability > 0);
        assert(mixture.broadProbability + mixture.backgroundProbability + mixture.routineProbability <= 1 + 1e-12);
        assert(mixture.backgroundScale > mixture.routineScale);
        assert(std::isfinite(mixture.expectedRevision));
    }
    // No count thresholds are required for sparse peers or booth size. With no
    // peer there is no claimed regression signal, but both rechecks remain.
    auto single = prepare({{0, 42, 20, 12, 5, 0, false}});
    assert(single[0].broadProbability == 0 && single[0].routineProbability > 0 && single[0].backgroundProbability > 0);
    auto sparse = prepare({rows[0], rows[1]});
    assert(sparse[0].peers == 1 && std::isfinite(sparse[0].discrepancy));
    auto changed = rows;
    changed.back().formal += .0001;
    assert(std::abs(prepare(changed).back().broadProbability - outlier.broadProbability) < 1e-6);

    // A compelling small-booth discrepancy must overcome weaker size evidence.
    // Multiplying by a booth-size taper used to impose a probability ceiling,
    // even for an arbitrarily implausible preference allocation.
    auto smallOutlierRows = rows;
    smallOutlierRows.back() = {24, 841, 300, 220, 200, 20, true};
    auto const smallOutlier = prepare(smallOutlierRows).back();
    assert(smallOutlier.discrepancy > 5 && smallOutlier.broadProbability > .95);

    auto distribution = compress(mixtures, 1234);
    assert(distribution.explicitBooths.size() == ExplicitBooths);
    assert(distribution.aggregateRevisions.size() == AggregateSamples);
    assert(draw(distribution, 5678) == draw(distribution, 5678));
    auto zeroDistribution = compress(single, 1234);
    bool sawUnchanged = false, sawPositive = false;
    for (std::uint64_t seed = 1; seed < 2000; ++seed) {
        double const revision = draw(zeroDistribution, seed);
        assert(revision >= 0 && revision <= single[0].pool);
        sawUnchanged = sawUnchanged || revision == 0;
        sawPositive = sawPositive || revision > 0;
    }
    assert(sawUnchanged && sawPositive);

    // Even without a regression discrepancy, a large booth needs nontrivial
    // tails for a recheck. Balanced reported preferences make the distribution
    // symmetric, so broad tails must appear on both sides without a mean shift.
    auto const balanced = prepare({{0, 15000, 6000, 4000, 2000, 2500, true}});
    assert(balanced[0].broadProbability == 0 && balanced[0].backgroundProbability > .2);
    assert(std::abs(balanced[0].expectedRevision) < 1e-8);
    auto const balancedDistribution = compress(balanced, 9123);
    std::size_t positiveTail = 0, negativeTail = 0, unchanged = 0;
    double sum = 0, secondMoment = 0;
    constexpr std::uint64_t draws = 20000;
    for (std::uint64_t seed = 1; seed <= draws; ++seed) {
        double const revision = draw(balancedDistribution, seed);
        assert(revision >= -2500 && revision <= 2500);
        positiveTail += revision > 100;
        negativeTail += revision < -100;
        unchanged += revision == 0;
        sum += revision;
        secondMoment += revision * revision;
    }
    assert(positiveTail > draws / 200 && negativeTail > draws / 200);
    assert(unchanged > draws / 4 && unchanged < draws / 2);
    assert(std::abs(sum / draws) < 2);
    // Contributor ranking must account for the new component as well as the
    // sampler: compare its prepared second moment with actual scenario draws.
    assert(std::abs(secondMoment / draws / balanced[0].revisionSecondMoment - 1) < .25);

    // This is the critical full-simulator handoff: an opposing recheck persists
    // when there are no additions, despite the prior proposing another share.
    std::map<int, double> const reported{{0, 8000}, {1, 6000}};
    auto counted = reported;
    std::map<int, double> projected{{0, 8000}, {1, 6000}};
    transfer(counted, projected, 0, 1, -1000);
    assert(counted.at(0) == 7000 && counted.at(1) == 7000);
    assert(reported.at(0) == 8000 && reported.at(1) == 6000);
    LiveData::VoteCountAccount source{&counted, &projected};
    auto account = LiveTurnoutMath::partitionAccount(source, [](int p) { return p; });
    auto shares = LiveTurnoutMath::reconcileForecast(account, {{0, 70}, {1, 30}});
    assert(shares.at(0) == 50 && shares.at(1) == 50);

    // With outstanding ballots, the recheck leaves that allowance unchanged,
    // and subsequent remainder variation cannot erase the adjusted counts.
    projected = {{0, 7250}, {1, 7150}};
    transfer(counted, projected, 0, 1, 100.375);
    assert(std::abs(LiveTurnoutMath::remaining(projected.at(0), counted.at(0)) - 250) < .001);
    assert(std::abs(LiveTurnoutMath::remaining(projected.at(1), counted.at(1)) - 150) < .001);
    account = LiveTurnoutMath::partitionAccount(source, [](int p) { return p; });
    shares = LiveTurnoutMath::reconcileForecast(account, {{0, 20}, {1, 80}});
    assert(shares.at(0) * 144 >= counted.at(0) - .001);
    assert(shares.at(1) * 144 >= counted.at(1) - .001);

    // Real rechecking draws have arbitrary fractional parts. Both accounts now
    // retain doubles, including through progress refresh and the final handoff.
    // These cases previously lost precision at the projected-count boundary.
    for (double revision : {.3, -.3, 27.812341, -127.812341}) {
        std::map<int, double> fractionalCounts{{0, 8000}, {1, 1000}};
        std::map<int, double> fractionalProjection{{0, 8000}, {1, 1000}};
        transfer(fractionalCounts, fractionalProjection, 0, 1, revision);
        double const total = double(fractionalProjection.at(0)) + double(fractionalProjection.at(1));
        double const progress = LiveTurnoutMath::completion(9000, total);
        assert(progress <= 1 && std::abs(progress - 1) < 1e-7);
        LiveData::VoteCountAccount fractionalSource{&fractionalCounts, &fractionalProjection};
        auto fractionalAccount = LiveTurnoutMath::partitionAccount(fractionalSource, [](int p) { return p; });
        auto fractionalShares = LiveTurnoutMath::reconcileForecast(fractionalAccount, {{0, 50}, {1, 50}});
        assert(std::abs(fractionalShares.at(0) - 100 * fractionalCounts.at(0) / 9000) < 1e-5);
    }
    bool rejectedShortfall = false;
    try { LiveTurnoutMath::remaining(8999, 9000); }
    catch (std::runtime_error const&) { rejectedShortfall = true; }
    assert(rejectedShortfall);
    std::cout << "Preference correction tests passed\n";
}
