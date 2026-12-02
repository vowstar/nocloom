"""A reader for the block YAML of the link load examples, for tests without a YAML library.

It reads block mappings and block sequences by indentation, flow mappings and flow sequences on
one line, quoted strings, whole decimal numbers and true or false. Every other scalar stays a
string, also a hexadecimal number. It is not a YAML parser: text outside this subset fails.
"""
import re


class BlockYamlError(ValueError):
    pass


def scalar(text):
    text = text.strip()
    if len(text) >= 2 and text[0] == text[-1] and text[0] in '\'"':
        return text[1:-1]
    if re.fullmatch(r'0|[1-9][0-9]*', text):
        return int(text)
    if text in ('true', 'false'):
        return text == 'true'
    if not text:
        raise BlockYamlError('empty scalar')
    return text


def flow(text, at=0):
    """A flow value from text[at:]: (value, next position)."""
    while at < len(text) and text[at] == ' ':
        at += 1
    if text[at] == '{':
        out, at = {}, at + 1
        while True:
            while text[at] == ' ':
                at += 1
            if text[at] == '}':
                return out, at + 1
            colon = text.index(':', at)
            key = scalar(text[at:colon])
            out[key], at = flow(text, colon + 1)
            while text[at] == ' ':
                at += 1
            if text[at] == ',':
                at += 1
    if text[at] == '[':
        out, at = [], at + 1
        while True:
            while text[at] == ' ':
                at += 1
            if text[at] == ']':
                return out, at + 1
            value, at = flow(text, at)
            out.append(value)
            while text[at] == ' ':
                at += 1
            if text[at] == ',':
                at += 1
    if text[at] in '\'"':
        end = text.index(text[at], at + 1)
        return text[at + 1:end], end + 1
    end = at
    while end < len(text) and text[end] not in ',}]':
        end += 1
    return scalar(text[at:end]), end


def value_of(text):
    value, end = flow(text)
    if text[end:].strip():
        raise BlockYamlError('text after a value: ' + text)
    return value


def loads(text):
    lines = []
    for raw in text.split('\n'):
        line = raw.rstrip()
        if not line.strip() or line.lstrip().startswith('#'):
            continue
        lines.append((len(line) - len(line.lstrip()), line.strip()))
    # A flow value can continue on lines that are indented more: join them.
    joined = []
    for indent, line in lines:
        if joined and joined[-1][1].count('{') + joined[-1][1].count('[') > \
                joined[-1][1].count('}') + joined[-1][1].count(']'):
            joined[-1] = (joined[-1][0], joined[-1][1] + ' ' + line)
        else:
            joined.append((indent, line))
    value, rest = block(joined, 0)
    if rest != len(joined):
        raise BlockYamlError('unexpected indentation at: ' + joined[rest][1])
    return value


def entry(line):
    """key and the text after the colon of a mapping line, or None."""
    match = re.match(r'([A-Za-z_][A-Za-z0-9_]*):(?: (.*))?$', line)
    return (match.group(1), match.group(2) or '') if match else None


def block(lines, at):
    indent = lines[at][0]
    if lines[at][1].startswith('- '):
        out = []
        while at < len(lines) and lines[at][0] == indent and lines[at][1].startswith('- '):
            item = lines[at][1][2:]
            if entry(item) and not item.startswith(('{', '[')):
                # A mapping whose first key is on the dash line.
                lines[at] = (indent + 2, item)
                value, at = block(lines, at)
            else:
                value, at = value_of(item), at + 1
            out.append(value)
        return out, at
    out = {}
    while at < len(lines) and lines[at][0] == indent and not lines[at][1].startswith('- '):
        pair = entry(lines[at][1])
        if not pair:
            raise BlockYamlError('expected key: value at: ' + lines[at][1])
        key, rest = pair
        if rest:
            out[key], at = value_of(rest), at + 1
        elif at + 1 < len(lines) and (lines[at + 1][0] > indent or (
                lines[at + 1][0] == indent and lines[at + 1][1].startswith('- '))):
            out[key], at = block(lines, at + 1)
        else:
            raise BlockYamlError('no value for ' + key)
    return out, at


def load(path):
    with open(path, encoding='utf-8') as source:
        return loads(source.read())
