"""Read one VEC Assembly distribution. The collector archives the source separately.

The 2022 and 2026 tables alternate transfers from an excluded candidate's whole pile
with resulting totals for every candidate still standing. Preserve ballot-paper
names and district totals, including a final published stage with more than two
candidates. A later website format can supply another reader at this boundary.
"""

import re

from bs4 import BeautifulSoup


class UnrecognisedDistribution(ValueError):
    """The archived source needs review before its figures can be used."""

    opening = None


class EmptyDistribution(UnrecognisedDistribution):
    """The VEC has created the district distribution page ahead of its table."""


def words(element):
    return ' '.join(element.stripped_strings).strip()


def norm(value):
    return ' '.join(value.split()).casefold()


def number(value):
    if not re.fullmatch(r'(?:\d+|\d{1,3}(?:,\d{3})+)', value):
        raise UnrecognisedDistribution(f'Expected a whole ballot count, found {value!r}')
    return int(value.replace(',', ''))


def votes_row(cells, candidates):
    if len(cells) != len(candidates) + 2:
        raise UnrecognisedDistribution('Candidate column count changed within the table')
    votes = {name: number(value) for name, value in zip(candidates, cells[1:-1]) if value}
    total = number(cells[-1])
    if sum(votes.values()) != total:
        raise UnrecognisedDistribution(f'{cells[0]} does not add up to its published total')
    return votes, total


OPENING_LABELS = ('total first preference votes recorded for each candidate', 'first preference votes')
TRANSFER_2022 = re.compile(r'Transfer of ([\d,]+) ballot papers? of (.+?)\s*\(\d+(?:st|nd|rd|th) excluded candidate\)', re.I)
TRANSFER_2026 = re.compile(r'([\d,]+) ballot papers? transferred from \d+(?:st|nd|rd|th) excluded candidate,\s*(.+)', re.I)


def has_inline_distribution(body):
    """Find results embedded in a normal district page without matching explanatory prose."""
    soup = BeautifulSoup(body, 'html.parser')
    for heading in soup.find_all(['h1', 'h2', 'h3', 'caption']):
        if re.search(r'\b(?:preference distributions?|distribution of preferences?(?: votes)?)\b',
                     words(heading), re.I):
            if heading.parent.find('table') and 'indicative full preference distribution for information' not in norm(words(heading.parent)):
                return True
    return any(norm(words(cell)) in OPENING_LABELS for cell in soup.select('tr > :first-child'))


def district_summary(soup, district):
    # The district overview gives the piles at the latest published stage
    # before the separate detail page gives each transfer. A "preferred votes"
    # table may instead be the indicative TCP for a preselected pair.
    tables = {}
    for table in soup.find_all('table'):
        rows = [[words(c) for c in row.find_all(['th', 'td'], recursive=False)] for row in table.find_all('tr')]
        if rows and len(rows[0]) == 4 and [norm(x) for x in rows[0][:2]] == ['candidate', 'party']:
            key = norm(rows[0][2])
            if key in ('1st pref. votes', 'votes after distribution'):
                if key in tables:
                    raise UnrecognisedDistribution('Ambiguous district summary tables')
                totals = {}
                for row in rows[1:]:
                    if len(row) != 4 or not row[0] or row[0] in totals:
                        raise UnrecognisedDistribution('Invalid district summary row')
                    totals[row[0]] = number(row[2])
                tables[key] = totals
    fp, piles = tables.get('1st pref. votes'), tables.get('votes after distribution')
    if fp and (not piles or len(piles) < 2 or sum(piles.values()) != sum(fp.values())):
        # A district can finish its FP recheck before publishing a distribution.
        # The indicative TCP and the election-night "counted" percentage say
        # nothing about whether the FP tally has finished changing.
        heading = next((h for h in soup.find_all(['h2', 'h3'])
                        if norm(words(h)) in ('first preference votes', 'first preference results')), None)
        status = heading.parent.select_one('.results-description') if heading else None
        scope = rf'(?: (?:in|for) (?:this district|{re.escape(norm(district))} district))?'
        complete = (r'\b(?:we have (?:finished|completed) (?:rechecking (?:all |the )?(?:votes|first preferences?)|'
                    r'the recheck|counting (?:all |the )?first preferences?)' + scope +
                    r'|(?:the (?:first preference )?recheck|rechecking)' + scope +
                    r' (?:is (?:now )?complete|has been completed))\s*(?:[.!]|$)')
        if status and sum(fp.values()) and re.search(complete, norm(words(status))):
            return {'district': district, 'formal_votes': sum(fp.values()), 'first_preferences': fp,
                    'final_tcp': None, 'reader': 'vec-final-fp-v1'}
    if not fp or not piles or not piles.keys() <= fp.keys() or len(piles) < 2:
        raise UnrecognisedDistribution('Expected a distribution table or a district distribution summary')
    formal = sum(fp.values())
    if not formal or any(count < fp[name] for name, count in piles.items()):
        raise UnrecognisedDistribution('Distribution piles disagree with the first preferences')
    finished = 'we have finished the preference distribution for this district' in norm(words(soup))
    if finished and sum(piles.values()) != formal:
        raise UnrecognisedDistribution('Finished district summary and first preferences have different totals')
    # Two remaining candidates holding every formal ballot settle the count
    # even when the overview still carries the generic provisional notice.
    # This uses the "Votes after distribution" table. The separate indicative
    # TCP may use a different pairing and never enters this calculation.
    heading = next((h for h in soup.find_all(['h2', 'h3']) if norm(words(h)) == 'elected member'), None)
    member = heading.parent.select_one('p b, p strong') if heading else None
    elected = next((n for n in piles if norm(n) == norm(words(member))), None) if member else None
    complete_pair = len(piles) == 2 and sum(piles.values()) == formal
    member_agrees = member is None or (elected is not None and piles[elected] == max(piles.values()))
    if complete_pair and elected and member_agrees:
        finished = True
    result = {'district': district, 'formal_votes': formal, 'first_preferences': fp,
            'reported_piles': piles, 'published_as_finished': finished,
            'final_tcp': piles if complete_pair and member_agrees else None,
            'reader': 'vec-district-summary-v1'}
    if result['final_tcp'] and len(set(piles.values())) == 1 and elected:
        result['elected'] = elected
    return result


def has_district_heading(soup, district):
    heading = soup.find('h1')
    return heading is not None and re.match(r'^' + re.escape(district) + r'\b', words(heading), re.I) is not None


def district_page(body, district, mime):
    """Check the page belongs to this district before reading any count from it."""
    if 'html' not in mime and not body.lstrip().startswith(b'<'):
        raise UnrecognisedDistribution(f'No distribution reader for {mime or "unknown file type"}')
    soup = BeautifulSoup(body, 'html.parser')
    if not has_district_heading(soup, district):
        raise UnrecognisedDistribution('District heading missing or belongs to a different district')
    return soup


def reported_tpp(soup, *, include_zero=False):
    """Read the optional Labor–Coalition table on the district overview.
    Its candidates can differ from the final two. A zero placeholder or an
    unfamiliar layout supplies no TPP evidence. The watcher can request explicit
    zeros to distinguish a count reset from a missing or unreadable table.
    The archive separately checks the counts against the distribution available at that time."""
    tables = [t for t in soup.find_all('table')
              if (heading := t.find_previous(['h2', 'h3', 'caption'])) is not None
              and norm(words(heading)) == 'two-party-preferred vote']
    if len(tables) != 1:
        return None
    rows = [[words(cell) for cell in row.find_all(['th', 'td'], recursive=False)]
            for row in tables[0].find_all('tr')]
    if (len(rows) != 3 or [norm(v) for v in rows[0]] !=
            ['candidate', 'party', 'preferences', '% preferred votes']
            or any(len(row) != 4 for row in rows[1:])):
        return None
    try:
        counts = {name: number(count) for name, _, count, _ in rows[1:]}
    except UnrecognisedDistribution:
        return None
    return counts if len(counts) == 2 and all(counts) and (include_zero or sum(counts.values())) else None


def read_distribution(body, district, mime='text/html', *, opening_only=False):
    """Return the published FP, transfers and stages, or raise without inventing votes."""
    return distribution_from_page(district_page(body, district, mime), district, opening_only)


def distribution_from_page(soup, district, opening_only=False):
    tables = []
    for table in soup.find_all('table'):
        rows = [[words(c) for c in row.find_all(['th', 'td'], recursive=False)]
                for row in table.find_all('tr')]
        if len(rows) >= 2 and rows[1] and norm(rows[1][0]) in OPENING_LABELS:
            # In 2026 the candidate link and party label share a column.
            # Keep the ballot name alone so the feed roster can match it.
            if norm(rows[1][0]) == 'first preference votes':
                cells = table.find('tr').find_all(['th', 'td'], recursive=False)
                rows[0] = [words(cell.find('a') or cell) for cell in cells]
            tables.append(rows)
    if not tables:
        if 'distribution' in norm(words(soup.h1)) and not (soup.find('main') or soup).find('table'):
            raise EmptyDistribution('District distribution page has no table yet')
        return district_summary(soup, district)
    if len(tables) != 1:
        raise UnrecognisedDistribution('Expected one VEC distribution table with an opening FP row')
    header, opening, *rows = tables[0]
    candidates = header[1:-1]
    if (len(candidates) < 2 or not all(candidates) or len(set(map(norm, candidates))) != len(candidates)
            or norm(header[-1]) != 'total'):
        raise UnrecognisedDistribution('Unrecognised candidate header')
    fp, formal = votes_row(opening, candidates)
    if set(fp) != set(candidates) or not formal:
        raise UnrecognisedDistribution('Opening FP count is incomplete')
    opening_result = {'district': district, 'formal_votes': formal, 'first_preferences': fp,
                      'reader': 'vec-final-fp-v1', 'final_tcp': None}
    if opening_only:
        return opening_result
    try:
        return read_rounds(rows, candidates, fp, formal, district)
    except UnrecognisedDistribution as issue:
        # The opening account still stands if a later transfer is illegible.
        # Only the validated FP can be supplied to the forecast in that case.
        issue.opening = opening_result
        raise


def read_rounds(rows, candidates, fp, formal, district):
    # The source leaves a candidate's column empty after exclusion. A printed
    # zero still identifies a continuing candidate. A transfer belongs to the
    # entire excluded pile, which may contain earlier transfers into that pile.
    current = fp
    rounds = []
    pending = None
    for cells in rows:
        if not cells or not any(cells):
            continue
        label = cells[0]
        transfer = TRANSFER_2022.fullmatch(label) or TRANSFER_2026.fullmatch(label)
        if transfer and pending is None:
            excluded = next((name for name in current if norm(name) == norm(transfer[2])), None)
            # The newer table prints "Excluded" where the older table left
            # a blank. Accept it only in the named donor's column on this row.
            if excluded and len(cells) == len(candidates) + 2:
                column = candidates.index(excluded) + 1
                if norm(cells[column]) == 'excluded':
                    cells[column] = ''
            votes, total = votes_row(cells, candidates)
            if (excluded is None or total != current[excluded] or total != number(transfer[1])
                    or not votes.keys() <= current.keys() - {excluded}):
                raise UnrecognisedDistribution(f'Transfer inconsistent with excluded pile: {label}')
            pending = {'excluded': excluded, 'transfers': votes, 'transferred': total}
        elif norm(label) in ('progressive total', 'final total') and pending is not None:
            votes, total = votes_row(cells, candidates)
            expected = {name: count + pending['transfers'].get(name, 0)
                        for name, count in current.items() if name != pending['excluded']}
            if votes != expected or total != formal:
                raise UnrecognisedDistribution(f'{label} disagrees with the preceding transfer')
            pending.update(totals=votes, published_label=label)
            rounds.append(pending)
            current, pending = votes, None
        else:
            raise UnrecognisedDistribution(f'Unrecognised distribution row or order: {label}')

    # A publication can end between the transfer and its confirmation row.
    # Keep the reported transfer distinguishable from a verified stage.
    final_pair = current if len(current) == 2 and rounds and norm(rounds[-1]['published_label']) == 'final total' else None
    return {'district': district, 'formal_votes': formal, 'first_preferences': fp,
            'rounds': rounds, 'pending_transfer': pending, 'final_tcp': final_pair,
            'reader': 'vec-html-distribution-v1'}
