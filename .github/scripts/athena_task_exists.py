# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0

"""Read-only guard for creating missing Athena tasks on GitHub label events."""

import json
import os
from pathlib import Path
import re
import sys
import urllib.error
import urllib.parse
import urllib.request


def github_number(event):
    item = event.get('issue') or event.get('pull_request') or {}
    match = re.search(r'/(?:issues|pull)/([1-9][0-9]*)(?:/|$)', item.get('html_url', ''))
    number = int(match.group(1)) if match else int(item.get('number', 0))
    if number <= 0:
        raise ValueError('GitHub event has no positive issue or PR number')
    return number


def nodes(data, *keys):
    for key in keys:
        if key in data and isinstance(data[key], list):
            if not all(isinstance(n, dict) and isinstance(n.get('name'), str) for n in data[key]):
                raise ValueError('Athena lookup returned invalid nodes')
            return data[key]
    raise ValueError('Athena lookup returned an unexpected response')


def task_exists(get, db_path, folder_name, prefix, number):
    """Match the shared Action's task keys, including moved-task fallbacks."""
    key = f'{prefix}-{number}'

    def matches(items):
        return any(n.get('name') == key or n.get('name', '').startswith(key + ':') for n in items)

    roots = nodes(get('/api/nodes/tree', {'parent_id': 'null', '_db_path': db_path}), 'tree')
    roots = [n for n in roots if str(n.get('type', '')).upper() == 'PROJECT']
    if len(roots) != 1:
        raise ValueError('Expected one Athena project root')
    children = nodes(get('/api/nodes/tree', {'parent_id': roots[0]['id'], '_db_path': db_path}), 'tree')
    parents = [n for n in children if n.get('name') == folder_name]
    if len(parents) != 1:
        raise ValueError('Configured Athena task parent is missing or ambiguous')
    tasks = nodes(get('/api/nodes/tree', {'parent_id': parents[0]['id'], '_db_path': db_path}), 'tree')
    if matches(tasks):
        return True
    for hashtag in (prefix.strip().lower(), f'github-issue-{number}'):
        data = get('/api/nodes/advanced_search', {
            '_db_path': db_path, 'type': 'task', 'hashtag': hashtag,
            'include_linked_dbs': 'false', 'q': key,
        })
        if matches(nodes(data, 'results', 'tree')):
            return True
    return False


def main():
    try:
        required = ('ATHENA_BASE_URL', 'ATHENA_DB_PATH', 'ATHENA_TICKET_PREFIX',
                    'ATHENA_TASKS_FOLDER', 'ATHENA_TOKEN', 'GITHUB_EVENT_PATH', 'GITHUB_OUTPUT')
        if any(not os.environ.get(name, '').strip() for name in required):
            raise ValueError('Required Athena configuration or GitHub event/output path is missing')
        event = json.loads(Path(os.environ['GITHUB_EVENT_PATH']).read_text())
        number = github_number(event)
        prefix = os.environ['ATHENA_TICKET_PREFIX']
        base_url = os.environ['ATHENA_BASE_URL'].rstrip('/')

        def get(path, params):
            request = urllib.request.Request(base_url + path + '?' + urllib.parse.urlencode(params), headers={
                'Authorization': 'Bearer ' + os.environ['ATHENA_TOKEN'], 'Accept': 'application/json',
            })
            with urllib.request.urlopen(request, timeout=30) as response:
                data = json.load(response)
            if not isinstance(data, dict) or data.get('success') is False:
                raise ValueError('Athena lookup was not successful')
            return data

        exists = task_exists(get, os.environ['ATHENA_DB_PATH'], os.environ['ATHENA_TASKS_FOLDER'], prefix, number)
        with Path(os.environ['GITHUB_OUTPUT']).open('a') as output:
            output.write(f'exists={str(exists).lower()}\n')
        print(f'{prefix}-{number}: ' + ('already exists; skipping label sync' if exists else 'missing; sync required'))
        return 0
    except urllib.error.HTTPError as error:
        print(f'::error::Athena lookup failed (HTTP {error.code}); refusing to assume the task is missing', file=sys.stderr)
    except (urllib.error.URLError, OSError, ValueError, KeyError, TypeError):
        print('::error::Athena lookup failed; check configuration, credentials, network and response format', file=sys.stderr)
    return 1


if __name__ == '__main__':
    sys.exit(main())
