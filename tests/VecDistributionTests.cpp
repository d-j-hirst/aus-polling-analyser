// Exercise the handover from the dated website archive to the live feed's
// candidate IDs. No network, project, or simulated election is required.
#include "../LiveDistrictDistribution.h"
#include <cassert>

int main() {
    using nlohmann::json;
    Results2::Election feed("2026vic");
    feed.seats[7].name = "Example";
    feed.liveCandidateRosters[7] = {10, 20, 30};
    feed.candidates[10].name = "Anna North";
    feed.candidates[20].name = "Sam East";
    feed.candidates[30].name = "Alex West";
    for (auto [id, code] : std::map<int, std::string>{{10,"ONP"}, {20,"NAT"}, {30,"ALP"}}) {
        feed.candidates[id].party = id;
        feed.parties[id].shortCode = code;
    }
    json fp{{"fp", {{"NORTH, Anna", 5}, {"EAST, Sam", 4}, {"WEST, Alex", 2}}},
            {"finalists", json::array()}, {"tcp", json::object()}};
    json pair = fp;
    pair["finalists"] = {"EAST, Sam", "NORTH, Anna"};
    json full = pair;
    full["tcp"] = {{"EAST, Sam", 6}, {"NORTH, Anna", 5}};
    json history = json::array();
    auto add = [&](std::string time, json facts) {
        history.push_back({{"available_at","2026-12-09T" + time + "Z"}, {"result",facts}});
    };
    add("01:00:00.123", fp);
    add("01:10:00", pair);
    add("01:30:00", full);
    auto withTpp = full;
    withTpp["tpp"] = {{"EAST, Sam",7},{"WEST, Alex",4}};
    add("01:32:00", withTpp);
    withTpp["tpp"]["EAST, Sam"] = 6; // One ballot short.
    add("01:34:00", withTpp);
    withTpp["tpp"] = full["tcp"]; // NAT vs ON is a different question.
    add("01:36:00", withTpp);
    add("01:40:00", nullptr);
    auto at = [&](std::string time, bool valid = true) {
        auto election = feed;
        json doc{{"election","2026vic"},{"schema",1},{"districts",{{"Example",history}}}};
        auto issues = LiveDistrictDistribution::apply(election, doc, "2026vic", "2026-12-09T" + time, "vic");
        assert(issues.empty() == valid);
        return election.seats.at(7);
    };
    assert(!at("12:00:00.122").distributionInProgress);
    auto first = at("12:00:00.123");
    assert(first.distributionInProgress->fp.at(10) == 5 && !first.distributionInProgress->finalists);
    auto second = at("12:15:00");
    assert(second.distributionInProgress->finalists && !second.finalResult && second.distributionInProgress->tcp.empty());
    auto last = at("12:30:00");
    assert(last.finalResult->tcp.at(20) == 6 && last.finalResult->winner == 20 && !last.distributionInProgress);
    assert(last.finalResult->tpp.empty());
    auto measured = at("12:32:00").finalResult;
    assert(measured->tpp.at(1) == 4 && measured->tpp.at(2) == 7);
    assert(measured->tcp == last.finalResult->tcp && measured->winner == last.finalResult->winner);
    for (auto time : {"12:34:00", "12:36:00"}) {
        auto separateInvalid = at(time, false).finalResult;
        assert(separateInvalid && separateInvalid->tpp.empty() && separateInvalid->tcp == last.finalResult->tcp);
    }
    assert(!at("12:41:00").finalResult && !at("12:41:00").distributionInProgress);
    full["tcp"]["EAST, Sam"] = 12;
    add("01:45:00",full);
    assert(!at("12:45:00",false).finalResult);
    fp["fp"].erase("WEST, Alex");
    add("01:50:00",fp);
    assert(!at("12:50:00",false).distributionInProgress);
    feed.liveCandidateRosters[7].insert(40);
    feed.candidates[40].name="Robin South";
    fp["fp"]={{"Anna North",5},{"Sam East",4},{"Alex West",2},{"Robin South",0}};
    fp["stages"]=json::array({{{"Anna North",6},{"Sam East",4},{"Robin South",1}}});
    fp["next_excluded"]="Robin South";
    auto progressive=LiveDistrictDistribution::match(fp,feed.liveCandidateRosters.at(7),feed);
    assert(progressive.stages.size()==1 && progressive.stages[0].at(40)==1 && progressive.nextExcluded==40);
    fp["stages"][0]["Anna North"]=4;
    fp["stages"][0]["Sam East"]=6;
    try { LiveDistrictDistribution::match(fp,feed.liveCandidateRosters.at(7),feed); assert(false); }
    catch (std::invalid_argument const&) {}
}
