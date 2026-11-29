"""Build the 2024 Queensland ranking priors from information available on 25 October.

ECQ's official 2020 distributions identify actual transfers at individual
exclusions. Its separate election-night counts, published by Antony Green,
identify which finalist was ranked higher on a particular party's original
ballots. The two observations answer different questions. The forecast README
documents their denominators, the 2024 cards and the less certain assumptions.
"""

import argparse
from collections import Counter, defaultdict
from itertools import permutations
import json
from pathlib import Path

from .prepare_qld_live import read_state_election


PARTIES = {'Australian Labor Party': 'ALP', 'The Greens': 'GRN',
           "Pauline Hanson's One Nation": 'ON'}
CORE = {'ALP', 'LNP', 'GRN', 'ON'}
ARCHIVE = 'https://resultsdata.elections.qld.gov.au/XMLData/publicResults_State2020_aurukun2020_Final.zip'
ORDERS = list(permutations('ABC'))


def read_exclusions(election):
    """Separate original four-party ballots from later, potentially mixed piles."""
    original = defaultdict(Counter)
    local = defaultdict(list)
    districts = election.findall('districts/district')
    if len(districts) != 93 or election.get('electionDay') != '2020-10-31':
        raise ValueError('Expected the 93 districts in the 2020 Queensland state election.')
    for district in districts:
        name = district.get('districtName')
        parties = {c.get('ballotOrderNumber'): PARTIES.get(c.get('partyCode'), c.get('partyCode'))
                   for c in district.findall('candidates/candidate')}
        summary = district.find("countRound[@id='4']/preferenceDistributionSummary")
        if summary is None or summary.find('preferenceDistribution') is None:
            raise ValueError(f'Missing official preference distribution for {name}. Use the final archive.')
        primaries = {c.get('ballotOrderNumber'): int(c.findtext('count'))
                     for c in summary.findall('primaryVotes/candidate')}
        for exclusion in summary.findall('preferenceDistribution'):
            number = exclusion.get('excludedBallotOrder')
            donor = parties[number]
            recipients = exclusion.findall('candidatePreferences')
            transfers = {parties[c.get('ballotOrderNumber')]: int(c.findtext('count')) for c in recipients}
            if len(transfers) != len(recipients) or int(exclusion.findtext('exhausted/count')):
                continue
            inherited = int(exclusion.findtext('votesDistributed')) - primaries[number]
            if inherited == 0 and len(transfers) == 3 and set(transfers) | {donor} == CORE:
                original[donor].update(transfers)
            # These contests have identifiable returning incumbents or another
            # KAP candidate in Cook. A half-weight local exclusion informs the
            # new rankings while allowing different candidates and campaigns.
            # The major-to-KAP observations use original ballots separately.
            kap = name in {'Hill', 'Hinchinbrook', 'Traeger', 'Cook'} and 'KAP' in transfers
            bolton = name == 'Noosa' and 'IND' in transfers
            if not ((kap and donor in {'GRN', 'ON'}) or (bolton and donor in {'ALP', 'GRN'})):
                continue
            if not (2 <= len(transfers) <= 4 and set(transfers) <= CORE | {'KAP', 'IND'}):
                continue
            row = dict(donor=donor, election='2020qld', source='ECQ final distribution',
                       original_votes=primaries[number], inherited_votes=inherited,
                       transfers=transfers, weight=0.5)
            if bolton:
                row['independent_name'] = 'Sandy Bolton'
            local[name].append(row)
    return original, local


def major_orders(comparisons):
    """Give the six orders equal starting weight, then match the two known pairs.

    Each pass scales orders on either side of each head-to-head contest in
    proportion. This supplies the least additional information about the
    unmeasured orderings consistent with the two supplied fractions.
    """
    weights = [1 / 6] * 6
    for _ in range(200):
        largest_error = 0.0
        for first, second, target in comparisons:
            ahead = [order.index(first) < order.index(second) for order in ORDERS]
            total = sum(w for w, higher in zip(weights, ahead) if higher)
            largest_error = max(largest_error, abs(total - target))
            weights = [w * (target / total if higher else (1 - target) / (1 - total))
                       for w, higher in zip(weights, ahead)]
        if largest_error < 1e-12:
            return weights
    raise ValueError('The historical major-party comparisons could not be reconciled.')


def minor_orders(counts, third, labor_over_lnp, labor_over_third=None):
    """Use unmixed four-party exclusions for first choice among the three rivals.

    A ballot already transferred to Labor ranks Labor above both alternatives.
    Subtract that known group from the head-to-head total to infer how often
    voters who transferred to the third party rank Labor above the LNP. An
    unobserved ordering of the last two parties splits evenly at the centre.
    """
    total = sum(counts.values())
    labor, lnp, other = (counts[p] / total for p in ('ALP', 'LNP', third))
    third_then_labor = labor_over_lnp - labor
    lnp_then_labor = lnp / 2 if labor_over_third is None else labor_over_third - labor
    return [labor / 2, labor / 2, lnp_then_labor, lnp - lnp_then_labor,
            third_then_labor, other - third_then_labor]


def profile(orders):
    """Convert complete orders into the five conditional choices used by the simulator."""
    if min(orders) <= 0 or abs(sum(orders) - 1) > 1e-10:
        raise ValueError('The observations are incompatible with positive six-order rankings.')
    abc, acb, bac, bca, cab, cba = orders
    ab = abc + acb + cab
    means = [ab, cab / ab, abc / (abc + acb), cba / (1 - ab), bac / (bac + bca)]
    # The one FP point means the same centre at all donor strengths. These
    # broad shared and district spreads are replay assumptions, not fitted
    # precision from the number of ballots in a historical district.
    return dict(primary_points=[dict(primary=0.1, means=[round(x, 9) for x in means])],
                election_concentration=[24] * 5, district_concentration=[9.666667] * 5)


def to_kap(donor, share):
    return dict(donor=donor, recipient='KAP', opponent='LNP' if donor == 'ALP' else 'ALP', share=share)


def make_settings(election):
    original, local = read_exclusions(election)
    districts = {name: {'historical_transfers': rows} for name, rows in local.items()}
    for name, donor, share in [('Hill', 'ALP', .840), ('Hinchinbrook', 'ALP', .777),
                              ('Traeger', 'LNP', .843), ('Cook', 'LNP', .816)]:
        districts[name]['additional_party_flows'] = [to_kap(donor, share)]
    # The order of A, B and C differs by donor. Labor ranks GRN/LNP/ON,
    # LNP ranks ALP/GRN/ON, and GRN and ON rank ALP/LNP/the other minor.
    profiles = {
        'labor': profile(major_orders([('A', 'B', .807), ('B', 'C', .576)])),
        'liberal_labor_first': profile(major_orders([('A', 'B', .60), ('C', 'A', .761)])),
        'liberal_greens_first': profile(major_orders([('A', 'B', .322), ('C', 'A', .761)])),
        'greens': profile(minor_orders(original['GRN'], 'ON', .801, .758)),
        'one_nation': profile(minor_orders(original['ON'], 'GRN', .338)),
    }
    return dict(schema_version=2, mode='active', model_version='qld2024-precount-rankings-1',
                sample_uncertainty=True, unknown_liberal_labor_first_probability=1,
                generic_concentrations=[24, 9.666667], profiles=profiles,
                additional_party_flows=[to_kap('ALP', .75), to_kap('LNP', .83)],
                districts=dict(sorted(districts.items())),
                live_report_flows=[['GRN', 'ALP', 'LNP'], ['ON', 'ALP', 'LNP'],
                                   ['ALP', 'LNP', 'KAP'], ['ON', 'LNP', 'KAP']],
                provenance=dict(evidence_cutoff='2024-10-25', historical_distribution=ARCHIVE,
                                method='See the ranked preferences section of forecasts/2024qld/README.md.'))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('archive', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    _, election = read_state_election(args.archive, 2020)
    args.output.write_text(json.dumps(make_settings(election), indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
