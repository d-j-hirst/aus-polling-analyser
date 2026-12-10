"""Exercise the published distribution and simulator comparisons as readers see them."""
from copy import deepcopy
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]/'uploads'))
from live_pipeline import activity, comparisons, distribution_highlights as highlights
from live_pipeline.storage import atomic, read
from live_pipeline.worker import Processor
from tests.test_live_automation import config, numerical, put


def forecast(frequencies, wins=None):
    return {'iterations': 10000, 'parties': {'0':'ALP','1':'LIB','2':'GRN','3':'IND'},
            'seats': {'Example': {'pairing_percent': frequencies, 'win_percent': {'0':65,'1':25,'2':10},
                                  'candidates': {}, 'tcp_percentiles': {'0/2': {'50':53}}}},
            'conditional_wins': {'Example':wins or {}}}


def account(stages=(), **kwargs):
    people = [('A North', 'ALP', 32), ('B West','LIB',24), ('C East','GRN',21),
              ('D South','IND',15), ('E Far','IND',8)]
    return dict(roster=[dict(id=i+10,report=i,name=n,party=p,fp=v) for i,(n,p,v) in enumerate(people)],
                stages=list(stages), **kwargs)


class DistributionHighlightsTests(unittest.TestCase):
    previous = forecast({'0/1':60,'0/2':30,'0/3':10}, {'0/1':70, '0/2':65,'0/3':80})
    current = forecast({'1/0':35,'0/2':63,'0/3':2}, {'1/0':40,'0/2':70,'0/3':80})
    four = {'10':34,'11':25,'12':24,'13':17}
    three = {'10':39,'11':27,'12':34}

    def story(self, old, new, forecasts=()):
        return highlights.district_story('Example', self.previous, self.current, old, new, forecasts)

    def test_names_for_party_candidates_and_independents(self):
        record = numerical('f00000002','2026-03-22T14:00:00')
        record['report']['seatCandidateNames'][0].append([1,'Preferred Name'])
        summary = comparisons.summary(record)
        seat = record['report']['seatNames'][0]
        self.assertNotIn('1',summary['seats'][seat]['win_percent'])
        self.assertEqual(summary['seats'][seat]['candidates']['1']['name'], 'Preferred Name')

        after = deepcopy(self.current)
        after['seats']['Example']['candidates'] = {
            '0':dict(name='Liz McKay',party='ALP'), '3':dict(name='Earlier independent',party='IND')}
        result = account([self.four])
        result['roster'][0]['name'] = 'MCKAY, Elizabeth Anne'
        result['roster'][3]['name'] = 'SOUTH, Danielle'
        story = highlights.district_story('Example', self.previous, after, account(), result, [])
        names = story['entities']
        self.assertEqual(names['{candidate:Example:0}']['label'], 'Liz McKay')
        self.assertEqual(names['{candidate:Example:3}']['label'], 'Danielle South')
        self.assertEqual(names['{candidate:Example:1}']['label'], 'B West')

    def test_pair_priority_uses_both_ends_and_strict_cutoffs(self):
        old = {('0','1'):82, ('0','2'):5, ('0','3'):1, ('1','2'):6, ('1','3'):6}
        new = {('0','1'):12, ('0','2'):5, ('0','3'):1, ('1','2'):6, ('1','3'):6, ('2','3'):70}
        self.assertEqual(highlights.selected_pairs(old,new), [('0','1'),('2','3'),('1','2'),('1','3')])
        self.assertEqual(highlights.selected_pairs({('0','1'):98,('0','2'):1.01,('0','3'):1},{}),
                         [('0','1'),('0','2')])

    def test_rounds_and_benchmarks_compare_with_window_start(self):
        old = account([self.four])
        new = account([self.four,self.three])
        final = forecast({'0/2':100}, {'0/2':72})
        baseline = {'draws':100,'donor':13,'recipients':{
            '10':{'transfer':40,'district':40}, '11':{'transfer':20,'district':31}, '12':{'transfer':40,'district':29}}}
        result = highlights.district_story('Example', self.previous, final, old, new, [baseline])
        text = ' '.join(result['points'])
        self.assertIn('fourth place, **17 votes**', text)
        self.assertIn('**10 (58.8%)**, **18.8 pp above**', text)
        self.assertIn('**7 votes (7.0 pp)**, **9.0 pp more**', text)
        self.assertIn('**30.0%** to **100.0%**', text)
        self.assertIn('**65.0%** to **72.0%**', text)
        self.assertIn('ruled out (previously **60.0%**)', text)
        self.assertIn('overtook',result['headline'])
        # A different window starts before either transfer and the old model
        # listed the pairing in a different proportion of all simulations.
        earlier = forecast({'0/2':97,'0/1':3}, {'0/2':73})
        story = highlights.district_story('Example', earlier, final, {}, new, [])
        self.assertIn('as expected',story['headline'])
        self.assertIn('**97.0%** to **100.0%**',' '.join(story['points']))
        self.assertNotIn('earlier estimate',' '.join(story['points']))

    def test_middle_round_shows_conditional_change_for_reversed_pair(self):
        story = self.story(account(),account([self.four]))
        line = next(p for p in story['points'] if '**60.0%** to **35.0%**' in p)
        self.assertIn('**70.0%** to **60.0%**',line)
        self.assertEqual(sum('of simulations.' in p for p in story['points']),3)
        self.assertIsNone(self.story(account([self.four]),account([self.four],next_excluded=13)))
        self.assertIsNone(self.story(account([self.three]),account([self.three],finalists=[10,12])))
        # An overview skipping two rounds cannot ascribe either transfer.
        self.assertNotIn('votes** were distributed',' '.join(self.story(account(),account([self.three]))['points']))

    def test_official_majority_pauses_until_the_final_even_if_several_rounds_arrived(self):
        majority = {'10':51,'11':25,'12':24,'13':0}
        latest = {'10':51,'11':25,'12':24}
        first = self.story(account(),account([majority,latest]))
        self.assertIn('with four candidates remaining',first['headline'])
        self.assertNotIn('vs', ' '.join(first['points']))
        self.assertIsNone(self.story(account([majority]), account([majority,latest])))
        final = account([majority,latest],tcp={'10':56,'11':44},winner=10)
        result = self.story(account([majority]), final)
        self.assertIn('**12 votes**',result['headline'])
        self.assertNotIn('distributed', ' '.join(result['points']))
        self.assertIsNone(self.story(final,deepcopy(final)))
        archived = {k:v for k,v in final.items() if k != 'winner'}
        self.assertIsNone(self.story(archived,final))
        tied = account(tcp={'10':50,'11':50})
        self.assertIn('was elected',self.story(tied,dict(tied,winner=10))['headline'])
        early = account()
        early['roster'][0]['fp'] = 80
        self.assertIn('on FP votes alone', self.story({},early)['headline'])
        half = account()
        half['roster'][0]['fp'] = 68
        self.assertNotIn('majority', self.story({},half)['headline'])

    def test_final_result_even_on_quiet_or_busy_updates(self):
        final = account([self.four,self.three],tcp={'10':54,'12':46},winner=10)
        story = self.story({},final)
        self.assertIn('**1.0 pp above**', ' '.join(story['points']))
        group = dict(available=True,count_activity=dict(known=True,changed_votes=0),distribution_stories={'Example':story})
        group['commentary_decision'] = activity.decision(group)
        report = highlights.add_to_edition(activity.notice(group,'today'),group['distribution_stories'])
        self.assertIn('final TCP', report['text']['summary'])
        self.assertNotIn('No new counting', report['text']['summary'])
        self.assertIn('{candidate:Example:0}',report['entities'])
        # Twelve simultaneous final counts are all accessible as seat details.
        bulk = {str(i):dict(story, headline='In {seat:'+str(i)+'}, a final TCP.') for i in range(12)}
        busy = highlights.add_to_edition({},bulk)
        self.assertEqual(len(busy['text']['developments']),12)
        self.assertEqual(busy['text']['summary'].count('{seat:'),10)

    def test_final_overtake_keeps_transfer_and_reports_margin_once(self):
        three = {'10':39, '11':20, '12':41}
        final = account([three], tcp={'10':54, '12':46}, winner=10)
        for median, comparison in [(54.013, 'within **0.05 pp**'), (54.06, '**0.1 pp below**')]:
            before = deepcopy(self.previous)
            before['seats']['Example']['tcp_percentiles']['0/2']['50'] = median
            story = highlights.district_story('Example', before, self.current, account([three]), final, [])
            self.assertIn('**8 votes**', story['headline'])
            points = ' '.join(story['points'])
            self.assertIn('**20 votes** were distributed', points)
            self.assertIn(comparison, points)
            self.assertNotIn('candidates left', points)

    def test_previous_tcp_count_requires_same_finalists_coverage_and_share(self):
        before = forecast({'0/2':100})
        before['seats']['Example']['tcp_percentiles']['0/2']['50'] = 55.8371
        final = {'Example':account(tcp={'10':28051, '12':22198}, winner=10)}
        def report(count, reference=before):
            earlier = {'booths':{'unit':{'seat_name':'Example','tcp_votes_current':count}}}
            # The more recent booth count cannot stand in for the window's
            # reference. Its only new information here is the official TCP.
            later = {'official_distributions':final, 'booths':{'unit':{'seat_name':'Example',
                     'tcp_votes_current':{'0':28051,'2':22198}}}}
            story = highlights.changes(reference,self.current,earlier,later)['Example']
            return ' '.join(story['points'])
        count = {'0':28074, '2':22175}
        line = report(count)
        self.assertIn('in line with the previous TCP count.', line)
        self.assertNotIn('earlier estimate', line)
        for unsuitable in ({}, {'0':28074,'1':22175}, {'0':2807,'2':2217}, {'0':28100,'2':22149}):
            self.assertNotIn('in line with the previous TCP count', report(unsuitable))
        revised = deepcopy(before)
        revised['seats']['Example']['tcp_percentiles']['0/2']['50'] = 56
        self.assertIn('**0.2 pp below** the earlier estimate', report(count,revised))
        revised['published_district_tcp'] = {'Example':{'candidates':{'10':0,'12':0}}}
        self.assertNotIn('in line with the previous TCP count', report(count,revised))

    def test_publisher_with_unchanged_feed_and_a_restart(self):
        # Use the ordinary diagnostic reader, package cache, same-feed revision
        # path and daily anchor. No test facts are injected into the writer.
        with TemporaryDirectory() as temp:
            folder = Path(temp)
            atomic(folder/'run.json', config())
            full = account([self.four,self.three],tcp={'10':54,'12':46},winner=10)
            cases = [('f00000001','2026-03-22T04:00:00',None), ('f00000002','2026-03-22T14:00:00',account([self.four])),
                     ('f00000003','2026-03-22T14:00:00',full), ('f00000004','2026-03-22T14:05:00',full)]
            def process():
                worker = Processor(folder, {'rules_only':True})
                try:
                    worker.tick()
                finally:
                    worker.close()
            for i,(identity,time,official) in enumerate(cases):
                record = numerical(identity,time)
                if i == 2:
                    record.update(revises_forecast_id='f00000002', input_revision='revised')
                path = folder/(identity+'.json')
                record['diagnostic_file'] = str(path)
                atomic(path,{'simulation_report':{}})
                district = {'name':'Light'}
                if official:
                    district['official_distribution'] = official
                atomic(folder/(identity+'.analysis.json'), {'seats':[district],'booths':[]})
                put(folder,record)
                process()
            def published(key):
                return read(folder/'packages'/key/'publication.json')
            final = published('f00000003')
            for window in ('previous','today','3h'):
                output = final['commentary'][window]
                self.assertEqual(output['kind'],'rules_based')
                self.assertIn('final TCP',output['text']['summary'])
                self.assertNotIn('distribution_stories',final['comparisons'][window])
            self.assertNotIn('final TCP',published('f00000004')['commentary']['previous']['text']['summary'])
