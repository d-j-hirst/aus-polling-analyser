"""Publish the district facts a live forecast may use, dated by first observation.

The forecast receives the opening FP, complete intermediate holdings, confirmed
exclusions and final results at the observation time of each publication.
"""

import gzip
import json
import re
from urllib.parse import urlsplit

from vec_2026_feed import write_complete
from vec_distribution_reader import district_page, distribution_from_page, reported_tpp, UnrecognisedDistribution


FORECAST_READER = 'published-piles-5'

# These disputed Labor–Liberal splits balance to the formal vote. Withhold
# only the exact figures reviewed, keeping the separate Greens–Liberal
# distributions. Each UTC instant records when the operator put the count
# on hold. The original VEC observation stays available to earlier replays.
TPP_HOLDS = {
    2026: {
        # Labor would receive only 4,790 preferences from 19,330 other
        # ballots, including 12,448 Greens first preferences.
        'Prahran': ('2026-12-14T06:59:00.000000+00:00',
                    {'HOPPER, Meghan': 9930, 'WESTAWAY, Rachel': 30826}),
        # At three candidates Labor held 11,419 votes. The reported TPP
        # implies only 3,439 of the Greens pile of 19,653 prefer Labor to
        # Liberal. Leave the direction of any correction to the VEC.
        'Pascoe Vale': ('2026-12-15T08:45:40.212387+00:00',
                        {'CIANFLONE, Anthony': 14858, 'TAGGAR, Rohit': 29973}),
    },
}


def apply_tpp_holds(history, holds):
    """Withdraw only a disputed split from its review time, retaining the source history."""
    for district, (since, disputed) in holds.items():
        changes = history.get(district, [])
        if not changes:
            continue
        # All collector timestamps use the same UTC format. A review between
        # sweeps adds a dated forecast revision so earlier replays can still
        # reproduce what was known before the review.
        accepted = []
        for index, entry in enumerate(changes):
            result = entry['result']
            if not result or result.get('tpp') != disputed:
                # If the VEC itself removes the disputed count later, the
                # forecast already has that state. Avoid a second revision.
                if not accepted or accepted[-1]['result'] != result:
                    accepted.append(entry)
                continue
            if entry['available_at'] < since:
                accepted.append(entry)
                if index + 1 < len(changes) and changes[index + 1]['available_at'] <= since:
                    continue
            # A corrected count qualifies normally, even with the same total.
            # A later repeat of the suspect split cannot override the hold.
            revised = {key: value for key, value in result.items() if key != 'tpp'}
            if not accepted or accepted[-1]['result'] != revised:
                accepted.append({'available_at': max(since, entry['available_at']), 'result': revised})
        history[district] = accepted


def forecast_facts(result):
    fp = result['first_preferences']
    stages = []
    pending = None
    if 'reported_piles' in result:
        remaining = result['reported_piles']
        # An overview can refresh during a transfer. Use a complete district
        # account before accepting its FP or identifying its final pair.
        if sum(remaining.values()) != sum(fp.values()):
            return None
        if 2 < len(remaining) < len(fp):
            stages.append(remaining)
    else:
        rounds = result.get('rounds', [])
        stages = [row['totals'] for row in rounds if len(row['totals']) > 2]
        remaining = set(rounds[-1]['totals'] if rounds else fp)
        pending = result.get('pending_transfer')
        if pending:
            remaining.remove(pending['excluded'])
    facts = {'fp': fp, 'finalists': sorted(remaining) if len(remaining) == 2 else [],
             'tcp': result['final_tcp'] or {}}
    if stages or 'rounds' in result or 'reported_piles' in result:
        facts['stages'] = stages
    if pending:
        facts['next_excluded'] = pending['excluded']
    if result.get('elected'):
        facts['elected'] = result['elected']
    return facts


def follows(earlier, later):
    """A later complete holding can remove candidates and add to surviving piles."""
    return later.keys() < earlier.keys() and all(v >= earlier[n] for n, v in later.items())


def compatible_stages(left, right):
    return all(a == b or follows(a, b) or follows(b, a)
               for a in left for b in right)


def combined_facts(sources):
    # Independently published overview and detail pages can refresh at different
    # times. A newer FP revision starts a fresh account. An older final result
    # can supplement a matching summary only if they agree on the finalists.
    if not sources:
        return None
    ordered = sorted(sources.values(), reverse=True, key=lambda entry: entry[0])
    latest = ordered[0][1]
    compatible = [row for _, row in ordered if row['fp'] == latest['fp']]
    stages, pair, tcp, pending = [], [], {}, None
    started = False
    for row in compatible:
        other = row.get('stages', [])
        finalists = row['finalists']
        newest = other[-1] if other else row['fp']
        leaving = row.get('next_excluded')
        if (not compatible_stages(stages, other) or (pair and finalists and pair != finalists)
                or any(not set(pair or finalists) <= s.keys() for s in stages + other)):
            continue
        if pending and (pending[1] in finalists or any(pending[1] in s and follows(pending[0], s) for s in other)):
            continue
        if leaving and (leaving in pair or any(leaving in s and follows(newest, s) for s in stages)):
            continue
        if row['tcp'] and any(any(v < s[n] for n, v in row['tcp'].items()) for s in stages + other):
            continue
        if tcp and any(any(v < s[n] for n, v in tcp.items()) for s in other):
            continue
        for stage in other:
            if stage not in stages:
                stages.append(stage)
        pair = pair or finalists
        tcp = tcp or row['tcp']
        started |= 'stages' in row
        if leaving and (pending is None or follows(pending[0], newest)):
            pending = (newest, leaving)
    stages.sort(key=len, reverse=True)
    result = dict(fp=latest['fp'], finalists=pair, tcp=tcp)
    if started:
        result['stages'] = stages
    if pending and pending[0] == (stages[-1] if stages else latest['fp']):
        result['next_excluded'] = pending[1]
    elected = next((row['elected'] for row in compatible if row['tcp'] == tcp and row.get('elected')), None)
    if elected:
        result['elected'] = elected
    return result


def publish_official_results(archive, year, rebuild=False):
    """Derive revisions offline, including pages captured before this reader existed."""
    db = archive.db
    db.execute('CREATE TABLE IF NOT EXISTS forecast_facts (revision INTEGER PRIMARY KEY, facts TEXT)')
    # A reader update can recognise final results on pages already archived.
    # Re-read those pages once, preserving their original observation times.
    rebuild = rebuild or archive.setting('forecast_reader', '') != FORECAST_READER
    with db:
        if rebuild:
            db.execute('DELETE FROM forecast_facts')
        rows = db.execute("""SELECT r.* FROM revisions r LEFT JOIN forecast_facts f ON f.revision=r.id
            WHERE f.revision IS NULL AND r.district != '' AND r.role IN
            ('district','probe','distribution','attachment') ORDER BY r.id""").fetchall()
        for row in rows:
            facts = None
            tpp = None
            # A district's new page can also link to an older election's
            # results. Dates in a VEC /results/ path identify that publication,
            # whereas the collector's archive year identifies the target.
            dated = re.search(r'/((?:19|20)\d\d)-(?:state-election-)?results(?:/|$)',
                              urlsplit(row['resolved']).path, re.I)
            if row['hash'] and (not dated or int(dated[1]) == year):
                body = gzip.decompress(archive.raw(row['hash']).read_bytes())
                try:
                    page = district_page(body, row['district'], row['mime'])
                    if row['role'] == 'district':
                        tpp = reported_tpp(page)
                    facts = forecast_facts(distribution_from_page(page, row['district']))
                except UnrecognisedDistribution as issue:
                    if issue.opening is not None:
                        facts = forecast_facts(issue.opening)
            observation = {'distribution': facts, 'tpp': tpp}
            db.execute('INSERT INTO forecast_facts VALUES (?,?)', (row['id'], json.dumps(observation, sort_keys=True)))
    path = archive.folder / 'official-district-results.json'
    revision = str(db.execute('SELECT coalesce(max(revision),0) FROM forecast_facts').fetchone()[0])
    # Review decisions change the forecast input even between VEC deliveries.
    # Keep the archived pages and extracted facts intact for later inspection.
    holds = TPP_HOLDS.get(year, {})
    if holds:
        revision += ':' + json.dumps(holds, sort_keys=True)
    # Mark the revision delivered only after the atomic replacement succeeds.
    # A locked file or an exit after the database commit can then be recovered
    # on the next sweep, even with unchanged source pages.
    if not rebuild and path.is_file() and archive.setting('forecast_published', '') == revision:
        return
    if not rebuild and not path.exists() and archive.setting('forecast_empty', '') == revision:
        return
    sources, history, revised_from = {}, {}, {}
    district_tpps = {}
    for row in db.execute("""SELECT id,seen,district,url,role,facts FROM forecast_facts JOIN revisions
            ON revision=id ORDER BY id"""):
        seat = row['district']
        pages = sources.setdefault(seat, {})
        observation = json.loads(row['facts'])
        facts = observation['distribution']
        # Only the overview publishes TPP. Its next edition may revise or
        # withdraw that count while the detailed preference distribution stays
        # unchanged. Keep both publication histories on their own clocks.
        tpp_changed = False
        if row['role'] == 'district':
            tpp_changed = district_tpps.get(seat) != observation['tpp']
            district_tpps[seat] = observation['tpp']
        previous = pages.get(row['url'])
        if facts and (not previous or previous[1] != facts):
            if previous:
                old = previous[1]
                before, after = old.get('stages', []), facts.get('stages', [])
                rollback = bool(before) and ((not after and not facts['finalists'])
                                             or (after and len(after[-1]) > len(before[-1]))
                                             or not compatible_stages(before, after))
                old_excluded = old.get('next_excluded')
                if old_excluded:
                    survivors = facts['finalists'] or (after[-1] if after else facts['fp'])
                    rollback = rollback or (old_excluded in survivors and old_excluded != facts.get('next_excluded'))
                if (rollback or old['fp'] != facts['fp'] or (old['finalists'] and old['finalists'] != facts['finalists'])
                        or (old['tcp'] and old['tcp'] != facts['tcp'])):
                    # A source explicitly revised an earlier result. An older
                    # copy on the other page cannot restore that result until
                    # that page itself publishes a new account.
                    revised_from[seat] = row['id']
                elif before and previous[0] >= revised_from.get(seat, 0):
                    # An overview usually shows only its current holdings.
                    # Carry the earlier verified stages from this same URL
                    # forward as its field shrinks.
                    facts = combined_facts({'current': (1, facts), 'earlier': (0, old)})
            pages[row['url']] = (row['id'], facts)
        elif not facts and previous:
            del pages[row['url']]
        elif not tpp_changed:
            continue
        current = combined_facts({url: entry for url, entry in pages.items()
                                  if entry[0] >= revised_from.get(seat, 0)})
        # Until every formal paper in the final distribution is accounted for
        # in the separate TPP count, the simulator continues estimating TPP.
        # The names remain attached so the simulator can verify affiliations
        # against the ballot and orient the count even if Labor appears second.
        tpp = district_tpps.get(seat)
        if (current and current['tcp'] and tpp and tpp.keys() <= current['fp'].keys()
                and sum(tpp.values()) == sum(current['tcp'].values())
                and all(v >= current['fp'][name] for name, v in tpp.items())
                and (tpp.keys() != current['tcp'].keys() or tpp == current['tcp'])):
            current['tpp'] = tpp
        if not current and seat not in history:
            continue
        changes = history.setdefault(seat, [])
        if not changes or changes[-1]['result'] != current:
            changes.append({'available_at': row['seen'], 'result': current})
    apply_tpp_holds(history, holds)
    if not history and not path.exists():
        archive.set('forecast_empty', revision)
        archive.set('forecast_reader', FORECAST_READER)
        return
    data = (json.dumps({'schema': 1, 'election': f'{year}vic', 'districts': history},
                       ensure_ascii=False, sort_keys=True, separators=(',', ':')) + '\n').encode()
    if not path.exists() or path.read_bytes() != data:
        write_complete(path, data)
    archive.set('forecast_published', revision)
    archive.set('forecast_reader', FORECAST_READER)
