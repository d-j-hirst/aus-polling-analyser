#include "LivePartyConversion.h"
#include "LivePartialCount.h"

#include <cassert>
#include <iostream>

using namespace LivePartyConversion;

void close(double a, double b) { assert(std::abs(a-b) < 1e-9); }

History fictionalHistory(std::string previous = "2019fed", std::string current = "2022fed") {
    std::istringstream input(
        "term,seat,party,candidate_key,fp,formal,alp,classic\n"
        "2019fed,Coast,GRN,alex green,1000,10000,850,1\n"
        "2019fed,Hill,GRN,pat green,3000,10000,2760,0\n"
        "2019fed,Hill,IND,lee river,2000,10000,1400,0\n"
        "2022fed,Hill,GRN,pat green,4000,10000,3960,0\n");
    return readHistory(input, previous, current);
}

void testHistoricalCategoryConsistency() {
    auto history = fictionalHistory();
    auto green = historicalFlow(history,"Hill","GRN");
    auto independent = historicalFlow(history,"Hill","IND",candidateKey("RIVER, Lee"));
    assert(green && independent);
    double greenRate = *green, independentRate = *independent;
    auto row = history.find("Hill","GRN");
    close(*green,greensFlow(logistic(history.greensLevel),row->strength(),history.greensResidual(*row),history));
    close(*independent,1400.5/2001);
    assert(!historicalFlow(history,"Renamed Hill","GRN"));
    assert(!historicalFlow(history,"Hill","IND",candidateKey("River, Sam")));
    assert(!historicalFlow(History{},"Hill","GRN"));
    assert(!historicalFlow(history,"Hill","VS"));

    // Unmatched early places must not lose the historical information used by
    // matched booths. Different category FP mixtures share the same rates;
    // their estimated Labor votes sum to the combined population's estimate.
    LivePartialCount::Counts ordinary{{0,300},{1,200},{2,300},{100001,200}};
    LivePartialCount::Counts early{{0,100},{1,300},{2,100},{100001,500}};
    LivePartialCount::Counts combined{{0,400},{1,500},{2,400},{100001,700}};
    LivePartialCount::Flows rates{{2,greenRate},{100001,independentRate}};
    LivePartialCount::Flows configured{{-1,50},{2,80}};
    auto a = historicalCategoryTpp(ordinary,{},rates,configured,{},10);
    auto b = historicalCategoryTpp(early,{},rates,configured,{},10);
    auto both = historicalCategoryTpp(combined,{},rates,configured,{},10);
    close(a.first,300+300*greenRate+200*independentRate);
    close(b.first,100+100*greenRate+500*independentRate);
    close(a.first+b.first,both.first);
    close(a.second+b.second,2000);

    // A non-classic pair supplies no measured TPP. A real classic pair is exact
    // even when its implied preferences differ from the district assumptions.
    auto nonclassic = historicalCategoryTpp(early,{{1,600},{100001,400}},rates,configured,{},10);
    close(nonclassic.first,b.first);
    auto measured = historicalCategoryTpp(early,{{0,420},{10,580}},rates,configured,{},10);
    close(measured.first,420);close(measured.second,1000);
    auto generic = historicalCategoryTpp(early,{}, {},configured,{},10);
    close(generic.first,430); // 100 Labor + 80 Greens + 250 independent.
    auto overridden = historicalCategoryTpp(early,{}, {},configured,{{2,70}},10);
    close(overridden.first,420);
    auto historical = historicalCategoryTpp(early,{},rates,configured,{{2,70}},10);
    close(historical.first,b.first);
    auto empty = historicalCategoryTpp({}, {}, {},configured,{},10);
    close(empty.first,0);close(empty.second,0);
}

void testHistorySelection() {
    auto history = fictionalHistory();
    assert(history.records.size() == 3 && history.hasGreens);
    assert(fictionalHistory("2022fed", "2022fed").records.empty());
    assert(fictionalHistory("2025fed", "2022fed").records.empty());
    assert(fictionalHistory("2019fed", "2022vic").records.empty());
    assert(fictionalHistory("2016fed").records.empty());
    assert(history.find("Hill", "GRN")->fp == 3000);
    assert(!history.find("New Hill", "GRN"));
    assert(history.find("Hill", "IND", candidateKey("RIVER, Lee")));
    assert(!history.find("Hill", "IND", candidateKey("Sam River")));
    auto duplicate = *history.find("Hill", "IND", "lee river");
    history.records.push_back(duplicate);
    assert(!history.find("Hill", "IND", "lee river"));
}

void testStrengthAndHistoricalOffsets() {
    auto history = fictionalHistory();
    close(phasedStrength(.2,0,0),logit(.2));
    assert(std::abs(phasedStrength(.2,40,80)-logit(.2)) < .03);
    assert(phasedStrength(.2,15000,50000) > phasedStrength(.2,150,500));
    double low = greensFlow(.85,logit(.1),0,history);
    double high = greensFlow(.85,logit(.3),0,history);
    close(low,.85);
    assert(high > .91 && high < .92);
    close(greensFlow(.85,logit(.3),0,History{}),.85);
    close(greensFlow(0,logit(.3),0,history),0);
    close(greensFlow(1,logit(.3),0,history),1);
    auto row = history.find("Hill","GRN");
    double rate = greensFlow(.85,row->strength(),history.greensResidual(*row),history);
    assert(rate > high && rate < logistic(row->flow()));

    // A matched booth's historical residual must be recomputed after changing
    // the party prior: applying that residual reconstructs the same old TCP.
    LivePartialCount::Counts fp{{0,3000},{1,4000},{2,3000}}, tcp{{0,5760},{1,4240}};
    LivePartialCount::Flows flows{{0,1},{1,0},{2,rate}};
    auto evidence = LivePartialCount::measure(fp,tcp,flows,0,1);
    assert(evidence);
    close(LivePartialCount::expectedFirst(fp,flows,evidence->offset),3000+3000*2760.5/3001);

    auto independent = history.find("Hill","IND","lee river");
    close(returningIndependentFlow(*independent,.5,.5),logistic(independent->flow()));
    assert(returningIndependentFlow(*independent,.55,.5) > logistic(independent->flow()));
}

History weightedHistory(std::string const& weight, std::string const& party = "GRN") {
    std::istringstream input(
        "term,seat,party,candidate_key,fp,formal,alp,classic,forward_residual_weight\n"
        "2019fed,Coast,GRN,alex green,1000,10000,850,1,1\n"
        "2019fed,Hill," + party + ",pat green,3000,10000,2400,0," + weight + "\n");
    return readHistory(input,"2019fed","2022fed");
}

void testExceptionalHistoricalResidual() {
    // A fictional campaign depressed preferences to Labor. Stop carrying that
    // district offset forward, while retaining its real old account and the
    // historical reconstruction used for matched swings/reference alignment.
    auto retained=weightedHistory("1"), excluded=weightedHistory("0"), half=weightedHistory("0.5");
    auto old=retained.find("Hill","GRN"), row=excluded.find("Hill","GRN");
    assert(old && row);
    close(row->fp,old->fp); close(row->alp,old->alp); close(row->formal,old->formal);
    close(row->flow(),old->flow()); close(row->strength(),old->strength());
    close(excluded.greensResidual(*row),retained.greensResidual(*old));
    assert(excluded.greensResidual(*row)<0);
    close(excluded.forwardGreensResidual(*row),0);
    close(half.forwardGreensResidual(*half.find("Hill","GRN")),.5*retained.greensResidual(*old));
    auto historical=[](History const& h, Record const& r) {
        return greensFlow(logistic(h.greensLevel),r.strength(),h.greensResidual(r),h);
    };
    close(historical(retained,*old),historical(excluded,*row));
    auto future=[](History const& h, Record const& r) {
        return greensFlow(.85,logit(.4),h.forwardGreensResidual(r),h);
    };
    assert(future(excluded,*row)>future(retained,*old));
    close(future(excluded,*row),greensFlow(.85,logit(.4),0,excluded));
    // Excluding part of a redistributed source does not renormalise its votes
    // onto other districts. It contributes zero residual, not absent history.
    double mixed=(40*excluded.forwardGreensResidual(*row)+60*retained.forwardGreensResidual(*old))/100;
    close(mixed,.6*retained.forwardGreensResidual(*old));
    close(excluded.greensLevel,retained.greensLevel);
    close(excluded.greensStrength,retained.greensStrength);
    auto legacy=fictionalHistory();
    close(legacy.forwardGreensResidual(*legacy.find("Hill","GRN")),
        legacy.greensResidual(*legacy.find("Hill","GRN")));

    for (auto const* invalid : {"-0.1","1.1","nan","inf","0junk",""}) {
        bool rejected=false;
        try { weightedHistory(invalid); } catch (std::exception const&) { rejected=true; }
        assert(rejected);
    }
    bool rejected=false;
    try { weightedHistory("0","IND"); } catch (std::runtime_error const&) { rejected=true; }
    assert(rejected); // Named independent history has no Greens district residual.
}

void testPublishedAccounts() {
    // Validate the shipped data's denominators and identities, without using
    // any target-election TPP to calibrate a fictional replay's current flows.
    for (auto const& term : {"2019fed","2022fed","2025fed"}) {
        std::ifstream input("analysis/Data/historical-party-tpp-flows.csv");
        assert(input);
        auto history = readHistory(input,term,"2028fed");
        assert(history.hasGreens);
        std::size_t greens = 0;
        for (auto const& row : history.records) {
            assert(history.find(row.seat,row.party,row.candidate));
            if (row.party == "GRN") ++greens;
            bool exceptional=std::string(term)=="2019fed" && row.seat=="Melbourne" && row.party=="GRN";
            close(row.forwardResidualWeight,exceptional ? 0 : 1);
            if (exceptional) {
                assert(row.fp==45876 && row.alp==39004 && row.formal==93064);
                close(history.forwardGreensResidual(row),0);
                assert(history.greensResidual(row)<0);
            }
        }
        assert(greens == (std::string(term) == "2025fed" ? 149 : 151));
    }
}

void testMatchedCalibration() {
    // Different source strengths have different normal flows. Learning the
    // residual must not flatten 83% and 88% to a shared absolute flow.
    auto account = [](double expected, int actual, int greens = 1000, int others = 0) {
        MatchedAccount result;
        LivePartialCount::Counts fp{{0,3000},{1,6000},{2,greens},{3,others}};
        LivePartialCount::Counts tcp{{0,3000+actual},{1,6000+greens+others-actual}};
        result.add(fp,tcp,{{0,1},{1,0},{2,expected},{3,.5}},0,1,2,100000,1);
        return result;
    };
    auto low = account(.83,830), high = account(.88,880);
    auto neutral = calibrate({low,high},2,5);
    close(neutral.factors.mean[0],0);
    close(neutral.factors.mean[1],0);
    auto empty = calibrate({},2,5);
    close(empty.factors.covariance[0][0],1);
    close(empty.factors.covariance[1][1],1);
    auto positive = calibrate(std::vector<MatchedAccount>(50,account(.83,800)),2,5);
    auto negative = calibrate(std::vector<MatchedAccount>(50,account(.17,200)),2,5);
    assert(positive.factors.mean[0] > 0);
    close(positive.factors.mean[0],-negative.factors.mean[0]);
    assert(positive.factors.covariance[0][0] >= TransferVarianceFloor);
    close(positive.factors.mean[1],0); // No independent exposure, no attribution.
    close(positive.factors.covariance[1][1],1);
    // Twenty thousand ballots at half quality give this district a sample
    // of ten thousand. Check the extra observation variance and both party
    // spreads against an independently constructed one-district fit.
    MatchedAccount matched;
    matched.add({{0,20000},{1,20000},{2,2000},{100000,20000}},{{0,35000},{1,27000}},
        {{0,1.},{1,0.},{2,.8},{100000,.5}},0,1,2,100000,.5);
    auto half = calibrate({matched},2,5);
    assert(matched.rawIndependentBallots == 20000);
    close(half.independentBallots,10000);
    assert(half.untaperedIndependentMean < 0.);
    LiveTppIntegration::Moments prior{{0,0,0},{{.5,0,0},{0,.5,0},{0,0,1}}};
    auto observation = matched.observation({2,5,CalibrationOtherFlowSd});
    auto fit = LiveTppIntegration::prepare(prior,{observation}).posterior;
    observation.variance += .5 * observation.h[1] * observation.h[1];
    auto safeguarded = LiveTppIntegration::prepare(prior,{observation}).posterior;
    close(half.untaperedIndependentMean,fit.mean[1]);
    close(half.factors.mean[0],fit.mean[0]);
    close(half.factors.mean[1],safeguarded.mean[1]);
    close(half.factors.covariance[0][0],fit.covariance[0][0]+TransferVarianceFloor);
    close(half.factors.covariance[1][1],safeguarded.covariance[1][1]+TransferVarianceFloor);
    close(half.factors.covariance[0][1],safeguarded.covariance[0][1]
        *std::sqrt(fit.covariance[0][0]/safeguarded.covariance[0][0]));
    close(half.factors.covariance[1][0],half.factors.covariance[0][1]);
    // One district with hundreds of booths still supplies one district-level
    // observation. Replicating an identical account's vote size cannot erase
    // the 5-point district variation allowance or population-transfer floor.
    auto large = low;
    large.pool*=100;large.expected*=100;large.observed*=100;
    for (auto& g : large.groups) g*=100;
    auto largeFit=calibrate({large},2,5);
    assert(largeFit.factors.covariance[0][0]>.9);
    auto mixed=calibrate(std::vector<MatchedAccount>(50,account(.83,483,100,900)),2,5);
    // The mixed residual is predominantly unidentified other preferences,
    // not a direct observation that Greens flow fell by 10 percentage points.
    assert(std::abs(mixed.factors.mean[0])<.2);
    auto partial=low;
    partial.add({{0,3000},{1,6000},{2,1000}},{{0,380},{1,620}},
        {{0,1},{1,0},{2,.83}},0,1,2,100000,1);
    close(partial.pool,low.pool); // Partial/unmatched current cohorts excluded.
}

void testDistrictIndependentBallotEvidence() {
    // A small campaign with unusually strong Labor transfers is followed
    // by a larger one whose transfers meet their own historical expectation.
    // Its ballots must strengthen the evidence for a smaller national shift.
    auto independentCount = [](int ballots, int transfersToLabor) {
        MatchedAccount account;
        account.add({{0,1000},{1,1000},{100000,ballots}},
            {{0,1000+transfersToLabor},{1,1000+ballots-transfersToLabor}},
            {{0,1},{1,0},{100000,.5}},0,1,2,100000,1);
        return account;
    };
    auto small = independentCount(200,150);
    auto large = independentCount(1800,900);
    auto first = calibrate({small},2,5);
    auto combined = calibrate({small,large},2,5);
    assert(first.factors.mean[1] < combined.factors.mean[1] && combined.factors.mean[1] < 0.);
    assert(combined.factors.covariance[1][1] < first.factors.covariance[1][1]);
    close(calibrate({large,small},2,5).factors.mean[1],combined.factors.mean[1]);
    // At the very same total sample, putting the stronger Labor transfers
    // in the larger campaign should move the national estimate further.
    auto reversed = calibrate({independentCount(200,100),independentCount(1800,1350)},2,5);
    close(combined.independentBallots,reversed.independentBallots);
    assert(reversed.factors.mean[1] < combined.factors.mean[1]);
}

int main() {
    testHistoricalCategoryConsistency();
    testMatchedCalibration();
    testDistrictIndependentBallotEvidence();
    testHistorySelection();
    testStrengthAndHistoricalOffsets();
    testExceptionalHistoricalResidual();
    testPublishedAccounts();
    std::cout << "Live party conversion tests passed.\n";
}
