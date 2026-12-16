"""Exercise district discovery, transfer accounting and replay history with small local pages."""

from contextlib import closing, redirect_stdout
from datetime import datetime, timedelta
import gzip
import json
from io import StringIO
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch
from zoneinfo import ZoneInfo

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'live_scripts'))
import vec_distributions as vec
from vec_distribution_reader import read_distribution, UnrecognisedDistribution
from vec_official_results import TPP_HOLDS, combined_facts, forecast_facts


def district_check(site, name, url):
    result = vec.DistrictCheck(name)
    vec.check_district(site, result, url)
    return result


def table(last_row=True):
    rows = [
        ['', 'A', 'B', 'C', 'TOTAL'],
        ['Total first preference votes recorded for each candidate', '5', '4', '2', '11'],
        ['Transfer of 2 ballot papers of C (1st excluded candidate)', '0', '2', '', '2'],
    ]
    if last_row:
        rows.append(['FINAL TOTAL', '5', '6', '', '11'])
    return ('<h1>Example District preference distribution</h1><table>' +
            ''.join('<tr>' + ''.join('<td>' + c + '</td>' for c in row) + '</tr>' for row in rows) +
            '</table>').encode()


def tpp_overview(first, second, heading='Two-party-preferred vote', candidate='C'):
    return (f'<h1>Example District</h1><h2>{heading}</h2><table><tr><th>Candidate</th><th>Party</th>'
            '<th>Preferences</th><th>% preferred votes</th></tr>'
            f'<tr><td>B</td><td>The Nationals</td><td>{first}</td><td></td></tr>'
            f'<tr><td>{candidate}</td><td>Australian Labor Party</td><td>{second}</td><td></td></tr>'
            '</table>').encode()


class DistributionScheduleTests(unittest.TestCase):
    first = datetime(2026, 12, 13, 9, 5, tzinfo=ZoneInfo('Australia/Melbourne'))

    def test_hourly_windows_and_late_checks(self):
        first = self.first
        self.assertEqual(vec.next_sweep_slot(first - timedelta(seconds=1), None), first)
        last = None
        for hour in range(14):
            due = first + timedelta(hours=hour)
            self.assertEqual(vec.next_sweep_slot(due, last), due)
            self.assertEqual(vec.next_sweep_slot(due + timedelta(minutes=15), last), due)
            following = due + timedelta(hours=1) if hour < 13 else first + timedelta(days=1)
            self.assertEqual(vec.next_sweep_slot(due + timedelta(minutes=4), due), following)
            last = due
        # Missed several checks, then woke after the evening window.
        self.assertEqual(vec.next_sweep_slot(first.replace(hour=23), first), first + timedelta(days=1))

    def test_missed_hours_do_not_queue_and_finish_time_does_not_move_next_check(self):
        first = self.first
        with TemporaryDirectory() as folder, redirect_stdout(StringIO()) as output:
            stop = Path(folder) / 'stop.request'
            with patch.object(vec, 'datetime', wraps=datetime) as clock, patch.object(vec, 'wait_until') as wait:
                clock.now.side_effect = [first.replace(hour=15, minute=18), first.replace(hour=15, minute=22),
                                         first.replace(hour=23, minute=10)]
                wait.side_effect = [True, False]
                due = vec.wait_for_slot(first, stop)
                self.assertEqual(due, first.replace(hour=15))
                self.assertIsNone(vec.wait_for_slot(due, stop))
                self.assertIn('2026-12-13 16:05 AEDT', output.getvalue())
                self.assertIn('2026-12-14 09:05 AEDT', output.getvalue())

    def test_restart_credits_legacy_check_and_saves_completed_slot(self):
        args = SimpleNamespace(year=2026, watch=True, interval=None, district=None)
        with TemporaryDirectory() as folder, redirect_stdout(StringIO()):
            stop = Path(folder) / 'stop.request'
            archive = vec.Archive(Path(folder))
            with closing(archive.db), patch.object(vec, 'publish_official_results'), patch.object(vec, 'sweep') as sweep:
                archive.db.execute('INSERT INTO sources(url, checked) VALUES (?, ?)',
                                   (vec.INDEX[2026], '2026-12-13T06:18:22+00:00'))
                _, last = vec.previous_sweep(archive, None)
                self.assertEqual(vec.next_sweep_slot(self.first.replace(hour=17, minute=35), last),
                                 self.first.replace(hour=18))
                with patch.object(vec, 'wait_for_slot', side_effect=[self.first.replace(hour=18), None]):
                    self.assertEqual(vec.collect(SimpleNamespace(archive=archive), args, stop), 0)
                sweep.assert_called_once()
                self.assertEqual(vec.previous_sweep(archive, None)[1], self.first.replace(hour=18))
                self.assertIsNone(vec.previous_sweep(archive, ['Eureka'])[1])

    def test_stop_during_wait_and_manual_sweep(self):
        args = SimpleNamespace(year=2026, watch=False, interval=None, district=None)
        with TemporaryDirectory() as folder, redirect_stdout(StringIO()):
            stop = Path(folder) / 'stop.request'
            site = Mock()
            with patch.object(vec, 'publish_official_results'), patch.object(vec, 'sweep', return_value=0) as sweep:
                self.assertEqual(vec.collect(site, args, stop), 0)
                sweep.assert_called_once()
                args.watch = True
                with patch.object(vec, 'previous_sweep', return_value=('key', self.first)), \
                        patch.object(vec, 'datetime', wraps=datetime) as clock, \
                        patch.object(vec.time, 'time', return_value=self.first.timestamp()), \
                        patch.object(vec.time, 'sleep', side_effect=lambda delay: stop.touch()):
                    clock.now.return_value = self.first
                    self.assertEqual(vec.collect(site, args, stop), 0)
                sweep.assert_called_once()
                self.assertFalse(stop.exists())


class VecDistributionTests(unittest.TestCase):
    def test_current_vec_transfer_table(self):
        # The VEC prints the party below each ballot name and labels the
        # donor's transfer cell. Later rounds leave the donor column blank.
        page = (table()
                .replace(b'<td>A</td>', b'<th><a>A</a><hr><div>Party One</div></th>', 1)
                .replace(b'Total first preference votes recorded for each candidate', b'First preference votes')
                .replace(b'Transfer of 2 ballot papers of C (1st excluded candidate)',
                         b'2 ballot papers transferred from 1st excluded candidate, C')
                .replace(b'<td>0</td><td>2</td><td></td>', b'<td>0</td><td>2</td><td>Excluded</td>'))
        result = read_distribution(page, 'Example')
        self.assertEqual(result['first_preferences'], {'A':5, 'B':4, 'C':2})
        self.assertEqual(result['rounds'][0]['transfers'], {'A':0, 'B':2})
        self.assertEqual(result['final_tcp'], {'A':5, 'B':6})
        pending = read_distribution(page.split(b'<tr><td>FINAL TOTAL')[0] + b'</table>', 'Example')
        self.assertEqual(pending['pending_transfer']['excluded'], 'C')
        self.assertIsNone(pending['final_tcp'])
        with self.assertRaises(UnrecognisedDistribution) as failed:
            read_distribution(page.replace(b'<td>0</td>', b'<td>Excluded</td>'), 'Example')
        self.assertEqual(failed.exception.opening['first_preferences'], result['first_preferences'])

    def test_complete_intermediate_piles_and_conflicting_sources(self):
        opening = dict(A=5, B=4, C=3, D=2, E=1)
        first = dict(A=5, B=4, C=4, D=2)
        second = dict(A=6, B=5, C=4)
        def detail(stages):
            return forecast_facts(dict(first_preferences=opening, final_tcp=None,
                                       rounds=[{'totals': s} for s in stages]))
        def overview(stage):
            return forecast_facts(dict(first_preferences=opening, final_tcp=None, reported_piles=stage))
        combined = combined_facts({'detail': (1, detail([first])), 'overview': (2, overview(second))})
        self.assertEqual(combined['stages'], [first, second])
        # A different exclusion at the same stage supersedes the old one.
        replacement = dict(A=5, B=4, C=3, E=3)
        self.assertEqual(combined_facts({'detail': (1, detail([first])),
                         'overview': (2, overview(replacement))})['stages'], [replacement])
        self.assertIsNone(overview(dict(A=6, B=5, C=3)))

    def test_district_overview_keeps_previous_stages_until_revised(self):
        def html_table(label, votes):
            rows = [['Candidate', 'Party', label, '%']] + [[n, 'X', str(v), ''] for n, v in votes.items()]
            return '<table>' + ''.join('<tr>' + ''.join('<td>' + c + '</td>' for c in r)
                                       + '</tr>' for r in rows) + '</table>'
        base = '<h1>Example District</h1>' + html_table('1st pref. votes', dict(A=5,B=4,C=3,D=2,E=1))
        first, second, revised = dict(A=5,B=4,C=4,D=2), dict(A=6,B=5,C=4), dict(A=6,B=6,C=3)
        with TemporaryDirectory() as folder:
            archive = vec.Archive(Path(folder))
            with closing(archive.db):
                url = vec.SITE + '/results/example'
                for counts in (first, second, revised):
                    page = (base + html_table('Votes after distribution', counts)).encode()
                    archive.record(url, 'Example', 'district', SimpleNamespace(url=url, status_code=200,
                                   content=page, headers={'Content-Type':'text/html'}), None)
                vec.publish_official_results(archive, 2026)
                rows = json.loads((archive.folder/'official-district-results.json').read_bytes())['districts']['Example']
                self.assertEqual([r['result']['stages'] for r in rows], [[first], [first, second], [revised]])

    def test_official_inputs_follow_the_publication_stages(self):
        url = vec.SITE + '/results/example'
        initial = table().split(b'<tr><td>Transfer of')[0] + b'</table>'
        with TemporaryDirectory() as folder:
            archive = vec.Archive(Path(folder))
            with closing(archive.db):
                path = archive.folder / 'official-district-results.json'
                def receive(body, status=200):
                    response = SimpleNamespace(status_code=status, url=url, content=body,
                                               headers={'Content-Type': 'text/html'})
                    archive.record(url, 'Example', 'distribution', response, None)
                    vec.publish_official_results(archive, 2026)
                receive(initial)
                receive(table(False))
                receive(table())
                stamp = path.stat().st_mtime_ns
                receive(table() + b'<!-- other text -->')
                self.assertEqual(path.stat().st_mtime_ns, stamp)
                receive(table().replace(b'FINAL TOTAL', b'Unrecognised result row'))
                receive(b'', 410)
                before = path.read_bytes()
                rows = json.loads(before)['districts']['Example']
                self.assertEqual([r['result'] and r['result']['finalists'] for r in rows],
                                 [[], ['A', 'B'], ['A', 'B'], [], None])
                self.assertEqual(rows[3]['result']['fp'], rows[0]['result']['fp'])
                self.assertEqual(rows[1]['result']['tcp'], {})
                self.assertEqual(rows[2]['result']['tcp'], {'A': 5, 'B': 6})
                vec.publish_official_results(archive, 2026, rebuild=True)
                self.assertEqual(path.read_bytes(), before)

    def test_separate_tpp_needs_a_matching_final_distribution_at_the_replay_date(self):
        with TemporaryDirectory() as temp:
            archive = vec.Archive(Path(temp))
            with closing(archive.db):
                def observe(role, body):
                    url = vec.SITE + '/results/' + role
                    archive.record(url, 'Example', role, SimpleNamespace(url=url, status_code=200,
                                   content=body, headers={'Content-Type':'text/html'}), None)
                    vec.publish_official_results(archive, 2026)
                    path = archive.folder/'official-district-results.json'
                    if path.exists():
                        return json.loads(path.read_bytes())['districts']['Example'][-1]['result']
                self.assertIsNone(observe('district', tpp_overview(7,4)))
                partial = observe('distribution',table(False))
                self.assertNotIn('tpp',partial)
                result = observe('distribution',table())
                self.assertEqual(result['tcp'], {'A':5,'B':6})
                self.assertEqual(result['tpp'], {'B':7,'C':4})
                for invalid in [tpp_overview(0,0), tpp_overview(7,3), tpp_overview(7,5), tpp_overview(10,1),
                                tpp_overview(7,4,'Two candidate preferred results'), tpp_overview(7,4,candidate='D'),
                                tpp_overview(7,'-')]:
                    result = observe('district',invalid)
                    self.assertNotIn('tpp',result)
                    self.assertEqual(result['tcp'], {'A':5,'B':6})
                self.assertEqual(observe('district',tpp_overview(8,3))['tpp'], {'B':8,'C':3})
                path = archive.folder/'official-district-results.json'
                before = path.read_bytes()
                vec.publish_official_results(archive, 2026, rebuild=True)
                self.assertEqual(path.read_bytes(),before)

    def test_review_withdraws_one_tpp_between_sweeps_and_accepts_a_correction(self):
        with TemporaryDirectory() as temp:
            archive = vec.Archive(Path(temp))
            with closing(archive.db):
                path = archive.folder / 'official-district-results.json'
                def receive(role, body, at):
                    url = vec.SITE + '/results/' + role
                    response = SimpleNamespace(url=url, status_code=200, content=body,
                                               headers={'Content-Type': 'text/html'})
                    with patch.object(vec, 'now', return_value=at):
                        archive.record(url, 'Example', role, response, None)
                    vec.publish_official_results(archive, 2026)

                def history():
                    return json.loads(path.read_bytes())['districts']['Example']

                receive('distribution', table(), '2026-12-14T05:00:00.000000+00:00')
                receive('district', tpp_overview(7, 4), '2026-12-14T06:00:00.000000+00:00')
                original = history()
                held_at = '2026-12-14T06:59:00.000000+00:00'
                disputed = {'B': 7, 'C': 4}
                self.assertEqual(original[-1]['result']['tpp'], disputed)
                with patch.dict(TPP_HOLDS, {2026: {'Example': (held_at, disputed)}}):
                    # No new page arrives when the operator flags the count.
                    vec.publish_official_results(archive, 2026)
                    held = history()
                    self.assertEqual(held[:-1], original)
                    self.assertEqual(held[-1], {'available_at': held_at, 'result': original[0]['result']})
                    receive('district', tpp_overview(0, 0), '2026-12-14T07:00:00.000000+00:00')
                    self.assertEqual(history(), held)
                    receive('district', tpp_overview(8, 3), '2026-12-14T08:00:00.000000+00:00')
                    self.assertEqual(history()[-1]['result']['tpp'], {'B': 8, 'C': 3})
                    receive('district', tpp_overview(7, 4), '2026-12-14T09:00:00.000000+00:00')
                    self.assertEqual(history()[-1]['result'], original[0]['result'])
                    before = path.read_bytes()
                    vec.publish_official_results(archive, 2026, rebuild=True)
                    self.assertEqual(path.read_bytes(), before)

    def test_tpp_notices_track_candidate_counts_across_restarts(self):
        source = {'resolved': vec.INDEX[2026] + '/example', 'checked': '2026-12-11T01:00:00+00:00'}
        with TemporaryDirectory() as folder:
            def sweep(pages):
                archive = vec.Archive(Path(folder))
                with closing(archive.db), redirect_stdout(StringIO()) as console:
                    notices = vec.Website(archive, spacing=0).notices
                    for page in pages:
                        notices.inspect('Example', source, page)
                return [line.split(' — ')[-1] for line in console.getvalue().splitlines() if ' — TPP figures' in line]

            self.assertEqual(sweep([tpp_overview(0, 0)] * 2), [])
            first = tpp_overview(600, 400)
            self.assertEqual(sweep([first, first]), [
                'TPP figures available: B 600 (60.0%) and C 400 (40.0%). Total 1,000.'])
            # Row order, page decorations, a missing table and an unparseable count cannot
            # establish a change in votes. A candidate-level revision can preserve the total.
            header, b, c = first.split(b'</tr>')[:3]
            reordered = b'</tr>'.join([header, c, b, b'</table>'])
            self.assertEqual(sweep([reordered, b'<h1>Example District</h1>', tpp_overview(600, '-'),
                                    tpp_overview(0, 0).replace(b'Example District', b'Other District'),
                                    first + b'<!-- update -->']), [])
            self.assertEqual(sweep([tpp_overview(599, 401), first]), [
                'TPP figures updated: B 599 (59.9%, -1 vote) and C 401 (40.1%, +1 vote). Total 1,000.',
                'TPP figures updated: B 600 (60.0%, +1 vote) and C 400 (40.0%, -1 vote). Total 1,000.'])
            self.assertEqual(sweep([tpp_overview(0, 0)] * 2), [
                'TPP figures reset to zero (previous total 1,000).'])
            self.assertEqual(len(sweep([first, first])), 1)
            self.assertEqual(len([s for s in (Path(folder) / 'discoveries.log').read_text(encoding='utf-8').splitlines()
                                  if ' — TPP figures' in s]), 5)

    def test_tpp_already_populated_on_first_visit_prints_to_console(self):
        with TemporaryDirectory() as folder:
            archive = vec.Archive(Path(folder))
            with closing(archive.db), redirect_stdout(StringIO()) as console:
                source = {'resolved': vec.INDEX[2026] + '/example', 'checked': '2026-12-11T01:00:00+00:00'}
                vec.Website(archive).notices.inspect('Example', source, tpp_overview(1, 0))
            self.assertIn('TPP figures available: B 1 (100.0%) and C 0 (0.0%). Total 1.', console.getvalue())

    def test_only_explicit_completed_recheck_closes_fp(self):
        page = b"""<h1>Example District</h1><div><h2>First preference results</h2>
            <p class="results-description">We have finished rechecking the votes.</p>
            <table><tr><th>Candidate</th><th>Party</th><th>1st pref. votes</th><th>% votes</th></tr>
            <tr><td>A</td><td>X</td><td>11</td><td>100%</td></tr>
            <tr><td>B</td><td>Y</td><td>0</td><td>0%</td></tr></table></div>"""
        self.assertEqual(read_distribution(page, 'Example')['first_preferences'], {'A': 11, 'B': 0})
        with self.assertRaises(UnrecognisedDistribution):
            read_distribution(page.replace(b'have finished rechecking', b'are rechecking'), 'Example')
        with self.assertRaises(UnrecognisedDistribution):
            read_distribution(page.replace(b'the votes.', b'the votes at one booth.'), 'Example')

    def test_district_discoveries_use_archived_baseline_and_survive_restart(self):
        url = vec.INDEX[2026] + '/results-by-district/Example-District-results'
        before = b'''<main><h2>Primaries</h2><table><tr><th>Votes</th></tr>
                     <tr><td>41</td></tr></table><a href="ordinary">Ordinary</a></main>'''
        extra = b'''<h2>Counting stages</h2><table><tr><th>Candidate</th><th>Balance</th></tr>
                    <tr><td>A</td><td>32</td></tr></table>
                    <a href="https://files.example/stages">Count details</a>
                    <a href="https://files.example/stages">A second label</a>'''
        updated = before.replace(b'</main>', extra + b'</main>')
        def page(body, status=200, location=url):
            return SimpleNamespace(status_code=status, url=location, content=body, is_redirect=False,
                                   headers={'Content-Type': 'text/html'})
        missing = page(b'', 404, url + '/example-results-distribution')
        with TemporaryDirectory() as folder:
            database = vec.Archive(Path(folder))
            with closing(database.db):
                database.record(url, 'Example', 'district', page(before), None)
                site = vec.Website(database, spacing=0)
                site.session.get = Mock(side_effect=[page(updated), missing, page(b'', 304), missing])
                console = StringIO()
                with redirect_stdout(console):
                    self.assertFalse(district_check(site, 'Example', url).available)
                    self.assertFalse(district_check(site, 'Example', url).available)
                lines = console.getvalue().splitlines()
                self.assertEqual(len(lines), 2)
                self.assertIn('Counting stages [Candidate | Balance]', lines[0])
                self.assertIn('Count details (https://files.example/stages)', lines[1])
                self.assertEqual(console.getvalue(), site.notices.log.read_text(encoding='utf-8'))
                self.assertNotIn('https://files.example/stages', [call.args[0] for call in site.session.get.call_args_list])
            # A restored page and changed vote totals still describe the same
            # items. The next process can recover a lost log from the ledger.
            database = vec.Archive(Path(folder))
            with closing(database.db):
                site.notices.log.unlink()
                site = vec.Website(database, spacing=0)
                changed_votes = updated.replace(b'>32<', b'>71<')
                site.session.get = Mock(side_effect=[page(before), missing, page(changed_votes), missing])
                console = StringIO()
                with redirect_stdout(console):
                    district_check(site, 'Example', url)
                    district_check(site, 'Example', url)
                self.assertEqual(console.getvalue(), '')
                self.assertEqual(lines, site.notices.log.read_text(encoding='utf-8').splitlines())

    def test_first_visit_and_second_identically_labelled_table(self):
        with TemporaryDirectory() as folder:
            archive = vec.Archive(Path(folder))
            with closing(archive.db):
                notices = vec.Website(archive, spacing=0).notices
                source = {'resolved': vec.INDEX[2026] + '/example', 'checked': '2026-12-10T03:00:00+00:00'}
                table = '<table><tr><td>12</td></tr></table>'
                console = StringIO()
                with redirect_stdout(console):
                    notices.inspect('Example', source, '<main><h2>Stages</h2>' + table + '</main>')
                    notices.inspect('Example', source, '<main><h2>Stages</h2>' + table * 2 + '</main>')
                    notices.inspect('Example', source, '<main><h2>Stages</h2>' + table.replace('12', '42') * 2 + '</main>')
                    notices.review('Example', source['resolved'], source['checked'], 'unfamiliar format')
                    notices.review('Example', source['resolved'], source['checked'], 'unfamiliar format')
                lines = notices.log.read_text(encoding='utf-8').splitlines()
                self.assertEqual(len(lines), 4)
                self.assertIn('first visit', lines[0])
                self.assertIn('initial table: Stages', lines[1])
                self.assertIn('new table: Stages (table 2 with these labels)', lines[2])
                self.assertIn('unfamiliar format', lines[3])
                self.assertEqual(console.getvalue().splitlines(), [lines[0], lines[2], lines[3]])

    def test_transfers_and_pending_round(self):
        result = read_distribution(table(), 'Example')
        self.assertEqual(result['rounds'][0]['transfers'], {'A': 0, 'B': 2})
        self.assertEqual(result['final_tcp'], {'A': 5, 'B': 6})
        partial = read_distribution(table(False), 'Example')
        self.assertEqual(partial['pending_transfer']['excluded'], 'C')
        self.assertIsNone(partial['final_tcp'])
        with self.assertRaises(UnrecognisedDistribution):
            read_distribution(table().replace(b'<td>5</td><td>6</td>', b'<td>4</td><td>7</td>'), 'Example')
        with self.assertRaises(UnrecognisedDistribution):
            read_distribution(table(), 'Another')
        # Some historical formal counts ended at an absolute majority before
        # the field reached two. Preserve their last stage without a final TCP.
        earlier_finish = table().replace(b'<td>C</td>', b'<td>Z</td><td>C</td>').replace(
            b'<td>2</td><td>11</td>', b'<td>3</td><td>2</td><td>14</td>').replace(
            b'<td></td><td>2</td>', b'<td>0</td><td></td><td>2</td>').replace(
            b'<td></td><td>11</td>', b'<td>3</td><td></td><td>14</td>')
        result = read_distribution(earlier_finish, 'Example')
        self.assertEqual(result['rounds'][-1]['totals'], {'A': 5, 'B': 6, 'Z': 3})
        self.assertIsNone(result['final_tcp'])

    def test_index_links_and_district_specific_publications(self):
        index = vec.INDEX[2026]
        district = index + '/results-by-district/Albert-Park-District-results'
        listing = f'<main><a href="{district}">Albert Park District Elected member: Name</a></main>'.encode()
        self.assertEqual(vec.district_pages(listing, index), {'Albert Park': district})
        html = b'''<main><div><h2>FP results</h2><a href="/download/primary.xls">Primary results</a>
             <p>The 2CP can change during the distribution of preferences.</p>
             <a href="/results/electoral-statistics/full-preference-distributions">Full distributions</a>
             <a href="other-path">Distributions</a>
             <a href="https://elsewhere.example/dop">Distribution</a></div></main>'''
        self.assertEqual(list(vec.distribution_links(html, district)), [vec.urljoin(district, 'other-path')])
        downloads = b'<tr><td>Albert Park distribution of preferences</td><td><a href="/file">Download XLS</a></td></tr>'
        self.assertIn(vec.SITE + '/file', vec.distribution_links(downloads, vec.DOWNLOADS))

    def test_overview_separates_indicative_tcp_and_reconciled_distribution(self):
        def count_table(column):
            return (f'<table><tr><th>Candidate</th><th>Party</th><th>{column}</th><th>% votes</th></tr>'
                    '<tr><td>A</td><td>P</td><td>8</td><td>80%</td></tr>'
                    '<tr><td>B</td><td>Q</td><td>2</td><td>20%</td></tr></table>')
        base = '<h1>Example District results</h1>' + count_table('1st pref. votes')
        with self.assertRaises(UnrecognisedDistribution):
            read_distribution((base + count_table('Preferred votes')).encode(), 'Example')
        body = base + '<section><h3>Preference distribution results</h3>' + count_table('Votes after distribution')
        self.assertTrue(vec.has_inline_distribution(body.encode()))
        reconciled = read_distribution(body.encode(), 'Example')
        self.assertFalse(reconciled['published_as_finished'])
        self.assertEqual(reconciled['final_tcp'], {'A': 8, 'B': 2})
        member = '<div><h2>Elected member</h2><p><b>A</b><em>Party</em></p></div>'
        self.assertEqual(read_distribution((body + member).encode(), 'Example')['final_tcp'], {'A':8, 'B':2})
        self.assertIsNone(read_distribution((body + member.replace('>A<', '>B<')).encode(), 'Example')['final_tcp'])
        incomplete = body.replace('Votes after distribution</th><th>% votes</th></tr><tr><td>A</td><td>P</td><td>8',
                                  'Votes after distribution</th><th>% votes</th></tr><tr><td>A</td><td>P</td><td>9')
        self.assertIsNone(read_distribution((incomplete + member).encode(), 'Example')['final_tcp'])
        with self.assertRaises(UnrecognisedDistribution):
            read_distribution((base + count_table('Preferred votes') + member).encode(), 'Example')
        finished = body + '<p>We have finished the preference distribution for this district.</p></section>'
        self.assertEqual(read_distribution(finished.encode(), 'Example')['final_tcp'], {'A': 8, 'B': 2})

    def test_distribution_notices_compare_figures_across_page_variants_and_restarts(self):
        url = vec.INDEX[2026] + '/results-by-district/Example-District-results'
        detail = url + '/example-results-distribution'
        overview = b'''<h1>Example District</h1><h2>Preference distribution results</h2>
            <table><tr><th>Candidate</th><th>Party</th><th>1st pref. votes</th><th>% votes</th></tr>
            <tr><td>A</td><td>P</td><td>5</td><td></td></tr>
            <tr><td>B</td><td>Q</td><td>4</td><td></td></tr>
            <tr><td>C</td><td>R</td><td>2</td><td></td></tr></table>
            <table><tr><th>Candidate</th><th>Party</th><th>Votes after distribution</th><th>% votes</th></tr>
            <tr><td>A</td><td>P</td><td>5</td><td></td></tr>
            <tr><td>B</td><td>Q</td><td>6</td><td></td></tr></table>'''
        revised = table().replace(b'>0</td><td>2<', b'>1</td><td>1<').replace(
            b'>5</td><td>6<', b'>6</td><td>5<')

        with TemporaryDirectory() as folder:
            root = Path(folder)
            def check(summary, distribution):
                archive = vec.Archive(root)
                with closing(archive.db), redirect_stdout(StringIO()) as console:
                    site = vec.Website(archive, spacing=0)
                    site.session.get = Mock(side_effect=[
                        SimpleNamespace(status_code=200, url=location, content=body, is_redirect=False,
                                        headers={'Content-Type': 'text/html'})
                        for location, body in [(url, summary), (detail, distribution)]])
                    self.assertTrue(district_check(site, 'Example', url).readable)
                    vec.publish_official_results(archive, 2026)
                    return console.getvalue()

            initial = check(overview, table())
            self.assertIn('district overview, 2 published candidate piles', initial)
            self.assertIn('detailed distribution, 1 verified exclusions', initial)
            path = root / 'official-district-results.json'
            original = path.read_bytes()
            meta = b'<meta property="og:url" content="example-district-results">'
            self.assertEqual(check(meta + overview, meta + table()), '')
            self.assertEqual(check(overview, table()), '')
            self.assertEqual(path.read_bytes(), original)
            for kind in ('parsed', 'summaries'):
                self.assertEqual(len(list((root / kind / 'Example').glob('*.json'))), 2)

            # Same total and exclusion count, but a different allocation and
            # then a return to the exact bytes of the original table.
            for body in (revised, table()):
                output = check(overview, body)
                self.assertEqual(output.count('11 formal votes'), 1)
                self.assertIn('detailed distribution', output)
            self.assertEqual(check(overview, table()), '')

    def test_probe_revisions_restart_and_offline_reparse(self):
        with TemporaryDirectory() as folder:
            root = Path(folder)
            url = vec.INDEX[2026] + '/results-by-district/Example-District-results'
            probe = url + '/example-results-distribution'
            def response(status, location, data=b''):
                return SimpleNamespace(status_code=status, url=location, content=data, is_redirect=False,
                                       headers={'Content-Type': 'text/html', 'ETag': 'one'})
            partial, complete = table(False), table()
            database = vec.Archive(root)
            with closing(database.db):
                site = vec.Website(database, spacing=0)
                site.session.get = Mock(side_effect=[
                    response(200, url, b'<h1>Example District</h1>'), response(404, probe),
                    response(304, url), response(200, probe, partial),
                    response(304, url), response(200, probe, complete),
                    response(304, url), response(304, probe),
                    response(304, url), response(200, probe, partial),
                ])
                self.assertFalse(district_check(site, 'Example', url).available)
                for _ in range(4):
                    self.assertTrue(district_check(site, 'Example', url).readable)
                events = database.db.execute('SELECT status,hash FROM revisions WHERE url=? ORDER BY id', (probe,)).fetchall()
                self.assertEqual([r['status'] for r in events], [404, 200, 200, 200])
                self.assertEqual(events[1]['hash'], events[3]['hash'])
                self.assertEqual(gzip.decompress(database.raw(events[2]['hash']).read_bytes()), complete)
                self.assertEqual(site.session.get.call_args.kwargs['headers'], {'If-None-Match': 'one'})
            database = vec.Archive(root)
            with closing(database.db):
                self.assertEqual(vec.reparse(database), 0)
                self.assertEqual(len(list((root / 'parsed' / 'Example').glob('*.json'))), 2)

    def test_limited_sweeps_rotate_and_expand(self):
        with TemporaryDirectory() as folder:
            archive = vec.Archive(Path(folder))
            with closing(archive.db):
                names = [*vec.PRIORITY, *('Other ' + str(i) for i in range(9))]
                selected = vec.select_districts(archive, names, 2026, None, False)
                self.assertEqual(selected[:8], list(vec.PRIORITY))
                archive.set('rotation', '4')
                following = vec.select_districts(archive, names, 2026, None, False)
                self.assertTrue(set(following[-4:]).isdisjoint(selected[-4:]))
                archive.set('distribution_seen', 'yes')
                self.assertEqual(vec.select_districts(archive, names, 2026, None, False), sorted(names))

    def test_sweep_distinguishes_available_pages_from_readable_districts(self):
        index = vec.INDEX[2026]
        districts = {n: f'{index}/results-by-district/{n}-District-results'
                     for n in ('Eureka', 'Mornington', 'Example')}
        detail = {n: f'{u}/{n.lower()}-results-distribution' for n,u in districts.items()}
        def placeholder(name):
            return f'<main><h1>{name} District distribution of preferences</h1><p>Formal votes: 50,000</p></main>'
        pages = {
            index: ''.join(f'<a href="{url}">{n} District</a>' for n,url in districts.items()),
            vec.DOWNLOADS: f'<a href="{detail["Eureka"]}">Eureka distribution</a>',
            districts['Eureka']: f'<a href="{detail["Eureka"]}">Distribution</a>',
            districts['Mornington']: '<h1>Mornington District</h1>',
            districts['Example']: '<h1>Example District</h1>',
            detail['Eureka']: placeholder('Eureka'),
            detail['Mornington']: placeholder('Mornington'),
            detail['Example']: '<h1>Page unavailable</h1>',
        }
        def reply(url, **kwargs):
            return SimpleNamespace(status_code=200, content=pages[url].encode(), url=url, is_redirect=False,
                                   headers={'Content-Type':'text/html'})
        with TemporaryDirectory() as folder:
            archive = vec.Archive(Path(folder))
            with closing(archive.db):
                site = vec.Website(archive, spacing=0)
                site.session.get = reply
                def sweep():
                    output = StringIO()
                    with redirect_stdout(output):
                        self.assertEqual(vec.sweep(site, 2026, SimpleNamespace(district=None, all_districts=True)), 0)
                    return output.getvalue()
                empty = sweep()
                self.assertIn('Districts checked: 3. Distribution pages available: 2. '
                              'Districts with readable distribution data: 0.', empty)
                self.assertEqual(empty.count('distribution page available, no table yet'), 2)
                self.assertEqual(archive.setting('distribution_seen', ''), 'yes')
                # An unfamiliar table warrants a fresh review at the same URL.
                with redirect_stdout(StringIO()):
                    site.notices.review('Mornington', detail['Mornington'], '2026-12-09', 'old placeholder review')
                pages[detail['Mornington']] = placeholder('Mornington').replace('</main>', '<table></table></main>')
                self.assertIn('Mornington: archived probe for review', sweep())
                self.assertNotIn('Mornington: archived probe for review', sweep())
                # Readable data may arrive inline, in an attachment, or as the
                # opening FP row in the detail publication before an exclusion.
                # Count Eureka only once across the downloads and district pages.
                attachment = vec.SITE + '/download/eureka'
                pages[detail['Eureka']] = placeholder('Eureka').replace(
                    '</main>', f'<a href="{attachment}">Download XLS</a></main>')
                pages[attachment] = table().decode().replace('Example District', 'Eureka District')
                pages[districts['Eureka']] = pages[attachment]
                pages[detail['Mornington']] = table().decode().replace('Example District', 'Mornington District').split(
                    '<tr><td>Transfer of')[0] + '</table>'
                self.assertIn('Distribution pages available: 2. Districts with readable distribution data: 2.', sweep())
                self.assertIn('Districts with readable distribution data: 2.', sweep())
                pages[districts['Eureka']] = '<h1>Eureka District</h1>'
                self.assertIn('Districts with readable distribution data: 2.', sweep())
                pages[detail['Mornington']] = placeholder('Mornington')
                self.assertIn('Districts with readable distribution data: 1.', sweep())

    def test_new_format_and_throttling_preserve_archived_evidence(self):
        url = vec.SITE + '/results/example-distribution'
        content = b'<h1>Example District preference distribution</h1><a href="/media/example.xlsx">Download XLSX</a>'
        with TemporaryDirectory() as folder:
            database = vec.Archive(Path(folder))
            with closing(database.db):
                site = vec.Website(database, spacing=0)
                def reply(status, address, body, headers):
                    return SimpleNamespace(status_code=status, content=body, url=address,
                                           is_redirect=False, headers=headers)
                site.session.get = Mock(side_effect=[
                    reply(200, url, content, {'Content-Type': 'text/html'}),
                    reply(200, vec.SITE + '/media/example.xlsx', b'workbook', {'Content-Type': 'application/octet-stream'}),
                    reply(429, url, b'', {'Retry-After': '600'}),
                ])
                check = vec.DistrictCheck('Example')
                vec.inspect_publication(site, url, check, 'probe')
                self.assertTrue(check.available)
                self.assertFalse(check.readable)
                with self.assertRaises(vec.Backoff) as raised:
                    site.get(url, 'Example', 'probe')
                self.assertEqual(raised.exception.seconds, 600)
                revisions = list(database.db.execute('SELECT role, hash FROM revisions ORDER BY id'))
                self.assertEqual([r['role'] for r in revisions], ['probe', 'attachment'])
                self.assertEqual(gzip.decompress(database.raw(revisions[1]['hash']).read_bytes()), b'workbook')
                self.assertFalse((database.folder / 'parsed').exists())
