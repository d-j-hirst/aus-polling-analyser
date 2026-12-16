# Automatic Live Results

For unattended folder ingestion, reporting and replay publication, see the
[automated operation guide](../docs/live-automation.md). The workflows below
remain available for manual snapshots and source preparation.

This guide explains how to supply reported election results to live forecasts
and reproduce forecasts from retained result feeds.

### Archive Victorian district preference distributions

This collector preserves the VEC's public district pages and the distributions linked from them. It runs independently of the XML feed extractor. From the repository root, start it in a separate terminal:

```powershell
.\live_scripts\vec_2026.ps1 distributions -Watch
```

Omit `-Watch` for one immediate sweep. The 2026 website watcher checks distributions and notional TPP counts hourly from **9:05 am through 10:05 pm Melbourne time**. The console shows the next scheduled check. A late start or wake from sleep catches up once for the latest missed check, then returns to the five-minute mark. The final check can start late during the 10 pm hour. From 11 pm the watcher waits for 9:05 am the following day. Restarting during a completed slot skips that check. This schedule is independent of the XML feed.

The collector spaces requests at least one second apart and honours server requests to back off. To restore continuous checking on a fixed interval, pass `--watch --interval 300` directly to `vec_distributions.py` for a five-minute wait after each sweep. This is also the default watch interval for 2022.

The collector checks the central downloads page and the eight 2026 districts with five or six candidates on every initial sweep. Four other districts rotate through each sweep. Finding a distribution page, even before figures appear, expands coverage to all 88 districts from the next sweep.

The sweep summary counts districts with an available distribution page or document and districts where the collector could read figures from it or from the district overview. A readable opening FP row in the distribution, published candidate piles or transfers qualify. Turnout totals and a standalone FP recheck do not qualify. Each district counts once even if its figures appear in several places. To watch a particular district from the start or run a historical extraction:

```powershell
.\analysis\.venv-win\Scripts\python.exe -B live_scripts/vec_distributions.py --year 2026 --district "Albert Park" --watch
.\analysis\.venv-win\Scripts\python.exe -B live_scripts/vec_distributions.py --year 2022
```

One collector at a time owns each year's archive. Stop a foreground watcher with Ctrl+C, or run `.\live_scripts\vec_2026.ps1 stop-distributions` to stop the 2026 watcher after its current sweep. Use `--all-districts` to check every district immediately. The 2022 state-election index covers 87 districts. Narracan held a later supplementary election. A district that elected a member on FP may have no distribution on its 2022 results page.

Files are stored under `downloads/vec-distributions/<year>/`. `parsed/<district>/` holds a JSON file per interpreted detailed table, including candidate names, FP votes, transfers from each excluded pile and the resulting totals. A published transfer that awaits a confirmation row is recorded separately. The reader also saves the district overview's explicitly labelled distribution totals in `summaries/<district>/`. These are another view of the same ballots. A final TCP can come from the final row of a detailed distribution or from an overview whose “Votes after distribution” table allocates every formal FP ballot between two remaining candidates. The overview may still say the results are provisional. If it names an elected member, that person must lead or tie. The indicative TCP count by voting centre is separate. Some 2022 distributions stopped earlier.

`observations.sqlite` records changes in publication order in the `revisions` table, including the UTC first sighting of each revision, URL, HTTP status, content type and content hash. The `sources` table records the most recent successful or missing-page check for each URL. The compressed original bytes for a hash are in `raw/<first two characters>/<hash>.gz`. A change back to an older version gets a fresh observation. For replay, use the observation time. A historical file first downloaded today provides no evidence of when its individual rounds first appeared in 2022.

The console and `discoveries.log` in the year's archive report each newly seen web link or table in a district page's main content, with the UTC timestamp, district and URL. Link notices include the link text. Table notices include the caption or nearby heading and any column headings. All HTTP and HTTPS links qualify for a notice, including external links and links with unexpected wording. The collector still uses the distribution-specific rules above to decide which destinations to fetch.

Previously archived district pages establish what has already been seen. On the first visit to a district without an archive, the console gives one inventory summary and the log lists the initial items. Subsequent additions appear individually in both places. The watcher remembers a link by destination and a table by its HTML ID or its labels and occurrence within the page. Changes to vote totals, restarts, and previously seen items reappearing do not repeat the discovery notices.

The console reports distribution figures when a page first provides them or when they differ from the previous figures at that URL. The district overview shows current candidate piles and the detailed distribution shows verified exclusions. A correction to an individual candidate’s votes can trigger a notice even if the formal total stays the same. The archive retains page changes such as differences in URL capitalisation without repeating the count on the console.

The console and log also report the first nonzero two-party-preferred (TPP) count observed in each district, including figures already present on the first sweep after upgrading. Further notices show each candidate’s revised votes and share, even when the total stays the same. A table that starts at zero produces only the table discovery notice. A published count that returns to zero gets a reset notice. These notices describe the figures on the VEC page as soon as they appear. The forecast uses them once they pass its checks against the final distribution.

The console and discovery log also identify unfamiliar publications for review once per district and URL. The original bytes remain available to a new reader. To regenerate district extractions with an updated reader, stop that year's collector and run:

```powershell
.\analysis\.venv-win\Scripts\python.exe -B live_scripts/vec_distributions.py --year 2026 --reparse
```

The reader accepts the VEC’s 2022 and 2026 district tables. It checks each transfer against the excluded candidate’s whole pile, including votes received in earlier rounds. It then checks each remaining candidate’s total against the previous round plus the votes just received. Placeholder pages contribute no results.

The collector also writes `official-district-results.json` in the year's archive. The live forecast reads the latest revision available at the forecast time. A completed FP recheck fixes the primaries. Once the distribution begins, each verified stage fixes the votes held by the candidates then remaining. If the commission has announced the next exclusion, the simulation follows it. It estimates the subsequent transfers using the original voters’ preference rankings. The local indicative TCP guides votes still held by other candidates while both members of that counted pair remain. A known final pairing fixes the last two names. A published final TCP fixes their votes as well. Each accepted stage must match the district ballot and account for every formal vote.

The district overview can also give a separate Labor–Coalition TPP count. The forecast uses this once it accounts for exactly as many ballots as the final distribution in that district. The two candidates must match the ballot, represent the two major sides and each have at least their FP tally. This fixes the district’s contribution to statewide TPP while the distribution determines the actual finalists and winner. A partial or withdrawn TPP count leaves the non-classic district’s TPP to the usual estimate.

An operator review can also withhold a specific suspect TPP split. The [collector’s review record](vec_official_results.py) preserves the original observation for earlier forecasts. The Liberal–Greens results and all exclusion rounds remain in use. A different TPP split goes through the usual checks automatically. The following times are Melbourne time.

- **Prahran, 14 December 2026 at 5:59 pm.** The forecast stopped using the reported 9,930 Labor and 30,826 Liberal votes pending verification. Of the 19,330 ballots that started with neither major party, 12,448 started with the Greens. The reported split would give Labor just 4,790 preferences from that entire group.
- **Pascoe Vale, 15 December 2026 at 7:45 pm.** The forecast stopped using the reported 14,858 Labor and 29,973 Liberal votes pending verification. Labor already held 11,419 votes with three candidates remaining. The reported TPP would give Labor only 3,439 (17.5%) of the 19,653 ballots then held by the Greens.

Each finalist keeps their commission candidate ID and name in the detailed export. Two independents can therefore have a TCP against one another while either victory contributes to the independent seat total. If district rankings are unavailable, the forecast warns the operator and estimates outstanding transfers from candidates’ primary support and ideological proximity.

On an official watched run, a change to these district results schedules a forecast even between XML deliveries. Replays select the latest revision observed by their snapshot time. The collector's default archive sits under the forecast workspace's `downloads/vec-distributions` directory. A custom `--archive` can be used to test an extraction separately. [VEC 2026 district results](https://www.vec.vic.gov.au/results/2026-results/district-election-page) · [VEC 2022 district results](https://www.vec.vic.gov.au/results/state-election-results/2022-state-election-results/results-by-district)

### Supply a result feed to the forecast

The loaders match previous-election booths and candidates to the current
election, then pass counted votes to the live projection. Automatic live
simulations combine three kinds of input:

1. A previous-election result, used to match booths and candidates.
2. A current-election preload (candidate, seat and booth structure with zero
   votes).
3. The latest current-election results.

`LivePreparation` validates and loads these inputs. Jurisdiction-specific XML
and JSON interpretation is handled by `ElectionData`; the resulting previous
and current elections are passed to `LiveV2`.

Run the GUI from the repository root. Relative paths in this document assume
that working directory. Each simulation stores a **Current results directory**
in its `.pol2` settings. New simulations and projects saved before version 65
default to `<HOME>/Downloads`, which expands at runtime to:

- Windows: `%USERPROFILE%\Downloads`
- macOS and Linux: `$HOME/Downloads`

Edit this path through **Edit Simulation** when live and replay simulations
need separate input directories. Absolute paths beneath the current user's
home directory are stored with the `<HOME>` prefix, preventing usernames and
personal home paths from entering the repository. The value is a machine-local
`.pol2` setting and is not exported to `forecast.json`. Durable support files
and the selected working copy continue to live under the repository's
`downloads` folder.

Version-65 projects that already contain an absolute path beneath the current
home directory are normalized to `<HOME>/...` when they are loaded and next
saved.

Live/media-feed snapshots and close derivatives are private operator inputs.
Do not commit retained XML/ZIP files, per-booth exports or replay comparisons.
Public final-result downloads and published statistics can still support the
historical workflow. Installed live parameters are maintained in source; see
[the turnout documentation](../docs/live-turnout.md) for their locations
and the distinction between applying the model and reproducing its calibration.

## Common workflow

1. Confirm the forecast or `.pol2` project has an automatic live simulation
   and the correct previous election code.
2. Install the jurisdiction's durable support files listed below.
3. For state elections, download or copy the current result feed into the
   simulation's configured current-results directory under the required
   official filename. Remove old matching feeds from another election if their
   names do not identify the election.
4. Run the model and projection, then run the automatic live simulation.
5. Check the log for the source selected and the repository working copy
   written as `downloads/<term>_latest.xml`.

The setup is validated immediately before the live simulation runs. Missing or
empty support files cause a fatal setup error rather than a partial run.

Historical `analysis/Booth Results/*.json` files are generated through
`python analysis/fetch_booth_results.py --election <code>`. Supported outputs
are recorded in generated provenance and included in the generated-data
archive. The durable `downloads/*.xml` support files remain manual,
machine-specific setup and are deliberately not archived.

`current_real_url` may also be set to `local:<filename>` to read an already
extracted current-result XML from `downloads/<filename>`. This bypasses the
configured-directory scan. Federal `current_test_url` supports the same form.

The Federal and SA replay scripts advance one snapshot when run without
arguments. At the final snapshot, they report that the end has been reached
and return successfully, leaving the installed feed and replay state unchanged.

## Federal (AEC)

Covered automatic-live specifications: `2022fed`, `2025fed` and `2028fed`.
The URLs stored in a historical or future specification must be checked before
use; AEC event IDs and archive paths are election-specific.

Configure all four live source fields in the election settings:

- `previous_results_url`: the previous election's final Detailed/Verbose ZIP.
- `preload_url`: the current election's Detailed/Preload ZIP. It must contain
  both the preload and polling-district XML files.
- `current_real_url`: the current election's Detailed/Light directory URL,
  ending in `/`. The newest filename in the listing is downloaded.
- `current_test_url`: a specific Detailed/Light ZIP used when
  `current_real_url` is blank.

Downloaded files are cached under URL-derived names in `downloads`. The
current Detailed/Light XML is extracted to `downloads/custom_results.xml`.
No file in the configured current-results directory is used for the normal AEC
path.

For historical replay, either configure a direct archived ZIP as
`current_test_url`, or place extracted XML in `downloads` and use
`local:<filename>`.

### Replaying Federal 2025 snapshots

`Replay-Federal2025LiveSnapshot.ps1` selects nine retained AEC result updates
and extracts the selected XML to `downloads/fed2025-replay.xml`. This lets
the GUI compare its existing vote-size rules with the turnout calculation
using the same counted votes and saved forecast settings. It does not run
the application or download feeds.

The checkpoint timestamps below are the AEC XML's `Created` times. They span
different amounts of counting and a prolonged postal counting period; the
last entry is the final retained feed, not an instruction to force completion.

| Timestamp argument | AEC source time | Count stage |
| --- | --- | --- |
| `20250503171746` | 3 May 17:17:46 | No results |
| `20250503195947` | 3 May 19:59:47 | Early ordinary and PPVC results |
| `20250504010119` | 4 May 01:01:19 | Later election-night results |
| `20250511215001` | 11 May 21:50:01 | Postal pause before the receipt deadline |
| `20250516214931` | 16 May 21:49:31 | Receipt deadline day |
| `20250518214938` | 18 May 21:49:38 | Processing after the receipt deadline |
| `20250519214849` | 19 May 21:48:49 | Continuing local late batches |
| `20250520214756` | 20 May 21:47:56 | Late declaration counting |
| `20250531210545` | 31 May 21:05:45 | Final retained count |

Run from the repository root:

```powershell
.\live_scripts\Replay-Federal2025LiveSnapshot.ps1 -List
.\live_scripts\Replay-Federal2025LiveSnapshot.ps1 20250503171746
.\live_scripts\Replay-Federal2025LiveSnapshot.ps1 -Interactive
.\live_scripts\Replay-Federal2025LiveSnapshot.ps1
```

`-List` returns the checkpoints and source availability without changing
the selection. An explicit timestamp or `-Interactive` chooses a checkpoint;
no argument advances to the next of these nine after the previous selection.
`-WhatIf` checks the selected ZIP and its header without installing anything.
The script searches ignored `downloads/turnout/feed-archive/` storage (or the
optional `POLLING_ANALYSER_FEED_DOWNLOADS`/`POLLING_ANALYSER_FEED_ARCHIVE` location) and existing repository
turnout caches. Use `-ArchiveDirectory` for another directory of retained
ZIPs. When a turnout artifact is present, its recorded ZIP hash must match.
The selection and source/XML hashes are stored under the ignored
`downloads/turnout/federal-gui-replay/` directory.

Use a separate copy of the Federal 2025 live project. In **Edit Simulation**,
set **Current Real URL** to `local:fed2025-replay.xml` and clear
**Current Test URL**. The state-election **Current results directory**
setting does not select AEC feeds. Keep the previous-results and preload URLs
unchanged if their corresponding cached XML files are available, including
the preload's polling-place file. Reports use the XML's source timestamp,
even though this working filename stays the same between selections.

Opening a saved project imports `forecasts/2025fed/forecast.json`, whose
settings take precedence over saved model, projection and live-source
settings. This package selects the replay XML, the 2025 preload, final 2022
previous results and the known 3 May 2025 election date. The live simulation
uses 20,000 iterations. Change the package if these settings need to persist
across reopening a project; editing only the `.pol2` does not change the
imported settings. The diagnostic output folder remains a saved-project
setting. Empty AEC location fields leave booth coordinates unknown, including
mobile services operating at multiple sites; nonempty coordinates are checked
before they are used for geographic matching.

The live application reads `forecasts/<election>/live-inputs/turnout-prior.json`
for the election being simulated. Prepare that required private input using
[the live turnout instructions](../docs/live-turnout.md). No turnout environment
variables or application restart are needed when switching elections.
Received count history accumulates under that election's `live-snapshots/`
directory; an earlier replay ignores later source times already stored there.

Set **Live output folder** to a diagnostic series name such as
`2025fed-turnout4`. This is a folder name under `live_runs/`, rather than a path.
Keep model, projection, iteration count and other simulation settings consistent
when comparing snapshot series. The GUI also supports saved SA and Federal snapshot sequences; see
[Live snapshot sequences](../docs/live-snapshot-sequences.md).

The replay shows how the live model behaves for a particular saved forecast. Its broader forecast accuracy also depends on the saved
model, projection and candidate/preference settings being suitable for
Federal 2025. A result-feed replay by itself does not establish that those
other inputs are suitable for a historical forecast.

## Victoria (VEC)

Covered automatic-live specifications: `2022vic` and `2026vic`.

Required durable files:

- `downloads/<term>_candidates.xml`
- `downloads/<term>_booths.xml`
- `analysis/Booth Results/<previous-term>.json`

For `2026vic`, the preparation command downloads the current VEC rosters,
builds the 2022 booth comparison if missing, prepares the turnout prior and
per-centre size and historical neighbourhood inputs, and
sets up the two run folders. The Python collector delivers timestamped Lower
House V2 ZIPs directly to the selected inbox. See the [Victorian rehearsal and
election-night instructions](../forecasts/2026vic/README.md).

The manual current-results directory also accepts the older
`mediafilelitepplh_YYYYMMDD_HHMMSS` and current
`mediafilelitepplhv2_YYYYMMDD_HHMMSS` filename forms. Its timestamp selects
the newest capture.

## New South Wales (NSWEC)

The automatic parser and acquisition path cover NSWEC feeds. Exported
`2023nsw` and `2027nsw` specifications currently use manual-live mode, so they
do not invoke this path without changing the simulation mode.

Required durable files:

- `downloads/<term>_zeros.xml`
- `analysis/Booth Results/<previous-term>.json`

Put NSWEC result ZIPs in the configured current-results directory. The
supported official filename form has a numeric sequence/time prefix followed
by `-SG`, then an eight-digit date. If several are present, the date and numeric
prefix select the newest. The result XML is extracted to
`downloads/<term>_latest.xml`.

## Queensland (ECQ)

The path has been used with the 2024 Queensland artifacts currently in the
repository.

Required durable files:

- `downloads/<term>_zeros.xml`
- `analysis/Booth Results/<previous-term>.json`

Put ECQ result ZIPs named `YYYYMMDDHHMMSS_publicResults...zip` in the configured
current-results directory. If several are present, the 14-digit filename
timestamp selects the newest. The result XML is extracted to
`downloads/<term>_latest.xml`.

VEC, NSWEC and ECQ ZIP extraction currently invokes Windows PowerShell. Their
directory handling is portable, but their extractor still requires Windows.

## Western Australia (WAEC)

Covered automatic-live specification: `2025wa`.

Required durable files:

- `downloads/<term>_candidates_prev.xml`
- `downloads/<term>_booths_prev.xml`
- `downloads/<term>_results_prev.xml`
- `downloads/<term>_candidates_current.xml`
- `downloads/<term>_booths_current.xml`

Put the extracted WAEC XML whose filename contains `LA VERBOSE RESULTS` in the
configured current-results directory. It is copied directly to
`downloads/<term>_latest.xml`; it is not treated as a ZIP.

During the live-election window (14 days before through 42 days after the
configured election date), the source is also copied beside itself with the
marker replaced by the local capture timestamp. Replays outside that window do
not create false at-the-time archives.

## South Australia (ECSA)

Covered automatic-live specification: `2026sa`.

Required durable files:

- `downloads/<term>_zeros.xml`
- `analysis/Booth Results/<previous-term>.json`

The current ECSA House of Assembly detail XML must have the exact filename
`el<year>_ha_detail.xml` in the configured current-results directory, for example
`el2026_ha_detail.xml`. The XML may be UTF-8 or UTF-16. It is copied directly to
`downloads/<term>_latest.xml`.

During the live-election window, a unique at-the-time copy is retained in
the configured directory using the XML's embedded `last_updated` value.
Replaying old feeds later does not create newly dated archive files.

### Replaying SA 2026 snapshots

`Replay-Sa2026LiveSnapshot.ps1` installs one of the timestamped
`el2026<timestamp>.xml` archives as `el2026_ha_detail.xml`.

Run from PowerShell in `live_scripts`:

```powershell
.\Replay-Sa2026LiveSnapshot.ps1 260315004007
.\Replay-Sa2026LiveSnapshot.ps1
.\Replay-Sa2026LiveSnapshot.ps1 -Interactive
.\Replay-Sa2026LiveSnapshot.ps1 -Interactive -ResultsDirectory C:\LiveTests\SA2026
```

The first command selects an explicit snapshot. The second advances one
snapshot from the previous selection. The third lists all snapshots and asks
for a selection. `-ResultsDirectory` must match the directory configured in
the simulation; it defaults to the user's Downloads directory. State is stored in the ignored
`.sa-2026-live-replay-state.json` file.

Use `-WhatIf` to validate a selection without replacing the Downloads file:

```powershell
.\Replay-Sa2026LiveSnapshot.ps1 260315004007 -WhatIf
```

The replay tool does not download data or alter timestamped source archives.

The Results tab can now configure and save an explicit sequence of SA or Federal
snapshot codes, then run it without the selection script. Shift-clicking **Run
Live Simulations** runs that saved sequence. See [Live snapshot
sequences](../docs/live-snapshot-sequences.md) for the default private input
folder, selection controls and retained results in Live Booths. The PowerShell
script remains useful for selecting a single feed for an ordinary manual run.

## Troubleshooting

For SA commentary checks, use `Step-SaCommentaryTrial.ps1 -RunId RUN_ID` to supply the first four captures one at a time. The [operator guide](../docs/live-automation.md#four-capture-sa-commentary-check) covers setup and paid benchmark consent. The [full local publication instructions](../docs/live-automation.md#full-sa-replay-with-local-publication) cover the whole archive.

- **No current-results file found:** check the exact filename convention and
  that the file is in the simulation's configured current-results directory,
  not the repository `downloads` folder.
- **Wrong snapshot selected:** remove feeds for other elections that share the
  same jurisdiction marker, or use `current_real_url=local:<filename>`.
- **Missing setup file:** create or restore the exact path listed by the setup
  validation error. Do not substitute a result file from another term.
- **Downloaded federal data is stale:** verify every AEC URL contains the event
  ID for the intended election; future forecast specifications often retain
  placeholders until the AEC publishes the live feed.
- **A replay created a new archive:** this should occur only inside the live
  window. SA archive names use ECSA's `last_updated`; WA uses local capture
  time because its selected source contract has no parsed feed timestamp.
