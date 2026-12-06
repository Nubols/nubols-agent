"""Test homes: config.json keeps runtime settings; agent settings go on the Default agent."""
import json
from pathlib import Path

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
