#!/usr/bin/env python3
"""gen_c_string.py NAME IN OUT -- a text file as `static const char NAME[]` (C escapes)."""
import sys
name, src, dst = sys.argv[1:4]
data = open(src, 'rb').read()
out = ['/* generated from %s by tools/farfaos/gen_c_string.py: do not edit */\n' % src,
       'static const char %s[] =\n' % name]
for line in data.split(b'\n'):
    s = ''.join(c if (32 <= ord(c) < 127 and c not in '"\\?') else '\\%03o' % ord(c)
                for c in (line + b'\n').decode('latin-1'))
    out.append('    "%s"\n' % s)
out.append(';\n')
open(dst, 'w').write(''.join(out))
