"""Explain what an official preference distribution settled in a forecast window.

The observed tallies belong to people on the ballot. The model's pairing
frequencies are percentages of all simulations. A conditional win percentage
uses only draws where those two people reached the final count.
"""
from collections import defaultdict

from . import commentary_format as display, count_context, pairing_commentary


def accounts(analysis):
    """Use only facts incorporated into this frozen forecast. Earlier exporter
    versions supplied the latest holding and grouped FP, without every round."""
    result = {}
    for seat in analysis.get('seats', ()):
        if seat.get('official_distribution'):
            result[seat['name']] = seat['official_distribution']
            continue
        old = seat.get('final_result') or seat.get('distribution_in_progress')
        if old:
            result[seat['name']] = {'legacy': old}
    return result


def legacy_account(old, roster, district):
    """Older grouped FP totals cannot establish that a single person won a
    majority. Use individually identified holdings and final TCP where available."""
    if 'legacy' not in old:
        return old
    row = old['legacy']
    people = list(roster)
    by_report = {str(c['report']): str(c['id']) for c in people}
    known_ids = set(by_report.values())
    for c in row.get('latest_holdings', ()):
        cid = str(c['candidate_id'])
        if cid in known_ids:
            continue
        matches = [p for p, who in district.get('candidates', {}).items() if who.get('name') == c['name']]
        # Without an unambiguous name match a person can still be named in
        # the transfer account. No party-level simulation belongs to them.
        key = matches[0] if len(matches) == 1 else str(-100001-int(cid))
        people.append(dict(id=cid, report=key, name=c['name'], party=(
            district['candidates'][key]['party'] if len(matches) == 1 else '')))
        by_report[key] = cid
        known_ids.add(cid)
    tcp = {}
    for item in row.get('tcp', ()):
        key = str(item['party_index'])
        if key not in by_report:
            person = district.get('candidates', {}).get(key, {})
            by_report[key] = key
            people.append(dict(id=key, report=key, name=person.get('name'), party=person.get('party')))
        tcp[by_report[key]] = int(item['value'])
    last = {str(c['candidate_id']): c['votes'] for c in row.get('latest_holdings', ())}
    return dict(roster=people, stages=[last] if last else [], tcp=tcp, legacy_fp=True,
                finalists=[by_report[str(k)] for k in row.get('finalists', ()) if str(k) in by_report],
                winner=by_report.get(str(row.get('winner'))))


def opening(account):
    if account.get('legacy_fp'):
        return {}
    return {str(c['id']): c['fp'] for c in account.get('roster', ())}


def majority(piles):
    total = sum(piles.values())
    return next((c for c, votes in piles.items() if votes * 2 > total), None)


def finalists(account, piles):
    pair = account.get('tcp') or account.get('finalists')
    if pair:
        return {str(c) for c in pair}
    # A complete three-candidate tally with a unique last candidate determines
    # the final two. A tie needs the commission's actual exclusion decision.
    if len(piles) == 3:
        last = [c for c, v in piles.items() if v == min(piles.values())]
        leaving = str(account.get('next_excluded'))
        if len(last) == 1 or leaving in last:
            return piles.keys() - {last[0] if len(last) == 1 else leaving}
    return set()


def possible_finalists(account, piles):
    """An identified lowest candidate cannot survive the next exclusion. Keep
    tied candidates possible until an official decision breaks that tie."""
    confirmed = finalists(account, piles)
    if confirmed:
        return confirmed
    if len(piles) < 3:
        return set(piles)
    lowest = [c for c in piles if piles[c] == min(piles.values())]
    pending = str(account.get('next_excluded'))
    return piles.keys() - ({pending} if pending in piles else set(lowest) if len(lowest) == 1 else set())


def pair_rates(summary, seat):
    result = {}
    draws = summary.get('iterations')
    for key, value in summary['seats'][seat].get('pairing_percent', {}).items():
        # The exporter stores a float proportion. Recover the exact frequency
        # at boundaries such as 500/10,000, which must count as exactly 5%.
        if draws:
            count = value*draws/100
            if abs(count-round(count)) < .001:
                value = 100*round(count)/draws
        result[tuple(sorted(key.split('/')))] = value
    return result


def selected_pairs(old, new):
    # Rank by the higher endpoint so a formerly likely contest that disappears
    # gets the same attention as a newly likely one. Both cutoffs are strict.
    pairs = sorted(old.keys() | new.keys(), key=lambda p: (-max(old.get(p, 0), new.get(p, 0)), p))
    return [p for i, p in enumerate(pairs) if max(old.get(p, 0), new.get(p, 0)) > (1 if i < 3 else 5)]


def pairing_points(seat, before, after, token, confirmed, possible, comparable):
    old, new = [pair_rates(s, seat) for s in (before, after)]
    points = []
    for pair in selected_pairs(old, new):
        a, b = pair
        previous, current = old.get(pair), new.get(pair)
        if not all(comparable(p) for p in pair):
            previous = None
        label = f'{token(a)} vs {token(b)}'
        if possible and not set(pair) <= possible and previous is not None and not current:
            line = f'{label} was ruled out (previously **{previous:.1f}%**).'
        elif current is None and previous is not None:
            # Rare simulated pairings are omitted from the numerical report.
            line = f'{label} had appeared in **{previous:.1f}%** of simulations and now falls below the reporting threshold.'
        elif current is None:
            continue
        elif previous is None:
            line = f'{label} now accounts for **{current:.1f}%** of simulations.'
        elif display.decimal(previous) == display.decimal(current):
            line = f'{label} held at **{current:.1f}%** of simulations.'
        else:
            verb = 'rose' if current > previous else 'fell'
            line = f'{label} {verb} from **{previous:.1f}%** to **{current:.1f}%** of simulations.'
        if current and (not confirmed or set(pair) == confirmed):
            wins = [pairing_commentary.pair_win_rate(s, seat, a, b) for s in (before, after)]
            prior, now = wins
            # Five points in wins within the same pairing is the editorial
            # threshold. For a confirmed pairing, also give the current outlook.
            if now and prior and previous is not None and abs(now[1] - prior[1]) >= 5:
                line += (f' The chance of {token(a)} winning that matchup '
                         f'{"rose" if now[1] > prior[1] else "fell"} from **{prior[1]:.1f}%** to **{now[1]:.1f}%**.')
            elif now and confirmed:
                favoured = a if now[1] >= 50 else b
                line += f' {token(favoured)} wins **{max(now[1], 100-now[1]):.1f}%** of simulations of that matchup.'
        points.append(line)
    return points


def pp_difference(change):
    value = display.decimal(abs(change))
    if value == '0.0':
        return 'within **0.05 pp** of the earlier estimate'
    return f'**{value} pp {"above" if change > 0 else "below"}** the earlier estimate'


def ordinal(n):
    suffix = 'th' if 10 < n % 100 < 14 else {1: 'st', 2: 'nd', 3: 'rd'}.get(n % 10, 'th')
    return {3: 'third', 4: 'fourth', 5: 'fifth', 6: 'sixth'}.get(n, f'{n}{suffix}')


def field_size(n):
    return {2:'two', 3:'three', 4:'four', 5:'five', 6:'six'}.get(n, str(n))


def key_transfer(stages, forecasts, person, contenders):
    """Select one transfer that explains the period, preferring an overtake
    among contenders, then the largest unexpected movement of district votes.
    A missing round or a revised opening cannot establish a donor's transfers."""
    best = None
    for previous, current in zip(stages, stages[1:]):
        lost = previous.keys() - current.keys()
        if (len(lost) != 1 or not current.keys() < previous.keys() or sum(previous.values()) != sum(current.values())
                or any(current[c] < previous[c] for c in current)):
            continue
        donor, = lost
        size = previous[donor]
        if not size:
            continue
        estimate = next((r['recipients'] for r in forecasts if str(r['donor']) == donor
                         and r['recipients'].keys() == current.keys() and r['draws'] >= 20), {})
        recipients = sorted(current, key=lambda c: (previous[c]-current[c], c))
        shown = [c for c in recipients if len(current) <= 3 or c in contenders or c == recipients[0]]
        gains = {c: current[c]-previous[c] for c in current}
        crossings = [(c, d) for c in shown for d in shown if previous[c] < previous[d] and current[c] > current[d]]
        surprise = max((abs(gains[c]-size*estimate[c]['transfer']/100) for c in shown), default=0) if estimate else 0
        score = (bool(crossings), surprise, size)
        if best and score <= best[0]:
            continue
        splits = []
        for c in shown:
            share = 100*gains[c]/size
            phrase = f'{person(c)} received **{gains[c]:,} ({share:.1f}%)**'
            if estimate:
                phrase += ', '+pp_difference(share-estimate[c]['transfer'])
            splits.append(phrase+'.')
        point = f'When {person(donor)} was excluded in {ordinal(len(previous))} place, **{size:,} votes** were distributed. '
        points = [point+' '.join(splits)]
        overtake = None
        if crossings:
            c, d = max(crossings, key=lambda pair: gains[pair[0]]-gains[pair[1]])
            overtake = c, d
        # Once only the finalists remain, the result line gives their margin.
        # Keep the transfer split but reserve the extra gap for earlier rounds.
        if overtake and len(current) > 2:
            gap = current[c]-current[d]
            share = 100*gap/sum(current.values())
            point = f'With {field_size(len(current))} candidates left, {person(c)} led {person(d)} by **{gap:,} votes ({share:.1f} pp)**'
            if estimate:
                difference = share-(estimate[c]['district']-estimate[d]['district'])
                if round(difference, 1):
                    point += f', **{abs(difference):.1f} pp {"more" if difference > 0 else "less"}** than projected'
            points.append(point+'.')
        best = score, points, (donor, len(previous), current, overtake)
    return (best[1], best[2]) if best else ([], None)


def stages_in_period(stages, prior, last, tcp, first_majority):
    # Only rounds after the starting holding belong to this window. A newly
    # available overview may skip stages. Compare adjacent holdings only where
    # the arithmetic establishes a single complete transfer.
    if prior in stages:
        stages = stages[stages.index(prior):]
    elif prior and last.keys() < prior.keys() and sum(prior.values()) == sum(last.values()):
        stages = [prior, *(s for s in stages if s.keys() < prior.keys())]
    elif prior:
        stages = [prior] if tcp and tcp.keys() < prior.keys() and sum(tcp.values()) == sum(prior.values()) else [last]
    if first_majority in stages:
        stages = stages[:stages.index(first_majority)+1]
    elif tcp:
        stages.append(tcp)
    return stages


def confirms_previous_count(before, seat, booths, tcp, report, winner, runner):
    """Distinguish confirmation of an almost complete indicative count from a
    forecast that happened to be accurate. Compare the same two people at the
    start of this reporting period, using only counted ballots."""
    published = before.get('published_district_tcp', {}).get(seat)
    if published is not None:
        # A published district total takes precedence over retained booth
        # figures after the commission withdraws or realigns a count.
        counts = published['candidates']
        first, second = winner, runner
    else:
        counts = count_context.counted_tcp_totals(booths)
        first, second = report[winner], report[runner]
    if not counts or counts.keys() != {first, second} or counts[first] <= counts[second]:
        return False
    counted, final = sum(counts.values()), sum(tcp.values())
    # Require ballot totals within 1% (allowing small rechecks in either
    # direction), the same winner, and a change in their share that rounds
    # to zero at the precision used elsewhere in Highlights.
    return (abs(counted-final) <= .01*final and tcp[winner] > tcp[runner]
            and display.decimal(abs(100*tcp[winner]/final - 100*counts[first]/counted)) == '0.0')


def final_result(seat, before, old_pairs, new, previous_tcp, person, report, comparable, points, previous_booths):
    """Give the actual margin and compare with the indicative count and
    earlier forecast for these same finalists. A tie may await an official winner."""
    tcp = new['tcp']
    winner, runner = sorted(tcp, key=lambda c: (-tcp[c], c != str(new.get('winner')), c))
    gap = tcp[winner]-tcp[runner]
    share = 100*tcp[winner]/sum(tcp.values())
    head = (f'{person(winner)} won by **{gap:,} votes** over {person(runner)}, with **{share:.1f}%** of the final TCP.'
            if gap else f'the final TCP was tied at **{tcp[winner]:,} votes each** for {person(winner)} and {person(runner)}.')
    if not gap and new.get('winner') is not None:
        head += f' {person(str(new["winner"]))} was elected.'
    if previous_tcp and gap:
        head = f'the revised final TCP gives {person(winner)} a **{gap:,}-vote** win over {person(runner)} (**{share:.1f}%**).'
    a, b = report[winner], report[runner]
    context = []
    if comparable(a) and comparable(b):
        earlier = before['seats'][seat]
        key = tuple(sorted((a, b)))
        if key in old_pairs:
            context.append(f'The earlier forecast gave this pairing a **{old_pairs[key]:.1f}%** chance.')
        matches_count = not previous_tcp and confirms_previous_count(
            before, seat, previous_booths, tcp, report, winner, runner)
        benchmarks = ['in line with the previous TCP count'] if matches_count else []
        median = count_context.district_tcp_median(earlier, a, b)
        if median is not None and (not matches_count or display.decimal(abs(share-median)) != '0.0'):
            benchmarks.append(pp_difference(share-median)+' for this pairing')
        if benchmarks:
            context.append(f'The final share for {person(winner)} was '+', and '.join(benchmarks)+'.')
    if context:
        points.insert(0, ' '.join(context))
    return head, points


def district_story(seat, before, after, old, new, forecasts, previous_booths=()):
    """Compare only the facts first incorporated within these two endpoints.
    Stop at the first absolute majority, including one on FP. A final TCP or
    an official revision can still settle a new fact after that point."""
    if old == new:
        return None
    current = after['seats'][seat]
    old = legacy_account(old, new.get('roster', []), before['seats'][seat])
    new = legacy_account(new, old.get('roster', []), current)
    district = '{seat:'+seat+'}'
    holder = current.get('holder', {})
    entities = {district: dict(kind='seat', seat=seat, label=seat, holder_margin=holder.get('margin'),
                               holder_party=after['parties'].get(holder.get('party_id')))}
    roster = {str(c['id']): c for c in new.get('roster', ())}
    report = {c: str(row['report']) for c, row in roster.items()}
    by_report = {v: k for k, v in report.items()}

    def token(p):
        key = '{candidate:'+seat+':'+p+'}'
        info = current.get('candidates', {}).get(p) or before['seats'][seat].get('candidates', {}).get(p, {})
        row = roster.get(by_report.get(p), {})
        badge = (info.get('party') if int(p) >= 0 else None) or row.get('party') or info.get('party') or after['parties'].get(p, '')
        # A party candidate keeps the report's display name. Independents
        # use the person identified on the ballot, including a second
        # independent occupying a separate slot in this district.
        ballot = row.get('name')
        label = info.get('name')
        if ballot and (not label or badge == 'IND' or row.get('party') == 'IND'):
            label = ballot
            if ',' in ballot:
                last, first = ballot.split(',', 1)
                label = first.strip()+' '+last.strip().title()
        label = label or badge or 'an unnamed candidate'
        entities[key] = dict(kind='candidate', seat=seat, party_id=p, label=label, party=badge)
        return key

    def person(c):
        return token(report[c]) if c in report else 'a candidate'

    def comparable(p):
        earlier = next((r for r in old.get('roster', ()) if str(r['report']) == p), None)
        if earlier and p in by_report:
            return str(earlier['id']) == by_report[p]
        # Unconfigured candidates sharing a generic forecast slot cannot be
        # identified retrospectively without a ballot identity at both ends.
        if int(p) < 0 or before['parties'].get(p) != after['parties'].get(p):
            return False
        old_name = before['seats'][seat].get('candidates', {}).get(p, {}).get('name')
        new_name = current.get('candidates', {}).get(p, {}).get('name') or roster.get(by_report.get(p), {}).get('name')
        return not old_name or not new_name or sorted(old_name.lower().replace(',', '').split()) == sorted(new_name.lower().replace(',', '').split())

    def story(head, points=()):
        return dict(headline=f'In {district}, '+head, points=list(points), entities=entities)

    if not new:
        return story('the forecast no longer uses the earlier official distribution and has resumed estimating the result.')
    initial = opening(new)
    stages = [initial, *new.get('stages', ())]
    old_stages = [opening(old), *old.get('stages', ())]
    last, prior = stages[-1], old_stages[-1]
    tcp = new.get('tcp', {})
    previous_tcp = old.get('tcp', {})
    # At a tied final count the commission's decision is new information even
    # when both tallies stay fixed. At an ordinary final count the votes already
    # identify the winner, including in older exports without a winner field.
    tied_decision = len(tcp) == 2 and len(set(tcp.values())) == 1 and str(new.get('winner')) != str(old.get('winner'))
    final_changed = tcp != previous_tcp or tied_decision
    if tcp and not final_changed:
        return None
    earlier_majority = majority(prior)
    first_majority = next((s for s in stages if majority(s) is not None), {})
    secured = majority(first_majority)
    pair = finalists(new, last)
    old_pair = finalists(old, prior)
    confirmed = {report[c] for c in pair if c in report}
    old_pairs, new_pairs = pair_rates(before, seat), pair_rates(after, seat)
    contenders = {by_report[p] for pair_key in selected_pairs(old_pairs, new_pairs) for p in pair_key if p in by_report}
    if earlier_majority and secured == earlier_majority and not tcp:
        return None
    stages = stages_in_period(stages, prior, last, tcp, first_majority)
    points, transfer = key_transfer(stages, forecasts, person, contenders)
    if tcp:
        head, points = final_result(seat, before, old_pairs, new, previous_tcp, person, report,
                                    comparable, [] if earlier_majority else points, previous_booths)
        return story(head, points)
    if secured:
        share = 100*first_majority[secured]/sum(first_majority.values())
        when = 'on FP votes alone' if first_majority == initial else f'with {field_size(len(first_majority))} candidates remaining'
        return story(f'{person(secured)} secured a majority {when}, with **{share:.1f}%** of the formal vote.', points)
    if previous_tcp:
        return story('the earlier final TCP has been withdrawn. The forecast is again estimating the final result.')
    if not old and not new.get('stages') and not pair:
        return story('the forecast now uses the final FP figures.')
    pending = str(new.get('next_excluded'))
    tie_resolved = (pending in last and pending != str(old.get('next_excluded'))
                    and list(last.values()).count(last[pending]) > 1)
    if prior == last and old_pair == pair and not tie_resolved:
        return None
    if old.get('legacy_fp') and not prior and not new.get('stages') and not pair:
        return None
    if earlier_majority and not secured:
        head = 'the revised distribution leaves the winner open again.'
    elif not last:
        return story('the forecast now uses revised official FP figures.')
    elif old and prior and last.keys() == prior.keys() and last != prior:
        head = 'the forecast now uses revised totals from the distribution of preferences.'
    elif len(pair) == 2 and old_pair != pair:
        a,b = sorted(pair, key=lambda c: (-last.get(c, 0), c))
        prob = old_pairs.get(tuple(sorted(confirmed))) if all(comparable(p) for p in confirmed) else None
        # The probability is of the final pairing, not of a particular donor
        # or transfer size. Attach the qualifier only to the pairing.
        qualifier = ' as expected' if prob is not None and prob >= 90 else ' unexpectedly' if prob is not None and prob <= 10 else ''
        if transfer and transfer[2] == last and transfer[3] and transfer[3][0] in pair and transfer[3][1] not in pair:
            donor, place, _, (up, down) = transfer
            other, = pair - {up}
            head = (f'after {person(donor)} was excluded in {ordinal(place)} place, {person(up)} overtook {person(down)} '
                    f'and will face {person(other)} in the final two{qualifier}.')
        else:
            head = f'{person(a)} and {person(b)} reached the final two{qualifier}.'
    elif tie_resolved:
        head = f'the tie for last place was resolved with the exclusion of {person(pending)}.'
    else:
        head = f'{field_size(len(last))} candidates remain in the distribution of preferences.'
    possible = {report[c] for c in possible_finalists(new, last) if c in report}
    outlook = pairing_points(seat, before, after, token, confirmed, possible, comparable)
    old_wins = before['seats'][seat].get('win_percent', {})
    moves = [(abs(v-old_wins[p]),p,v,old_wins[p]) for p,v in current.get('win_percent', {}).items()
             if p in old_wins and comparable(p) and abs(v-old_wins[p]) >= 1]
    if moves:
        _,p,v,u = max(moves)
        movement = f'the win chance for {token(p)} {"rose" if v > u else "fell"} to **{v:.1f}% ({v-u:+.1f} pp)**'
        points.insert(0, movement[0].upper()+movement[1:]+'.')
        if not confirmed and transfer and not tie_resolved:
            donor, place, _, _ = transfer
            head = f'{movement} after the exclusion of {person(donor)} in {ordinal(place)} place.' if len(stages) == 2 else (
                f'{movement} as the distribution narrowed to {field_size(len(last))} candidates.')
    elif not confirmed and not tie_resolved and prior != last:
        # The main change can be the runner-up, even when every likely final
        # favours the same winner. Lead with the most likely current pairing
        # when the distribution materially changed its probability.
        if new_pairs:
            pair = max(new_pairs, key=new_pairs.get)
            chance = new_pairs[pair]
            earlier = old_pairs.get(pair)
            if earlier is not None and all(comparable(p) for p in pair) and abs(chance-earlier) >= 1:
                a,b = pair
                head = (f'the chance of a final two between {token(a)} and {token(b)} '
                        f'{"rose" if chance > earlier else "fell"} to **{chance:.1f}%**, with {field_size(len(last))} candidates left.')
    return story(head, points+outlook)


def changes(before, after, old_evidence, new_evidence):
    old, new = (ev.get('official_distributions', {}) for ev in (old_evidence, new_evidence))
    expected = old_evidence.get('distribution_projections', {})
    results = {}
    previous_booths = defaultdict(list)
    for booth in old_evidence.get('booths', {}).values():
        previous_booths[booth['seat_name']].append(booth)
    for seat in sorted(old.keys() | new.keys()):
        if seat in before['seats'] and seat in after['seats']:
            item = district_story(seat, before, after, old.get(seat, {}), new.get(seat, {}),
                                  expected.get(seat, ()), previous_booths[seat])
            if item:
                results[seat] = item
    return results


def add_to_edition(edition, stories):
    """Use the same official account in both editions, including a quiet or
    same-feed update. Keep every final result in the district details even
    on a day when more than ten district headlines reach the website."""
    if not stories:
        return edition
    text = edition.get('text') or {}
    summary = text.get('summary', '')
    ordinary = summary.split('\n- ')[1:] if summary.startswith('Key changes:') else []
    replaced = {'{seat:'+s+'}' for s in stories}
    def keep(line):
        seats = {t for t in display.TOKEN.findall(line) if t.startswith('{seat:')}
        return not (len(seats) == 1 and seats <= replaced)
    heads = [s['headline'] for s in stories.values()]
    heads.extend(line for line in ordinary if keep(line))
    details = []
    entities = dict(edition.get('entities', {}))
    for seat, item in stories.items():
        # Each district remains readable by itself if its summary is clipped.
        points = item['points']
        if points or len(stories) > 10:
            # A final result always has a durable seat detail when the website's
            # headline cap could hide it. Elsewhere the selected detail supplies
            # the counts supporting the headline without repeating it verbatim.
            intro = item['headline'].split('}, ', 1)[-1]
            if not points or len(stories) > 10 or 'final TCP' in intro:
                points = [intro[:1].upper()+intro[1:], *points]
            details.append({'seats':[seat], 'text': f'In {{seat:{seat}}}:\n- '+
                            '\n- '.join(points)})
        entities.update(item['entities'])
    details.extend(s for s in text.get('developments', ())
                   if not (len(s.get('seats', ())) == 1 and s['seats'][0] in stories))
    if summary and not ordinary and edition.get('status') == 'complete' and edition.get('kind') not in (
            'distribution_update', 'no_new_counting', 'minor_changes', 'revised_forecast', 'call_update', 'rules_based'):
        heads.append(summary)
    published = dict(edition)
    if edition.get('status') != 'complete' or edition.get('kind') in ('distribution_update','no_new_counting','minor_changes','call_update','revised_forecast'):
        published.update(source='local', kind='rules_based')
        published.pop('reason', None)
    return dict(published, status='complete', format='seat-bullets-v1', entities=entities,
                text=dict(text, summary='Key changes:\n- '+'\n- '.join(display.limit_seat_headlines(heads)),
                          developments=details, insufficient_evidence=False))
