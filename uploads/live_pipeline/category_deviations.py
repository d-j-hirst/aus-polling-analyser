"""Translate the live model's category swing estimates into percentage points.

The model compares each type of vote with ordinary election-day booths in
the same districts, after allowing for its usual voting pattern. Each bias
and its standard deviation are in log-odds units. For display, apply them
at the party's projected ordinary share, held fixed across the percentiles.
This describes uncertainty about the shared category effect. It is distinct
from uncertainty about the final share of votes counted in that category.
"""
from collections import Counter
import math
from statistics import NormalDist

from .comparisons import pairs


STANDARD_CATEGORIES = {
    ('booth_type', 'PPVC'): 'PPVC / EVC',
    ('vote_type', 'EVC early'): 'EVC early',
    ('vote_type', 'Early'): 'Early',
    ('vote_type', 'Postal'): 'Postal',
    ('vote_type', 'Absent'): 'Absent',
    ('vote_type', 'PrePoll'): 'Pre-poll',
    ('vote_type', 'Provisional'): 'Provisional',
}


def _ordinary_and_category_votes(booths):
    """Count each reporting unit once. An Ordinary-labelled PPVC is an early
    centre. A declaration has its own vote type regardless of reporting place.
    The one per cent inclusion threshold uses all projected formal FP votes.
    For TPP the reference uses votes projected to reach either major side."""
    sizes = Counter()
    ordinary_fp, ordinary_tpp = Counter(), Counter()
    for booth in booths.values():
        vote = booth.get('vote_type') or 'Invalid'
        key = ('booth_type', booth.get('booth_type') or 'Invalid') if vote == 'Ordinary' else ('vote_type', vote)
        fp = booth.get('fp_votes_projected', {})
        sizes[key] += sum(fp.values())
        if key == ('booth_type', 'Normal'):
            ordinary_fp.update(fp)
            ordinary_tpp.update(booth.get('tpp_votes_projected', {}))
    return sizes, ordinary_fp, ordinary_tpp


def _bands(record, share, quantiles):
    """Convert the model's normal approximation on its working scale to a
    signed difference in vote share. The same adjustment in odds moves a
    party on 10% fewer points than a party on 50%."""
    if not 0 < share < 1:
        return None
    if record is None:
        # In a complete diagnostic a missing bias key means the live projection
        # applies no extra category swing (e.g. GRN at the first uncounted
        # PPVCs). It has no fitted spread to publish. One value denotes a
        # point estimate; fifteen identical values would claim certainty.
        return [0.]
    mean, sd = record.get('bias'), record.get('std_dev')
    if mean is None or not math.isfinite(mean) or (sd is not None and (not math.isfinite(sd) or sd < 0)):
        return None
    if sd is None:
        quantiles, sd = [0.], 0.
    odds = math.log(share / (1 - share))
    result = []
    for z in quantiles:
        log_odds = odds + (mean + sd * z) / 25
        exp = math.exp(-abs(log_odds))
        adjusted = (1 if log_odds >= 0 else exp) / (1 + exp)
        result.append(round(100 * (adjusted - share), 3))
    return result


def forecast_rows(evidence, report, labels):
    """Build a compact public table from the same capture's booth estimates
    and shared biases. Only named parties with an election-wide projection
    or trend qualify. Candidate IDs and synthetic Others pools are excluded."""
    evidence_rows = evidence.get('category_biases', {})
    thresholds = report.get('voteTotalThresholds') or []
    if not evidence_rows or len(thresholds) != 15 or not all(0 < q < 100 for q in thresholds):
        return []
    quantiles = [NormalDist().inv_cdf(q / 100) for q in thresholds]
    sizes, fp, tpp = _ordinary_and_category_votes(evidence.get('booths', {}))
    total, ordinary_fp, ordinary_tpp = sum(sizes.values()), sum(fp.values()), sum(tpp.values())
    if not total or not ordinary_fp:
        return []
    # Older files store the party tables as objects; newer reports use a
    # list of ID/value pairs. Resolve all three through the same party IDs.
    party_ids = {p for key in ('fpFrequencies', 'fpTrend')
                 for p, data in pairs(report.get(key)).items() if p.isdigit() and data}
    parties = [p for p, abbr in pairs(report.get('partyAbbr')).items() if p in party_ids and abbr]
    quantities = [('tpp', 'tpp', tpp['0'] / ordinary_tpp)] if ordinary_tpp else []
    quantities.extend((f'fp/{p}', p, fp[p] / ordinary_fp) for p in parties)
    rows = []
    for kind, category in dict.fromkeys([*STANDARD_CATEGORIES, *sorted(sizes)]):
        key = (kind, category)
        size = sizes[key]
        if (size <= 0 or category in ('Normal', 'Invalid') or
                (key not in STANDARD_CATEGORIES and size < total * .01)):
            continue
        row = dict(key=f'{kind}/{category}', label=labels.get(category.casefold(),
                   STANDARD_CATEGORIES.get(key, category)), fp={})
        for quantity, party, share in quantities:
            values = _bands(evidence_rows.get(f'{quantity}/{kind}/{category}'), share, quantiles)
            if values is not None:
                if quantity == 'tpp':
                    row['tpp'] = values
                else:
                    row['fp'][party] = values
        if row.get('tpp') or row['fp']:
            rows.append(row)
    return rows
