# Queensland 2024 live replay

This package prepares the 2024 Queensland election for diagnostic live replays.
It supplies the current ballot roster, comparable 2020 booth accounts and a
turnout prior using information available before counting. Received captures,
prepared turnout samples and replay outputs remain private operator files.

## Candidates and count accounts

All 525 candidates across 93 districts are checked against ECQ's roster. The
authored seat file retains its pre-election margins and campaign assumptions.
Running-party lists include the number of independent and unmodelled minor
candidates: for example, `OTH**` represents three candidates. Candidate-name
entries identify representatives of modelled parties; listing a low-profile
independent on the ballot does not create a prominent-independent prior.

Queensland's LNP is one party. There is no separate Liberal/National split or
National candidacy probability to configure. Existing independent-incumbent
and prominent-candidate settings are retained.

The ECQ reader prefers official rechecks once they cover a comparable number
of votes, retaining fuller preliminary accounts while the rechecks are still
partial. Both rounds are available in the current source, so this selection
also works when starting a replay midway through rechecking. They are never
added together.

A recheck is clearly smaller when the shortfall exceeds the shared allowance
of the greater of 10 votes or 5% of the official count. For example, an official
batch of 10 FP votes does not replace 3,552 preliminary votes. A larger downward
correction can nevertheless replace the preliminary account once official FP
and TCP reconcile within that allowance, identify the complete ballot and two
finalists, and respect the finalists' primary counts. This also allows an
explicit, reconciled correction to zero.

FP and TCP can catch up separately. A new TCP pairing is a different account
and is not held merely because it has fewer votes than the old pairing. The
official distribution's two-candidate account remains usable when the indicative
round disappears. Empty placeholders remain unavailable; malformed records
continue through normal input recovery. The shared recovery checks reconcile
the selected accounts after round selection.

Physical ordinary, early and mobile booths are counted once. Early absents,
election-day absents, postals, in-person declarations and telephone votes are
separate category accounts. Early absents use the same category in both years.
The two telephone service labels contribute to one telephone account.

The private preload adds Mackay City from ECQ's updated pre-election venue
list, without importing any counted votes. The older preload omitted it.
Historical parties keep their affiliation even when absent from the current
ballot. The 2020 booth history uses official first preferences and available
final two-candidate accounts from [ECQ's final archive](https://resultsdata.elections.qld.gov.au/XMLData/publicResults_State2020_aurukun2020_Final.zip).
Missing historical TCP accounts are left missing.

## Turnout assumptions

The maintained `2024qld/earlier_only` preset uses earlier elections to estimate
turnout and formality variation. Current enrolment and venue identities come
from the preload; previous resident vote counts divide the starting allowance
between districts and categories.

The statewide controls are 1,620,434 early votes cast and 692,180 postal ballots
dispatched, reported in the [election-day early-voting summary](https://antonygreen.com.au/early-voting-and-how-tonights-queensland-election-night-count-might-unfold/).
The early control covers ordinary early booths and early absents together, but
these retain separate live records and uncertain shares of that total.

The 2020 ratio of formal early votes to early votes issued is
1,235,086 / 1,288,696 = 0.95840. Applying it gives an initial expectation of
about 1,553,024 formal early votes. This is a starting estimate, not a fixed
total: with only one comparable election, the common uncertainty has a standard
deviation of 10% of that expectation. District allocation retains a further
20% relative uncertainty. The postal conversion factor is 0.77109, giving
about 533,731 expected formal postal votes, also with broad conversion and
district-allocation uncertainty.

Mobile polling was cancelled in 2020. Its zero counts therefore do not define
the expected size of the resumed 2024 service. Mobile allowances use 2017
district counts, with a statewide fallback where necessary; these are marked
as unmatched estimates. Other matched venues use their previous size, and new
venues use the district median for their kind of booth.

The timetable uses Queensland local time (AEST): polls close on 26 October at
18:00 and postal receipt closes on 5 November at 18:00, following the
[ECQ election timetable](https://www.ecq.qld.gov.au/elections/election-events/2024-election-events/2024-state-general-election).
Receipt closure does not mean counting is complete.

With the private source files installed, regenerate historical accounts from
the repository root:

```powershell
.\analysis\.venv-win\Scripts\python.exe -B analysis\scripts\elections\prepare_qld_live.py downloads\turnout\qld\publicResults_State2020_aurukun2020_Final.zip --year 2020 --historical-output "analysis/Booth Results/2020qld.json"
```

Then prepare the fixed turnout prior from `analysis/`:

```powershell
.\.venv-win\Scripts\python.exe -B -m scripts.turnout.turnout_prepare_qld 2024qld
```

This prepares 256 turnout outcomes and eight per-snapshot count draws for the
existing live interface. It performs no Stan fitting or forecast simulation.
The normalized inputs and source hashes are retained in `live-inputs/`.

## Ranked preferences

The replay uses ranked preferences from its opening forecast. The question
for each source party is how its original voters rank the candidates left in
the count. A measured two-candidate split informs earlier exclusions as well
as the final margin. The opening assumptions use evidence available by
25 October 2024.

| Original ballots | Higher preference | Alternative | Opening centre and evidence |
| --- | --- | --- | --- |
| ON | LNP | Labor | 66.2%, measured across 69 districts in 2020 |
| Greens | Labor | LNP | 80.1%, measured across 70 districts |
| KAP | LNP | Labor | 57.9%, measured across seven districts |
| LNP | ON | Labor | 76.1%, measured across eight indicative counts |
| Labor | LNP | ON | 57.6%, measured across five indicative counts |
| Labor | Greens | LNP | 80.7%, measured in Maiwar |
| Greens | Labor | ON | 75.8%, measured in three districts |
| LNP | Labor | Greens | 60%, the Queensland project's existing estimate under Labor-first advice |
| LNP | KAP | Labor | 83%, a rounded midpoint of Traeger (84.3%) and Cook (81.6%) |
| Labor | KAP | LNP | 75%, the project's general estimate. The measured flows were 84.0% in Hill, 77.7% in Hinchinbrook and 54.7% in Warrego |

An indicative count follows original ballots to the two candidates ECQ chose
to count on election night. It can measure that comparison even when a
different pair ultimately finishes first and second. The table gives prior
centres. Each draw can vary the flows across the election and by district,
and the classic flows reconcile with the projected district TPP.
[2020 indicative counts by district](https://antonygreen.com.au/minor-party-preference-flows-at-the-2020-queensland-election/)
and [2020 aggregate flows](https://antonygreen.com.au/analysis-of-the-2020-queensland-election-result/).

KAP stands in eleven districts. The four measured incoming rates are used
individually in Cook, Hill, Hinchinbrook and Traeger. The general estimates
cover the other KAP contests. In Mirani, Stephen Andrew moved from ON to
KAP, and the LNP card ranked ON second, Andrew fourth and Labor fifth. The
profile uses the general party estimates there. How much of Andrew's 2020
flow followed him to KAP was unknown. KAP also recommended the LNP in
Townsville, Thuringowa and Mundingburra in 2024. The replay uses the measured
2020 KAP starting flow in all three. The size of the change under that new
recommendation is a source of uncertainty in those districts.
[Andrew's change of party](https://www.abc.net.au/news/2024-09-14/queensland-election-miles-katter-kap-lnp/104347910),
[LNP Mirani card](https://www.lnp.org.au/getmedia/cc6b408f-d013-4264-9405-4fbe344c0b87/HTV_Mirani.pdf)
and [Katter's October announcement](https://www.indailyqld.com.au/news/archive/2024/10/02/they-need-to-be-taught-a-lesson-katter-reveals-plan-to-preference-lnp-for-first-time).

The LNP recommended Labor ahead of the Greens in 2024. The 2020 South
Brisbane count gave Labor 32.2% of LNP preferences under the opposite
recommendation. That figure supplies the alternative profile only. The
announced 2024 direction applies statewide.
[Crisafulli's October announcement](https://www.abc.net.au/news/2024-10-01/election-campaign-underway-steven-miles-david-crisafulli/104417818).

Full rankings also need an estimate of what happens with three rivals still
standing. For major-party donors the six possible orders start equally
weighted, then the calculation matches the two supplied pairwise splits.
For ON and Greens, clean four-party exclusions give the first destination.
Of 3,427 original ON ballots in Algester and Stretton, 1,897 went to the
LNP, 858 to Labor and 672 to the Greens. Of 5,663 Greens ballots in Jordan
and Woodridge, 3,618 went to Labor, 1,031 to the LNP and 1,014 to ON.
The measured pairwise flows then constrain the ordering of the remaining
candidates. Where a lower ordering remains unknown, either order starts
equally likely. These small district samples warrant broad uncertainty.
[ECQ's final 2020 distributions](https://resultsdata.elections.qld.gov.au/XMLData/publicResults_State2020_aurukun2020_Final.zip).

Other official exclusions can include ballots inherited from candidates
excluded earlier. The profile carries original and inherited counts
separately in the KAP districts with comparable exclusions, and for returning
Noosa independent Sandy Bolton. These local rounds receive half weight, a
modelling assumption. For example, 1,333 of 2,461 ballots in Hinchinbrook's
ON exclusion transferred to KAP ahead of both majors. Of the pile, 364
ballots started with another candidate. The simulation varies where those
inherited ballots went and preserves the draw's Labor–LNP split.

Local counted TCP for a KAP finalist updates that district. The live model
pools non-classic preference evidence between districts for pairs among the
majors, Greens and ON. KAP finalist pairs remain district-specific. The
statewide flow table and Forecast History show four comparisons. For
Labor–LNP contests they show how Greens and ON voters divide. For LNP–KAP
contests they show how Labor and ON voters divide. Each estimate covers
projected first-preference voters for the source party across all districts
where all three parties stand, however likely the pairing is in each district.

Regenerate the profile from the repository root with the 2020 archive installed.

```powershell
.\analysis\.venv-win\Scripts\python.exe -B -m analysis.scripts.elections.prepare_qld_rankings downloads/turnout/qld/publicResults_State2020_aurukun2020_Final.zip analysis/Preferences/2024qld.json
```

## Replay captures

Store operator-supplied captures in
`forecasts/2024qld/live-snapshots/feeds/`. Configure the desired chronological
selection using the [snapshot sequence interface](../../docs/live-snapshot-sequences.md).
Received feeds, generated selection lists, replay projects and forecast outputs
are local artifacts rather than part of this configuration package.

Capture comparison ignores export timestamps and derived percentages, retaining
count corrections, availability, candidate identities, enrolment and official-round
changes. The council by-election in the same XML does not trigger a state
forecast update. Repeated state-election accounts can be omitted from a replay;
a return to an earlier account after a correction remains a real update.
An unchanged numerical feed can still lead to a different forecast through
elapsed counting time, so a data-change selection does not test every possible
update cadence.

ECQ's [final 12 November archive](https://resultsdata.elections.qld.gov.au/XMLData/publicResults_SGE2024_ICCDiv4_Final.zip)
provides an endpoint that includes Mirani's completed two-candidate count.
It supplies results only, never the turnout prior or accepted-count history in
advance.
