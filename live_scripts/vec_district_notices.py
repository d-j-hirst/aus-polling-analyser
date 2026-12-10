"""Report new links and tables on a VEC district page, independently of result parsing."""

from collections import Counter
import gzip
import json
import sys
from urllib.parse import urljoin, urlsplit

from bs4 import BeautifulSoup

from vec_2026_feed import write_complete


def label(text):
    return ' '.join(text.split())


def table_identity(table, heading):
    """Describe a table by its labels. Candidate rows and vote totals can change every sweep."""
    caption = table.find('caption', recursive=False)
    title = label(caption.get_text(' ', strip=True) if caption else '') or label(table.get('aria-label', '')) or heading
    head = table.find('thead', recursive=False)
    if head:
        headers = head.find_all(['th', 'td'])
    else:
        first_row = table.find('tr')
        headers = first_row.find_all('th', recursive=False) if first_row else []
        # Some tables use a row heading for each candidate instead of a column header.
        if first_row and (first_row.find('td', recursive=False) or any(c.get('scope') == 'row' for c in headers)):
            headers = []
    columns = [label(c.get_text(' ', strip=True)) for c in headers if c.get_text(strip=True)]
    element_id = table.get('id', '')
    signature = ['id', element_id] if element_id else ['labels', title.casefold(), [c.casefold() for c in columns]]
    description = title or element_id or 'Unlabelled table'
    if columns:
        description += ' [' + ' | '.join(columns) + ']'
    return signature, description


def district_items(body, page_url):
    """Inventory even unfamiliar links and tables. Detection alone never fetches their targets."""
    soup = BeautifulSoup(body, 'html.parser')
    main = soup.find('main') or soup
    heading = ''
    occurrences = Counter()
    for element in main.find_all(['a', 'table', 'h1', 'h2', 'h3', 'h4', 'h5', 'h6']):
        if element.name.startswith('h'):
            heading = label(element.get_text(' ', strip=True))
        elif element.name == 'a':
            href = element.get('href', '').strip()
            if not href or href == '#':
                continue
            try:
                target = urljoin(page_url, href)
                parts = urlsplit(target)
            except ValueError:
                continue
            if parts.scheme in ('http', 'https') and parts.netloc:
                name = label(element.get_text(' ', strip=True) or element.get('aria-label', '') or element.get('title', ''))
                yield 'link', target, f'{name} ({target})' if name else target
        else:
            signature, description = table_identity(element, heading)
            key = json.dumps(signature, ensure_ascii=False)
            occurrences[key] += 1
            occurrence = occurrences[key]
            if occurrence > 1:
                description += f' (table {occurrence} with these labels)'
            yield 'table', f'{occurrence}:{key}', f'{description} ({page_url})'


class DistrictNotices:
    """Remember discoveries across sweeps and restarts and keep a readable operator log."""

    def __init__(self, archive):
        self.archive = archive
        self.db = archive.db
        self.log = archive.folder / 'discoveries.log'
        with self.db:
            self.db.execute('''CREATE TABLE IF NOT EXISTS district_notices (
                district TEXT, kind TEXT, identity TEXT, message TEXT,
                PRIMARY KEY (district, kind, identity))''')
            baseline_version = archive.setting('district_notice_baseline', '')
            if not baseline_version:
                # On upgrade, use pages already captured before this watcher
                # starts. A change published during downtime is then visible
                # on its first new fetch. Include old versions so that an item
                # disappearing and returning will not trigger a second notice.
                for row in self.db.execute("""SELECT DISTINCT district,resolved,hash FROM revisions
                                              WHERE role='district' AND status=200 AND hash IS NOT NULL"""):
                    body = gzip.decompress(archive.raw(row['hash']).read_bytes())
                    self.db.executemany('INSERT OR IGNORE INTO district_notices VALUES (?,?,?,NULL)',
                                        ((row['district'], kind, key) for kind, key, _ in district_items(body, row['resolved'])))
            if baseline_version != '2':
                # Existing archives already have a first visit, including
                # districts whose first page contained no links or tables.
                self.db.execute("""INSERT OR IGNORE INTO district_notices
                                   SELECT DISTINCT district,'baseline','',NULL FROM revisions
                                   WHERE role='district' AND status=200 AND hash IS NOT NULL""")
                self.db.execute("INSERT OR REPLACE INTO settings VALUES ('district_notice_baseline','2')")

        # SQLite is the durable record. Recover the readable log if a previous
        # process stopped between recording a discovery and appending its line.
        messages = self.db.execute('SELECT message FROM district_notices WHERE message IS NOT NULL ORDER BY rowid')
        recorded = ''.join(row[0] + '\n' for row in messages).encode('utf-8')
        if not self.log.exists() or self.log.read_bytes() != recorded:
            write_complete(self.log, recorded)

    def emit(self, district, entries, *, first_visit=False):
        lines = []
        console = []
        with self.db:
            for kind, key, message in entries:
                added = self.db.execute('INSERT OR IGNORE INTO district_notices VALUES (?,?,?,?)',
                                        (district, kind, key, message))
                if added.rowcount:
                    lines.append(message)
                    if not first_visit or kind == 'baseline':
                        console.append(message)
        if lines:
            with self.log.open('a', encoding='utf-8', newline='\n') as log:
                log.writelines(line + '\n' for line in lines)
            for line in console:
                # Windows terminals and redirected output can use a narrower
                # character set than the UTF-8 VEC page and discovery log.
                encoding = sys.stdout.encoding or 'utf-8'
                print(line.encode(encoding, errors='backslashreplace').decode(encoding), flush=True)

    def inspect(self, district, source, body):
        seen = self.db.execute("SELECT 1 FROM district_notices WHERE district=? AND kind='baseline' AND identity=''",
                               (district,)).fetchone()
        stamp = f"{source['checked']}  {district}"
        status = 'new' if seen else 'initial'
        entries = [(kind, key, f"{stamp} — {status} {kind}: {description}")
                   for kind, key, description in district_items(body, source['resolved'])]
        if not seen:
            # Keep the entire initial inventory available for inspection, even
            # if the district already links to an unfamiliar publication. Only
            # subsequent additions can be identified as changes to this page.
            distinct = {(kind, key) for kind, key, _ in entries}
            counts = Counter(kind for kind, _ in distinct)
            entries.insert(0, ('baseline', '', f"{stamp} — first visit. Initial inventory in discoveries.log "
                                               f"(links: {counts['link']}, tables: {counts['table']})."))
        self.emit(district, entries, first_visit=not seen)

    def review(self, district, url, checked, message, *, kind='review'):
        self.emit(district, [(kind, url, f'{checked}  {message}')])
