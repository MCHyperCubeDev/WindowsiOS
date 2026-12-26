import importlib.util
import json
import tempfile
import threading
import unittest
from unittest.mock import patch
from types import SimpleNamespace
import urllib.error
import urllib.request
from functools import partial
from http.server import HTTPServer
from pathlib import Path

spec = importlib.util.spec_from_file_location(
    'guest_debug_server', Path(__file__).resolve().parents[1] / 'scripts' / 'guest_debug_server.py')
bridge = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bridge)


class BridgeTest(unittest.TestCase):
    def test_reverse_preserves_live_tunnel_and_recreates_missing_mapping(self):
        command = ['adb', '-P', '5038']
        with patch.object(bridge.subprocess, 'run') as run:
            run.return_value = SimpleNamespace(returncode=0, stdout='device tcp:8768 tcp:8768\n')
            self.assertTrue(bridge.ensure_adb_reverse(command, 8768))
            self.assertEqual(run.call_count, 1)
            run.reset_mock()
            run.side_effect = [SimpleNamespace(returncode=1, stdout=''),
                               SimpleNamespace(returncode=0, stdout=''),
                               SimpleNamespace(returncode=0)]
            self.assertFalse(bridge.ensure_adb_reverse(command, 8768))
            self.assertTrue(bridge.ensure_adb_reverse(command, 8768))
            self.assertEqual(run.call_args.args[0], command + ['reverse', 'tcp:8768', 'tcp:8768'])

    def test_authenticated_queue_and_idempotent_result(self):
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory)
            (state / 'tasks').mkdir()
            (state / 'results').mkdir()
            token = 'a' * 48
            handler = partial(bridge.Handler, state=state, token=token, server_url='http://127.0.0.1:8768')
            with HTTPServer(('127.0.0.1', 0), handler) as server:
                worker = threading.Thread(target=server.serve_forever, daemon=True)
                worker.start()
                endpoint = f'http://127.0.0.1:{server.server_port}'

                def request(path, data=None, authenticated=True):
                    headers = {'Authorization': f'Bearer {token}'} if authenticated else {}
                    body = None if data is None else json.dumps(data).encode('utf-8')
                    with urllib.request.urlopen(
                        urllib.request.Request(endpoint + path, data=body, headers=headers), timeout=3
                    ) as response:
                        return response.read()

                try:
                    with self.assertRaises(urllib.error.HTTPError) as denied:
                        request('/next', authenticated=False)
                    self.assertEqual(denied.exception.code, 403)
                    self.assertEqual(json.loads(request('/next')), {})
                    self.assertNotIn(b'__DEBUG_TOKEN__', request('/bootstrap/' + token, authenticated=False))
                    task_id = 'b' * 32
                    task = {'id': task_id, 'shell': 'cmd', 'command': 'echo test', 'timeout_seconds': 5}
                    bridge.save_json(state / 'tasks' / f'0001-{task_id}.json', task)
                    self.assertEqual(json.loads(request('/next')), task)
                    self.assertEqual(json.loads(request('/next')), task)
                    with self.assertRaises(urllib.error.HTTPError):
                        request('/result', {'id': '../invalid'})
                    result = {'id': task_id, 'exit_code': 0, 'stdout': '中文\n'}
                    request('/result', result)
                    request('/result', {'id': task_id, 'stdout': 'must not overwrite'})
                    self.assertEqual(json.loads((state / 'results' / f'{task_id}.json').read_text(encoding='utf-8')), result)
                    self.assertEqual(json.loads(request('/next')), {})
                finally:
                    server.shutdown()
                    worker.join(timeout=3)


if __name__ == '__main__':
    unittest.main()
