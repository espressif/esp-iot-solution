# SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
# SPDX-License-Identifier: Apache-2.0

"""Verify that label-triggered backfill skips existing tasks and fails closed."""

import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest import mock
import urllib.error
import urllib.parse


SCRIPT = Path(__file__).resolve().parents[2] / '.github/scripts/athena_task_exists.py'
SPEC = importlib.util.spec_from_file_location('athena_task_exists', SCRIPT)
CHECKER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(CHECKER)


class TaskExistsTests(unittest.TestCase):
    def setUp(self):
        self.children = {
            'null': [{'id': 'root', 'type': 'project', 'name': 'ESP IoT Solution'}],
            'root': [
                {'id': 'issues', 'type': 'checklist', 'name': '## GitHub Issues'},
                {'id': 'prs', 'type': 'checklist', 'name': '## Github PRs'},
            ],
            'issues': [],
            'prs': [],
        }
        self.search = {}
        self.calls = []

    def get(self, path, params):
        self.calls.append((path, params))
        self.assertEqual(params['_db_path'], 'project/test.db')
        if path == '/api/nodes/tree':
            return {'tree': self.children[params['parent_id']]}
        self.assertEqual(path, '/api/nodes/advanced_search')
        self.assertEqual(params['q'], 'IOT-42')
        return {'results': self.search.get(params['hashtag'], [])}

    def exists(self, folder='## GitHub Issues'):
        return CHECKER.task_exists(self.get, 'project/test.db', folder, 'IOT', 42)

    def test_existing_task_under_each_parent_skips_before_search(self):
        for parent, folder in [('issues', '## GitHub Issues'), ('prs', '## Github PRs')]:
            with self.subTest(parent=parent):
                self.calls.clear()
                self.children[parent] = [{'id': 'existing', 'name': 'IOT-42: Athena content edited by hand'}]
                self.assertTrue(self.exists(folder))
                self.assertFalse(any(path.endswith('advanced_search') for path, _ in self.calls))

    def test_missing_task_requires_both_fallbacks_to_complete(self):
        self.assertFalse(self.exists())
        hashtags = [p['hashtag'] for path, p in self.calls if path.endswith('advanced_search')]
        self.assertEqual(hashtags, ['iot', 'github-issue-42'])

    def test_other_numbers_and_prefixes_do_not_count_as_existing(self):
        self.children['issues'] = [{'name': name} for name in ('IOT-420: another task', 'OTHER-42: another repo', 'IOT-42-extra')]
        self.assertFalse(self.exists())

    def test_task_moved_elsewhere_is_found_by_prefix_search(self):
        self.search['iot'] = [{'id': 'moved', 'name': 'IOT-42: moved task'}]
        self.assertTrue(self.exists())

    def test_task_with_only_issue_hashtag_is_still_found(self):
        self.search['github-issue-42'] = [{'id': 'moved', 'name': 'IOT-42'}]
        self.assertTrue(self.exists())

    def test_missing_or_ambiguous_parent_stops_instead_of_creating_folder(self):
        for parents in ([], [self.children['root'][0]] * 2):
            with self.subTest(parents=parents):
                self.children['root'] = parents
                with self.assertRaises(ValueError):
                    self.exists()

    def test_malformed_lookup_does_not_mean_task_missing(self):
        for payload in ({}, {'tree': {}}, {'tree': [None]}, {'tree': [{'name': None}]}):
            with self.subTest(payload=payload), self.assertRaises(ValueError):
                CHECKER.task_exists(lambda *args: payload, 'project/test.db', '## GitHub Issues', 'IOT', 42)

    def test_number_comes_from_issue_or_pr_itself_not_title_references(self):
        for kind, path in [('issue', 'issues'), ('pull_request', 'pull')]:
            event = {kind: {'number': 42, 'html_url': f'https://github.com/owner/repo/{path}/42', 'title': 'Fixes IOT-7 and #7'}}
            self.assertEqual(CHECKER.github_number(event), 42)
        with self.assertRaises(ValueError):
            CHECKER.github_number({})

    def run_main(self, *, existing=False, failure=None):
        if existing:
            self.children['issues'] = [{'id': 'existing', 'name': 'IOT-42: original title'}]
        requests = []

        def urlopen(request, **kwargs):
            requests.append(request)
            self.assertEqual(request.get_method(), 'GET')
            self.assertEqual(request.get_header('Authorization'), 'Bearer test-only-token')
            parts = urllib.parse.urlsplit(request.full_url)
            params = dict(urllib.parse.parse_qsl(parts.query))
            return io.BytesIO(json.dumps(self.get(parts.path, params)).encode())

        with tempfile.TemporaryDirectory() as tmp:
            event = Path(tmp) / 'event.json'
            output = Path(tmp) / 'output'
            event.write_text(json.dumps({'action': 'labeled', 'issue': {'number': 42}}))
            env = {
                'ATHENA_BASE_URL': 'https://athena.example.invalid', 'ATHENA_DB_PATH': 'project/test.db',
                'ATHENA_TICKET_PREFIX': 'IOT', 'ATHENA_TASKS_FOLDER': '## GitHub Issues',
                'ATHENA_TOKEN': 'test-only-token', 'GITHUB_EVENT_PATH': str(event), 'GITHUB_OUTPUT': str(output),
            }
            with mock.patch.dict(os.environ, env), mock.patch.object(CHECKER.urllib.request, 'urlopen', side_effect=failure or urlopen), contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                code = CHECKER.main()
            return code, output.read_text() if output.exists() else '', requests

    def test_outputs_skip_or_sync_decision_using_only_get_requests(self):
        for existing in (False, True):
            with self.subTest(existing=existing):
                code, output, requests = self.run_main(existing=existing)
                self.assertEqual(code, 0)
                self.assertEqual(output, f'exists={str(existing).lower()}\n')
                self.assertTrue(requests)

    def test_auth_server_and_network_errors_never_emit_missing_decision(self):
        errors = [urllib.error.HTTPError('https://athena.example.invalid', code, 'error', {}, None) for code in (401, 403, 500)]
        errors.append(urllib.error.URLError('network unavailable'))
        for error in errors:
            with self.subTest(error=error):
                code, output, _ = self.run_main(failure=error)
                self.assertEqual(code, 1)
                self.assertEqual(output, '')


if __name__ == '__main__':
    unittest.main()
