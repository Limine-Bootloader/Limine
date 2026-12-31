#!/usr/bin/env python3
"""Check commit messages against the rules CONTRIBUTING.md sets for them.

--range BASE..HEAD checks each commit in that range but for merges, as CI
does for a pull request, and --message-file FILE checks the one message in
FILE. The exit status is 1 when a message breaks a rule.
"""

import argparse
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

# Conventional Commits types that are no area here, as build, ci, docs, and test are.
COMMIT_TYPES = {
    'chore', 'feat', 'feature', 'fix', 'hotfix', 'perf', 'refactor', 'revert', 'style', 'tests',
    'wip'
}

# Verbs whose imperative ends in -ed or -ing, as their other forms do.
IMPERATIVE_ED_ING = {
    'bleed', 'breed', 'bring', 'cling', 'embed', 'exceed', 'feed', 'fling', 'heed', 'need',
    'ping', 'proceed', 'reseed', 'ring', 'seed', 'shed', 'shred', 'sing', 'sling', 'speed',
    'spring', 'sting', 'string', 'succeed', 'swing', 'wed', 'weed', 'wring'
}

# Forms of a verb other than its imperative that end in neither -ed nor -ing.
NOT_IMPERATIVE = {
    'Adds', 'Allows', 'Avoids', 'Brought', 'Built', 'Bumps', 'Changes', 'Checks', 'Cleans',
    'Converts', 'Corrects', 'Creates', 'Deletes', 'Disables', 'Drops', 'Enables', 'Ensures',
    'Fixes', 'Handles', 'Implements', 'Improves', 'Introduces', 'Kept', 'Made', 'Makes', 'Moves',
    'Prevents', 'Rebuilt', 'Refactors', 'Removes', 'Renames', 'Replaces', 'Reverts', 'Rewrote',
    'Supports', 'Updates', 'Uses', 'Validates', 'Verifies', 'Wrote'
}

AREA = re.compile(r'[A-Za-z0-9_.*+{},/-]+')
BRACES = re.compile(r'\{[^{}]*\}')
SCOPED_TYPE = re.compile(r'[A-Za-z]+\([^)]*\)!?:')
BANG_TYPE = re.compile(r'[A-Za-z0-9_./-]+!:')
REVERT = re.compile(r'(Revert|Reapply) ".+"')
TRAILER = re.compile(r'([A-Za-z][A-Za-z0-9-]*): (\S.*)')
# What git cherry-pick -x puts among the trailers.
CHERRY_PICKED = re.compile(r'\(cherry picked from commit [0-9a-f]{40,64}\)')
GENERATED = re.compile(r'(?i)\bgenerated (with|by)\b.*\b(ai|antigravity|chatgpt|claude|codex'
                       r'|copilot|cursor|gemini|windsurf)\b')
URL_HOST = re.compile(r'(?i)\bhttps?://([a-z0-9.-]+)')

# How AI assistants name themselves as co-authors, where people do not, and
# where their sessions are.
AI_DOMAINS = ('aider.chat', 'anthropic.com', 'chatgpt.com', 'claude.ai', 'claude.com',
              'cursor.com', 'gemini.google.com', 'openai.com', 'opencode.ai')
# These domains also have addresses of people, so match the whole address.
AI_ADDRESSES = {
    'agent@warp.dev', 'amp@ampcode.com', 'crush@charm.land', 'openhands@all-hands.dev',
    'qwen-coder@alibabacloud.com', 'roomote@roocode.com', 'vibe@mistral.ai'
}
AI_FIRST_WORDS = {'antigravity', 'chatgpt', 'codex', 'copilot', 'cursor', 'gemini', 'windsurf'}
AI_BOT = re.compile(r'(?i)(claude|codex|copilot|cursor|devin|factory-droid|gemini|jules|openhands)'
                    r'[\w-]*\[bot\]')
CLAUDE = re.compile(r'(?i)claude(?: (?:code|fable|haiku|opus|sonnet)\b.*)?')

# What AI tools put in a trailer's key, where the trailers people use have
# none of it, and in its value, as AGENT_NAME:MODEL_VERSION.
AI_KEY_WORDS = {
    'ai', 'antigravity', 'chatgpt', 'claude', 'codex', 'copilot', 'gemini', 'llm', 'windsurf'
}
# A line of the body may begin with these, so they only count in a trailer.
ORDINARY_KEY_WORDS = {'agent', 'cursor', 'session'}
AGENT_MODEL = re.compile(r'(?i)(antigravity|chatgpt|claude|codex|copilot|cursor|gemini|windsurf)'
                         r'[\w .-]*:\S')

WIDTH = 72
BODY_LINES = 3
# A cherry-picked commit may have a note of what differs besides its own body.
CHERRY_PICKED_BODY_LINES = 6


def tracked_names():
    """The names of the files git tracks here, which an area may quote."""
    try:
        out = subprocess.run(['git', '-C', ROOT, 'ls-files'], stdout=subprocess.PIPE,
                             stderr=subprocess.DEVNULL, check=True).stdout.decode()
    except (OSError, subprocess.CalledProcessError):
        return set()
    return {os.path.basename(path) for path in out.split('\n') if path != ''}


def parse(text):
    """A message's lines, its body lines, and its trailers as (key, value)."""
    lines = [line.rstrip() for line in text.strip('\n').split('\n')]
    rest = '\n'.join(lines[1:]).strip('\n')
    paragraphs = [p.split('\n') for p in re.split(r'\n\n+', rest) if p != '']
    trailers = []
    if paragraphs and all(TRAILER.fullmatch(line) or CHERRY_PICKED.fullmatch(line)
                          for line in paragraphs[-1]):
        matches = [TRAILER.fullmatch(line) for line in paragraphs.pop()]
        trailers = [match.groups() for match in matches if match is not None]
    body = [line for p in paragraphs for line in p]
    return lines, body, trailers


def credits_ai(author):
    """Whether a `Name <email>` names an AI assistant."""
    name, _, email = author.partition('<')
    address = email.rstrip('>').strip().lower()
    domain = address.rpartition('@')[2]
    return (address in AI_ADDRESSES
            or AI_BOT.search(author) is not None
            or any(domain == d or domain.endswith('.' + d) for d in AI_DOMAINS)
            or any(word in AI_FIRST_WORDS for word in name.lower().split()[:1])
            or CLAUDE.fullmatch(name.strip()) is not None)


def links_ai(text):
    """Whether text links to an AI assistant, such as to one of its sessions."""
    return any(host == d or host.endswith('.' + d)
               for host in (h.lower() for h in URL_HOST.findall(text)) for d in AI_DOMAINS)


def names_ai(key, value, is_trailer):
    """Whether a trailer, or a line shaped like one, credits, names, or links
    to an AI assistant. Only a value naming a person is read as a name, so that
    a word like "cursor" elsewhere is no AI."""
    words = key.lower().split('-')
    return (key.lower() == 'assisted-by'
            or not AI_KEY_WORDS.isdisjoint(words)
            or (is_trailer and not ORDINARY_KEY_WORDS.isdisjoint(words))
            or AGENT_MODEL.match(value) is not None
            or links_ai(value)
            or ((key.lower().endswith('-by') or '<' in value) and credits_ai(value)))


def is_lowercase(area, names):
    """Whether area is lowercase but for a file name it quotes."""
    path, _, last = area.rpartition('/')
    return path == path.lower() and (last == last.lower() or '.' in last or last in names)


def check_subject(subject, names, errors, warnings):
    if len(subject) > WIDTH:
        warnings.append(f'the subject is {len(subject)} columns long, past about {WIDTH}')
    if REVERT.fullmatch(subject):
        return
    if SCOPED_TYPE.match(subject):
        errors.append('the subject is a Conventional Commit: no `type(scope):` prefix')
        return
    if BANG_TYPE.match(subject):
        errors.append('the subject is a Conventional Commit: no `!` before its colon')
        return

    levels = []
    rest = subject
    while True:
        head, sep, tail = rest.partition(': ')
        areas = head.split(', ')
        if sep == '' or not all(AREA.fullmatch(area) for area in areas):
            break
        # A summary's first word may take a colon too, but is not lowercase.
        if levels and not all(area.lower() in COMMIT_TYPES or is_lowercase(area, names)
                              for area in areas):
            break
        levels.append(areas)
        rest = tail
    if not levels:
        errors.append('the subject is not `<area>: <Summary>`')
        return

    for areas in levels:
        for area in areas:
            if area.lower() in COMMIT_TYPES:
                errors.append(f'`{area}` is a Conventional Commits type, not an area')
            elif area == 'checks' and len(areas) > 1:
                errors.append('the area names the checks that come with a change: drop `checks`')
            elif area.startswith('checks/'):
                errors.append(f'the test suite\'s area is `checks`, not `{area}`')
            elif ',' in BRACES.sub('', area):
                errors.append(f'`{area}` joins several areas with `,`, not `, `')
            elif not is_lowercase(area, names):
                errors.append(f'the area `{area}` is not lowercase, and only a file name it quotes '
                              'may be')

    summary = rest
    if summary == '':
        errors.append('the summary is empty')
        return
    if not 'A' <= summary[0] <= 'Z':
        errors.append('the summary does not begin with an uppercase letter')
    if summary.endswith('.'):
        errors.append('the summary ends with a period')
    word = re.match(r'[A-Za-z]*', summary).group()
    if word.lower().endswith(('ed', 'ing')):
        imperative = word.lower() in IMPERATIVE_ED_ING
    else:
        imperative = word not in NOT_IMPERATIVE
    if not imperative:
        errors.append(f'the summary is not in the imperative mood: `{word}`')


def check_ai(lines, trailers, errors):
    """No line but the subject credits, names, or links to an AI assistant,
    whether among the trailers or misplaced in the body."""
    for line in lines[1:]:
        match = TRAILER.fullmatch(line)
        if GENERATED.search(line):
            errors.append('a "Generated with" line credits an AI assistant')
        elif match is not None and names_ai(*match.groups(), match.groups() in trailers):
            errors.append(f'`{line}` credits an AI assistant, as no trailer may')
        elif links_ai(line):
            errors.append(f'`{line}` links to an AI assistant')


def check_message(text, names):
    """The errors and warnings for one commit message."""
    errors = []
    warnings = []
    if text.strip() == '':
        return ['the message is empty'], warnings
    lines, body, trailers = parse(text)

    check_subject(lines[0], names, errors, warnings)
    if len(lines) > 1 and lines[1] != '':
        errors.append('no blank line follows the subject')
    picked = any(CHERRY_PICKED.fullmatch(line) for line in lines)
    limit = CHERRY_PICKED_BODY_LINES if picked else BODY_LINES
    if len(body) > limit:
        errors.append(f'the body is {len(body)} lines long, past the {limit} it may be')
    if not all(line.isascii() for line in [lines[0]] + body):
        errors.append('the subject or body has a non-ASCII character')
    check_ai(lines, trailers, errors)
    for line in body:
        if len(line) > WIDTH:
            warnings.append(f'a body line is {len(line)} columns long, past about {WIDTH}')
    return errors, warnings


def escape(text, prop=False):
    """text, escaped for a GitHub Actions workflow command."""
    text = text.replace('%', '%25').replace('\r', '%0D').replace('\n', '%0A')
    if prop:
        text = text.replace(':', '%3A').replace(',', '%2C')
    return text


def report(name, subject, errors, warnings):
    annotate = os.environ.get('GITHUB_ACTIONS') == 'true'
    print(f'{name}: {subject}')
    for kind, msgs in (('error', errors), ('warning', warnings)):
        for msg in msgs:
            print(f'    {kind}: {msg}')
            if annotate:
                print(f'::{kind} title={escape(name, True)}::{escape(msg)}')


def git(*args):
    return subprocess.run(['git', *args], stdout=subprocess.PIPE, check=True).stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument('--range', help='the commits to check, as BASE..HEAD')
    group.add_argument('--message-file', help='a file holding the one message to check')
    args = parser.parse_args()

    if args.message_file is not None:
        with open(args.message_file, 'rb') as f:
            messages = [('message', f.read())]
    else:
        try:
            shas = git('rev-list', '--no-merges', '--reverse', args.range).decode().split()
            messages = [(sha[:12], git('-c', 'log.showSignature=false', 'log', '-1', '--format=%B', sha))
                        for sha in shas]
        except (OSError, subprocess.CalledProcessError) as e:
            print(f'cannot list the commits in {args.range}: {e}', file=sys.stderr)
            return 2

    names = tracked_names()
    failed = 0
    for name, message in messages:
        text = message.decode(errors='replace')
        errors, warnings = check_message(text, names)
        if text.encode() != message:
            errors.append('the message is not UTF-8')
        if errors or warnings:
            report(name, text.strip('\n').split('\n')[0], errors, warnings)
        if errors:
            failed += 1

    noun = 'commit message' if len(messages) == 1 else 'commit messages'
    if failed != 0:
        print(f'\nFailed: {failed} of {len(messages)} {noun}. See "AI-assisted contributions" '
              'and "Commit conventions" in CONTRIBUTING.md.')
        return 1
    print(f'Passed: {len(messages)} {noun}.')
    return 0


if __name__ == '__main__':
    sys.exit(main())
