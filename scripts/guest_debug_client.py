import argparse
import json
import os
import sys
import time
import urllib.error
import urllib.request


def request(base, token, method, path, body=None):
    data = None if body is None else json.dumps(body).encode('utf-8')
    headers = {'Authorization': f'Bearer {token}'}
    if data is not None:
        headers['Content-Type'] = 'application/json; charset=utf-8'
    call = urllib.request.Request(base.rstrip('/') + path, data=data, headers=headers, method=method)
    with urllib.request.urlopen(call, timeout=60) as response:
        return json.loads(response.read())


def wait_result(base, token, task_id, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            return request(base, token, 'GET', f'/result/{task_id}')
        except urllib.error.HTTPError as error:
            if error.code != 404:
                raise
        time.sleep(0.5)
    raise TimeoutError(task_id)


def main():
    parser = argparse.ArgumentParser(description='Send commands to the debug server embedded in WindowsiOS.')
    parser.add_argument('--url', required=True, help='For example http://192.168.1.10:8769')
    parser.add_argument('--token', default=os.environ.get('WINANVM_DEBUG_TOKEN'),
                        help='Bearer token, or set WINANVM_DEBUG_TOKEN')
    subcommands = parser.add_subparsers(dest='action', required=True)
    subcommands.add_parser('status')
    result = subcommands.add_parser('result')
    result.add_argument('id')
    result.add_argument('--wait', type=int, default=0, metavar='SECONDS')
    queue = subcommands.add_parser('queue')
    queue.add_argument('--shell', choices=('cmd', 'powershell', 'interactive', 'launch'),
                       default='powershell')
    command = queue.add_mutually_exclusive_group(required=True)
    command.add_argument('--command')
    command.add_argument('--command-file')
    queue.add_argument('--timeout', type=int, choices=range(1, 601), default=120)
    run = subcommands.add_parser('run')
    run.add_argument('--shell', choices=('cmd', 'powershell', 'interactive', 'launch'),
                     default='powershell')
    command = run.add_mutually_exclusive_group(required=True)
    command.add_argument('--command')
    command.add_argument('--command-file')
    run.add_argument('--timeout', type=int, choices=range(1, 601), default=120)
    run.add_argument('--wait', type=int, default=None, metavar='SECONDS')
    update = subcommands.add_parser('update')
    update.add_argument('--wait', type=int, default=120, metavar='SECONDS')
    args = parser.parse_args()
    if not args.token:
        parser.error('Pass --token or set WINANVM_DEBUG_TOKEN.')

    try:
        if args.action == 'status':
            print(json.dumps(request(args.url, args.token, 'GET', '/status'),
                             ensure_ascii=False, indent=2))
            return 0
        if args.action == 'result':
            value = (wait_result(args.url, args.token, args.id, args.wait)
                     if args.wait else request(args.url, args.token, 'GET', f'/result/{args.id}'))
            print(json.dumps(value, ensure_ascii=False, indent=2))
            return 0
        if args.action == 'update':
            queued = request(args.url, args.token, 'POST', '/queue', {
                'shell': 'update',
                'command': '',
                'timeout_seconds': 120,
            })
            print(queued['id'])
            value = wait_result(args.url, args.token, queued['id'], args.wait)
            print(json.dumps(value, ensure_ascii=False, indent=2))
            return 0
        text = args.command if args.command is not None else open(
            args.command_file, encoding='utf-8-sig').read()
        queued = request(args.url, args.token, 'POST', '/queue', {
            'shell': args.shell,
            'command': text,
            'timeout_seconds': args.timeout,
        })
        print(queued['id'])
        if args.action == 'run':
            value = wait_result(args.url, args.token, queued['id'],
                                args.wait if args.wait is not None else args.timeout + 30)
            print(json.dumps(value, ensure_ascii=False, indent=2))
        return 0
    except (OSError, TimeoutError, urllib.error.URLError, urllib.error.HTTPError) as error:
        print(f'debug bridge error: {error}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    raise SystemExit(main())
