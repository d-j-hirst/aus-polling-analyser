# Victorian live forecast for 2026

These instructions connect the Victorian Lower House feed to the forecast for the private trial on Wednesday 25 November and the election on Saturday 28 November. On trial day, zero files start at 5:30 pm Victorian time. From 6 pm to 8 pm the VEC publishes fictitious results against the real candidates at five-minute intervals. Use the private replay to check that the local website receives each forecast. Tied first preferences and missing TCP figures are valid trial inputs. [VEC results data feed](https://www.vec.vic.gov.au/about-us/media/2026-results-data-feed)

## Victorian Socialists during the live count

The election-night forecasts initially included Victorian Socialists (VS) in Others. From the first forecast issued with the revised roster, the model counts the VEC's named VS candidate separately in each of the 88 districts. Earlier forecasts retain the grouping in use when they were issued. Socialist Alliance is a separate party and remains in Others.

### Socialist Alliance preferences in Broadmeadows

Sue Bolton's previous candidacies give the forecast evidence about the preferences of her own voters. In Wills, 71.5% of her 2022 first-preference voters and 83.6% of her 2025 first-preference voters preferred the Greens to Labor. The estimate gives the two elections equal weight. It also uses the strong flow to Labor over Liberal on those same ballots. Bolton's exclusion in Pascoe Vale in 2022 helps estimate how often Victorian Socialists receive her preferences while still in the count. That exclusion included ballots inherited from other candidates, so the model allows substantial variation in the split. [Wills 2022](https://results.aec.gov.au/27966/Website/HouseDivisionPage-27966-234.htm) · [Wills 2025](https://results.aec.gov.au/31496/Website/HouseDivisionPage-31496-234.htm) · [Pascoe Vale distribution](https://www.vec.vic.gov.au/results/state-election-results/2022-state-election-results/results-by-district/pascoe-vale-district-results/pascoe-vale-results-distribution)

The live forecast matches Bolton's name and Socialist Alliance affiliation to the Broadmeadows ballot. Her reported first preferences and estimated share of outstanding Others votes determine how many ballots use those rankings in each simulation. Her votes remain under Others in the published first-preference totals. The later preferences of those ballots follow the same order at each exclusion, and the district's Labor–Coalition TPP still constrains the complete allocation. This evidence applies specifically to Bolton's voters. [Preference assumptions](../../analysis/Preferences/grouped/2026vic.json)

Where available, the ranked count uses the 2022 district exclusion to estimate how VS voters rank the Greens, Labor and Liberal. Elsewhere it can borrow the 2025 Cooper distribution. As VS support has grown, the forecast gives the historical split less influence. For the additional support it assumes a 45% Greens, 40% Labor and 15% Liberal split with those three remaining. Ivanhoe gives the borrowed split half weight. The numbers stored as 10,000 units in the preference settings express these assumed proportions. They are not a ballot sample.

The Labor–Liberal estimate also has a separate VS preference rate. The assumed share going to Labor ranges from 75% for additional supporters to 87.35% at full historical weight. An observed Labor–One Nation count establishes that pairing's totals while the Labor–Liberal split still has to be estimated. For outstanding early and postal FP votes the model compares those categories with election-day results within other districts and updates the estimate as the district's own category votes arrive.

For preferences **received by VS from Liberal voters**, the Victorian settings reduce the share preferring VS to Labor by up to 13.1 percentage points and the share preferring VS to the Greens by up to 7.4 points. These are modelling choices. In the 2025 federal Senate ballot data for Cooper, 25.6% of Coalition first-preference voters who explicitly ranked all three parties put VS above Labor, and 41.6% put VS above the Greens. The corresponding figures in Wills were 24.6% and 50.2%. Those voters are a selected sample, and federal Senate rankings can differ from state lower-house rankings. The reductions bring Preston's central estimates to about 25% and 42% and allow for differences across districts and simulated counts. They apply wherever the parties stand. [AEC 2025 Senate ballot data](https://results.aec.gov.au/31496/Website/SenateDownloadsMenu-31496-Csv.htm)

## Before each event

From PowerShell in the repository root, refresh the inputs while the GUI watcher is stopped. For the trial, use the command below. Before the official count, run it again with `-PrepareFor election` to refresh the shared inputs and the election-day project.

```powershell
.\live_scripts\vec_2026.ps1 prepare -PrepareFor rehearsal
```

The command verifies the candidate roster against a Lower House zero count, extracts the candidate and location files to `downloads`, rebuilds the turnout prior, and matches the current ordinary venues to the 2025 federal House results for One Nation. The received setup ZIPs and any available test samples are retained in separate directories under `forecasts/2026vic/live-inputs/vec`. If the VEC replaces a setup ZIP under the same name, its earlier copy is kept under `setup/previous`. Each run starts with an empty inbox. The collector delivers fresh, timestamped zeros during the trial opening. [How federal geography informs the outstanding vote](../../docs/live-one-nation-booths.md)

After Friday's early voting closes and before starting the official GUI watcher, update the expected early and postal counts from PowerShell in the repository root.

```powershell
.\live_scripts\vec_2026.ps1 refresh-turnout
```

This reads the public VEC district workbook. If it still ends on Thursday, the command prints the coverage date and exits before changing any forecast inputs. Run the same command again when Friday's figures appear. A successful import reports the statewide figures, checks all 88 districts, rebuilds the turnout prior and keeps the workbook for subsequent ordinary `prepare` commands. For a downloaded copy, run `.\.venv-win\Scripts\python.exe -B -m scripts.turnout.turnout_prepare_vic 2026vic --voting-statistics "path-to-workbook.xlsx"` from `analysis`. Append `--check-only` to validate without installing. [VEC voting statistics](https://www.vec.vic.gov.au/voting/2026-state-election/voting-statistics)

The collector reads the signed **container URL** from the current user's encrypted file `forecasts/2026vic/live-inputs/vec-sas.dpapi`. On a new Windows account, paste the full URL from the VEC into the masked prompt below. The command also accepts the URL in the environment variable `VEC_SAS_URL`. Keep the URL out of project files and command history.

```powershell
New-Item -ItemType Directory -Force forecasts/2026vic/live-inputs | Out-Null
Read-Host 'VEC signed container URL' -AsSecureString | ConvertFrom-SecureString | Set-Content -LiteralPath forecasts/2026vic/live-inputs/vec-sas.dpapi
```

## Start a run

| Occasion | Project under `live_runs` | PowerShell collector command |
| --- | --- | --- |
| Private trial, 25 November | `2026vic-trial-1/2026vic-trial-1.pol2` | `.\live_scripts\vec_2026.ps1 rehearsal -Watch` |
| Official count, 28 November onwards | `2026vic-live/2026vic-live.pol2` | `.\live_scripts\vec_2026.ps1 election -Watch` |

1. Use an Analyser build that reads the three VEC early vote types separately and applies the Victorian One Nation declaration weights. Open the appropriate project, press **F1** and run the saved macro `run-model:0;run-projection:0`. Wait for the model and projection to finish.
2. Select **Results → Watch / Resume**. This calculates the start-of-counting forecast and watches the selected run's `inbox`. Start the matching collector if it is not already running. Leave the computer awake.
3. The collector checks Azure once a minute. Each validated Lower House ZIP appears in the inbox in one rename. The trial accepts zeros from the 5:30 pm publication and counts from the 6 pm publication through the final 8 pm cycle. The collector performs a final scan at or after 8:30 pm. Restarting it collects outstanding in-window files while they are still on Azure, including the following morning before the VEC's noon removal. Omit `-Watch` for one scan.

To start or restart the trial uploader, run the following from the repository root with the local backend running. Its console confirms each accepted upload. The local frontend displays the first counted forecast at `/2026vic/replays/2026vic-trial-1` and retains the subsequent history.

```powershell
.\analysis\.venv-win\Scripts\python.exe -B uploads\upload_manager.py --watch 2026vic-trial-1 --local
```

The trial configuration publishes the numerical forecast and mechanical comparisons with commentary off. Its uploader accepts only the local destination. The trial and official count have separate inboxes, accepted histories and publication queues.

## Saturday's official count

The official run is `2026vic-live`. It publishes numerical comparisons and rule-written reports to the local, test and production servers. The commentary is generated once per comparison on this computer and costs no API credits.

1. After the VEC clears the trial and after saving the final pre-election project, refresh the official copy with the GUI watcher stopped. Run the read-only check again. It compares the installed roster with Azure, reports the feed credential expiry if available, and checks the live API on each destination. A failed destination check identifies which website needs attention. It does not prevent the collector from receiving files.

   ```powershell
   .\live_scripts\vec_2026.ps1 prepare -PrepareFor election
   .\live_scripts\vec_2026.ps1 check-election
   ```

2. Open `live_runs/2026vic-live/2026vic-live.pol2`, press **F1** to run its saved model/projection macro, then choose **Results → Watch / Resume**. Start early enough for the GUI to calculate the zero-count reference and calibrate betting odds. In separate PowerShell windows from the repository root, start the collector and official publisher.

   ```powershell
   .\live_scripts\vec_2026.ps1 election -Watch
   .\live_scripts\vec_2026.ps1 publish-election
   ```

   The collector accepts Lower House V2 ZIPs dated from the **6 pm AEDT publication on Saturday 28 November** and continues after midnight. It can start waiting before 6 pm. The first ZIP may contain XML created moments earlier. Reissued content under an existing filename is saved under `vec-conflicts` for inspection and the original stays in the official inbox. A setup zero can be several days old. The GUI uses the Saturday deliveries to start the official counting history.

3. Once the publisher reports `Uploaded 2026vic-live/origin` for the destinations you want to open, select the official run there. With the updated website deployed, run this from the repository root (use `--test` or `--remote` for one destination). The Django admin action **Live runs → Select one public live run as official** is also available.

   ```powershell
   .\analysis\.venv-win\Scripts\python.exe -B uploads\upload_manager.py --select-official 2026vic-live --all
   ```

   The selected run's pre-count forecast is visible immediately at `/forecast/2026vic/live/` and on the live seat pages. It has no observation timestamp or count-history point. You can inspect it before sharing the link. The announcement and Live mode link open at **5:30 pm AEDT on Saturday 28 November**, including on already-open polling forecast pages. If the run is still being prepared, the live page waits and refreshes automatically. The first timestamped VEC delivery replaces the preview and starts the count history, even if it reports zero votes. Use `.\live_scripts\vec_2026.ps1 list` to inspect the current feed without copying anything into the run.

The publisher command runs `upload_manager.py --watch 2026vic-live --all --idle-hours 0`, allowing it to wait through quiet post-election periods until stopped. If a server is unavailable, the others continue to receive forecasts and the publisher retries the missing destination. After a restart, open the same official project and restart the same commands to reuse the count history and upload receipts. [Live automation and recovery](../../docs/live-automation.md)

## What the forecast counts

The 2026 forecast varies the share of One Nation voters expected to preference Labor over the Coalition by district. In 295 federal district results from 2019, 2022 and 2025 where ON stood and the final pair was Labor–Coalition, that share tended to be lower where Labor was weaker. The relationship persisted when measuring district strength using only the other parties’ ballots. Applying this federal relationship in a state election is an assumption. [2019 AEC preference counts](https://results.aec.gov.au/24310/Website/Downloads/HouseTcpFlowByDivisionDownload-24310.csv) · [2022 AEC preference counts](https://results.aec.gov.au/27966/Website/Downloads/HouseTcpFlowByDivisionDownload-27966.csv) · [2025 AEC preference counts](https://results.aec.gov.au/31496/Website/Downloads/HouseTcpFlowByDivisionDownload-31496.csv)

Each simulated election takes its statewide ON flow as the starting point. It compares each district’s projected Labor TPP with a statewide reference weighted by where ON voters are projected to live. Both the comparison and the adjustment use odds. For example, halving Labor’s TPP odds relative to that reference multiplies the odds of an ON ballot reaching Labor by about 0.87. A starting flow of 25% then becomes 22.5%. The same rule continues in very safe seats. Only one historical observation had Labor TPP below 28%, so the size of the effect there is extrapolated. The usual uncertainty about preferences and the evidence from actual counts still apply.

The forecast treats a very low Labor or combined Coalition first-preference share as unusual. One possible explanation is that too many of a minor party’s preferences were assigned to that side in a particular simulation. For example, if One Nation has 30% of first preferences and sends 20% of them to Labor instead of 30%, Labor can have three extra points of first preferences for the same Labor–Nationals TPP. The forecast allows Greens, One Nation and grouped Others flows to move back towards their respective local estimates. If that explains only part of the shortfall, it can also redistribute some of those parties’ first preferences. Offsetting adjustments in other districts preserve statewide party primaries, with Liberal and National balanced together.

The size of this safeguard varies between simulations. With typical settings a near-zero major primary can recover about six points. A previously weak major or a strong independent reduces the adjustment, and available votes can limit it further. The safeguard applies to the pre-count forecast used in odds calibration and as the live starting point. Reported votes then update that forecast normally and can take the party below six per cent.

Ordinary polling places and named early voting centres each have their own estimate. A joint early centre has a separate count for each district it serves. For FP and TCP, the forecast subtracts the votes at named centres from the VEC’s inclusive district `EVCEarly` total, candidate by candidate. A positive row labelled **EVC early** is the part of that total whose location is unknown. If the location and district figures cannot be reconciled, the forecast uses the usable district account and records the discrepancy. Mobile early votes and the remaining district `Early` category keep their separate counts. [VEC results data feed technical guide](https://www.vec.vic.gov.au/-/media/caa76d02dbe94dc481d8584db66af4c3.pdf)

The venue workbook supplies each centre’s locality and its share of expected home early turnout within the district. For example, Polwarth’s EVC 1 appears as Colac EVC and EVC 2 as Torquay EVC. Where two centres share a suburb the display includes the VEC’s identifying label. The result at the five nearest matched 2022 ordinary booths of the reporting district informs each centre’s Labor, Coalition and Greens FP mix and, where measured, Labor–Coalition TPP. Other candidates generally start at their existing home early-vote shares. The centres together reproduce the district’s starting mix. Once counting begins, a centre keeps its measured votes. A result above or below the expectation for its own location can also revise the estimate at centres still counting. [Historical tests and coverage](../../analysis/reports/2026vic-early-centres/README.md)

Labor did not stand in Narracan's supplementary poll. The 2026 district forecast starts Labor, Liberal and the Greens from their 2018 primary shares on the current boundaries, respectively 31.9%, 55.6% and 6.0%. The Greens statewide change also starts in 2018. At ordinary booths shared with 2018, Labor and Greens support follows the local pattern from that election, balanced to their current district forecasts. Other locations share the district adjustment. The supplementary result still supplies the other candidates’ historical comparisons and the turnout history. [Redistributed 2018 results, page 59](https://www.abc.net.au/dat/news/elections/vic/2018/guide/VIC2021_FinalRedistribution.pdf#page=59)

For One Nation, the forecast compares the five nearest ordinary sites mapped to Narracan in the 2025 federal election and the five nearest same-named Narracan booths from the January 2023 supplementary poll. It averages the two neighbourhoods' log odds and uses half the difference from the centre average, with less influence at distant venues such as Moe. Equal election weights and half-strength transfer are assumptions about EVC catchments. The adjustment preserves the district early-vote share and leaves all reported ballots in place. At a 20% district early estimate, the starting shares are 21.2% in Drouin, 20.9% in Moe and 19.2% in Warragul. The other candidates divide the balance in their existing proportions.

For the official count, the forecast uses the VEC workbook issued at 7:26 am AEDT on Saturday 28 November. Across all 88 districts, 348,772 early votes were cast on Friday, bringing the early total to 2,282,749. Friday closed with 715,422 net postal applications and 339,035 postal votes returned. [VEC voting statistics](https://www.vec.vic.gov.au/voting/2026-state-election/voting-statistics)

The VEC closed Keysborough Gardens Primary School in Mordialloc for election day. Its feed entry **Keysborough Gardens** (19553) remains present with zero expected votes. The VEC advised feed recipients that votes from redirected electors will be reported at **Chapel** (18556, Sirius College). The forecast assumes 80% of the closed booth’s usual turnout follows that redirection. It allocates the other 20% in proportion to the usual sizes of the three other open ordinary booths with a Keysborough address in this district: Keysborough, Keysborough Park and Maralinga. This split allows some voters to choose another centre independently. Mordialloc's expected ordinary total stays the same. A positive first-preference return at Keysborough Gardens would trigger a check against the closure notice. [VEC closure notice](https://x.com/electionsvic/status/2126468262896746861)

Before Friday's workbook was available, the forecast used each group's 2022 share of formal votes, scaled to the current roll and expected formal vote. Narracan used the pooled November 2022 rates and shares because its poll was postponed. The provisional relative standard deviations for these historical estimates were 15% statewide and 15% independently per district. [2022 Victorian election results](https://www.vec.vic.gov.au/results/state-election-results/2022-state-election-results)

Once installed, each district's early votes and processed postal applications less cancellations set the two starting estimates. The historical conversion factors applied to these counts are 95.2% for early votes and 69.7% for net applications. The resulting estimates allow for informal votes, unreturned postals and uncertainty about both conversion rates. Postal returns to date are retained in the audit. The workbook supplies district totals only, so the allocation among centres still uses the separate venue evidence. [VEC voting statistics](https://www.vec.vic.gov.au/voting/2026-state-election/voting-statistics)

Within the early total, the 2022 recheck supplies the fraction cast at named home centres. For example, if 75% voted at home centres and the VEC expects one mobile voter per 25 centre voters, the early turnout estimate divides into 75% home, 3% mobile and 22% residual. Using that attendance ratio assumes similar formality and home-district participation at mobile and fixed centres. The input audit records each district's three weights. The prepared historical comparison preserves every candidate's published early totals. It marks the mobile and residual split, the three-way two-candidate split and Narracan's three-way split as estimates. [VEC 2022 recheck workbook](https://www.vec.vic.gov.au/-/media/c4665365795d431e811d0ce818e373d4.xlsx) · [VEC 2026 venue estimates](https://www.vec.vic.gov.au/-/media/19326aa361284a49a69b08194421da96.xlsx)

For One Nation first preferences, the 2025 Victorian federal results set the starting difference between home in-person voters and two declaration groups. Election-day absents receive the full within-division difference, postals receive half, and residual early voters start at the home in-person share. These estimates are balanced against expected turnout to reproduce each district's pre-election median. [How the declaration estimates work](../../docs/live-one-nation-booths.md#victorian-declaration-votes)

The historical comparison combines the 87 November 2022 district rechecks with the VEC's January 2023 Narracan supplementary election. For Narracan, the primary workbook supplies a complete booth and declaration breakdown for 37,503 formal votes. The recheck reports 37,205 formal votes but omits the detailed declaration split. The preparation uses the primary count consistently for that district. Each district's two-candidate comparison uses the VEC's published two-candidate table. The generator verifies the sum for every candidate separately. [Narracan supplementary election results](https://www.vec.vic.gov.au/results/state-election-results/state-by-elections-timeline/narracan-district-supplementary-election-results)

To rebuild the historical file independently, run the following from `analysis` using the Windows non-Stan environment. Add `--cached` to reuse the public source tables in `downloads/turnout/vec-2022-public`.

```powershell
.\.venv-win\Scripts\python.exe -B -m scripts.elections.prepare_vec_2022_booths
```
