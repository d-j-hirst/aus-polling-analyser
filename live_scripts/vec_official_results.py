"""Publish the district facts a live forecast may use, dated by first observation.

The forecast receives the opening FP, complete intermediate holdings, confirmed
exclusions and final results at the observation time of each publication.
"""

import gzip
import json
import re
from urllib.parse import urlsplit

from vec_2026_feed import write_complete
from vec_distribution_reader import read_distribution, UnrecognisedDistribution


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
    # The first reader cached just FP and final pairs. Re-read existing raw
    # pages once, preserving when each intermediate stage was first observed.
    rebuild = rebuild or archive.setting('forecast_reader', '') != 'published-piles-1'
    with db:
        if rebuild:
            db.execute('DELETE FROM forecast_facts')
        rows = db.execute("""SELECT r.* FROM revisions r LEFT JOIN forecast_facts f ON f.revision=r.id
            WHERE f.revision IS NULL AND r.district != '' AND r.role IN
            ('district','probe','distribution','attachment') ORDER BY r.id""").fetchall()
        for row in rows:
            facts = None
            # A district's new page can also link to an older election's
            # results. Dates in a VEC /results/ path identify that publication,
            # whereas the collector's archive year identifies the target.
            dated = re.search(r'/((?:19|20)\d\d)-(?:state-election-)?results(?:/|$)',
                              urlsplit(row['resolved']).path, re.I)
            if row['hash'] and (not dated or int(dated[1]) == year):
                body = gzip.decompress(archive.raw(row['hash']).read_bytes())
                try:
                    facts = forecast_facts(read_distribution(body, row['district'], row['mime']))
                except UnrecognisedDistribution:
                    # An unfamiliar transfer row still goes to operator review.
                    # Its failure cannot turn a validated opening FP into a
                    # provisional count or justify fixing the final pairing.
                    if b'total first preference votes recorded for each candidate' in body.lower():
                        try:
                            facts = forecast_facts(read_distribution(body, row['district'], row['mime'], opening_only=True))
                        except UnrecognisedDistribution:
                            pass
            db.execute('INSERT INTO forecast_facts VALUES (?,?)', (row['id'], json.dumps(facts, sort_keys=True)))
    path = archive.folder / 'official-district-results.json'
    revision = str(db.execute('SELECT coalesce(max(revision),0) FROM forecast_facts').fetchone()[0])
    # Mark the revision delivered only after the atomic replacement succeeds.
    # A locked file or an exit after the database commit can then be recovered
    # on the next sweep, even with unchanged source pages.
    if not rebuild and path.is_file() and archive.setting('forecast_published', '') == revision:
        return
    if not rebuild and not path.exists() and archive.setting('forecast_empty', '') == revision:
        return
    sources, history, revised_from = {}, {}, {}
    for row in db.execute("""SELECT id,seen,district,url,facts FROM forecast_facts JOIN revisions
            ON revision=id ORDER BY id"""):
        seat = row['district']
        pages = sources.setdefault(seat, {})
        facts = json.loads(row['facts'])
        previous = pages.get(row['url'])
        if facts:
            if previous and previous[1] == facts:
                continue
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
        elif previous:
            del pages[row['url']]
        else:
            continue
        current = combined_facts({url: entry for url, entry in pages.items()
                                  if entry[0] >= revised_from.get(seat, 0)})
        changes = history.setdefault(seat, [])
        if not changes or changes[-1]['result'] != current:
            changes.append({'available_at': row['seen'], 'result': current})
    if not history and not path.exists():
        archive.set('forecast_empty', revision)
        archive.set('forecast_reader', 'published-piles-1')
        return
    data = (json.dumps({'schema': 1, 'election': f'{year}vic', 'districts': history},
                       ensure_ascii=False, sort_keys=True, separators=(',', ':')) + '\n').encode()
    if not path.exists() or path.read_bytes() != data:
        write_complete(path, data)
    archive.set('forecast_published', revision)
    archive.set('forecast_reader', 'published-piles-1')
