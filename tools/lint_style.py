#!/usr/bin/env python3
"""Style lint: one statement per line, one declarator per declaration, braces on every if/else/for/while."""
import re
import sys

DECL = re.compile(r'^\s*(?:(?:const|static|unsigned|signed|struct|volatile|extern|register)\s+)*[A-Za-z_]\w*(?:\s+\w+)?\s*\**\s*\w+')
KEYWORDS = ('return', 'if', 'for', 'while', 'switch', 'else', 'case', 'goto', 'do', 'break', 'continue', 'typedef', '#')


def strip(line):
    line = re.sub(r'//.*$', '', line)
    line = re.sub(r'/\*.*?\*/', '', line)
    line = re.sub(r'"(\\.|[^"\\])*"', '""', line)
    return re.sub(r"'(\\.|[^'\\])'", "''", line)


def top_level_commas(text):
    depth = 0
    count = 0
    for ch in text:
        if ch in '([{':
            depth += 1
        elif ch in ')]}':
            depth -= 1
        elif ch == ',' and depth == 0:
            count += 1
    return count


def check(path):
    problems = []
    lines = open(path).read().split('\n')
    in_macro = False
    prev = ';'
    in_block = False
    for i, raw in enumerate(lines, 1):
        if in_block:
            in_block = '*/' not in raw
            continue
        if raw.lstrip().startswith('/*') and '*/' not in raw:
            in_block = True
            continue
        line = strip(raw)
        s = line.strip()
        was_macro = in_macro
        continuation = bool(prev) and prev[-1] not in ';{}:' and not prev.startswith('#')
        if s:
            prev = s
        in_macro = s.endswith('\\')
        if not s or s.startswith('#') or was_macro or in_macro or continuation:
            continue
        no_for = re.sub(r'\bfor\s*\(.*\)', 'for(...)', s)
        if no_for.count(';') > 1 and not s.startswith('struct') and '{' not in no_for[:2]:
            problems.append((i, 'multiple statements on one line'))
        if s.endswith(';') and not s.startswith(KEYWORDS) and DECL.match(s) and '(' not in s.split('=')[0]:
            if top_level_commas(s) > 0 and not s.startswith('return'):
                problems.append((i, 'multiple declarators in one declaration'))
        if re.match(r'^(if|for|while)\b.*\)\s*[^{;\s].*;$', s) or re.match(r'^else\s+[^{i\s]', s):
            problems.append((i, 'control statement body must be in braces'))
        if re.match(r'^(if|for|while)\b.*\)\s*$', s) and not s.endswith('{'):
            nxt = next((strip(l).strip() for l in lines[i:] if strip(l).strip()), '')
            if not nxt.startswith('{'):
                problems.append((i, 'control statement without braces'))
    return problems


def main():
    bad = 0
    for path in sys.argv[1:]:
        for ln, msg in check(path):
            print(f'{path}:{ln}: {msg}')
            bad += 1
    print(f'lint: {bad} problem(s)')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
