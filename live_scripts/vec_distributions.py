"""Discover and archive VEC Assembly preference distributions independently of the live feed."""

import argparse
from dataclasses import dataclass
from datetime import datetime, timezone
from email.utils import parsedate_to_datetime
import gzip
import hashlib
import json
from pathlib import Path
import re
import sqlite3
import sys
import time
from urllib.parse import unquote, urldefrag, urljoin, urlsplit

from bs4 import BeautifulSoup
import requests

from vec_2026_feed import ROOT, run_lock, write_complete
from live_pipeline.storage import RunLockBusy
from vec_district_notices import DistrictNotices
from vec_official_results import publish_official_results
from vec_distribution_reader import EmptyDistribution, has_inline_distribution, read_distribution, UnrecognisedDistribution, words


SITE = 'https://www.vec.vic.gov.au'
INDEX = {2022: SITE + '/results/state-election-results/2022-state-election-results/results-by-district',
         2026: SITE + '/results/2026-results/district-election-page'}
DOWNLOADS = SITE + '/results/2026-results/election-downloads-page'
# Official 2026 Assembly candidate roster: Sandringham has five candidates,
# these seven others have six. All other seats also receive rotating checks.
PRIORITY = ('Sandringham', 'Bass', 'Bentleigh', 'Narracan', 'Oakleigh', 'South-West Coast', 'Thomastown', 'Warrandyte')
DISTRICT_PATH = re.compile(r'/results-by-district/([\w-]+)-district-results/?$', re.I)
DIST_LINK = re.compile(r'\bdistributions?\b|\bdistribution[s]?[- ]of[- ]preferences?\b', re.I)


def now():
    return datetime.now(timezone.utc).isoformat(timespec='microseconds')


def official_url(base, href):
    url = urldefrag(urljoin(base, href))[0]
    parts = urlsplit(url)
    if parts.scheme == 'https' and parts.netloc.lower() in ('vec.vic.gov.au', 'www.vec.vic.gov.au'):
        return url
    return None


def page_links(body, url):
    soup = BeautifulSoup(body, 'html.parser')
    main = soup.find('main') or soup
    for anchor in main.select('a[href]'):
        target = official_url(url, anchor['href'])
        if target and target != url:
            yield anchor, target


def district_pages(body, index_url):
    pages = {}
    for anchor, target in page_links(body, index_url):
        path = urlsplit(target).path
        match = DISTRICT_PATH.search(path)
        if match and path.lower().startswith(urlsplit(index_url).path.lower().rstrip('/') + '/'):
            # Some index cards include the elected member after the seat name.
            name = re.split(r'\s+District\b', words(anchor), flags=re.I)[0].strip()
            if name.lower().replace(' ', '-') == match[1].lower():
                pages[name] = target
    if not pages:
        raise ValueError('The district index has no recognisable district links')
    return pages


def distribution_links(body, url, attachments=False):
    links = {}
    for anchor, target in page_links(body, url):
        label = words(anchor)
        path = unquote(urlsplit(target).path)
        # Archives sometimes refer readers to a statewide retrospective list
        # covering several elections. It is a different publication from
        # this district's contemporaneous distribution.
        if path.startswith('/results/electoral-statistics/'):
            continue
        # Recognise a file even if its link just says "Download XLS" and
        # the publication title is printed in the surrounding table row.
        if re.search(r'download|\.xlsx?\b|\.pdf\b', label + ' ' + target, re.I):
            row = anchor.find_parent('tr')
            if row:
                label += ' ' + words(row)
            elif re.fullmatch(r'download(?:\s+(?:xls[x]?|pdf|csv))?', label.strip(), re.I):
                heading = anchor.find_previous(['h2', 'h3', 'h4'])
                if heading:
                    label += ' ' + words(heading)
            if attachments:
                links[target] = label
        if DIST_LINK.search(label) or DIST_LINK.search(unquote(target).replace('-', ' ')):
            links[target] = label
    return links


class Archive:
    """Keep immutable source bytes and each change of publication state.

    A second sighting of identical bytes updates the HTTP cache only. A change
    from A to B and back to A records three events but stores two raw files.
    The capture time is our first sighting, independent of the VEC's HTTP date.
    """

    def __init__(self, folder):
        self.folder = folder
        folder.mkdir(parents=True, exist_ok=True)
        self.db = sqlite3.connect(folder / 'observations.sqlite')
        self.db.row_factory = sqlite3.Row
        self.db.executescript('''
            CREATE TABLE IF NOT EXISTS sources (
                url TEXT PRIMARY KEY, status INTEGER, hash TEXT, resolved TEXT, mime TEXT,
                etag TEXT, modified TEXT, checked TEXT);
            CREATE TABLE IF NOT EXISTS revisions (
                id INTEGER PRIMARY KEY, seen TEXT, district TEXT, role TEXT, url TEXT,
                resolved TEXT, status INTEGER, hash TEXT, mime TEXT, modified TEXT);
            CREATE INDEX IF NOT EXISTS revisions_by_source ON revisions(url,id);
            CREATE TABLE IF NOT EXISTS settings (name TEXT PRIMARY KEY, value TEXT);
        ''')

    def setting(self, name, default):
        row = self.db.execute('SELECT value FROM settings WHERE name=?', (name,)).fetchone()
        return row[0] if row else default

    def set(self, name, value):
        with self.db:
            self.db.execute('INSERT OR REPLACE INTO settings VALUES (?,?)', (name, value))

    def raw(self, digest):
        return self.folder / 'raw' / digest[:2] / (digest + '.gz')

    def record(self, url, district, role, response, previous):
        seen = now()
        if response.status_code == 304:
            if previous is None or not previous['hash']:
                raise ValueError(f'Unexpected HTTP 304 for {url}')
            status, digest, resolved, mime, etag, modified = (
                previous[key] for key in ('status', 'hash', 'resolved', 'mime', 'etag', 'modified'))
        else:
            status, resolved = response.status_code, response.url
            body = response.content if status == 200 else None
            digest = hashlib.sha256(body).hexdigest() if body is not None else None
            if digest and not self.raw(digest).is_file():
                write_complete(self.raw(digest), gzip.compress(body, mtime=0))
            mime = response.headers.get('Content-Type', '').split(';')[0].lower()
            etag, modified = response.headers.get('ETag'), response.headers.get('Last-Modified')
        # A direct probe can later become an explicitly linked publication.
        # Record both discoveries even if the content did not change.
        last = self.db.execute('SELECT status,hash,resolved,mime FROM revisions WHERE url=? AND district=? '
                               'AND role=? ORDER BY id DESC LIMIT 1', (url, district, role)).fetchone()
        with self.db:
            if last is None or tuple(last) != (status, digest, resolved, mime):
                self.db.execute('INSERT INTO revisions(seen,district,role,url,resolved,status,hash,mime,modified) '
                                'VALUES (?,?,?,?,?,?,?,?,?)',
                                (seen, district, role, url, resolved, status, digest, mime, modified))
            self.db.execute('INSERT OR REPLACE INTO sources VALUES (?,?,?,?,?,?,?,?)',
                            (url, status, digest, resolved, mime, etag, modified, seen))
        return self.db.execute('SELECT * FROM sources WHERE url=?', (url,)).fetchone()

    def decode(self, source, district, body):
        # Each extracted result points back to its exact source. A reader
        # upgrade can regenerate these derivatives offline from the raw files.
        result = read_distribution(body, district, source['mime'])
        kind = 'parsed' if 'rounds' in result else 'summaries'
        out = self.folder / kind / district / (source['hash'] + '.json')
        result.update(source_url=source['resolved'], source_sha256=source['hash'])
        data = (json.dumps(result, indent=2, ensure_ascii=False) + '\n').encode()
        if not out.exists() or out.read_bytes() != data:
            write_complete(out, data)
            detail = (f"{len(result['rounds'])} verified exclusions" if kind == 'parsed' else
                      f"{len(result['reported_piles'])} published candidate piles" if 'reported_piles' in result
                      else 'completed FP recheck')
            print(f"{district}: {result['formal_votes']:,} formal votes, {detail}.", flush=True)
        return result


class Backoff(Exception):
    def __init__(self, seconds):
        super().__init__(f'VEC requested a pause. Next sweep in at least {seconds:.0f} seconds.')
        self.seconds = seconds


class Website:
    def __init__(self, archive, spacing=1):
        self.archive = archive
        self.notices = DistrictNotices(archive)
        self.session = requests.Session()
        self.session.headers['User-Agent'] = 'Australian Election Forecasts preference-distribution archive/1.0'
        self.spacing = spacing
        self.next_request = 0

    def get(self, url, district, role):
        previous = self.archive.db.execute('SELECT * FROM sources WHERE url=?', (url,)).fetchone()
        headers = {}
        if previous and previous['hash']:
            headers = {h: previous[k] for h, k in [('If-None-Match', 'etag'), ('If-Modified-Since', 'modified')]
                       if previous[k]}
        target = url
        for _ in range(5):
            time.sleep(max(0, self.next_request - time.monotonic()))
            self.next_request = time.monotonic() + self.spacing
            response = self.session.get(target, headers=headers, allow_redirects=False, timeout=(10, 25))
            if response.is_redirect:
                target = official_url(target, response.headers['Location'])
                if not target:
                    raise ValueError(f'Unexpected redirect outside the VEC website from {url}')
                continue
            if response.status_code in (429, 503):
                retry = response.headers.get('Retry-After', '')
                seconds = 300
                if retry.isdigit():
                    seconds = max(1, int(retry))
                elif retry:
                    try:
                        seconds = max(1, parsedate_to_datetime(retry).timestamp() - time.time())
                    except (TypeError, ValueError, OverflowError):
                        pass
                raise Backoff(seconds)
            if response.status_code not in (200, 304, 404, 410):
                raise ValueError(f'VEC returned HTTP {response.status_code} for {url}')
            item = self.archive.record(url, district, role, response, previous)
            if not item['hash']:
                return None, b''
            body = response.content if response.status_code == 200 else gzip.decompress(self.archive.raw(item['hash']).read_bytes())
            return item, body
        raise ValueError(f'Too many redirects from {url}')


@dataclass
class DistrictCheck:
    """What this sweep found across one district's overview, detail page and downloads."""
    name: str
    available: bool = False
    readable: bool = False

    def record_figures(self, result):
        # An opening row in a distribution is readable even before the first
        # exclusion. A completed FP recheck on the ordinary overview is a
        # separate forecast input and says nothing about distribution progress.
        if 'rounds' in result or 'reported_piles' in result:
            self.available = self.readable = True


def inspect_publication(site, url, check, role):
    district = check.name
    item, body = site.get(url, district, role)
    if not item:
        return
    # An explicitly advertised document is available once retrieved. A
    # guessed URL can return a generic HTTP 200 page, so require a district
    # distribution heading or recognisable figures before counting a probe.
    if role == 'distribution':
        check.available = True
    html = 'html' in item['mime'] or body.lstrip().startswith(b'<')
    issue = None
    review_kind = 'review'
    try:
        check.record_figures(site.archive.decode(item, district, body))
    except UnrecognisedDistribution as exc:
        issue = str(exc)
    if html and issue:
        soup = BeautifulSoup(body, 'html.parser')
        main = soup.find('main') or soup
        heading = main.find('h1')
        if heading and re.match(re.escape(district) + r'\b', words(heading), re.I) and DIST_LINK.search(words(heading)):
            check.available = True
            if not main.find('table'):
                # Keep an empty page distinct from a later unfamiliar table at
                # the same URL, so the latter can still trigger a review notice.
                message = f"{item['checked']}  {district}: distribution page available, no table yet ({url})"
                site.notices.emit(district, [('empty_page', url, message)])
                issue = None
            else:
                # Older collectors recorded empty pages as an ordinary review.
                # An unfamiliar results table at that URL still needs attention.
                review_kind = 'distribution_table_review'
    if issue:
        site.notices.review(district, url, item['checked'], f'{district}: archived {role} for review ({issue}): {url}',
                            kind=review_kind)
    if html and role != 'attachment':
        # A document linked from a placeholder can hold the actual results.
        for link, label in distribution_links(body, item['resolved'], attachments=True).items():
            if link != url and re.search(r'\.(?:xlsx?|csv|pdf)\b|download', link + ' ' + label, re.I):
                inspect_publication(site, link, check, 'attachment')


def check_district(site, check, url):
    district = check.name
    parent, body = site.get(url, district, 'district')
    if parent:
        site.notices.inspect(district, parent, body)
    links = distribution_links(body, parent['resolved']) if parent else {}
    if parent and has_inline_distribution(body):
        check.available = True
        try:
            check.record_figures(site.archive.decode(parent, district, body))
        except UnrecognisedDistribution as issue:
            site.notices.review(district, url, parent['checked'], f'{district}: inline distribution needs review ({issue}): {url}')
    if links:
        for link in links:
            inspect_publication(site, link, check, 'distribution')
    else:
        slug = district.lower().replace(' ', '-')
        probe = url.rstrip('/') + '/' + slug + '-results-distribution'
        inspect_publication(site, probe, check, 'probe')


def select_districts(archive, pages, year, requested, all_districts):
    if requested:
        names = {name.casefold(): name for name in pages}
        unknown = [name for name in requested if name.casefold() not in names]
        if unknown:
            raise ValueError('District absent from the VEC index: ' + ', '.join(unknown))
        return list(dict.fromkeys(names[name.casefold()] for name in requested))
    if year == 2022 or all_districts or archive.setting('distribution_seen', ''):
        return sorted(pages)
    priority = [name for name in PRIORITY if name in pages]
    others = sorted(set(pages) - set(priority))
    if not others:
        return priority
    offset = int(archive.setting('rotation', '0')) % len(others)
    rotating = (others[offset:] + others[:offset])[:4]
    return priority + rotating


def sweep(site, year, args):
    index, body = site.get(INDEX[year], '', 'index')
    if not index:
        raise ValueError('District index unavailable')
    pages = district_pages(body, index['resolved'])
    expected = 87 if year == 2022 else 88  # Narracan held a separate supplementary election in 2023.
    if len(pages) != expected:
        print(f'Warning: VEC index contains {len(pages)} of {expected} expected districts.', flush=True)
    selected = select_districts(site.archive, pages, year, args.district, args.all_districts)
    checks = {name: DistrictCheck(name) for name in selected}
    print(f'{now()} Checking {len(selected)} of {len(pages)} districts.', flush=True)
    if year == 2026:
        downloads, body = site.get(DOWNLOADS, '', 'downloads')
        if downloads:
            for link, label in distribution_links(body, downloads['resolved']).items():
                names = [name for name in pages if re.search(r'\b' + re.escape(name) + r'\b', label + ' ' + unquote(link).replace('-', ' '), re.I)]
                if len(names) == 1:
                    name = names[0]
                    check = checks.setdefault(name, DistrictCheck(name))
                    inspect_publication(site, link, check, 'distribution')
                    if check.available:
                        site.archive.set('distribution_seen', 'yes')
                else:
                    item, _ = site.get(link, '', 'election publication')
                    if item:
                        site.notices.review('', link, item['checked'], f'Election-wide distribution link archived for review: {link}')
                        site.archive.set('distribution_seen', 'yes')
    errors = 0
    for name in selected:
        check = checks[name]
        try:
            check_district(site, check, pages[name])
        except (requests.RequestException, ValueError) as exc:
            errors += 1
            print(f'{name}: check failed: {exc}', flush=True)
        finally:
            if check.available:
                site.archive.set('distribution_seen', 'yes')
            # The district page can already hold a usable result even if its
            # detail link timed out or the VEC asked us to pause requests.
            publish_official_results(site.archive, year)
    if year == 2026 and not args.district and not args.all_districts:
        site.archive.set('rotation', str(int(site.archive.setting('rotation', '0')) + 4))
    available = sum(check.available for check in checks.values())
    readable = sum(check.readable for check in checks.values())
    print(f'Districts checked: {len(checks)}. Distribution pages available: {available}. '
          f'Districts with readable distribution data: {readable}. Check errors: {errors}.', flush=True)
    return errors


def reparse(archive):
    """Revisit distinct historical bodies, even if the publisher replaced the file."""
    issues = 0
    for row in archive.db.execute("SELECT DISTINCT district,resolved,hash,mime,role FROM revisions WHERE hash IS NOT NULL"):
        if not row['district'] or row['role'] not in ('district', 'distribution', 'probe', 'attachment'):
            continue
        body = gzip.decompress(archive.raw(row['hash']).read_bytes())
        if row['role'] == 'district' and not has_inline_distribution(body):
            continue
        try:
            archive.decode(row, row['district'], body)
        except EmptyDistribution:
            # A placeholder is a valid archived observation before any round.
            continue
        except UnrecognisedDistribution as issue:
            issues += 1
            print(f"{row['district']}: {row['hash']} needs review ({issue})")
    return issues


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--year', type=int, choices=INDEX, default=2026)
    parser.add_argument('--archive', type=Path, default=ROOT / 'downloads/vec-distributions')
    scope = parser.add_mutually_exclusive_group()
    scope.add_argument('--district', action='append', help='check only this district (repeatable)')
    scope.add_argument('--all-districts', action='store_true', help='include every district from the first sweep')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--watch', action='store_true')
    mode.add_argument('--stop', action='store_true', help='ask the watcher to stop after its current sweep')
    mode.add_argument('--reparse', action='store_true', help='rebuild extractions from archived sources offline')
    parser.add_argument('--interval', type=int, default=300, help='seconds between watch sweeps (minimum 60)')
    args = parser.parse_args()
    if args.interval < 60:
        parser.error('--interval must be at least 60')
    if args.reparse and (args.district or args.all_districts):
        parser.error('--reparse processes the whole local archive for the selected year')
    folder = args.archive / str(args.year)
    stop_file = folder / 'stop.request'
    if args.stop:
        write_complete(stop_file, b'')
        print('Stop requested. An active watcher will finish its current sweep.')
        return 0
    with run_lock(folder, 'collector.lock'):
        stop_file.unlink(missing_ok=True)
        archive = Archive(folder)
        try:
            if args.reparse:
                issues = reparse(archive)
                publish_official_results(archive, args.year, rebuild=True)
                return int(bool(issues))
            site = Website(archive)
            while True:
                delay = args.interval
                try:
                    publish_official_results(archive, args.year)
                    errors = sweep(site, args.year, args)
                except (Backoff, requests.RequestException, ValueError, OSError) as exc:
                    print(f'Check incomplete: {exc}', flush=True)
                    errors = 1
                    if isinstance(exc, Backoff):
                        delay = max(delay, exc.seconds)
                if not args.watch:
                    return int(bool(errors))
                resume_at = time.monotonic() + delay
                while not stop_file.exists() and time.monotonic() < resume_at:
                    time.sleep(min(2, max(0, resume_at - time.monotonic())))
                if stop_file.exists():
                    stop_file.unlink(missing_ok=True)
                    print('Stopped at operator request.', flush=True)
                    return 0
        finally:
            archive.db.close()


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except RunLockBusy as exc:
        sys.exit(f'Another process owns the distribution archive. {exc}')
    except KeyboardInterrupt:
        sys.exit(0)
