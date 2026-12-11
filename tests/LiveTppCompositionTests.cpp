// Portable tests of live TPP accounting, uncertainty and information sharing.
#include "../LiveTppComposition.h"
#include "../LiveCoalitionTcp.h"

#include <cassert>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <map>

using namespace LiveTppComposition;

void checkClose(double actual, double expected, double tolerance = 1e-8) {
    if (std::abs(actual-expected) > tolerance) {
        std::cerr << actual << " != " << expected << '\n';
        std::abort();
    }
}

void testCountScaleAccounting() {
    // A category's growth changes its weight, never supplies a signed vote
    // correction. Recentring preserves every requested total even far from 50%.
    for (double total : {5., 49., 75., 98.}) {
        auto account = centre({65, 30, 45}, {100, 600, 300}, total);
        checkClose(dot(account.shares, account.fractions), total);
        double sum = 0;
        for (double w : account.contrastWeights) sum += w;
        checkClose(sum, 1);
        for (std::size_t d = 0; d < 3; ++d) {
            double residual = 0;
            for (std::size_t c = 0; c < 3; ++c)
                residual += account.fractions[c]*derivative(account.shares[c])*
                    ((c == d ? 1. : 0.)-account.contrastWeights[d]);
            checkClose(residual, 0);
        }
    }
    auto mixed = centre({80,20}, {100,900}, 26);
    checkClose(mixed.shares[0],80); checkClose(mixed.shares[1],20);
    // The direct TPP model starts early and postal below the ordinary swing.
    // In a district with 30% early and 20% postal voting this puts the whole
    // seat half a transformed point lower. The implied ordinary movement is
    // still zero. The same cancellation must work with different booth leans.
    for (auto const& composition : {centre({50,50,50},{50,30,20},50),
                                    centre({70,40,15},{50,30,20},50)}) {
        Vector const contrasts{0.,-1.,-1.};
        double const shift = districtCategoryShift(composition,contrasts);
        for (size_t c=0; c<contrasts.size(); ++c)
            checkClose(composition.seatLoading*shift+contrasts[c]-dot(composition.contrastWeights,contrasts),contrasts[c]);
    }
    checkClose(districtCategoryShift(centre({50,50,50},{50,30,20},50),{0.,-1.,-1.}),-.5);
    // Linearising a count-scale mixture agrees with finite differences.
    auto account = centre({75,30}, {30,70}, 50);
    auto shifted = centre({75,30}, {30,70}, share(.00001));
    for (int c = 0; c < 2; ++c)
        checkClose((transform(shifted.shares[c])-transform(account.shares[c]))/.00001,
            account.seatLoading, 1e-6);
    CategoryEvidence complete;
    complete.expected = complete.weight = 1000;
    complete.baselineFirst = complete.weightedBaselineShare = 65000;
    complete.weightedObservedShare = 60000;
    checkClose(observedShare(complete),60);
    // A very unrepresentative early batch still produces a bounded estimate.
    complete.weight = 10; complete.weightedBaselineShare = 100;
    complete.weightedObservedShare = 990;
    assert(observedShare(complete) > 99 && observedShare(complete) < 100);
    auto geography = referenceMixtures({{.1,.4},{.3,.2},{0,0}}, {100,200,0}, {1,2,1});
    for (int c=0;c<2;++c) checkClose(100*geography[0][c]+400*geography[1][c],0);
    assert(geography[2] == Vector({0,0})); // Inactive district has no fabricated mix.
}

void testGroupedChannels() {
    auto fed = categoryCovariance({1,104,102,105}, "fed", false);
    auto vic = categoryCovariance({106,102,105}, "vic", false);
    auto nsw = categoryCovariance({106,102,105}, "nsw", false);
    auto local = categoryCovariance({1,104,102,105}, "fed", true);
    // SD tuning scales the WHOLE covariance matrix, including cross-category
    // terms. This preserves correlations for local and shared departures.
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) {
        checkClose(fed[i][j], 1.21*SharedCovariance[i][j]);
        checkClose(local[i][j], 1.21*LocalCovariance[i][j]);
    }
    auto unchangedSeatPrior = jointPrior({{0},{{9}}},fed,{{0,0,0,0}});
    checkClose(unchangedSeatPrior.moments.covariance[0][0],9);
    double meanVariance = (fed[0][0]+2*fed[0][1]+fed[1][1])/4;
    checkClose(vic[0][0], meanVariance+(fed[0][0]-2*fed[0][1]+fed[1][1])/12);
    assert(vic[0][0] > meanVariance); // Unknown hidden split did not become 50:50 certainty.
    checkClose(vic[1][1], fed[2][2]); // VIC Absent is day-only.
    checkClose(nsw[0][0], fed[0][0]); // NSW early is distinct from its combined absent.
    checkClose(nsw[1][1], (fed[1][1]+2*fed[1][2]+fed[2][2])/4+
        (fed[1][1]-2*fed[1][2]+fed[2][2])/12);
    auto wa = categoryCovariance({104,102}, "wa", false,2025);
    checkClose(wa[0][0],fed[0][0]); checkClose(wa[1][1],nsw[1][1]);
    auto oldWa = categoryCovariance({104,102}, "wa", false,2021);
    checkClose(oldWa[0][0],vic[0][0]); checkClose(oldWa[1][1],fed[2][2]);
    Matrix root;
    assert(factor(vic, root) && factor(nsw, root));
    auto unknown = categoryCovariance({2,103}, "fed", false);
    checkClose(unknown[0][0],25); checkClose(unknown[0][1],0);
    // Two report labels can observe the same underlying early channel. Their
    // singular shared covariance is valid; it must not acquire independent noise.
    auto aliases = categoryCovariance({1,104,102}, "wa", false,2025);
    auto aliasedPrior = jointPrior({{0},{{9}}},aliases,{{0,0,0}});
    auto draw = extend(prepareExtension(aliasedPrior.moments,1),{0},[](auto){return 1.;});
    checkClose(draw[1],draw[2]);
}

void testInferredReferenceAlignment() {
    // With no change in the underlying FP-derived result, an offset between
    // synthetic history and the seat prior must not create an apparent swing.
    // Check complete and partial reporting with heterogeneous booth sizes.
    Vector old{35,45}, sizes{300,700};
    for (double priorShare : {30.,55.,75.}) {
        auto aligned = centre(old,sizes,priorShare);
        double shift = transform(aligned.shares[0])-transform(old[0]);
        CategoryEvidence complete;
        for (int b=0;b<2;++b) {
            double baseline = share(transform(old[b])+shift);
            auto received = alignInferredReference(
                *receivedComparison(sizes[b],0,0,transform(old[b]),{},false),shift);
            complete.baselineFirst += sizes[b]*baseline;
            complete.add(sizes[b],sizes[b],.5,received.transformedShare-transform(baseline),1,5);
            complete.weightedObservedShare += sizes[b]*.5*share(received.transformedShare);
            complete.weightedBaselineShare += sizes[b]*.5*baseline;
            checkClose(received.inferredFirst,sizes[b]*baseline/100);
        }
        checkClose(observedShare(complete),priorShare);
        auto update = prepare({{transform(priorShare)},{{9}}},
            {{{1},transform(observedShare(complete)),complete.variance(complete)}});
        checkClose(share(update.posterior.mean[0]),priorShare);
    }

    // One reporting booth still gets its normal historical comparison; the
    // other booth contributes only its expected size, never invented evidence.
    auto aligned = centre(old,sizes,55);
    double shift = transform(aligned.shares[0])-transform(old[0]);
    for (int reporting=0;reporting<2;++reporting) {
        CategoryEvidence partial;
        for (int b=0;b<2;++b) {
            double baseline = aligned.shares[b];
            partial.baselineFirst += sizes[b]*baseline;
            if (b != reporting) { partial.add(sizes[b],0,0,0,0,0); continue; }
            auto received = alignInferredReference(
                *receivedComparison(sizes[b],0,0,transform(old[b]),{},false),shift);
            partial.add(sizes[b],sizes[b],.5,received.transformedShare-transform(baseline),1,5);
            partial.weightedObservedShare += sizes[b]*.5*share(received.transformedShare);
            partial.weightedBaselineShare += sizes[b]*.5*baseline;
        }
        checkClose(observedShare(partial),55);
        checkClose(partial.weightedDeviation,0);
    }

    // Baringa's archived 22:36 FP estimate was 56.951%; 22:41 TCP was 3197/5620
    // on identical FPs. Correct historical early-venue classification changes
    // the reference offset from -6.22355 to +.528100 without fitting that TCP.
    // The repaired comparison stays close; measured TCP and raw FP estimates
    // retain their values independently of either reference offset.
    auto inferred = *receivedComparison(5620,0,0,6.99647,{},false);
    auto counted = *receivedComparison(5620,5620,3197,{}, {},false);
    checkClose(share(inferred.transformedShare),56.95116,1e-5);
    assert(std::abs(share(inferred.transformedShare)-share(counted.transformedShare)) < .07);
    auto faulty = alignInferredReference(inferred,-6.22355);
    auto repaired = alignInferredReference(inferred,.528100);
    assert(share(counted.transformedShare)-share(faulty.transformedShare)>6);
    assert(std::abs(share(repaired.transformedShare)-share(counted.transformedShare))<1);
    for (double offset : {-20.,0.,20.}) {
        auto measured = alignInferredReference(counted,offset);
        assert(measured.transformedShare==counted.transformedShare);
        assert(measured.samplingVariance==counted.samplingVariance);
        assert(measured.inferredFirst==0 && measured.inferredFraction==0);
        assert(measured.votes==5620);
    }
    checkClose(inferred.transformedShare,6.99647);
}

void testAbsolutePendingPreferenceAllocation() {
    // 200 of 1000 FP ballots have a measured TCP (120 Labor); the other 800
    // have an estimated 40% allocation. The raw received account has 440 Labor
    // votes. Reference alignment changes only a detached comparison's inferred
    // allocation, preserving the 120 measured Labor and 80 measured Coalition.
    auto original = *receivedComparison(1000,200,120,{},320,false);
    checkClose(original.inferredFirst,320);
    double first = (original.votes+.5)*share(original.transformedShare)/100-.25;
    checkClose(first,440);
    checkClose(original.inferredFraction,.8);
    for (double shift : {-20.,0.,20.}) {
        auto aligned = alignInferredReference(original,shift);
        double receivedFirst = (aligned.votes+.5)*share(aligned.transformedShare)/100-.25;
        checkClose(receivedFirst-aligned.inferredFirst,120);
        checkClose((aligned.votes-receivedFirst)-(800-aligned.inferredFirst),80);
        double expectedPending = 800/(1+std::exp(-(std::log(.4/.6)+shift/25)));
        checkClose(aligned.inferredFirst,expectedPending);
        checkClose(aligned.samplingVariance,samplingVariance(1000,receivedFirst));
        assert(aligned.votes==original.votes && aligned.inferredFraction==original.inferredFraction);
    }
    auto unchanged = alignInferredReference(original,0);
    assert(unchanged.transformedShare==original.transformedShare);
    assert(unchanged.inferredFirst==original.inferredFirst);
    assert(unchanged.samplingVariance==original.samplingVariance);
    checkClose(original.inferredFirst,320);
    // OPV exhaustion is not missing preferences. Actual counts, genuine zero
    // pending allocations and missing observations keep their existing meaning.
    auto exhausted = *receivedComparison(1000,800,400,{}, {},true);
    checkClose(exhausted.inferredFraction,0);
    checkClose(exhausted.inferredFirst,0);
    assert(!receivedComparison(0,0,0,{}, {},false));
    for (double firstPending : {0.,800.}) {
        auto endpoint = *receivedComparison(1000,200,120,{},firstPending,false);
        assert(std::isfinite(endpoint.transformedShare) && endpoint.samplingVariance>0);
        double endpointFirst = (endpoint.votes+.5)*share(endpoint.transformedShare)/100-.25;
        checkClose(endpointFirst-endpoint.inferredFirst,120);
        for (double shift : {-20.,20.}) {
            auto aligned = alignInferredReference(endpoint,shift);
            double receivedFirst = (aligned.votes+.5)*share(aligned.transformedShare)/100-.25;
            checkClose(receivedFirst-aligned.inferredFirst,120);
            assert(std::isfinite(aligned.transformedShare) && aligned.samplingVariance>0);
        }
    }
    assert(alignInferredReference(exhausted,20).transformedShare==exhausted.transformedShare);
}

void testBudgetAndCorrelatedDraws() {
    Moments baseline{{2,-1},{{4,2},{2,4}}};
    auto prior = jointPrior(baseline, {{4,1},{1,9}}, {{.2,-.1},{-.2,.1}});
    checkClose(prior.budgetScale,1);
    auto extension = prepareExtension(prior.moments,2);
    Accumulator measured;
    // Exact orthogonal ensemble verifies all variances/covariances without
    // Monte Carlo tolerances. Actual baseline draws are retained unchanged.
    for (int axis = 0; axis < 4; ++axis) for (double sign : {-1.,1.}) {
        Vector z(4); z[axis] = sign*std::sqrt(4.);
        Vector original{2+2*z[0],-1+z[0]+std::sqrt(3.)*z[1]};
        auto state = extend(extension,original,[&](std::size_t i){return z[2+i];});
        assert(state[0] == original[0] && state[1] == original[1]);
        measured.add(state);
    }
    auto actual = measured.finish();
    for (std::size_t i = 0; i < actual.mean.size(); ++i) {
        checkClose(actual.mean[i],prior.moments.mean[i]);
        for (std::size_t j = 0; j < actual.mean.size(); ++j)
            checkClose(actual.covariance[i][j],prior.moments.covariance[i][j]);
    }
    auto limited = jointPrior(baseline,{{1000}},{{1},{-1}});
    assert(limited.budgetScale < .01 && limited.budgetScale > 0);
    auto stillValid = prepareExtension(limited.moments,2);
    assert(!stillValid.root.empty());
    for (int i = 0; i < 2; ++i) for (int j = 0; j < 2; ++j)
        checkClose(limited.moments.covariance[i][j],baseline.covariance[i][j]);
    // A deterministic baseline seat must not receive additional uncertainty.
    auto fixed = jointPrior({{0,0},{{0,0},{0,1}}},{{4}},{{0},{0}});
    auto fixedDraw = extend(prepareExtension(fixed.moments,2),{0,1},[](auto){return 1.;});
    assert(fixedDraw[0] == 0);
    auto noBudget = jointPrior({{0},{{0}}},{{4}},{{1}});
    assert(noBudget.budgetScale == 0);
    assert(extend(prepareExtension(noBudget.moments,1),{0},[](auto){return 1.;})[0] == 0);
}

void testLocalCancellationAndCompletion() {
    Moments baseline{{0},{{9}}};
    auto joint = jointPrior(baseline,{{4}},{{0}});
    // 60% ordinary and 40% early: local differences are negatively correlated
    // and cancel in the full-seat total, even though neither variance vanishes.
    Matrix exposure{{-.4},{.6}};
    auto local = mappedCovariance(exposure,{{16}});
    assert(local[0][1] < 0);
    std::vector<Observation> raw{{{1,-.4},-2,.0001},{{1,.6},3,.0001}};
    for (int i=0;i<2;++i) local[i][i] += raw[i].variance;
    auto update = prepare(joint.moments,decorrelate(raw,local));
    checkClose(update.posterior.mean[0],0,1e-5); // .6*(-2)+.4*3 = 0.
    assert(update.posterior.covariance[0][0] < .001);
    auto ordinary = prepare(joint.moments,decorrelate({raw[0]},{{local[0][0]}}));
    assert(ordinary.posterior.covariance[0][0] < 9);
    assert(ordinary.posterior.covariance[0][0] > update.posterior.covariance[0][0]);
    assert(ordinary.posterior.covariance[1][1] > 2); // One category does not identify its contrast.
    std::reverse(raw.begin(),raw.end());
    Matrix reverse{{local[1][1],local[1][0]},{local[0][1],local[0][0]}};
    auto reversed = prepare(joint.moments,decorrelate(raw,reverse));
    checkClose(reversed.posterior.mean[0],update.posterior.mean[0]);
    checkClose(reversed.posterior.covariance[0][0],update.posterior.covariance[0][0]);
}

void testRegionalMissDoesNotIdentifyUnseenPostals() {
    // Fictional regions differ by four points and by postal size. An ordinary
    // count must identify that regional miss, not invent extreme postal swings.
    int const seats = 20;
    Moments baseline{Vector(seats),Matrix(seats,Vector(seats,1))};
    Matrix mix(seats,Vector(2));
    for (int s=0;s<seats;++s) {
        for (int t=0;t<seats;++t) if ((s<10)==(t<10)) baseline.covariance[s][t] += 4;
        baseline.covariance[s][s] += 1;
        mix[s] = {0,s<10 ? -.1 : .1};
    }
    auto prior = jointPrior(baseline,{{4,1},{1,6.25}},mix);
    std::vector<Observation> ordinary, paired;
    for (int s=0;s<seats;++s) {
        double postal = s<10 ? .1 : .3;
        Observation o{Vector(seats+2),s<10 ? -2. : 2.,1};
        o.h[s]=1; o.h[seats]=-.3; o.h[seats+1]=-postal;
        ordinary.push_back(o);
        auto early=o; early.value += 2; early.h[seats] += 1;
        paired.push_back(o); paired.push_back(early);
    }
    auto first = prepare(prior.moments,ordinary);
    assert(std::abs(first.posterior.mean[seats+1]) < .1);
    auto oldConnection = jointPrior(baseline,{{4,1},{1,6.25}},Matrix(seats,Vector(2)));
    auto oldResult = prepare(oldConnection.moments,ordinary);
    assert(std::abs(oldResult.posterior.mean[seats+1]) > .1);
    auto later = prepare(prior.moments,paired);
    assert(std::abs(later.posterior.mean[seats+1]) < 2);
    double firstMean=0,laterMean=0,firstVar=0,laterVar=0;
    for (int s=0;s<seats;++s) {
        firstMean+=first.posterior.mean[s]/seats; laterMean+=later.posterior.mean[s]/seats;
        for (int t=0;t<seats;++t) {
            firstVar+=first.posterior.covariance[s][t]/(seats*seats);
            laterVar+=later.posterior.covariance[s][t]/(seats*seats);
        }
    }
    assert(laterMean>firstMean); // Favourable early counts must not drive a negative postal cascade.
    assert(laterVar<firstVar && firstVar<3.1);
    std::cout << "Fictional regional miss: postal " << first.posterior.mean[seats+1]
        << " -> " << later.posterior.mean[seats+1] << "; mean " << firstMean << " -> " << laterMean << '\n';
}

void testInferredPrecision() {
    // The explicit conversion covariance owns preference uncertainty. FP and
    // TCP comparisons with the same quality have identical sampling/scatter
    // precision; the retained half comparison weight affects coverage only.
    for (double coverage : {.001,.01,.1,.5}) {
        CategoryEvidence direct, inferred;
        direct.add(10000,10000*coverage,1,0,0,5,1);
        inferred.add(10000,10000*coverage,.5,0,1,5,1);
        checkClose(inferred.variance(inferred)/direct.variance(direct),
            (1-.5*coverage)/(1-coverage));
    }
    // Uncertain preferences must not double reporting-location heterogeneity.
    CategoryEvidence scattered, inferredScatter;
    for (double movement : {-20.,20.}) {
        scattered.add(10000,100,1,movement,0,0,0);
        inferredScatter.add(10000,100,1,movement,1,0,0);
    }
    checkClose(inferredScatter.variance(inferredScatter),scattered.variance(scattered));
    double previous = 0;
    for (int step=0;step<=100;++step) {
        double fraction=step/100.;
        CategoryEvidence partial;
        partial.add(10000,1000,1-.5*fraction,0,fraction,5,1);
        assert(partial.variance(partial) >= previous);
        previous=partial.variance(partial);
    }
}

void testPooledPreferenceEvidence() {
    // PPVC and declaration means already use the ordinary preference fit.
    // Their uncertainty must credit that same evidence, while retaining the
    // local floor even with many matches. Empty categories invent no matches.
    std::map<int, CategoryEvidence> categories;
    categories[0].matchedPreferenceUnits = 20;
    categories[1].matchedPreferenceUnits = 2;
    categories[105].matchedPreferenceUnits = 0;
    checkClose(pooledPreferenceUnits(categories),22);
    Observation ordinary{{1},3,1}, ppvc = ordinary, postal = ordinary, measured = ordinary;
    ordinary.category=0; ppvc.category=1; postal.category=105;
    for (auto row : {ordinary,ppvc,postal}) {
        row.inferredFraction=1; row.unresolvedPreferenceFraction=.3;
        row.localMatchedUnits=pooledPreferenceUnits(categories);
        row.sharedMatchedUnits=1000;
        ObservationBlock block{{row,measured},{{1,0},{0,1}}};
        allowForConversionUncertainty(block,.01);
        checkClose(block.rows[0].localConversionSd,
            std::sqrt(35*.3*localConversionRetention(22)));
        checkClose(block.rows[0].sharedConversionSd,std::sqrt(35*.3/1001));
        checkClose(block.rows[0].value,3);
        checkClose(block.covariance[1][1],1); // Recorded TCP retains its precision.
    }
    categories[1].matchedPreferenceUnits += 3;
    checkClose(pooledPreferenceUnits(categories),25);
    assert(localConversionRetention(25) >= LocalConversionVarianceFloor);
}

void testReportingOrderProgress() {
    ReportingProgress empty, tiny, sparse, complete;
    checkClose(reportingOrderSd(empty,false),0);
    tiny.add(80,80,0); tiny.add(100000,0,0);
    assert(reportingOrderSd(tiny,false) > .99*ReportingOrderInitialSd);
    sparse.add(10000,1000,.8);
    checkClose(sparse.coverage(false),.1); checkClose(sparse.coverage(true),.02);
    assert(reportingOrderSd(sparse,true) > reportingOrderSd(sparse,false));
    complete.add(10000,10000,0);
    checkClose(reportingOrderSd(complete,false),0);
    checkClose(reportingOrderSd(complete,true),0);
    // Broad booth coverage alone cannot make a tiny fraction of votes precise.
    ReportingProgress smallBooths;
    for (int i=0;i<100;++i) smallBooths.add(10,10,0);
    smallBooths.add(100000,0,0);
    assert(smallBooths.coverage(true) < .01);
    double previous = ReportingOrderInitialSd;
    for (int i=0;i<=100;++i) {
        ReportingProgress progress; progress.add(10000,i*100.,0);
        assert(reportingOrderSd(progress,true) <= previous);
        previous=reportingOrderSd(progress,true);
    }
    auto together=tiny; together.include(sparse);
    checkClose(together.expectedVotes,tiny.expectedVotes+sparse.expectedVotes);
    checkClose(together.tcpVotes,tiny.tcpVotes+sparse.tcpVotes);
    Observation early{{1,0,0},-2,1}; early.category=1;
    applyReportingOrder(early,sparse,1);
    assert(early.h == Vector({1,0,0})); // No new early/postal category noise.
}

void testCompletionReportingOrder() {
    // A locally complete category can still be geographically unrepresentative.
    // Its restored comparison weight should temper collective movement without
    // altering the observation itself or introducing a third shared factor.
    ReportingProgress progress; progress.add(10000,5000,.6);
    Observation ordinary{{1,0,0},-3,1}; ordinary.fpDerivedGroup=true;
    applyReportingOrder(ordinary,progress,1);
    auto compensated=ordinary;
    compensated.restoredComparisonFraction=.8;
    applyReportingOrder(compensated,progress,1);
    checkClose(compensated.compensationReportingOrderSd,2);
    checkClose(compensated.h[1],std::hypot(reportingOrderSd(progress,false),2.));
    checkClose(compensated.h[2],0);
    checkClose(compensated.value,ordinary.value);
    checkClose(compensated.variance,ordinary.variance);
    auto prior=withReportingOrder(Moments{{0},{{4}}});
    auto usual=prepare(prior,{ordinary}).posterior;
    auto adjusted=prepare(prior,{compensated}).posterior;
    assert(std::abs(adjusted.mean[0]) < std::abs(usual.mean[0]));
    assert(adjusted.covariance[0][0] > usual.covariance[0][0]);
    assert(adjusted.covariance[0][0] < prior.covariance[0][0]);

    // Measured TCP uses its own correlated factor, but the extra allowance
    // disappears with full FP coverage even when preferences remain incomplete.
    Observation measured{{1,0,0},-3,1}; measured.restoredComparisonFraction=.8;
    applyReportingOrder(measured,progress,1);
    checkClose(measured.compensationReportingOrderSd,2);
    checkClose(measured.h[1],0);
    checkClose(measured.h[2],std::hypot(reportingOrderSd(progress,true),2.));
    ReportingProgress completeFp; completeFp.add(10000,10000,.6);
    applyReportingOrder(measured,completeFp,1);
    checkClose(measured.compensationReportingOrderSd,0);
    checkClose(measured.h[2],reportingOrderSd(completeFp,true));

    Observation ppvc{{1,0,0},-3,1}; ppvc.category=1;
    ppvc.restoredComparisonFraction=.8;
    applyReportingOrder(ppvc,progress,1);
    assert(ppvc.h == Vector({1,0,0}));
    checkClose(ppvc.compensationReportingOrderSd,0);
}

void testSharedReportingOrderConditioning() {
    Moments baseline{{0},{{4}}};
    auto prior=withReportingOrder(baseline);
    checkClose(prior.covariance[0][0],4);
    checkClose(prior.covariance[0][1],0);
    checkClose(prior.covariance[1][2],ReportingOrderCorrelation);
    assert(prepare(prior,{}).posterior.covariance==prior.covariance);
    ReportingProgress sparse; sparse.add(10000,500,.8);
    Observation row{{1,0,0},-3,1}; row.fpDerivedGroup=true;
    applyReportingOrder(row,sparse,1);
    double orderVariance=std::pow(reportingOrderSd(sparse,false),2);
    // Copying the same sample pattern across many districts cannot average
    // away the shared reporting error. Independent residual noise can shrink.
    for (int locations : {1,10,100}) {
        std::vector<Observation> rows(locations,row);
        auto updated=prepare(prior,rows);
        double residual=orderVariance+1./locations;
        checkClose(updated.posterior.mean[0],-12/(4+residual));
        checkClose(updated.posterior.covariance[0][0],4*residual/(4+residual));
        assert(updated.posterior.covariance[0][0] <= 4);
    }
    // A typical advancing count narrows smoothly even though the TCP-ready
    // subset lags FP. No post-conditioning draw error can inflate these bands.
    double lastVariance=4;
    for (int step=1;step<=100;++step) {
        double fp=step/100., tcp=fp*fp;
        ReportingProgress progress; progress.add(10000,10000*fp,1-tcp/fp);
        Observation inferred{{1,0,0},-1,1/fp}, measured{{1,0,0},-3,1/tcp};
        inferred.fpDerivedGroup=true;
        applyReportingOrder(inferred,progress,1); applyReportingOrder(measured,progress,1);
        auto result=prepare(prior,{inferred,measured});
        assert(result.posterior.covariance[0][0] <= lastVariance+1e-10);
        lastVariance=result.posterior.covariance[0][0];
    }
    // Extension and conditioning must produce the same moments used by the
    // displayed diagnostics. Orthogonal draws avoid Monte Carlo tolerances.
    auto extension=prepareExtension(prior,1);
    auto update=prepare(prior,{row});
    Accumulator draws;
    for (int axis=0;axis<4;++axis) for (double sign : {-1.,1.}) {
        Vector z(4); z[axis]=2*sign;
        auto state=extend(extension,{2*z[0]},[&](std::size_t i){return z[1+i];});
        draws.add(condition(update,state,[&](std::size_t){return z[3];}));
    }
    auto actual=draws.finish();
    for (std::size_t i=0;i<3;++i) {
        checkClose(actual.mean[i],update.posterior.mean[i]);
        for (std::size_t j=0;j<3;++j)
            checkClose(actual.covariance[i][j],update.posterior.covariance[i][j]);
    }
}

void testSparseSampleUncertainty() {
    // A completed booth is still a sparse sample of an uncounted district.
    // More received votes reduce the extrapolation allowance continuously;
    // complete category evidence removes the unreported-vote component. The
    // separate comparison floor below remains for small completed samples.
    double previous = 1e100;
    for (double votes : {1., 55., 110., 500., 1000., 5000., 10000., 50000.}) {
        CategoryEvidence evidence;
        evidence.add(50000, votes, 1, -10, 0, 10, 0);
        double base = evidence.variance(evidence), added = evidence.sparseSampleVariance(base,evidence);
        checkClose(added, base*std::pow(5000*(1-votes/50000)/votes,2));
        assert(base+added < previous);
        previous = base+added;
        if (votes == 50000) checkClose(added, 0);
    }
    // Coverage counts real received ballots, without halving FP observations
    // a second time. Preference conversion keeps its separate uncertainty.
    CategoryEvidence fp, tcp;
    fp.add(50000,5000,.5,0,1,10,0);
    tcp.add(50000,5000,1,0,0,10,0);
    checkClose(fp.sampleCoverage(),tcp.sampleCoverage());
    checkClose(fp.sparseSampleVariance(10,fp),tcp.sparseSampleVariance(10,tcp));

    // Fictional correlated districts demonstrate the practical contract: a
    // tiny sample can move its own district and others, but only modestly.
    // The prior is unchanged, and conditioning still reduces its covariance.
    CategoryEvidence tiny;
    tiny.add(50000,110,1,-12,0,10,0);
    Moments prior{{0,0},{{9,6},{6,9}}};
    Observation old{{1,0},-12,tiny.variance(tiny)}, limited=old;
    limited.variance += tiny.sparseSampleVariance(old.variance,tiny);
    auto before=prepare(prior,{old}), after=prepare(prior,{limited});
    assert(std::abs(after.posterior.mean[0]) < .01*std::abs(before.posterior.mean[0]));
    assert(std::abs(after.posterior.mean[1]) < .01*std::abs(before.posterior.mean[1]));
    assert(after.posterior.covariance[0][0] <= prior.covariance[0][0]);
    assert(after.posterior.covariance[1][1] <= prior.covariance[1][1]);
}

void testSourcePartitionKeepsCommonSampleProgress() {
    // These identical locations have no conversion error. Moving information
    // between source groups must leave their combined location precision equal
    // to the unsplit sample, through sparse counts, completion and low-quality
    // historical comparisons. Group-specific variance still recognises that
    // each receives only its allotted fraction of the information.
    for (double votes : {20.,600.,2000.}) for (double quality : {.1,.5,1.}) {
        for (double fraction : {0.,.001,.25,.5,.75,.999,1.}) {
            CategoryEvidence whole, measured, inferred;
            for (int booth=0;booth<5;++booth) {
                whole.add(2000,votes,quality,3,0,10);
                measured.add(2000,votes,quality,3,0,10,{},fraction);
                inferred.add(2000,votes,quality,3,1,10,{},1-fraction);
            }
            double precision=0;
            for (auto const* group : {&measured,&inferred}) {
                if (group->weight <= 0) continue;
                precision += 1/group->locationVariance(whole);
                double base=group->variance(whole);
                double added=group->sparseSampleVariance(base,whole);
                double ratio=5000*(1-whole.sampleCoverage())/(5*votes);
                checkClose(added/base,ratio*ratio);
                // Completion uses quality-weighted combined coverage; raw
                // sample coverage remains independent of that discount.
                double comparison=group->comparisonVariance();
                double missing=1-whole.comparisonCoverage();
                checkClose(base,std::max(.0001,missing*comparison));
            }
            checkClose(1/precision,whole.locationVariance(whole));
            checkClose(whole.sampleCoverage(),votes/2000);
            checkClose(whole.comparisonCoverage(),quality*votes/2000);
        }
    }

    // The same contract holds when the groups contain separate locations,
    // rather than fractions of each location. Identical booths isolate the
    // source label from genuine differences in geography or preference flows.
    for (int measuredBooths=0;measuredBooths<=6;++measuredBooths) {
        CategoryEvidence whole, measured, inferred;
        for (int booth=0;booth<6;++booth) {
            double part=booth<measuredBooths ? 1. : 0.;
            whole.add(2000,500,1,3,1-part,10);
            measured.add(2000,500,1,3,1-part,10,{},part);
            inferred.add(2000,500,1,3,1-part,10,{},1-part);
        }
        double precision=0;
        if (measured.weight > 0) precision += 1/measured.locationVariance(whole);
        if (inferred.weight > 0) precision += 1/inferred.locationVariance(whole);
        checkClose(1/precision,whole.locationVariance(whole));
    }

    // Unreported or unusable comparisons supply an expected population, not
    // evidence. Neither group may treat the 100 usable votes as a completed
    // sample just because other source records exist. The combined count is
    // also capped per location, so excess at one cannot fill a missing booth.
    CategoryEvidence whole, group;
    whole.add(1000,100,1,3,0,10);
    whole.add(9000,0,0,0,0,0);
    group.add(1000,100,1,3,0,10,{},.5);
    group.add(9000,0,0,0,0,0);
    checkClose(group.sparseSampleVariance(1,whole),std::pow(5000*.99/100,2));
    CategoryEvidence uneven;
    uneven.add(1000,2000,1,3,0,10);
    uneven.add(1000,0,0,0,0,0);
    checkClose(uneven.reporting.fpVotes,1000);
    checkClose(uneven.sampleCoverage(),.5);
}

void testComparisonCompletionCurve() {
    // Completion means the share of expected FP votes received across the
    // whole category, not a fraction of booths or just the TCP-ready subset.
    checkClose(comparisonQualityFloor(.75),0);
    checkClose(comparisonQualityFloor(.80),.104);
    checkClose(comparisonQualityFloor(.90),.648);
    checkClose(comparisonQualityFloor(.95),.896);
    checkClose(comparisonQualityFloor(1),1);
    checkClose(comparisonQualityFloor(-.1),0);
    checkClose(comparisonQualityFloor(1.1),1);
    double previous = 0;
    for (int step=0;step<=1000;++step) {
        double value = comparisonQualityFloor(step/1000.);
        assert(value >= previous && value >= 0 && value <= 1);
        previous = value;
    }
    // Both ends flatten. A tiny last booth cannot cause a confidence jump.
    assert(comparisonQualityFloor(.75001) < 1e-8);
    assert(1-comparisonQualityFloor(.99999) < 1e-8);
    ReportingProgress almost;
    almost.add(49950,49950,0); almost.add(50,0,0);
    assert(comparisonQualityFloor(almost.fpVotes/almost.expectedVotes) > .9999);
    bool invalid = false;
    try { comparisonQualityFloor(std::numeric_limits<double>::quiet_NaN()); }
    catch (std::logic_error const&) { invalid = true; }
    assert(invalid);
}

struct CompletionBooth {
    double target, received, quality, baseline, observed, inferred;
};

CategoryEvidence completionEvidence(std::vector<CompletionBooth> const& booths,
    double minimum, std::optional<bool> inferredGroup = {}) {
    // Fictional locations use the production count-scale aggregation. Their
    // deliberately unequal sizes and historical leans expose residual bias
    // from an unmatched large centre after the full category is received.
    CategoryEvidence evidence;
    for (auto const& booth : booths) {
        evidence.baselineFirst += booth.target*booth.baseline;
        auto group = !inferredGroup ? EvidenceSourceGroup::All :
            *inferredGroup ? EvidenceSourceGroup::FpDerivedTpp : EvidenceSourceGroup::MeasuredTcp;
        double contribution = evidenceGroupFraction(group,booth.inferred);
        double quality = std::max(booth.quality,minimum);
        evidence.add(booth.target,booth.received,quality,
            transform(booth.observed)-transform(booth.baseline),booth.inferred,10,0,contribution);
        double weight = std::min(booth.target,booth.received)*quality*contribution;
        evidence.weightedObservedShare += weight*booth.observed;
        evidence.weightedBaselineShare += weight*booth.baseline;
    }
    return evidence;
}

void testPartialPreferenceInformationPartition() {
    // Group weights are information allocations, not counts or conversion
    // fractions. Preserve the endpoints while strongly discounting a sizeable
    // unmatched batch, whose primary composition may be unrepresentative.
    auto measuredWeight = [](double gap) {
        return evidenceGroupFraction(EvidenceSourceGroup::MeasuredTcp,gap);
    };
    checkClose(measuredWeight(0),1);
    checkClose(measuredWeight(1),0);
    checkClose(measuredWeight(.05),.5);
    assert(measuredWeight(7./2004) > .995);
    assert(measuredWeight(.25) < .025);
    double previous = 1;
    for (int i=0; i<=1000; ++i) {
        double gap=i/1000., measured=measuredWeight(gap);
        checkClose(measured+evidenceGroupFraction(EvidenceSourceGroup::FpDerivedTpp,gap),1);
        checkClose(evidenceGroupFraction(EvidenceSourceGroup::All,gap),1);
        assert(measured <= previous);
        previous=measured;
    }
    // A modest recheck changes the unresolved fraction, not the booth's entire
    // source group. Use a 2,004-vote booth and deliberately different pending
    // preferences to test both location precision and the observation mean.
    auto posteriorFor = [](double pending) {
        double total = 2004, tcp = total-pending;
        auto received = *receivedComparison(total,tcp,.6*tcp,
            25*std::log((.3*total+.25)/(.7*total+.25)),.3*pending,false);
        CategoryEvidence whole;
        whole.add(3000,total,1,received.transformedShare,received.inferredFraction,
            8,received.samplingVariance);
        std::vector<Observation> rows;
        for (auto group : {EvidenceSourceGroup::MeasuredTcp,EvidenceSourceGroup::FpDerivedTpp}) {
            double part = evidenceGroupFraction(group,received.inferredFraction);
            CategoryEvidence evidence;
            evidence.add(3000,total,1,received.transformedShare,received.inferredFraction,
                8,received.samplingVariance,part);
            if (evidence.weight > 0) rows.push_back({{1},received.transformedShare,evidence.locationVariance(whole)});
        }
        return prepare(Moments{{0},{{25}}},rows).posterior;
    };
    auto baseline = posteriorFor(0);
    for (double pending : {1.,2.,7.,41.}) {
        auto changed = posteriorFor(pending);
        assert(std::abs(changed.mean[0]-baseline.mean[0]) < .1*pending);
        assert(changed.covariance[0][0]/baseline.covariance[0][0] < 1+.02*pending);
    }
    // Check continuity throughout the transition, including both endpoints.
    for (double pending : {0.,1.,7.,40.,100.2,500.,1002.,1800.,2003.999}) {
        auto a=posteriorFor(pending), b=posteriorFor(pending+.001);
        assert(std::abs(a.mean[0]-b.mean[0]) < .001);
        assert(std::abs(a.covariance[0][0]-b.covariance[0][0]) < .001);
    }
    // Splitting an identical location never grants extra precision. Mean and
    // variance numerators, received-vote coverage and preference exposure each
    // partition exactly; the full expected population remains in both groups.
    for (double fraction : {.0005,.0035,.02,.25,.5,.9}) {
        CategoryEvidence all, measured, inferred;
        all.add(3000,2004,1,2,fraction,8,1);
        measured.add(3000,2004,1,2,fraction,8,1,measuredWeight(fraction));
        inferred.add(3000,2004,1,2,fraction,8,1,
            evidenceGroupFraction(EvidenceSourceGroup::FpDerivedTpp,fraction));
        checkClose(measured.weight+inferred.weight,all.weight);
        checkClose((measured.residualVarianceSum+inferred.residualVarianceSum)/all.residualVarianceSum,1);
        checkClose((measured.squaredWeight+inferred.squaredWeight)/all.squaredWeight,1);
        checkClose(measured.reporting.fpVotes+inferred.reporting.fpVotes,all.reporting.fpVotes);
        checkClose(measured.inferredWeight+inferred.inferredWeight,all.inferredWeight);
        checkClose(1/measured.locationVariance(all)+1/inferred.locationVariance(all),1/all.locationVariance(all));
    }
}

void testComparisonCompletionAccounting() {
    std::vector<CompletionBooth> booths{{4000,4000,1,60,56,0},{12000,12000,.05,45,52,1}};
    auto original = completionEvidence(booths,0);
    auto complete = completionEvidence(booths,comparisonQualityFloor(1));
    checkClose(complete.weight,16000);
    checkClose(observedShare(complete),53); // (4000*56+12000*52)/16000.
    assert(std::abs(observedShare(original)-53) > 2);
    // Until the agreed start, normal historical matching remains unchanged.
    auto early = completionEvidence(booths,comparisonQualityFloor(.70));
    checkClose(observedShare(early),observedShare(original));
    checkClose(early.locationVariance(early),original.locationVariance(original));

    // Both groups share whole-category physical coverage. The tiny measured
    // group must not claim completion by itself, nor hold the larger FP group
    // at low quality after most ballots have arrived. Received votes in excess
    // of a target do not compensate for another unreported location.
    booths = {{500,500,.1,52,48,0},{14500,13000,.05,49,51,1}};
    ReportingProgress progress;
    for (auto const& booth : booths) progress.add(booth.target,booth.received,booth.inferred);
    checkClose(progress.fpVotes/progress.expectedVotes,.9);
    double floor = comparisonQualityFloor(progress.fpVotes/progress.expectedVotes);
    auto measured = completionEvidence(booths,floor,false);
    auto inferred = completionEvidence(booths,floor,true);
    checkClose(measured.weight,500*.648);
    checkClose(inferred.weight,13000*.648);
    checkClose(measured.expected,15000);
    checkClose(inferred.expected,15000);
    checkClose(measured.inferredWeight,0);
    checkClose(inferred.inferredWeight,inferred.weight);
    ReportingProgress uneven;
    uneven.add(1000,2000,0); uneven.add(1000,0,0);
    checkClose(uneven.fpVotes/uneven.expectedVotes,.5);

    // Full FP completion does not complete preferences. Their pool retains
    // the same explicit conversion uncertainty after comparison weights lift.
    Observation row;
    row.inferredFraction = row.unresolvedPreferenceFraction = 1;
    ObservationBlock block{{row},{{complete.locationVariance(complete)}}};
    allowForConversionUncertainty(block,1);
    assert(block.rows.front().conversionVariance > 0);
}

void testSmallCompletedCategoryPrecision() {
    // A completed tiny category can have a precise local count, but is weak
    // evidence for a general district movement. Completion must change its
    // aggregation weight without bypassing that extrapolation safeguard.
    auto old = completionEvidence({{100,100,.1,50,38,0}},0);
    auto revised = completionEvidence({{100,100,.1,50,38,0}},1);
    double guarded = retainSmallCategoryVariance(revised.locationVariance(revised),old.locationVariance(old),100);
    assert(guarded >= old.locationVariance(old)*std::pow(5000./5100,2));
    assert(revised.locationVariance(revised) > 90); // No longer collapses at completion.
    Moments prior{{0,0},{{9,6},{6,9}}};
    // The old reporting-only variance vanishes at completion, even though
    // neither this small comparison nor its use elsewhere became more reliable.
    double reportingOnly = revised.variance(revised)+revised.sparseSampleVariance(revised.variance(revised),revised);
    Observation bare{{1,0},-12,reportingOnly}, limited=bare;
    limited.variance = guarded;
    auto before = prepare(prior,{bare}), after = prepare(prior,{limited});
    assert(std::abs(after.posterior.mean[0]) < .1*std::abs(before.posterior.mean[0]));
    assert(std::abs(after.posterior.mean[1]) < .1*std::abs(before.posterior.mean[1]));

    // The bound releases smoothly with real vote volume; it cannot increase
    // precision beyond the revised location variance or multiply conversion.
    double previous = 1e100;
    for (double votes : {0.,100.,1000.,5000.,20000.,50000.}) {
        double variance = retainSmallCategoryVariance(.1,100,votes);
        assert(variance <= previous && variance >= .1);
        previous = variance;
    }
    checkClose(retainSmallCategoryVariance(1,100,50000),1);
    checkClose(retainSmallCategoryVariance(10,1,100),10);
}

void testPersistentSparseComparison() {
    // The same 100 votes at one location have the same underlying comparison
    // uncertainty whether that is the whole category or more places await
    // counting. Completion removes missing-vote uncertainty, not the floor on
    // how much this sparse evidence can teach other divisions.
    CategoryEvidence complete, incomplete;
    complete.add(100,100,1,12,0,10,0);
    incomplete.add(100,100,1,12,0,10,0);
    incomplete.add(900,0,1,0,0,10,0);
    checkClose(complete.comparisonVariance(),incomplete.comparisonVariance());
    assert(complete.locationVariance(complete) > 90);
    assert(complete.locationVariance(complete) <= incomplete.locationVariance(incomplete));

    // More distinct locations with the same total votes genuinely broaden the
    // sample. A large ordinary category retains very little of the new floor.
    CategoryEvidence one, ten, broad;
    one.add(1000,1000,1,2,0,10,0);
    for (int i=0;i<10;++i) ten.add(100,100,1,2,0,10,0);
    for (int i=0;i<100;++i) broad.add(500,500,1,2,0,10,0);
    assert(ten.locationVariance(ten) < one.locationVariance(one)/9);
    assert(broad.locationVariance(broad) < .01);

    // Keep the earlier sparse-count response exactly where its existing
    // reporting allowance already exceeds the comparison floor.
    for (double votes : {1.,100.,1000.,5000.,10000.}) {
        CategoryEvidence early;
        early.add(50000,votes,1,-10,0,10,0);
        double reporting=early.variance(early)+early.sparseSampleVariance(early.variance(early),early);
        checkClose(early.locationVariance(early),reporting);
    }
    CategoryEvidence almost;
    almost.add(100,99.999,1,12,0,10,0);
    assert(std::abs(almost.locationVariance(almost)-complete.locationVariance(complete)) < .001);

    // Parkes's three Remote teams (2019): the 176-vote team had only 17
    // historical votes, 16 for ALP. That produces sharply differing booth
    // comparisons, retained as uncertainty after all 409 current votes arrive.
    CategoryEvidence parkes;
    for (auto const& b : std::vector<std::array<double,4>>{
        {28,44,25,43},{74,79,52,113},{16,1,64,112}}) {
        double total=b[2]+b[3];
        double deviation=transform(100*b[2]/total)-transform(100*b[0]/(b[0]+b[1]));
        double location=4.5+7*std::exp(-total*.0001);
        parkes.add(total,total,1,deviation,0,location,samplingVariance(total,b[2]));
    }
    assert(parkes.sampleCoverage() == 1);
    assert(parkes.locationVariance(parkes) > 300);
    // A correlated second district should no longer take a large inferred
    // movement from those three complete but unrepresentative comparisons.
    Moments prior{{0,0},{{9,6},{6,9}}};
    Observation old{{1,0},-40,parkes.variance(parkes)+25}, limited=old;
    limited.variance=parkes.locationVariance(parkes)+25; // Existing local-category variance remains.
    auto before=prepare(prior,{old}),after=prepare(prior,{limited});
    assert(std::abs(after.posterior.mean[1]) < .1*std::abs(before.posterior.mean[1]));
    assert(after.posterior.covariance[1][1] <= prior.covariance[1][1]);
}

void testConversionBudget() {
    // Three districts with unequal target sizes, mixed measured/inferred
    // categories and an unreported district. The enlarged block covariance
    // must cover a fully shared conversion error in EVERY linear combination.
    Vector budgets{.2,.3,.4}, fractions{1,.3,.8,0,1,.5};
    Matrix bound(6,Vector(6));
    for (std::size_t s=0;s<budgets.size();++s) {
        ObservationBlock block{{Observation{},Observation{}},Matrix(2,Vector(2))};
        for (int c=0;c<2;++c) {
            block.rows[c].inferredFraction=fractions[2*s+c];
            block.rows[c].unresolvedPreferenceFraction=fractions[2*s+c];
        }
        allowForConversionUncertainty(block,budgets[s]);
        for (int c=0;c<2;++c) for (int d=0;d<2;++d)
            bound[2*s+c][2*s+d]=block.covariance[c][d];
        checkClose(block.rows[0].conversionVariance,35*fractions[2*s]*(1+1/budgets[s]));
    }
    Matrix remainder=bound, root;
    for (int i=0;i<6;++i) for (int j=0;j<6;++j) remainder[i][j]-=35*std::sqrt(fractions[i]*fractions[j]);
    assert(factor(remainder,root));
    checkClose(bound[3][3],0); // A measured category gets no conversion error.

    // Many districts cannot average away the national error. Equivalent
    // shared uncertainty survives splitting; independent local error averages down.
    for (int districts : {1,10,100}) {
        std::vector<Observation> observations;
        for (int s=0;s<districts;++s) {
            Observation row{{1},2,0}; row.inferredFraction=1;
            row.unresolvedPreferenceFraction=1;
            ObservationBlock block{{row},{{.1*districts}}};
            allowForConversionUncertainty(block,1./districts);
            auto rows=decorrelate(block.rows,block.covariance);
            observations.insert(observations.end(),rows.begin(),rows.end());
        }
        auto update=prepare({{0},{{4}}},observations);
        double residual = 35.1 + 35./districts;
        checkClose(update.posterior.mean[0],8/(4+residual));
        checkClose(update.posterior.covariance[0][0],4*residual/(4+residual));
    }
    // Splitting one district into categories must not duplicate the allowance.
    Observation row{{1},2,0}; row.inferredFraction=1;
    row.unresolvedPreferenceFraction=1;
    ObservationBlock split{{row,row},{{.2,0},{0,.2}}};
    allowForConversionUncertainty(split,1);
    auto splitResult=prepare({{0},{{4}}},decorrelate(split.rows,split.covariance));
    checkClose(splitResult.posterior.covariance[0][0],4*70.1/74.1);
}

void testUncertaintyOnlyUpdate() {
    // These fictional districts have independent priors. An extreme direct
    // result in one must not train a signed conversion correction for the
    // other's unchanged FP estimate. Genuine baseline correlations, when
    // present, still propagate ordinary election/regional movements normally.
    Moments prior{{0,0},{{4,0},{0,4}}};
    Observation direct{{1,0},-8,.1}, inferred{{0,1},0,.1};
    inferred.inferredFraction=1;
    inferred.unresolvedPreferenceFraction=.5;
    ObservationBlock block{{inferred},{{.1}}};
    allowForConversionUncertainty(block,.5);
    auto rows=decorrelate(block.rows,block.covariance);
    rows.push_back(direct);
    auto update=prepare(prior,rows);
    checkClose(update.posterior.mean[1],0);
    auto reversed=rows; std::reverse(reversed.begin(),reversed.end());
    auto other=prepare(prior,reversed);
    checkClose(other.posterior.mean[0],update.posterior.mean[0]);
    checkClose(other.posterior.covariance[1][1],update.posterior.covariance[1][1]);
    Matrix reduction=prior.covariance, root;
    for (int i=0;i<2;++i) for (int j=0;j<2;++j) reduction[i][j]-=update.posterior.covariance[i][j];
    assert(factor(reduction,root));

    // Exact orthogonal draws check that scenario conditioning really produces
    // the reported moments, rather than adding unconditioned noise afterwards.
    Accumulator draws;
    for (int axis=0;axis<4;++axis) for (double sign : {-1.,1.}) {
        Vector z(4); z[axis]=2*sign;
        draws.add(condition(update,{2*z[0],2*z[1]},[&](std::size_t i){return z[2+i];}));
    }
    auto measured=draws.finish();
    for (int i=0;i<2;++i) {
        checkClose(measured.mean[i],update.posterior.mean[i]);
        for (int j=0;j<2;++j) checkClose(measured.covariance[i][j],update.posterior.covariance[i][j]);
    }
    // As TCP replaces the inferred part, precision increases smoothly. A
    // complete measured count can determine the result; an all-FP count cannot.
    double previous=4;
    for (int step=0;step<=100;++step) {
        Observation row{{1},2,.0001}; row.inferredFraction=1-step/100.;
        row.unresolvedPreferenceFraction=.5*row.inferredFraction;
        ObservationBlock partial{{row},{{.0001}}};
        allowForConversionUncertainty(partial,.5);
        auto next=prepare({{0},{{4}}},decorrelate(partial.rows,partial.covariance));
        assert(next.posterior.covariance[0][0] <= previous);
        previous=next.posterior.covariance[0][0];
        if (step==100) checkClose(next.posterior.mean[0],2,.0001);
    }
    assert(prepare(prior,{}).posterior.covariance == prior.covariance);
}

void testMatchedConversionPrecision() {
    // Breadth comes from reporting locations, not treating every transferred
    // ballot as an independent estimate of a district's preference behaviour.
    checkClose(matchedPreferenceUnit(500,1),.5);
    checkClose(matchedPreferenceUnit(0,1),0);
    checkClose(matchedPreferenceUnit(500,0),0);
    assert(matchedPreferenceUnit(1e9,1) < 1);
    checkClose(conversionSd(3),std::sqrt(35./4));

    Observation inferred{{1},4,1}; inferred.inferredFraction=1;
    inferred.unresolvedPreferenceFraction=.5;
    double previous = 1e9;
    for (double matches : {0.,1.,10.,100.,1000.,4000.}) {
        inferred.sharedMatchedUnits = matches;
        inferred.localMatchedUnits = matches/151;
        ObservationBlock block{{inferred},{{1}}};
        allowForConversionUncertainty(block,1./151);
        assert(block.rows[0].conversionVariance < previous);
        previous = block.rows[0].conversionVariance;
        auto result=prepare({{0},{{9}}},decorrelate(block.rows,block.covariance));
        assert(result.posterior.covariance[0][0] <= 9);
        if (matches == 4000) {
            // Strong measured calibration no longer turns an FP comparison
            // into a roughly 30-point uncertainty simply because there are
            // many other districts in the election.
            assert(std::sqrt(previous) < 3);
            assert(result.posterior.mean[0] > 2);
        }
    }
    // Sparse local calibration retains uncertainty even when the election's
    // shared correction is well established. New counts never fit a new mean.
    inferred.localMatchedUnits=0;
    ObservationBlock sparse{{inferred},{{1}}};
    allowForConversionUncertainty(sparse,1./151);
    assert(sparse.rows[0].conversionVariance > 17.5);
    assert(sparse.rows[0].conversionVariance < 18.5);
    checkClose(sparse.rows[0].value,4);

    // Category-specific precision must still cover a shared residual for
    // every linear combination, not only the all-ordinary national average.
    Matrix bound(4,Vector(4)), root;
    Vector shared;
    for (int district=0; district<2; ++district) {
        Observation a{{1},0,0}, b=a;
        a.inferredFraction=.7; b.inferredFraction=1;
        a.unresolvedPreferenceFraction=.35; b.unresolvedPreferenceFraction=.5;
        a.sharedMatchedUnits=1000; b.sharedMatchedUnits=10;
        a.localMatchedUnits=20; b.localMatchedUnits=2;
        ObservationBlock block{{a,b},Matrix(2,Vector(2))};
        allowForConversionUncertainty(block,district==0 ? .3 : .7);
        for (int i=0; i<2; ++i) {
            auto const& row=block.rows[i];
            shared.push_back(row.sharedConversionSd);
            for (int j=0; j<2; ++j) bound[2*district+i][2*district+j]=block.covariance[i][j];
        }
    }
    for (int i=0; i<4; ++i) for (int j=0; j<4; ++j) bound[i][j]-=shared[i]*shared[j];
    assert(factor(bound,root));
}

void testPreferencePoolScale() {
    // Direct major-party FPs do not require an estimated transfer. Both
    // Coalition partners count on the same side of the hypothetical TPP.
    std::map<int,int> fp{{0,300},{1,200},{10,100},{2,250},{101,150}};
    checkClose(preferencePoolFraction(fp,10),.4);
    checkClose(preferencePoolFraction(std::map<int,int>{{0,40},{1,60}},10),0);
    checkClose(preferencePoolFraction(std::map<int,int>{},10),0);
    checkClose(conversionShareJacobian(50),1);
    checkClose(conversionShareJacobian(80),1.5625);
    checkClose(localConversionRetention(0),1);
    checkClose(localConversionRetention(3),.2+.8/7);
    assert(std::sqrt(localConversionRetention(10)) < .5);
    assert(localConversionRetention(1e9) >= .2);

    auto row = [](double pool, double evidence, double percent=50.) {
        Observation value{{1},0,0}; value.inferredFraction=1;
        value.unresolvedPreferenceFraction=pool;
        value.localMatchedUnits=evidence;
        value.sharedMatchedUnits=1000;
        value.conversionJacobian=conversionShareJacobian(percent);
        ObservationBlock block{{value},{{0}}};
        allowForConversionUncertainty(block,1);
        return block.rows[0];
    };
    checkClose(std::pow(row(.5,0).localConversionSd,2),17.5);
    checkClose(std::pow(row(.5,3).localConversionSd,2),5.5);
    // Double the pool doubles variance, not SD; a zero pool receives neither
    // local nor shared conversion noise, even without any calibration matches.
    checkClose(row(.4,0).conversionVariance,2*row(.2,0).conversionVariance);
    checkClose(row(0,0).conversionVariance,0);
    checkClose(row(.5,0,80).conversionVariance,
        row(.5,0).conversionVariance*1.5625*1.5625);
    bool rejected=false;
    try { row(-.1,0); } catch (std::logic_error const&) { rejected=true; }
    assert(rejected);
}

void testMeasuredLocationsRemainInformative() {
    // A fictional category has one 1,000-vote measured booth and then an
    // equally sized FP-only booth. Keep the original measured observation;
    // do not increase its error by pooling the conversion allowance into it.
    CategoryEvidence direct, inferred;
    direct.add(9000,0,0,0,0,0);
    direct.add(1000,1000,1,0,0,5,0);
    inferred.add(9000,0,0,0,0,0);
    inferred.add(1000,1000,.5,0,1,5,0);
    Observation measured{{1},2,direct.variance(direct)}, estimated{{1},2,inferred.variance(inferred)};
    estimated.inferredFraction=1;
    estimated.unresolvedPreferenceFraction=.5;
    estimated.localMatchedUnits=.5; estimated.sharedMatchedUnits=.5;
    auto before=prepare({{0},{{9}}},{measured});
    ObservationBlock block{{measured,estimated},{{measured.variance,0},{0,estimated.variance}}};
    allowForConversionUncertainty(block,1./151);
    checkClose(block.covariance[0][0],measured.variance);
    checkClose(block.covariance[0][1],0);
    auto after=prepare({{0},{{9}}},decorrelate(block.rows,block.covariance));
    assert(after.posterior.covariance[0][0] < before.posterior.covariance[0][0]);
    assert(after.posterior.mean[0] > before.posterior.mean[0]);
    // A common scatter floor also protects against unlike reporting subsets
    // looking individually homogeneous merely because we split the rows.
    assert(direct.variance(direct, 100) > direct.variance(direct));
}

void testPartyTransferUncertainty() {
    Observation row{{1},0,.01};
    row.inferredFraction = 1;
    row.unresolvedPreferenceFraction = .6;
    row.greensPreferenceFraction = .2;
    row.independentPreferenceFraction = .3;
    row.sharedMatchedUnits = 100000;
    row.localMatchedUnits = 20;
    ObservationBlock block{{row},{{.01}}};
    allowForConversionUncertainty(block,.1);
    checkClose(block.rows[0].greensTransferSd,.4);
    checkClose(block.rows[0].independentTransferSd,1.5);
    assert(block.rows[0].sharedConversionSd < .02);
    // Abundant unrelated booths shrink the general correction, not the
    // population-transfer floor. Partial actual TPP removes both group errors.
    auto half = row;
    half.inferredFraction *= .5;
    half.unresolvedPreferenceFraction *= .5;
    half.greensPreferenceFraction *= .5;
    half.independentPreferenceFraction *= .5;
    ObservationBlock partial{{half},{{.01}}};
    allowForConversionUncertainty(partial,.1);
    checkClose(partial.rows[0].greensTransferSd,.2);
    assert(partial.covariance[0][0] < block.covariance[0][0]);
    // Group errors are absent from the residual block: their exact shared
    // state loadings supply the covariance. Budget scaling affects only the
    // older general correction, not a group's local precision.
    checkClose(block.rows[0].conversionVariance, block.covariance[0][0]-.01+.16+2.25);
    auto direct = row;
    direct.inferredFraction=direct.unresolvedPreferenceFraction=0;
    direct.greensPreferenceFraction=direct.independentPreferenceFraction=0;
    ObservationBlock measured{{direct},{{.01}}}; allowForConversionUncertainty(measured,.1);
    checkClose(measured.covariance[0][0],.01);
    block.rows[0].h.resize(3);
    applyPartyTransfer(block,1);
    auto update=prepare(withPartyTransfer({{0},{{9}}}),decorrelate(block.rows,block.covariance));
    assert(update.posterior.covariance[0][0] <= 9);
}

void testPartySensitiveLocalPrecision() {
    // The same counted FP movement is more informative when its preference
    // pool is Greens than when it belongs to an unfamiliar independent. This
    // is evidence-quality weighting, not a rule favouring a swing's direction.
    auto compare = [](bool greens, double matches, double movement) {
        Observation row{{1,0,0},movement,.01};
        row.inferredFraction=1; row.unresolvedPreferenceFraction=.4;
        row.greensPreferenceFraction=greens ? .4 : 0;
        row.independentPreferenceFraction=greens ? 0 : .4;
        row.sharedMatchedUnits=100000; row.localMatchedUnits=matches;
        ObservationBlock block{{row},{{.01}}};
        allowForConversionUncertainty(block,.5); applyPartyTransfer(block,1);
        return prepare(withPartyTransfer({{0},{{9}}}),decorrelate(block.rows,block.covariance));
    };
    auto green=compare(true,0,8), independent=compare(false,0,8);
    assert(green.posterior.mean[0] > 6);
    assert(independent.posterior.mean[0] < 3);
    assert(green.posterior.covariance[0][0] < independent.posterior.covariance[0][0]);
    assert(compare(true,10,8).posterior.covariance[0][0] < green.posterior.covariance[0][0]);
    checkClose(compare(true,0,-8).posterior.mean[0],-green.posterior.mean[0]);

    // Keep different local voter pools distinct across categories. A measured
    // row has no exposure, and partial TCP smoothly removes the party pool.
    Observation a{{1,0,0},0,.01}, b=a;
    a.inferredFraction=b.inferredFraction=1;
    a.unresolvedPreferenceFraction=b.unresolvedPreferenceFraction=.4;
    a.greensPreferenceFraction=.4; b.independentPreferenceFraction=.4;
    a.sharedMatchedUnits=b.sharedMatchedUnits=100000;
    ObservationBlock mixed{{a,b},{{.01,0},{0,.01}}};
    allowForConversionUncertainty(mixed,.5);
    checkClose(mixed.rows[0].localConversionSd* mixed.rows[0].localConversionSd,1.6);
    checkClose(mixed.rows[1].localConversionSd* mixed.rows[1].localConversionSd,14);
    checkClose(mixed.covariance[0][1],mixed.rows[0].sharedConversionSd*mixed.rows[1].sharedConversionSd/.5);
    double previous=9;
    for (int i=0;i<=100;++i) {
        auto r=a; r.inferredFraction=1-i/100.;
        r.unresolvedPreferenceFraction=r.greensPreferenceFraction=.4*r.inferredFraction;
        ObservationBlock partial{{r},{{.01}}};
        allowForConversionUncertainty(partial,.5); applyPartyTransfer(partial,1);
        auto next=prepare(withPartyTransfer({{0},{{9}}}),decorrelate(partial.rows,partial.covariance));
        assert(next.posterior.covariance[0][0] <= previous+1e-10);
        previous=next.posterior.covariance[0][0];
    }
}

void testExactPartyTransferCovariance() {
    // Two fictional districts: verify that the small-block latent-state path
    // is exactly equivalent to a dense observation covariance across districts.
    Moments prior=withPartyTransfer({{0,1},{{9,2},{2,6}}});
    Observation a{{1,0,0,0},5,.2}, b{{0,1,0,0},-2,.3};
    a.inferredFraction=b.inferredFraction=1;
    a.unresolvedPreferenceFraction=b.unresolvedPreferenceFraction=.5;
    a.greensPreferenceFraction=.3; a.independentPreferenceFraction=.2;
    b.greensPreferenceFraction=.4; b.independentPreferenceFraction=.1;
    a.sharedMatchedUnits=b.sharedMatchedUnits=1000;
    ObservationBlock first{{a},{{.2}}}, second{{b},{{.3}}};
    allowForConversionUncertainty(first,.3); allowForConversionUncertainty(second,.7);
    applyPartyTransfer(first,2); applyPartyTransfer(second,2);
    auto rows=decorrelate(first.rows,first.covariance);
    auto more=decorrelate(second.rows,second.covariance); rows.insert(rows.end(),more.begin(),more.end());
    auto actual=prepare(prior,rows);
    Matrix H{first.rows[0].h,second.rows[0].h};
    auto cross=mappedCovariance(H,prior.covariance); // H*P*H'
    cross[0][0]+=first.covariance[0][0]; cross[1][1]+=second.covariance[0][0];
    checkClose(cross[0][1],2+.6*.8+1*.5); // baseline plus shared group covariance
    Matrix root; assert(factor(cross,root));
    Vector innovation{5,-3};
    for (std::size_t i=0;i<4;++i) {
        Vector ph{dot(prior.covariance[i],H[0]),dot(prior.covariance[i],H[1])};
        auto gain=covarianceSolve(root,ph);
        checkClose(actual.posterior.mean[i],prior.mean[i]+dot(gain,innovation));
        for (std::size_t j=0;j<4;++j)
            checkClose(actual.posterior.covariance[i][j],prior.covariance[i][j]
                -dot(gain,{dot(prior.covariance[j],H[0]),dot(prior.covariance[j],H[1])}));
    }
    std::reverse(rows.begin(),rows.end());
    auto reversed=prepare(prior,rows);
    for (std::size_t i=0;i<4;++i) checkClose(reversed.posterior.mean[i],actual.posterior.mean[i]);

    // Scenario draws use the same extra states and covariance as diagnostics.
    auto extension=prepareExtension(prior,2);
    Matrix seatRoot; assert(factor({{9,2},{2,6}},seatRoot));
    Accumulator samples;
    for (int axis=0;axis<6;++axis) for (double sign : {-1.,1.}) {
        Vector z(6); z[axis]=std::sqrt(6.)*sign;
        Vector seats{3*z[0],1+seatRoot[1][0]*z[0]+seatRoot[1][1]*z[1]};
        auto state=extend(extension,seats,[&](std::size_t i){return z[2+i];});
        samples.add(condition(actual,state,[&](std::size_t i){return z[4+i];}));
    }
    auto moments=samples.finish();
    for (std::size_t i=0;i<4;++i) {
        checkClose(moments.mean[i],actual.posterior.mean[i]);
        for (std::size_t j=0;j<4;++j) checkClose(moments.covariance[i][j],actual.posterior.covariance[i][j]);
    }
}

void testExternallyCalibratedFactors() {
    // A wildly surprising seat result cannot teach an external flow error.
    // Conditional uncertainty remains shared across seats, not thrown away.
    Moments prior{{0,1,.3,-.2},{{9,2,0,0},{2,6,0,0},{0,0,.8,-.1},{0,0,-.1,.7}}};
    std::vector<Observation> rows{{{1,0,.8,.2},10,.5},{{0,1,.5,1},-5,.7}};
    auto result=prepareWithExternalFactors(prior,rows,2);
    for (std::size_t i=2;i<4;++i) {
        checkClose(result.posterior.mean[i],prior.mean[i]);
        for (std::size_t j=2;j<4;++j) checkClose(result.posterior.covariance[i][j],prior.covariance[i][j]);
    }
    auto changed=prior;changed.mean[0]=-30;
    auto other=prepareWithExternalFactors(changed,rows,2);
    checkClose(other.posterior.mean[2],.3);
    checkClose(other.posterior.mean[3],-.2);
    // Dense conditional calculation: K=P H'/(H P H'+R), with factor
    // uncertainty propagated AFTER computing this gain, not used to weaken it.
    Matrix seatCov{{9,2},{2,6}}, S{{9.5,2},{2,6.7}},root;
    assert(factor(S,root));
    Matrix K{covarianceSolve(root,{9,2}),covarianceSolve(root,{2,6})};
    Vector residual{10-.8*.3-.2*(-.2),-6-.5*.3-1*(-.2)};
    Matrix F{{.8,.2},{.5,1}}, B(2,Vector(2));
    for (std::size_t i=0;i<2;++i) {
        checkClose(result.posterior.mean[i],prior.mean[i]+dot(K[i],residual));
        for (std::size_t j=0;j<2;++j) for (std::size_t k=0;k<2;++k) B[i][j]+=K[i][k]*F[k][j];
    }
    for (std::size_t i=0;i<2;++i) for (std::size_t j=0;j<2;++j) {
        double covariance=seatCov[i][j]-dot(K[i],seatCov[j]);
        for (std::size_t a=0;a<2;++a) for (std::size_t b=0;b<2;++b)
            covariance+=B[i][a]*prior.covariance[2+a][2+b]*B[j][b];
        checkClose(result.posterior.covariance[i][j],covariance);
    }
    std::reverse(rows.begin(),rows.end());
    auto reversed=prepareWithExternalFactors(prior,rows,2);
    for (std::size_t i=0;i<4;++i) {
        checkClose(result.posterior.mean[i],reversed.posterior.mean[i]);
        for (std::size_t j=0;j<4;++j) checkClose(result.posterior.covariance[i][j],reversed.posterior.covariance[i][j]);
    }
    auto extension=prepareExtension(prior,2);
    Matrix seatRoot;assert(factor(seatCov,seatRoot));
    Accumulator samples;
    for (int axis=0;axis<6;++axis) for (double sign : {-1.,1.}) {
        Vector z(6);z[axis]=std::sqrt(6.)*sign;
        auto state=extend(extension,{3*z[0],1+seatRoot[1][0]*z[0]+seatRoot[1][1]*z[1]},
            [&](std::size_t i){return z[2+i];});
        samples.add(condition(result,state,[&](std::size_t i){return z[4+i];}));
    }
    auto actual=samples.finish();
    for (std::size_t i=0;i<4;++i) {
        checkClose(result.posterior.mean[i],actual.mean[i]);
        for (std::size_t j=0;j<4;++j) checkClose(result.posterior.covariance[i][j],actual.covariance[i][j]);
    }
    auto none=prepareWithExternalFactors(prior,{},2);
    assert(none.posterior.mean==prior.mean && none.posterior.covariance==prior.covariance);
}

void testCategoryBaselineProvenanceAndDirectCounts() {
    CategoryHistory missing;
    assert(missing.source() == BaselineSource::Unavailable);
    missing.synthetic = true;
    assert(missing.source() == BaselineSource::Unavailable); // A marker cannot invent votes.
    CategoryHistory actual{40,100,false}, synthetic{40,100,true};
    assert(actual.source() == BaselineSource::Historical);
    assert(synthetic.source() == BaselineSource::Synthetic);

    // A completed 100-vote category with 10 Labor votes in a 10,000-vote
    // seat changes its mean by only 0.4 points. It cannot teach another seat
    // that Labor has lost 40 points; no observation enters the joint update.
    DirectVotes mobile{100,10};
    Moments prior{{0,0},{{16,8},{8,16}}};
    auto unchanged = prepare(prior,{});
    assert(unchanged.posterior.mean == prior.mean);
    checkClose(mobile.centre(50,10000),49.6);
    checkClose(share(unchanged.posterior.mean[1]),50);
    for (double p : {1.,25.,50.,75.,99.})
        checkClose(mobile.centre(p,100),10); // Every ballot known: exact result.
    DirectVotes partial{100,10,50,30,4}; // 50 measured plus 50 pending preferences.
    checkClose(partial.centre(50,1000),49);
    checkClose(partial.shareAt(50,1000,40),48);
    checkClose(partial.shareAt(50,1000,80),50);
    // Unreported ballots retain the prior and explicit zero received votes
    // have no effect. An estimate for pending preferences is not a fixed count.
    checkClose(DirectVotes{}.centre(63,1000),63);
}

void testDirectPendingCountEndpoints() {
    // Regression for a one-vote FP recheck before the corresponding TCP update:
    // the percentage round trip used to invent a denominator just below one.
    auto received = receivedComparison(144,143,73,0.,1.,false);
    assert(received);
    assert(received->votes*received->inferredFraction < 1);
    DirectVotes direct;
    checkClose(direct.add(*received,143,73),1,0);
    checkClose(direct.inferredShare(),100,0);
    assert(std::isfinite(conversionShareJacobian(direct.inferredShare())));
    checkClose(direct.centre(50,144),100.*74/144);

    // Exercise both endpoints and mixtures of completed/partial units. Pending
    // votes are exact count differences; they never acquire fake preferences
    // from OPV exhaustion or from a fully measured count.
    for (int total = 8; total <= 10000; ++total) for (int gap : {1,2,7}) {
        for (double pendingFirst : {0.,double(gap)}) {
            DirectVotes account;
            auto partial = receivedComparison(total,total-gap,0,0.,pendingFirst,false);
            checkClose(account.add(*partial,total-gap,0),gap,0);
            checkClose(account.inferredShare(),pendingFirst == 0 ? 0 : 100,0);
            assert(std::isfinite(conversionShareJacobian(account.inferredShare())));
        }
    }
    auto exhausted = receivedComparison(144,143,73,0.,{},true);
    DirectVotes opv;
    checkClose(opv.add(*exhausted,143,73),0,0);
    checkClose(opv.inferredVotes,0,0);
    checkClose(opv.centre(50,143),100.*73/143);
    DirectVotes mixed;
    mixed.add(*received,143,73);
    mixed.add(*receivedComparison(114,111,52,0.,2.,false),111,52);
    checkClose(mixed.inferredVotes,4,0);
    checkClose(mixed.inferredShare(),75,0);
    auto bad=*received; bad.inferredFirst=2;
    bool rejected=false;
    try { mixed.add(bad,143,73); } catch (std::logic_error const&) { rejected=true; }
    assert(rejected); // Preserve the guard for actual inconsistent accounts.
}

void testSyntheticBaselineUncertaintySurvivesCompletion() {
    Observation a; a.h={1};a.value=5;a.variance=.0001;a.category=1;
    Observation b=a;
    auto historic=observationBlock({a,b},{{},{ }},{});
    a.syntheticBaselineSd=b.syntheticBaselineSd=SyntheticBaselineSd;
    auto synthetic=observationBlock({a,b},{{},{ }},{});
    checkClose(synthetic.covariance[0][1],16);
    // Two completed information groups cannot count the same comparison twice.
    auto real=prepare({{0},{{16}}},decorrelate(historic.rows,historic.covariance));
    auto estimated=prepare({{0},{{16}}},decorrelate(synthetic.rows,synthetic.covariance));
    assert(estimated.posterior.mean[0] < real.posterior.mean[0]);
    assert(estimated.posterior.covariance[0][0] > 7.99);

    // Shared baseline error is external: new seat counts must not declare the
    // synthetic historical split accurate merely because they disagree with it.
    auto prior=withSyntheticBaselines({{0,0},{{16,4},{4,16}}},1);
    a.h={1,0,SyntheticBaselineSharedSd};b.h={0,1,SyntheticBaselineSharedSd};
    a.variance=b.variance=16;
    auto result=prepareWithExternalFactors(prior,{a,b},2);
    checkClose(result.posterior.mean[2],0);
    checkClose(result.posterior.covariance[2][2],1);
    assert(result.posterior.covariance[0][1] > 1);
}

void testUnifiedCategoryReceivedAccount() {
    // Caloundra at 22:41: measured Beerwah/Baringa, plus Caloundra/CBD
    // primaries awaiting preferences. The deliberately conflicting comparison
    // means are allowed to guide missing places, never the received population.
    CategoryVoteAccount votes;
    votes.add(9075,9075,4894,0,0,45.49,0,0,0);
    votes.add(10611,10611,4421.1696964336984,10611,4421.1696964336984,
        45.49,1486./10611,654./10611,93./10611);
    Observation measured{{1,0,0},15,20}, inferred{{1,0,0},-15,20};
    measured.seat=inferred.seat=0;
    inferred.fpDerivedGroup=true;
    Observation pending;
    pending.inferredFraction=1;
    pending.unresolvedPreferenceFraction=1486./10611;
    pending.greensPreferenceFraction=654./10611;
    pending.independentPreferenceFraction=93./10611;
    pending.localMatchedUnits=3.12888;
    pending.sharedMatchedUnits=323.607;
    pending.conversionJacobian=conversionShareJacobian(100*votes.pendingFirst/votes.pending);
    prepareConversionScales(pending);
    auto estimate=unifiedCategoryObservation(votes,{measured,inferred},{{20,0},{0,20}},pending,0,45.49,1);
    checkClose(estimate.categoryEstimate,47.31875290274154);
    checkClose(estimate.receivedFirstVotes,9315.169696433699);
    checkClose(estimate.remainingVotes,0);
    checkClose(estimate.h[1],0);checkClose(estimate.h[2],0);
    checkClose(estimate.variance,1e-8);
    assert(estimate.localConversionSd > 0);
    bool pooledAgain=false;
    try { auto copy=estimate;prepareConversionScales(copy); }
    catch (std::logic_error const&) { pooledAgain=true; }
    assert(pooledAgain);
    // Even extreme changes in source selection and their historical quality
    // cannot move received votes when no places remain. Preference uncertainty
    // remains on its own actual ballot population, not on the measured votes.
    auto alternate=unifiedCategoryObservation(votes,{measured,inferred},{{2000,0},{0,1}},pending,0,45.49,1);
    checkClose(alternate.value,estimate.value);
    checkClose(alternate.localConversionSd,estimate.localConversionSd);
    checkClose(alternate.sharedConversionSd,estimate.sharedConversionSd);

    // The next TCP batch equal to its prediction replaces, rather than adds to,
    // its inferred allocation. All-known results have no conversion exposure.
    CategoryVoteAccount finalVotes;
    finalVotes.add(19686,19686,votes.firstVotes,0,0,45.49,0,0,0);
    auto final=unifiedCategoryObservation(finalVotes,{measured},{{20}},Observation{},0,45.49,1);
    checkClose(final.categoryEstimate,estimate.categoryEstimate);
    checkClose(final.localConversionSd,0);checkClose(final.sharedConversionSd,0);
    checkClose(final.greensTransferSd,0);checkClose(final.independentTransferSd,0);
    // Preserve the existing distinction between exact own counts and uncertain
    // transfer of a small remote/mobile category's swing to the wider seat.
    measured.comparisonVarianceFloor=36;
    auto sparse=unifiedCategoryObservation(finalVotes,{measured},{{20}},Observation{},0,45.49,1);
    checkClose(sparse.categoryEstimate,estimate.categoryEstimate);
    checkClose(sparse.variance,36);
}

void testUnifiedCategoryPreservesMeasuredInformation() {
    // Ryan's motivating failure: FP-only information must not assign conversion
    // error to measured TCP. Here a newly received 1,000-vote booth has exactly
    // the expected TPP. It replaces an uncertain unreported place; the existing
    // measured 600/1,000 account is unchanged. Unlike the former merged row,
    // its precision remains available for predicting the unreported population.
    CategoryVoteAccount early, later;
    early.add(1000,1000,600,0,0,50,0,0,0);
    early.add(9000,0,0,0,0,50,0,0,0);
    later.add(1000,1000,600,0,0,50,0,0,0);
    later.add(1000,1000,500,1000,500,50,.2,.1,0);
    later.add(8000,0,0,0,0,50,0,0,0);
    Observation measured{{1,0,0},0,25}, inferred{{1,0,0},0,25};
    measured.seat=inferred.seat=0;
    inferred.fpDerivedGroup=true;inferred.greensLocalConversionSd=2;
    Observation pending;pending.greensLocalConversionSd=2;
    auto before=unifiedCategoryObservation(early,{measured},{{25}},Observation{},0,50,1);
    auto after=unifiedCategoryObservation(later,{measured,inferred},{{25,0},{0,29}},pending,0,50,1);
    checkClose(before.categoryEstimate,51);checkClose(after.categoryEstimate,51);
    checkClose(early.firstVotes,600);checkClose(later.firstVotes,1100);
    assert(after.variance+std::pow(after.localConversionSd,2) < before.variance);
    // The unknown-place precision never gets worse simply from an additional
    // source: correlated FP error cannot contaminate the measured comparison.
    for (double extra : {0.,1.,100.,1000000.}) {
        auto weights=futureComparisonWeights({{25,0},{0,25+extra}});
        double variance=weights[0]*weights[0]*25+weights[1]*weights[1]*(25+extra);
        assert(variance <= 25+1e-10);
    }
    auto correlated=futureComparisonWeights({{25,20},{20,100}});
    checkClose(correlated[0],80./85);
    checkClose(correlated[0]+correlated[1],1);
    auto redundant=futureComparisonWeights({{25,25},{25,25}});
    checkClose(redundant[0]+redundant[1],1);
}

void testUnifiedCategoryPartialAndUnreportedCounts() {
    // One pending vote and small downward/changed candidate revisions use the
    // effective received account supplied by recovery. No fractional inversion
    // invents negative pending quantities. The category helper itself does not
    // decide whether a source revision should be accepted.
    CategoryVoteAccount partial;
    partial.add(2004,2004,1200.4,1,.4,50,.3,.2,0);
    checkClose(partial.pending,1);checkClose(partial.firstVotes,1200.4);
    CategoryVoteAccount noCount;
    noCount.add(10000,0,0,0,0,55,0,0,0);
    checkClose(noCount.meanShare(0),55);
    checkClose(noCount.meanShare(3),share(transform(55)+3));
    // Explicitly reduced scenario counts are inputs, not an extra future pool.
    CategoryVoteAccount revised;
    revised.add(1997,1997,1197,0,0,50,0,0,0);
    checkClose(revised.remaining,0);checkClose(revised.expected,1997);
    Observation comparison{{1,0,0},0,25};comparison.seat=0;
    auto clean=unifiedCategoryObservation(revised,{comparison},{{25}},Observation{},0,50,1);
    revised.revisionVariance=25;
    auto correction=unifiedCategoryObservation(revised,{comparison},{{25}},Observation{},0,50,1);
    checkClose(correction.categoryEstimate,clean.categoryEstimate);
    assert(correction.variance > clean.variance);
    // OPV callers supply continuing ballots. Already exhausted FP ballots must
    // not be reintroduced into the TPP account's denominator.
    CategoryVoteAccount continuing;
    continuing.add(800,600,350,0,0,50,0,0,0);
    checkClose(continuing.meanShare(0),56.25);
}

void testParallelCoalitionTcpAccounts() {
    using namespace LiveCoalitionTcp;
    using enum SourceGroup;
    auto odds = LivePartialCount::logOdds;
    auto centre = [](std::size_t) { return 0.; };
    std::array<double,3> shares{40,20,30};
    std::vector<Source> fp{{Labor,40,0},{Liberal,20,odds(.2)},
        {National,30,odds(.2)},{Other,10,odds(.7)}};
    Booth measured{0,{},{}};
    measured.pairs[0] = {100,62,{},{}};
    measured.pairs[1].pending = fp;
    LiveCoalitionTcp::Observation old{0,0,{{National,30,odds(.2)},{Other,10,odds(.7)}},40,22,1};
    auto prior = LiveCoalitionTcp::prepare({measured},{});
    auto trained = LiveCoalitionTcp::prepare({measured},{old});
    auto liberal = trained.draw(0,100,shares,centre);
    checkClose(liberal.labor,62);
    checkClose(liberal.counted,100);
    auto national = trained.draw(1,100,shares,centre);
    assert(!pendingBenchmark(trained,0,0));
    auto benchmark = pendingBenchmark(trained,0,1).value();
    checkClose(benchmark.total,100);
    checkClose(benchmark.labor,national.labor);
    checkClose(national.counted,0);
    assert(national.labor > prior.draw(1,100,shares,centre).labor);
    assert(national.labor < liberal.labor);

    // An empty replacement contributes neither a count nor a fitted
    // observation. The old Liberal tally can be supplied by history.
    Counts primaries{{0,40},{1,20},{10,30},{7,10}};
    checkClose(referenceOpponent({{0,0},{10,0}},false,10),1);
    checkClose(referenceOpponent({{0,0},{1,0}},true,10),10);
    checkClose(referenceOpponent({{0,0},{10,0}},true,10),10);
    checkClose(referenceOpponent({{0,62},{1,38}},true,10),1);
    measured.pairs[1] = {100,54,{},{}};
    LiveCoalitionTcp::Observation replacement{0,1,{{Liberal,20,odds(.2)},{Other,10,odds(.7)}},30,14,1};
    auto both = LiveCoalitionTcp::prepare({measured},{old,replacement});
    auto extreme = [](std::size_t) { return 20.; };
    checkClose(both.draw(0,100,shares,extreme).labor,62);
    checkClose(both.draw(1,100,shares,extreme).labor,54);

    // A partial count holds its own 60 TCP ballots. Reserve a feasible
    // subset of the FP mix even if the matched FP batch is unavailable.
    auto pending = remainingPrimaries(primaries,{{0,30},{10,30}},nullptr,10);
    checkClose(pending.at(0),20);
    checkClose(pending.at(1),20./3);
    checkClose(pending.at(10),10);
    checkClose(pending.at(7),10./3);
    Counts earlier{{0,25},{1,15},{10,15},{7,5}};
    auto exact = remainingPrimaries(primaries,{{0,30},{10,30}},&earlier,10);
    checkClose(exact.at(0),15);
    checkClose(exact.at(1),5);
    checkClose(exact.at(10),15);
    checkClose(exact.at(7),5);

    // Both estimates receive the same future primary pools and apply each
    // excluded partner's leakage to its own votes.
    Booth newVoters{0,fp,{}};
    auto future = LiveCoalitionTcp::prepare({newVoters},{});
    checkClose(future.draw(0,100,shares,centre).labor,53);
    checkClose(future.draw(1,100,shares,centre).labor,51);
}

void testFixedCoalitionOpponent() {
    using namespace LiveCoalitionTcp;
    using enum SourceGroup;
    using CoalitionPreference::historicalNational;
    assert(!historicalNational(true,true,false,10,30,true));
    assert(historicalNational(true,false,true,30,10,false));
    assert(!historicalNational(false,true,false,24,15,true));
    assert(historicalNational(false,false,false,0,0,true));
    auto normal = [](std::size_t) { return 0.; };
    auto odds = LivePartialCount::logOdds;
    CoalitionPreference::Scenario scenario;
    scenario.priorFp = {{0,40},{1,20},{10,30},{7,10}};
    scenario.rates = {{7,.7},{-1,.5}};
    scenario.leakage = {.3,.2,false};
    auto project = [&](auto const& fp,double reference) {
        return CoalitionPreference::projectPrimaries(scenario,fp,10,reference,-1);
    };
    checkClose(CoalitionPreference::feasibleLeakage(.2,30,10,3),.1);
    checkClose(CoalitionPreference::feasibleLeakage(.2,30,10,19),.3);
    checkClose(CoalitionPreference::feasibleLeakage(.2,30,10,10),.2);
    auto baseLeak = CoalitionPreference::sample(false,0,0);
    auto liberalShock = CoalitionPreference::sample(false,1,0);
    auto nationalShock = CoalitionPreference::sample(false,0,1);
    checkClose(baseLeak.liberal,.2);
    checkClose(baseLeak.national,.2);
    assert(liberalShock.liberal > baseLeak.liberal && liberalShock.national == baseLeak.national);
    assert(nationalShock.national > nationalShock.liberal && nationalShock.liberal > baseLeak.liberal);
    auto fp = scenario.priorFp;
    scenario.results = project(fp,53.);
    checkClose(scenario.results.labor[0],53);
    checkClose(scenario.results.labor[1],53);
    scenario.leakage.liberal = .1;
    checkClose(project(fp,53).labor[0],53);
    checkClose(project(fp,53).labor[1],49);
    scenario.leakage.nationalReference = true;
    checkClose(project(fp,49).labor[0],53);
    checkClose(project(fp,49).labor[1],49);
    fp[10] -= 2; fp[7] += 2;
    checkClose(project(fp,49).labor[0],54);
    checkClose(project(fp,49).labor[1],50.4);
    fp = scenario.priorFp;
    scenario.results = project(fp,49);
    std::vector<Source> sources{{Labor,40,0,0},{Liberal,20,odds(.2),1},
        {National,30,odds(.2),10},{Other,10,odds(.7),7}};
    Booth booth{0,{},{}};
    for (auto& pair : booth.pairs) pair.pending = sources;
    auto empty = prepare({booth},{});
    empty.countedFp = fp;
    auto before = scenario.results.labor;
    empty.update(scenario,fp,10,-1,100,normal);
    assert(before == scenario.results.labor);
    auto regional = scenario;
    empty.broadLogOdds = std::log(2.);
    empty.update(regional,fp,10,-1,100,normal);
    for (size_t p = 0; p < 2; ++p) checkClose(regional.results.labor[p]-before[p],10.*(1.4/1.7-.7));
    auto districtEvidence = scenario;
    empty.broadLogOdds = 0.;
    empty.update(districtEvidence,fp,10,-1,100,normal,{},{{7,std::log(2.)}});
    for (size_t p = 0; p < 2; ++p) checkClose(districtEvidence.results.labor[p],regional.results.labor[p]);
    // Empty feed labels and the first partner's withdrawal leave its
    // retained positive count in its own account. New NAT evidence can fill
    // that account without spending the original LIB ballots twice.
    booth.pairs[0] = {100,59,{},{}};
    auto libCount = prepare({booth},{{0,0,{sources[2],sources[3]},40,19,1}});
    libCount.countedFp = fp;
    libCount.update(scenario,fp,10,-1,100,normal);
    checkClose(scenario.results.labor[0],59);
    assert(scenario.results.counted[0] && !scenario.results.counted[1]);
    assert(scenario.results.labor[1] > before[1]);
    booth.pairs[1] = {100,47,{},{}};
    auto both = prepare({booth},{});
    both.countedFp = fp;
    both.update(scenario,fp,10,-1,100,normal);
    checkClose(scenario.results.labor[0],59);
    checkClose(scenario.results.labor[1],47);
    // Revising three counted ballots towards Labor against Liberal cannot
    // also change the count against the National candidate.
    both.update(scenario,fp,10,-1,100,normal,{3,0});
    checkClose(scenario.results.labor[0],62);
    checkClose(scenario.results.labor[1],47);
    assert(scenario.results.counted[0] && scenario.results.counted[1]);
}

void testUncertaintyAcrossCoalitionHandover() {
    using namespace LiveCoalitionTcp;
    using enum SourceGroup;
    auto odds = LivePartialCount::logOdds;
    CoalitionPreference::Scenario scenario;
    scenario.priorFp = {{0,35},{1,10},{10,30},{7,25}};
    scenario.rates = {{7,.6},{-1,.5}};
    auto fp = scenario.priorFp;
    auto project = [&](auto& draw) {
        double reference = draw.leakage.nationalReference ? 52. : 56.;
        draw.results = CoalitionPreference::projectPrimaries(draw,fp,10,reference,-1);
    };
    // Hold leakage and primaries fixed. A one-SD preference difference
    // must vary only the counterfactual, in either historical orientation.
    scenario.opponentDifference = CoalitionPreference::OpponentDifferenceSd;
    for (bool refNat : {false,true}) {
        scenario.leakage.nationalReference = refNat;
        project(scenario);
        checkClose(scenario.results.labor[refNat],refNat ? 52. : 56.);
        assert(refNat ? scenario.results.labor[0] < 55. : scenario.results.labor[1] > 53.);
    }
    scenario.leakage.nationalReference = false;
    project(scenario);
    auto zero = [](std::uint64_t) { return 0.; };
    std::vector<Source> voters{{Labor,35,0,0},{Liberal,10,odds(.2),1},
        {National,30,odds(.2),10},{Other,25,odds(.6),7}};
    Booth ordinary{0,{},{}}, early{1,{},{}};
    ordinary.sourceId = 17; early.sourceId = 39;
    for (auto* booth : {&ordinary,&early}) {
        booth->minorPrimaries[7] = 25;
        for (auto& pair : booth->pairs) pair.pending = voters;
    }
    ordinary.pairs[0] = {100,56,{},{}};
    LiveCoalitionTcp::Observation lib{0,0,{voters[2],voters[3]},55,21,1};
    auto stillLiberal = prepare({ordinary,early},{lib},false);
    auto update = [&](LiveCoalitionTcp::Prepared const& model, double difference, auto normal) {
        auto draw = scenario;
        draw.opponentDifference = difference;
        project(draw);
        model.update(draw,fp,10,-1,200,normal);
        return draw.results;
    };
    // The old 100 ballots measure their expected split. Replaying
    // them from history cannot resolve the other matchup's uncertainty.
    double const sd = CoalitionPreference::OpponentDifferenceSd;
    auto high = update(stillLiberal,sd,zero), low = update(stillLiberal,-sd,zero);
    checkClose(high.labor[0],low.labor[0]);
    checkClose(high.labor[1],scenario.results.labor[1],.1); // half-ballot smoothing of the small batch
    double const oldWidth = high.labor[1]-low.labor[1];
    assert(oldWidth > 4.);
    // The same category or booth draw must act on every pending voter
    // there and on the observation predicting its transfers. A leaning
    // ordinary booth implies a different preference rate across the district
    // than a representative one, even with the same published count.
    for (auto key : { (1ULL<<32), (3ULL<<32)+17 }) {
        auto lean = [=](std::uint64_t term) { return term == key ? 1. : 0.; };
        auto geography = drawGeographicFlows(stillLiberal,lean);
        checkClose((geography.rate(7,.6,0)+geography.rate(7,.6,1))*.5,.6);
        auto varied = update(stillLiberal,sd,lean);
        assert(varied.labor[0] < high.labor[0] && varied.labor[1] < high.labor[1]);
    }
    // A newly measured NAT batch constrains both the count already in
    // hand and the remaining transfer rates. At completion its sampled
    // result must equal the actual count even under extreme flow draws.
    early.pairs[1] = {100,52,{},{}};
    LiveCoalitionTcp::Observation nat{1,1,{voters[1],voters[3]},35,17,1};
    auto partial = prepare({ordinary,early},{lib,nat},false);
    auto highPartial = update(partial,sd,zero), lowPartial = update(partial,-sd,zero);
    assert(highPartial.counted[1] && !high.counted[1]);
    assert(highPartial.labor[1] > lowPartial.labor[1] && highPartial.labor[1]-lowPartial.labor[1] < oldWidth*.5);
    ordinary.pairs[1] = {100,48,{},{}};
    auto complete = prepare({ordinary,early},{lib,nat},false);
    checkClose(update(complete,sd,zero).labor[1],50.);
    checkClose(update(complete,-sd,[](std::uint64_t) {return -2.;}).labor[1],50.);
}

int main() {
    testUncertaintyAcrossCoalitionHandover();
    testFixedCoalitionOpponent();
    testParallelCoalitionTcpAccounts();
    testUnifiedCategoryReceivedAccount();
    testUnifiedCategoryPreservesMeasuredInformation();
    testUnifiedCategoryPartialAndUnreportedCounts();
    testCategoryBaselineProvenanceAndDirectCounts();
    testDirectPendingCountEndpoints();
    testSyntheticBaselineUncertaintySurvivesCompletion();
    testExternallyCalibratedFactors();
    testPartySensitiveLocalPrecision();
    testExactPartyTransferCovariance();
    testPartyTransferUncertainty();
    testCountScaleAccounting();
    testInferredReferenceAlignment();
    testAbsolutePendingPreferenceAllocation();
    testGroupedChannels();
    testBudgetAndCorrelatedDraws();
    testLocalCancellationAndCompletion();
    testRegionalMissDoesNotIdentifyUnseenPostals();
    testInferredPrecision();
    testPooledPreferenceEvidence();
    testReportingOrderProgress();
    testCompletionReportingOrder();
    testSharedReportingOrderConditioning();
    testSparseSampleUncertainty();
    testSourcePartitionKeepsCommonSampleProgress();
    testComparisonCompletionCurve();
    testComparisonCompletionAccounting();
    testPartialPreferenceInformationPartition();
    testSmallCompletedCategoryPrecision();
    testPersistentSparseComparison();
    testConversionBudget();
    testUncertaintyOnlyUpdate();
    testMatchedConversionPrecision();
    testPreferencePoolScale();
    testMeasuredLocationsRemainInformative();
    std::cout << "Live TPP composition tests passed.\n";
}
