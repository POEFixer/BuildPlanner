#!/usr/bin/env python3
# BuildPlanner - the Lua data reader the data tools share
# lua_literal.py - reads the data subset of Lua that Path of Building Community (PoE2) writes its data
# files in (src/Data/Gems.lua, src/TreeData/<version>/tree.lua): one `return { ... }` chunk of nested
# tables, double-quoted strings, numbers, true / false / nil, and comments. Anything else (code, long
# strings, single quotes) is refused with LuaError. Standard library only; make_gems.py and strip_tree.py
# load this file by its path, so `python -I` works.
#
#   parse_chunk(text)  the returned value: tables as dicts (positional entries keyed 1, 2, ...; a key
#                      written twice keeps its LAST value, as in Lua)
#   to_json(value)     the same value as JSON data: a table whose keys are exactly 1..n becomes a list,
#                      an empty table an empty list, any other table an object with string keys
import re


class LuaError(Exception):
    pass


_TOKEN = re.compile(
    r'\s+|--\[\[.*?\]\]|--[^\n]*'                       # whitespace, comments
    r'|(?P<str>"(?:[^"\\\n]|\\.)*")'                   # "string"
    r'|(?P<num>-?(?:0[xX][0-9a-fA-F]+|\d+(?:\.\d*)?(?:[eE][-+]?\d+)?))'
    r'|(?P<name>[A-Za-z_][A-Za-z0-9_]*)'
    r'|(?P<op>[{}\[\]=,;])',
    re.S)

_ESCAPES = {'n': '\n', 't': '\t', 'r': '\r', '\\': '\\', '"': '"', "'": "'", '\n': '\n', 'a': '\a', 'b': '\b',
            'f': '\f', 'v': '\v'}


def _unescape(body):
    out = []
    i = 0
    while i < len(body):
        c = body[i]
        if c != '\\':
            out.append(c)
            i += 1
            continue
        i += 1
        if i >= len(body):
            raise LuaError('a string ends in a backslash')
        e = body[i]
        if e.isdigit():
            j = i
            while j < len(body) and j < i + 3 and body[j].isdigit():
                j += 1
            out.append(chr(int(body[i:j])))
            i = j
            continue
        if e not in _ESCAPES:
            raise LuaError('unknown escape \\' + e)
        out.append(_ESCAPES[e])
        i += 1
    return ''.join(out)


def _tokens(text):
    pos = 0
    while pos < len(text):
        m = _TOKEN.match(text, pos)
        if not m:
            raise LuaError('unexpected text at offset %d: %r' % (pos, text[pos:pos + 30]))
        pos = m.end()
        if m.group('str') is not None:
            yield ('str', _unescape(m.group('str')[1:-1]))
        elif m.group('num') is not None:
            t = m.group('num')
            yield ('num', int(t, 16) if t.lower().startswith(('0x', '-0x')) else (float(t) if any(c in t for c in '.eE') else int(t)))
        elif m.group('name') is not None:
            yield ('name', m.group('name'))
        elif m.group('op') is not None:
            yield ('op', m.group('op'))


class _Parser:
    def __init__(self, text):
        self.toks = list(_tokens(text))
        self.i = 0

    def peek(self):
        return self.toks[self.i] if self.i < len(self.toks) else ('eof', None)

    def take(self, kind=None, value=None):
        t = self.peek()
        if kind and t[0] != kind or value is not None and t[1] != value:
            raise LuaError('expected %s %r, found %r' % (kind, value, t))
        self.i += 1
        return t

    def value(self):
        t = self.peek()
        if t == ('op', '{'):
            return self.table()
        if t[0] in ('str', 'num'):
            self.i += 1
            return t[1]
        if t[0] == 'name' and t[1] in ('true', 'false', 'nil'):
            self.i += 1
            return {'true': True, 'false': False, 'nil': None}[t[1]]
        raise LuaError('unexpected %r' % (t,))

    def table(self):
        self.take('op', '{')
        out = {}
        n = 0
        while self.peek() != ('op', '}'):
            t = self.peek()
            if t == ('op', '['):
                self.take()
                key = self.value()
                self.take('op', ']')
                self.take('op', '=')
                out[key] = self.value()
            elif t[0] == 'name' and self.i + 1 < len(self.toks) and self.toks[self.i + 1] == ('op', '='):
                self.i += 2
                out[t[1]] = self.value()
            else:
                n += 1
                out[n] = self.value()
            if self.peek() in (('op', ','), ('op', ';')):
                self.take()
            elif self.peek() != ('op', '}'):
                raise LuaError('expected , or } but found %r' % (self.peek(),))
        self.take('op', '}')
        return out

    def chunk(self):
        self.take('name', 'return')
        v = self.value()
        if self.peek()[0] != 'eof':
            raise LuaError('text after the returned table')
        return v


def parse_chunk(text):
    """The value a `return <value>` data chunk returns; tables are dicts (see the file header)."""
    return _Parser(text).chunk()


def to_json(value):
    """A parsed value as JSON data: a sequence 1..n -> list, an empty table -> [], other tables -> objects
    with string keys (a number key as its decimal text). Path of Building's own tree.json writes its tables
    the same way."""
    if isinstance(value, dict):
        if not value:
            return []
        keys = list(value.keys())
        if all(isinstance(k, int) and not isinstance(k, bool) for k in keys) and sorted(keys) == list(range(1, len(keys) + 1)):
            return [to_json(value[k]) for k in range(1, len(keys) + 1)]
        out = {}
        for k, v in value.items():
            if isinstance(k, bool) or not isinstance(k, (str, int)):
                raise LuaError('a table key that is neither text nor an integer: %r' % (k,))
            out[k if isinstance(k, str) else str(k)] = to_json(v)
        return out
    return value
