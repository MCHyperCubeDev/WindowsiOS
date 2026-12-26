import argparse
import hmac
import json
import re
import secrets
import subprocess
import threading
import time
import uuid
from functools import partial
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path

TASK_ID = re.compile(r'^[a-f0-9]{32}$')
MAX_BODY = 16 * 1024 * 1024


def ensure_adb_reverse(command, port):
    endpoint = f'tcp:{port}'
    result = subprocess.run(command + ['reverse', '--list'], capture_output=True, text=True, timeout=5)
    if result.returncode:
        return False
    if any(line.split()[-2:] == [endpoint, endpoint] for line in result.stdout.splitlines()):
        return True
    return subprocess.run(command + ['reverse', endpoint, endpoint],
                          capture_output=True, timeout=5).returncode == 0


def maintain_adb_reverse(stop, command, port):
    previous = None
    while not stop.is_set():
        try:
            ready = ensure_adb_reverse(command, port)
        except (OSError, subprocess.TimeoutExpired):
            ready = False
        if ready != previous:
            print('ADB tunnel ready' if ready else 'ADB unavailable; waiting to reconnect', flush=True)
            previous = ready
        stop.wait(3)


def save_json(path, value):
    temporary = path.with_suffix('.tmp')
    temporary.write_text(json.dumps(value, ensure_ascii=False, indent=2), encoding='utf-8')
    temporary.replace(path)


class Handler(BaseHTTPRequestHandler):
    def __init__(self, *args, state, token, server_url, **kwargs):
        self.state = state
        self.token = token
        self.server_url = server_url
        super().__init__(*args, **kwargs)

    def setup(self):
        super().setup()
        self.connection.settimeout(15)

    def log_message(self, format, *args):
        pass

    def reply(self, status, payload, content_type='application/json'):
        self.send_response(status)
        self.send_header('Content-Type', content_type)
        self.send_header('Content-Length', str(len(payload)))
        self.end_headers()
        self.wfile.write(payload)

    def authenticated(self):
        return hmac.compare_digest(self.headers.get('Authorization', ''), f'Bearer {self.token}')

    def do_GET(self):
        if hmac.compare_digest(self.path, f'/bootstrap/{self.token}'):
            script = Path(__file__).with_name('guest-debug-agent.ps1').read_text(encoding='utf-8')
            script = script.replace('__SERVER_URL__', self.server_url).replace('__DEBUG_TOKEN__', self.token)
            self.reply(200, script.encode('utf-8'), 'text/plain; charset=utf-8')
            return
        if not self.authenticated():
            self.reply(403, b'{}')
            return
        if self.path != '/next':
            self.reply(404, b'{}')
            return
        save_json(self.state / 'status.json', {'last_seen': time.time(), 'client': self.client_address[0]})
        for path in sorted((self.state / 'tasks').glob('*.json')):
            task = json.loads(path.read_text(encoding='utf-8'))
            if not (self.state / 'results' / f'{task["id"]}.json').exists():
                self.reply(200, json.dumps(task).encode('utf-8'))
                return
        self.reply(200, b'{}')

    def do_POST(self):
        if not self.authenticated():
            self.reply(403, b'{}')
            return
        if self.path != '/result':
            self.reply(404, b'{}')
            return
        try:
            length = int(self.headers.get('Content-Length', '-1'))
            if not 0 <= length <= MAX_BODY:
                raise ValueError('Invalid body length')
            result = json.loads(self.rfile.read(length))
            task_id = result['id']
            if not isinstance(task_id, str) or not TASK_ID.fullmatch(task_id):
                raise ValueError('Invalid task ID')
            if not any((self.state / 'tasks').glob(f'*-{task_id}.json')):
                raise ValueError('Unknown task')
        except (ValueError, KeyError, TypeError):
            self.reply(400, b'{}')
            return
        destination = self.state / 'results' / f'{task_id}.json'
        if not destination.exists():
            save_json(destination, result)
            print(f'Completed {task_id}: exit={result.get("exit_code")}, timeout={result.get("timed_out")}', flush=True)
        self.reply(200, b'{}')


def main():
    parser = argparse.ArgumentParser(description='Temporary LAN command bridge for an owned Windows VM.')
    parser.add_argument('--state-dir', type=Path, required=True)
    subcommands = parser.add_subparsers(dest='action', required=True)
    serve = subcommands.add_parser('serve')
    serve.add_argument('--bind', required=True)
    serve.add_argument('--port', type=int, default=8768)
    serve.add_argument('--adb-reverse', action='store_true', help='use 10.0.2.2 and maintain an ADB reverse tunnel')
    serve.add_argument('--adb', type=Path, help='ADB executable (defaults to the bundled Android SDK)')
    serve.add_argument('--adb-port', type=int, default=5038)
    serve.add_argument('--serial', help='ADB device serial when more than one device is connected')
    queue = subcommands.add_parser('queue')
    queue.add_argument('--shell', choices=('cmd', 'powershell'), default='powershell')
    command = queue.add_mutually_exclusive_group(required=True)
    command.add_argument('--command')
    command.add_argument('--command-file', type=Path)
    queue.add_argument('--timeout', type=int, choices=range(1, 601), default=90, metavar='1..600')
    args = parser.parse_args()
    state = args.state_dir.resolve()
    for name in ('tasks', 'results'):
        (state / name).mkdir(parents=True, exist_ok=True)
    if args.action == 'queue':
        task_id = uuid.uuid4().hex
        text = args.command if args.command is not None else args.command_file.read_text(encoding='utf-8-sig')
        task = {'id': task_id, 'shell': args.shell, 'command': text, 'timeout_seconds': args.timeout}
        save_json(state / 'tasks' / f'{time.time_ns():020d}-{task_id}.json', task)
        print(task_id)
        return
    token_file = state / 'token.txt'
    if not token_file.exists():
        token_file.write_text(secrets.token_hex(24), encoding='ascii')
    token = token_file.read_text(encoding='ascii').strip()
    if not re.fullmatch(r'[a-f0-9]{48}', token):
        parser.error('Invalid token file.')
    if args.adb_reverse and args.bind != '127.0.0.1':
        parser.error('--adb-reverse requires --bind 127.0.0.1')
    guest_host = '10.0.2.2' if args.adb_reverse else args.bind
    server_url = f'http://{guest_host}:{args.port}'
    handler = partial(Handler, state=state, token=token, server_url=server_url)
    print(f'Listening at http://{args.bind}:{args.port}; guest URL {server_url}; bootstrap token is in {token_file}', flush=True)
    stop = threading.Event()
    worker = None
    with HTTPServer((args.bind, args.port), handler) as server:
        if args.adb_reverse:
            adb = args.adb or Path(__file__).resolve().parents[1] / '.cache/android/sdk/platform-tools/adb.exe'
            command = [str(adb), '-P', str(args.adb_port)]
            if args.serial:
                command += ['-s', args.serial]
            worker = threading.Thread(target=maintain_adb_reverse, args=(stop, command, args.port), daemon=True)
            worker.start()
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass
        finally:
            stop.set()
            if worker:
                worker.join(timeout=6)


if __name__ == '__main__':
    main()
