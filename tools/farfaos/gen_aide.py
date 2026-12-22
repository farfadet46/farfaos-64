#!/usr/bin/env python3
"""gen_aide.py -- the in-OS help pages from their Markdown sources.

    python3 tools/farfaos/gen_aide.py

docs/guides/creer-une-application.md -> resources/web/aide/creer-une-application.html
(opened by Atelier Lua > Aide > Tutoriel). Uses the vendored markdown-it-py.
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, '..', '..'))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'vendor'))
from markdown_it import MarkdownIt  # noqa: E402

PAGES = [('docs/guides/creer-une-application.md', 'resources/web/aide/creer-une-application.html')]


def main():
    md = MarkdownIt('commonmark').enable('table')
    for src, dst in PAGES:
        with open(os.path.join(ROOT, src), encoding='utf-8') as f:
            text = f.read()
        title = text.splitlines()[0].lstrip('# ').strip()
        body = md.render(text)
        html = ('<!DOCTYPE html>\n<html lang="fr">\n<head>\n<meta charset="utf-8">\n'
                f'<title>{title}</title>\n<link rel="stylesheet" href="aide.css">\n</head>\n'
                f'<body>\n{body}</body>\n</html>\n')
        out = os.path.join(ROOT, dst)
        os.makedirs(os.path.dirname(out), exist_ok=True)
        with open(out, 'w', encoding='utf-8') as f:
            f.write(html)
        print(f'{dst}: {len(html)} bytes')


if __name__ == '__main__':
    main()
