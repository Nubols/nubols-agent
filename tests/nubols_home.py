"""Test homes: config.json keeps runtime settings; agent settings go on the Default agent."""
import contextlib
import json
import os
from pathlib import Path
import signal
import tempfile
import time

AGENT_KEYS = ('model', 'reasoning_effort', 'security_mode', 'thinking', 'temperature', 'max_tokens')


def write_config(path, text):
    """Write config.json text, moving agent settings into agents/default.md."""
    path = Path(path)
    config = json.loads(text)
    agent = {key: config.pop(key) for key in AGENT_KEYS if key in config}
    path.write_text(json.dumps(config))
    if agent:
        profile = path.parent / 'agents' / 'default.md'
        profile.parent.mkdir(parents=True, exist_ok=True)
        lines = [f'{key}: {str(value).lower() if isinstance(value, bool) else value}' for key, value in agent.items()]
        profile.write_text('---\n' + '\n'.join(lines) + '\n---\n')
    return len(text)


def stop_shared_runtimes(directory):
    """End the runtimes that terminals started in `directory`. They outlive the
    terminal on purpose, and still write there while the test deletes it."""
    for endpoint in Path(directory).rglob('runtime.json'):
        try:
            pid = json.loads(endpoint.read_text())['pid']
            os.kill(pid, signal.SIGTERM)
        except (OSError, ValueError, KeyError):
            continue
        deadline = time.monotonic() + 15
        while _running(pid):
            if time.monotonic() > deadline:
                raise AssertionError(f'the shared runtime {pid} did not stop')
            time.sleep(.02)


def _running(pid):
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    return True


@contextlib.contextmanager
def temporary_home(prefix):
    """A temporary directory whose shared runtimes end before it is deleted."""
    with tempfile.TemporaryDirectory(prefix=prefix) as directory:
        try:
            yield directory
        finally:
            stop_shared_runtimes(directory)
