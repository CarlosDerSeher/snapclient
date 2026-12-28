#!/usr/bin/env python3
"""Bundle the vendored noble files into one gzipped script for the web UI.

The files are the unmodified ES modules from npm (see README.md). Each file
becomes a function scope that returns its exports; `import { a } from './x.js'`
becomes a lookup in x.js's exports, which is all the module syntax these files
use. Each package has its own table (both have a utils.js). Comments are left out, and so is
every top-level declaration that the wanted functions don't use (most of aes.js is other modes).
The packages are made for that: package.json has "sideEffects": false. The result defines
window.noble = {sha256, sha512, hkdf, gcm}.

usage: bundle_noble.py OUT.js.gz
"""
import gzip
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))

PACKAGES = [
    ('noble-hashes', ['_u64.js', 'utils.js', '_md.js', 'sha2.js', 'hmac.js', 'hkdf.js'],
     ['sha256', 'sha512', 'hkdf']),
    ('noble-ciphers', ['utils.js', '_polyval.js', 'aes.js'], ['gcm']),
]

DECL = re.compile(r'^(export\s+)?(?:async\s+)?(?:function\*?|const|let|var|class)\s+([A-Za-z_$][\w$]*)')
IDENT = re.compile(r'[A-Za-z_$][\w$]*')
IMPORT = re.compile(r'^import\s*\{([^}]*)\}\s*from\s*[\'"]\./([\w.]+)[\'"];\s*$')
# comments on lines of their own, but not the /*! licence notes
LINE_COMMENT = re.compile(r'^[ \t]*//.*\n', re.M)
BLOCK_COMMENT = re.compile(r'^[ \t]*/\*(?!!)(?:(?!\*/).)*\*/[ \t]*\n', re.M | re.S)
EXPORT_LIST = re.compile(r'^export\s*\{([^}]*)\};\s*$')


class Module:
    """One file: its top-level statements, what they declare, import and export."""

    def __init__(self, pkg, f):
        self.path, self.name = os.path.join(HERE, pkg, f), f
        self.title = f'{pkg}/{f}'
        self.imports = {}   # name -> file
        self.exports = {}   # public name -> local name
        self.parts = []     # [declared name or None, text]
        self.keep = set()   # names that are used
        with open(self.path, encoding='utf-8') as fh:
            text = fh.read()
        text = LINE_COMMENT.sub('', BLOCK_COMMENT.sub('', text))
        for line in text.split('\n'):
            self.add(line)

    def add(self, line):
        m = IMPORT.match(line)
        if m:
            for n in filter(None, (n.strip() for n in m.group(1).split(','))):
                if ' as ' in n:
                    sys.exit(f'{self.path}: renamed import: {line}')
                self.imports[n] = m.group(2)
            return
        if re.match(r'^import\s', line):
            sys.exit(f'{self.path}: unsupported import: {line}')
        m = EXPORT_LIST.match(line)
        if m:
            for n in filter(None, (n.strip() for n in m.group(1).split(','))):
                local, _, public = n.partition(' as ')
                self.exports[public.strip() or local.strip()] = local.strip()
            return
        if re.match(r'^export\s+(\*|default)', line):
            sys.exit(f'{self.path}: unsupported export: {line}')
        m = DECL.match(line)
        if m and m.group(1):
            self.exports[m.group(2)] = m.group(2)
        line = re.sub(r'^export\s+', '', line)
        # a statement starts in the first column after the end of the last one
        last = re.sub(r'\s*//.*$', '', self.parts[-1][1]) if self.parts else ';'
        ended = last.endswith((';', '}', '*/'))
        if m and not ended:
            sys.exit(f'{self.path}: declaration inside a statement: {line}')
        if ended and re.match(r'[^\s})\]]', line):
            self.parts.append([m and m.group(2), line])
        elif line.strip():
            self.parts[-1][1] += '\n' + line

    def use(self, names, modules):
        """Keep these local names and everything they need. A name counts as used wherever
        it appears, also in a string or as a property: that keeps too much, never too little."""
        todo = [n for n in names if n not in self.keep]
        self.keep.update(todo)
        for n in todo:
            if n in self.imports:
                other = modules[self.imports[n]]
                if n not in other.exports:
                    sys.exit(f'{self.path}: {self.imports[n]} has no export {n}')
                other.use([other.exports[n]], modules)
        known = set(self.imports) | {n for n, _ in self.parts if n}
        for n, text in self.parts:
            if n in todo:
                self.use(known & set(IDENT.findall(text)), modules)

    def js(self):
        """A function scope that returns the exports."""
        out = [f'const {{ {n} }} = M[{f!r}];' for n, f in self.imports.items() if n in self.keep]
        out += [text for n, text in self.parts if n is None or n in self.keep]
        ret = ', '.join(f'{p}: {l}' for p, l in self.exports.items() if l in self.keep)
        return (f'// ---- {self.title}\nM[{self.name!r}] = (function () {{\n' + '\n'.join(out) +
                f'\nreturn {{ {ret} }};\n}})();')


def main():
    parts = ['/* noble-hashes and noble-ciphers (MIT, Paul Miller), see '
             'third_party/README.md. Generated by bundle_noble.py. */',
             "'use strict';", 'window.noble = {};']
    for pkg, files, wanted in PACKAGES:
        modules = {f: Module(pkg, f) for f in files}
        picks = []
        for name in wanted:
            m = next((m for m in modules.values() if name in m.exports), None)
            if not m:
                sys.exit(f'{pkg}: missing export {name}')
            picks.append(f'{name}: M[{m.name!r}].{name}')
            m.use([m.exports[name]], modules)
        for m in modules.values():  # statements that declare nothing always stay
            m.use({n for d, text in m.parts if d is None for n in IDENT.findall(text)
                   if n in m.imports or any(n == p for p, _ in m.parts)}, modules)
        parts.append('(function () {\nconst M = {};\n' +
                     '\n'.join(m.js() for m in modules.values() if m.keep) +
                     f'\nObject.assign(window.noble, {{ {", ".join(picks)} }});\n}})();')
    data = '\n'.join(parts).encode('utf-8')
    with open(sys.argv[1], 'wb') as f:
        # mtime 0: the same input gives the same image
        f.write(gzip.compress(data, compresslevel=9, mtime=0))


if __name__ == '__main__':
    main()
