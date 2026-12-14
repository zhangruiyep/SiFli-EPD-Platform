"""Single-source firmware version resolution and monotonic version_code mapping."""

import argparse
import json
import os
import re
import shutil
import subprocess
from pathlib import Path

SEMVER_RE = re.compile(r'^[vV]?(\d+)\.(\d+)\.(\d+)(?:-(alpha|beta|rc)\.(\d+))?$')

PRERELEASE_OFFSETS = {
    'alpha': (0, 29),   # slots 1..29
    'beta': (29, 29),   # slots 30..58
    'rc': (59, 39),     # slots 60..98
}
STABLE_SLOT = 99


def release_board_slug(board: str) -> str:
    """Strip internal core suffix (_hcpu) from user-facing release asset names."""
    return board[:-5] if board.endswith('_hcpu') else board


def parse_semver(raw: str) -> dict:
    """Parse a release version or tag (e.g. 'v0.6.0-rc.1' or '0.6.0') into metadata."""
    if not isinstance(raw, str) or not raw.strip():
        raise ValueError(f'Empty version string: {raw!r}')
    text = raw.strip()
    m = SEMVER_RE.fullmatch(text)
    if not m:
        raise ValueError(
            f'Invalid version {raw!r}; expected [v]MAJOR.MINOR.PATCH[-(alpha|beta|rc).N]')
    major, minor, patch = int(m.group(1)), int(m.group(2)), int(m.group(3))
    if minor > 99 or patch > 99:
        raise ValueError(f'Minor and patch must be <= 99 for monotonic version_code: {raw!r}')
    channel, num_str = m.group(4), m.group(5)
    if channel is None:
        slot = STABLE_SLOT
        prerelease = ''
        canonical = f'{major}.{minor}.{patch}'
    else:
        num = int(num_str)
        base, limit = PRERELEASE_OFFSETS[channel]
        if num < 1 or num > limit:
            raise ValueError(f'Prerelease number for {channel} must be 1..{limit}: {raw!r}')
        slot = base + num
        prerelease = f'{channel}.{num}'
        canonical = f'{major}.{minor}.{patch}-{prerelease}'
    version_code = major * 1_000_000 + minor * 10_000 + patch * 100 + slot
    return {
        'version': canonical,
        'tag': f'v{canonical}',
        'major': major,
        'minor': minor,
        'patch': patch,
        'prerelease': prerelease,
        'version_code': version_code,
        'is_prerelease': bool(prerelease),
    }


def _git_exact_tag(repo_root: Path, git_exe: str, git_env: dict | None) -> str | None:
    try:
        tag = subprocess.check_output(
            [git_exe, '-C', str(repo_root), 'describe', '--tags', '--exact-match', 'HEAD'],
            env=git_env, stderr=subprocess.DEVNULL, text=True, timeout=5,
        ).strip()
    except (OSError, subprocess.SubprocessError):
        return None
    if not SEMVER_RE.fullmatch(tag):
        return None
    # Treat as an official tagged build only when tracked sources are clean.
    try:
        rc = subprocess.call(
            [git_exe, '-C', str(repo_root), 'diff', '--quiet', 'HEAD', '--', '.', ':!SiFli-SDK'],
            env=git_env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=5,
        )
        if rc != 0:
            return None
    except (OSError, subprocess.SubprocessError):
        return None
    return tag


def resolve_version(repo_root, override: str | None = None, git_exe: str | None = None,
                    git_env: dict | None = None) -> dict:
    """Resolve canonical firmware version from override > clean git tag > VERSION file."""
    repo_root = Path(repo_root).resolve()
    git_bin = git_exe or shutil.which('git') or 'git'
    env = git_env if git_env is not None else os.environ.copy()

    explicit = (override or '').strip()
    if not explicit and env.get('GITHUB_REF_TYPE') == 'tag':
        ref_name = env.get('GITHUB_REF_NAME', '').strip()
        if SEMVER_RE.fullmatch(ref_name):
            explicit = ref_name

    if explicit:
        info = parse_semver(explicit)
        info['is_release_tag'] = True
        info['source'] = 'override'
        return info

    exact_tag = _git_exact_tag(repo_root, git_bin, env)
    if exact_tag:
        info = parse_semver(exact_tag)
        info['is_release_tag'] = True
        info['source'] = 'git-tag'
        return info

    version_file = repo_root / 'VERSION'
    if not version_file.is_file():
        raise FileNotFoundError(f'Missing version file: {version_file}')
    info = parse_semver(version_file.read_text(encoding='utf-8').splitlines()[0])
    info['is_release_tag'] = False
    info['source'] = 'VERSION'
    return info


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--repo', type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument('--override', default='')
    parser.add_argument('--field', help='Print a single field value')
    args = parser.parse_args()
    info = resolve_version(args.repo, override=args.override or None)
    if args.field:
        val = info[args.field]
        print(str(val).lower() if isinstance(val, bool) else val)
    else:
        print(json.dumps(info, ensure_ascii=False, indent=2))


if __name__ == '__main__':
    main()
