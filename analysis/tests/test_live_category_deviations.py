"""Check the public category comparisons without running the simulator."""
import math
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'uploads'))
from live_pipeline.category_deviations import forecast_rows


class CategoryDeviationTests(unittest.TestCase):
    def test_projected_volume_party_selection_and_signed_units(self):
        def booth(venue, vote, total):
            return dict(booth_type=venue, vote_type=vote,
                        fp_votes_projected={'0': total * .4, '1': total * .5, '2': total * .1},
                        tpp_votes_projected={'0': total * .5, '1': total * .5})
        # The extra category qualifies exactly at 1% of all projected FP votes.
        booths = {'hall': booth('Normal', 'Ordinary', 880), 'centre': booth('PPVC', 'Ordinary', 100),
                  'mobile': booth('Remote', 'Ordinary', 10), 'prison': booth('Prison', 'Ordinary', 9),
                  'postal': booth('Other', 'Postal', 1)}
        record = dict(bias=25 * math.log(49 / 51), std_dev=2)
        categories = ['booth_type/PPVC', 'booth_type/Remote', 'booth_type/Prison', 'vote_type/Postal']
        biases = {f'{metric}/{key}': record for key in categories for metric in ['tpp', 'fp/0', 'fp/2', 'fp/99']}
        evidence = dict(booths=booths, category_biases=biases)
        report = dict(partyAbbr=[[0, 'ALP'], [2, 'GRN'], [99, 'IND']], fpFrequencies=[[0, [1]]],
                      fpTrend=[[2, [1]]], voteTotalThresholds=[.1, .5, 1, 2.5, 5, 10, 25, 50, 75, 90, 95, 97.5, 99, 99.5, 99.9])
        rows = {row['key']: row for row in forecast_rows(evidence, report, {'postal': 'Postal Votes'})}
        self.assertEqual(set(rows), set(categories) - {'booth_type/Prison'})
        postal = rows['vote_type/Postal']
        self.assertEqual(postal['label'], 'Postal Votes')
        self.assertEqual(postal['tpp'][7], -1.)
        self.assertEqual(postal['tpp'], sorted(postal['tpp']))
        self.assertLess(postal['tpp'][4], -1)
        self.assertGreater(postal['tpp'][10], -1)
        self.assertEqual(set(postal['fp']), {'0', '2'})
        self.assertLess(abs(postal['fp']['2'][7]), abs(postal['fp']['0'][7]))
        legacy = dict(report, partyAbbr=dict(report['partyAbbr']), fpTrend=dict(report['fpTrend']))
        self.assertEqual(forecast_rows(evidence, report, {}), forecast_rows(evidence, legacy, {}))
        del biases['tpp/vote_type/Postal']
        self.assertEqual(next(row for row in forecast_rows(evidence, report, {}) if row['label'] == 'Postal')['tpp'], [0.])
        self.assertEqual(forecast_rows({}, report, {}), [])
