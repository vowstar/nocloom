"""Negative-control support: the fault wrapper and result classification.

A fault build compiles once: the fixture emits each faulted component as a
core module with an added nl_nlv_fault_sel input (inline faults) and whole
variant copies (variant faults); the wrapper here keeps the original module
name and port list, reads +NLV_FAULT=k once at time zero and selects the
outputs. With k = 0 the build must reproduce the baseline event hash.

A fault with op "scenario" changes no RTL: it breaks an endpoint premise
through the stimulus. It runs the baseline build with the tape that the case
scenario builds from the fault's params, and it is CAUGHT only when every
expectation is hit (the hang and the premise named for it).
"""

import re

CLASSES = ("CAUGHT", "CAUGHT_OTHER", "SURVIVED", "TIMEOUT", "TOOL_ERROR", "BUILD_FAIL",
           "ANCHOR_LOST")


class AnchorLost(ValueError):
    pass


_MAX_DEPTH = 32
_MAX_UINT_DIGITS = 9
_MAX_WIDTH = 1 << 24
_ASSIGN_LINE = re.compile(r"^assign ([A-Za-z_][A-Za-z0-9_]*) = ([^;\n]+);$", re.ASCII)
_PORT_DECL = re.compile(
    r"^(?:input|output|inout)[ \t]+(?:(?P<kind>wire|reg)[ \t]+)?"
    r"(?:\[(?P<msb>[0-9]+):(?P<lsb>[0-9]+)\][ \t]+)?(?P<name>[A-Za-z_][A-Za-z0-9_]*)$",
    re.ASCII,
)
_UNSAFE_CHAR = re.compile(r"[^\t\n\x20-\x7e]")
_ALLOWED_DIRECTIVES = frozenset(("`default_nettype none", "`default_nettype wire"))
_BODY_ALLOWED_KEYWORDS = frozenset((
    "wire", "reg", "assign", "always", "posedge", "negedge", "or",
    "begin", "if", "else", "end",
))
_VERILOG_KEYWORDS = frozenset((
    "alias", "always", "always_comb", "always_ff", "always_latch", "and",
    "assert", "assign", "assume", "automatic", "before", "begin", "bind",
    "bins", "binsof", "bit", "break", "buf", "bufif0", "bufif1", "byte",
    "case", "casex", "casez", "cell", "chandle", "checker", "class",
    "clocking", "cmos", "config", "const", "constraint", "context",
    "continue", "cover", "covergroup", "coverpoint", "cross", "deassign",
    "default", "defparam", "design", "disable", "dist", "do", "edge",
    "else", "end", "endcase", "endchecker", "endclass", "endclocking",
    "endconfig", "endfunction", "endgenerate", "endgroup", "endinterface",
    "endmodule", "endpackage", "endprimitive", "endprogram", "endproperty",
    "endspecify", "endsequence", "endtable", "endtask", "enum", "event",
    "eventually", "expect", "export", "extends", "extern", "final",
    "first_match", "for", "force", "foreach", "forever", "fork", "forkjoin",
    "function", "generate", "genvar", "global", "highz0", "highz1", "if",
    "iff", "ifnone", "ignore_bins", "illegal_bins", "implements", "implies",
    "import", "incdir", "include", "initial", "inout", "input", "inside",
    "instance", "int", "integer", "interconnect", "interface", "intersect",
    "join", "join_any", "join_none", "large", "let", "liblist", "library",
    "local", "localparam", "logic", "longint", "macromodule", "matches",
    "medium", "modport", "module", "nand", "negedge", "nettype", "new",
    "nexttime", "nmos", "nor", "noshowcancelled", "not", "notif0", "notif1",
    "null", "or", "output", "package", "packed", "parameter", "pmos",
    "posedge", "primitive", "priority", "program", "property", "protected",
    "pull0", "pull1", "pulldown", "pullup", "pulsestyle_ondetect",
    "pulsestyle_onevent", "pure", "rand", "randc", "randcase", "randsequence",
    "rcmos", "real", "realtime", "ref", "reg", "reject_on", "release",
    "repeat", "restrict", "return", "rnmos", "rpmos", "rtran", "rtranif0",
    "rtranif1", "s_always", "s_eventually", "s_nexttime", "s_until",
    "s_until_with", "scalared", "sequence", "shortint", "shortreal",
    "showcancelled", "signed", "small", "soft", "solve", "specify",
    "specparam", "static", "string", "strong", "strong0", "strong1",
    "struct", "super", "supply0", "supply1", "sync_accept_on",
    "sync_reject_on", "table", "tagged", "task", "this", "throughout",
    "time", "timeprecision", "timeunit", "tran", "tranif0", "tranif1",
    "tri", "tri0", "tri1", "triand", "trior", "trireg", "type", "typedef",
    "union", "unique", "unique0", "unsigned", "until", "until_with",
    "untyped", "use", "uwire", "var", "vectored", "virtual", "void",
    "wait", "wait_order", "wand", "weak", "weak0", "weak1", "while",
    "wildcard", "wire", "with", "within", "wor", "xnor", "xor",
))
_BODY_TOKEN = re.compile(
    r"(?:"
    r"(?P<BAD><<<|>>>|===|!==|/\*|\*/|\(\*|\*\))|"
    r"(?P<NUM>[0-9]+(?:'[A-Za-z0-9_]+)?)|"
    r"(?P<IDENT>[A-Za-z_][A-Za-z0-9_]*)|"
    r"(?P<OP><<|>>|<=|>=|==|!=|&&|\|\||~&|~\||~\^|\^~|[&|^~+\-!<>=?:])|"
    r"(?P<PUNCT>[()\[\]{},;.#@])"
    r")",
    re.ASCII,
)
_EXPR_TOKEN = re.compile(
    r"(?:"
    r"(?P<BAD><<<|>>>|===|!==|/\*|\*/|\(\*|\*\))|"
    r"(?P<NUM>[0-9]+(?:'[A-Za-z0-9_]+)?)|"
    r"(?P<IDENT>[A-Za-z_][A-Za-z0-9_]*)|"
    r"(?P<OP><<|>>|<=|>=|==|!=|&&|\|\||~&|~\||~\^|\^~|[&|^~+\-!<>])|"
    r"(?P<PUNCT>[()\[\]{},:])"
    r")",
    re.ASCII,
)
_BASE_DIGITS = {
    "b": set("01_xz"),
    "o": set("01234567_xz"),
    "d": set("0123456789_"),
    "h": set("0123456789abcdef_xz"),
}
_CLOSE_DELIM = {"(": ")", "[": "]", "{": "}"}


class _Unsupported(Exception):
    pass


def _parse_uint(text):
    """Parse a bounded non-negative ASCII decimal integer, or return None."""
    if not isinstance(text, str) or not text or len(text) > _MAX_UINT_DIGITS:
        return None
    value = 0
    for ch in text:
        if not ("0" <= ch <= "9"):
            return None
        value = value * 10 + (ord(ch) - 48)
    return value


def _classify_num(val, text, next_pos):
    if next_pos < len(text):
        ch = text[next_pos]
        if (ch == "'" or ch == "_" or ("0" <= ch <= "9")
                or ("A" <= ch <= "Z") or ("a" <= ch <= "z")):
            return None
    if "'" in val:
        _, rest = val.split("'", 1)
        if len(rest) < 2 or rest[0] not in "bBdDhHoO":
            return None
        return "LIT"
    return "INT"


def _tokenize_body(orig_lines, start_idx, end_idx):
    tokens = []
    for lineno in range(start_idx, end_idx):
        code = orig_lines[lineno].split("//", 1)[0]
        pos, end = 0, len(code)
        while pos < end:
            if code[pos] in (" ", "\t"):
                pos += 1
                continue
            m = _BODY_TOKEN.match(code, pos)
            if not m or m.lastgroup == "BAD":
                return None
            kind = m.lastgroup
            val = m.group(kind)
            pos = m.end()
            if kind == "NUM":
                kind = _classify_num(val, code, pos)
                if kind is None:
                    return None
            elif kind == "IDENT" and val in _VERILOG_KEYWORDS and val not in _BODY_ALLOWED_KEYWORDS:
                return None
            tokens.append((lineno, kind, val))
    return tokens


class _BodyParser:
    """Strict whitelist parser for flat ANSI Verilog-2001 module bodies."""

    def __init__(self, tokens, decls, used_names):
        self.tokens = tokens
        self.decls = decls
        self.used_names = used_names
        self.pos = 0
        self.top_assign_lines = set()
        self.line_stmt_counts = {}

    def peek(self, offset=0):
        idx = self.pos + offset
        return self.tokens[idx] if idx < len(self.tokens) else (-1, None, None)

    def consume(self, kind=None, value=None):
        lineno, tk, tv = self.peek()
        if (kind is not None and tk != kind) or (value is not None and tv != value):
            raise _Unsupported
        self.pos += 1
        return lineno, tk, tv

    def _skip_balanced(self, open_ch, allow_event=False):
        self.consume("PUNCT", open_ch)
        stack = [_CLOSE_DELIM[open_ch]]
        while stack:
            _, tk, tv = self.consume()
            if tk is None:
                raise _Unsupported
            if tk == "IDENT" and tv in _VERILOG_KEYWORDS:
                if not (allow_event and tv in ("posedge", "negedge", "or")):
                    raise _Unsupported
            elif tk == "PUNCT" and tv in _CLOSE_DELIM:
                stack.append(_CLOSE_DELIM[tv])
            elif tk == "PUNCT" and tv in (")", "]", "}"):
                if tv != stack[-1]:
                    raise _Unsupported
                stack.pop()

    def _skip_to_semi(self, reject_top_comma=False):
        stack = []
        while True:
            lineno, tk, tv = self.consume()
            if tk is None:
                raise _Unsupported
            if tk == "IDENT" and tv in _VERILOG_KEYWORDS:
                raise _Unsupported
            if tk == "PUNCT" and tv == ";" and not stack:
                return lineno
            if reject_top_comma and tk == "PUNCT" and tv == "," and not stack:
                raise _Unsupported
            if tk == "PUNCT" and tv in _CLOSE_DELIM:
                stack.append(_CLOSE_DELIM[tv])
            elif tk == "PUNCT" and tv in (")", "]", "}"):
                if not stack or tv != stack[-1]:
                    raise _Unsupported
                stack.pop()

    def _parse_proc_stmt(self, depth):
        if depth > _MAX_DEPTH:
            raise _Unsupported
        _, tk, tv = self.peek()
        if tk == "IDENT" and tv == "begin":
            self.consume()
            # Named blocks can introduce local declarations that shadow top nets.
            if self.peek()[2] == ":":
                raise _Unsupported
            while self.peek()[1:] != ("IDENT", "end"):
                if self.peek()[1] is None:
                    raise _Unsupported
                self._parse_proc_stmt(depth + 1)
            self.consume("IDENT", "end")
            return
        if tk == "IDENT" and tv == "if":
            self.consume()
            self._skip_balanced("(")
            self._parse_proc_stmt(depth + 1)
            if self.peek()[1:] == ("IDENT", "else"):
                self.consume()
                self._parse_proc_stmt(depth + 1)
            return
        if tk == "IDENT" and tv not in _VERILOG_KEYWORDS:
            self.consume("IDENT")
            if self.peek()[1:] == ("PUNCT", "["):
                self._skip_balanced("[")
            _, opk, opv = self.consume("OP")
            if opv not in ("<=", "="):
                raise _Unsupported
            self._skip_to_semi(reject_top_comma=True)
            return
        raise _Unsupported

    def parse(self):
        while self.pos < len(self.tokens):
            start_line, tk, tv = self.peek()
            if tk != "IDENT":
                raise _Unsupported
            if tv in ("wire", "reg"):
                decl_kind = tv
                self.consume()
                if self.peek()[1:] == ("PUNCT", "["):
                    self.consume("PUNCT", "[")
                    msb = _parse_uint(self.consume("INT")[2])
                    self.consume("OP", ":")
                    lsb = _parse_uint(self.consume("INT")[2])
                    self.consume("PUNCT", "]")
                    if msb is None or lsb is None:
                        raise _Unsupported
                    width = abs(msb - lsb) + 1
                    if width > _MAX_WIDTH:
                        raise _Unsupported
                    is_vector = True
                else:
                    msb, lsb, width, is_vector = 0, 0, 1, False
                name = self.consume("IDENT")[2]
                if name in _VERILOG_KEYWORDS or name in self.used_names:
                    raise _Unsupported
                if self.peek()[1:] == ("OP", "="):
                    self.consume()
                    end_line = self._skip_to_semi(reject_top_comma=True)
                else:
                    end_line = self.consume("PUNCT", ";")[0]
                self.used_names.add(name)
                self.decls[name] = (msb, lsb, width, is_vector, decl_kind)
                for ln in {start_line, end_line}:
                    self.line_stmt_counts[ln] = self.line_stmt_counts.get(ln, 0) + 1
            elif tv == "assign":
                self.consume()
                lhs = self.consume("IDENT")[2]
                if lhs in _VERILOG_KEYWORDS:
                    raise _Unsupported
                self.consume("OP", "=")
                end_line = self._skip_to_semi(reject_top_comma=True)
                for ln in {start_line, end_line}:
                    self.line_stmt_counts[ln] = self.line_stmt_counts.get(ln, 0) + 1
                if start_line == end_line:
                    self.top_assign_lines.add(start_line)
            elif tv == "always":
                self.consume()
                self.consume("PUNCT", "@")
                self._skip_balanced("(", allow_event=True)
                self._parse_proc_stmt(0)
                end_line = self.tokens[self.pos - 1][0]
                for ln in {start_line, end_line}:
                    self.line_stmt_counts[ln] = self.line_stmt_counts.get(ln, 0) + 1
            elif tv not in _VERILOG_KEYWORDS:
                self.consume("IDENT")
                if self.peek()[1:] == ("PUNCT", "#"):
                    self.consume("PUNCT", "#")
                    self._skip_balanced("(")
                inst = self.consume("IDENT")[2]
                if inst in _VERILOG_KEYWORDS or inst in self.used_names:
                    raise _Unsupported
                self.used_names.add(inst)
                self._skip_balanced("(")
                end_line = self.consume("PUNCT", ";")[0]
                for ln in {start_line, end_line}:
                    self.line_stmt_counts[ln] = self.line_stmt_counts.get(ln, 0) + 1
            else:
                raise _Unsupported
        return {ln for ln in self.top_assign_lines if self.line_stmt_counts.get(ln) == 1}


def _parse_top_module(rtl, orig_lines, mod_start, mod_end, component):
    """Verify the top module is flat, unsigned ANSI Verilog-2001.

    Returns (header_end, decls, top_assign_lines) or None when any directive,
    generate block, scope shadowing, signed declaration or unrecognized item
    is present.
    """
    if _UNSAFE_CHAR.search(rtl):
        return None
    for line in orig_lines:
        if "/*" in line or "*/" in line or '"' in line or "\\" in line or "$" in line:
            return None
        if "`" in line and line.strip(" \t") not in _ALLOWED_DIRECTIVES:
            return None
    header_end = next((i for i in range(mod_start + 1, mod_end)
                       if orig_lines[i].strip(" \t") == ");"), -1)
    if header_end <= mod_start + 1:
        return None
    decls = {}
    used_names = set()
    for idx in range(mod_start + 1, header_end):
        raw = orig_lines[idx]
        if "//" in raw:
            return None
        stripped = raw.rstrip(" \t")
        is_last = idx == header_end - 1
        if is_last:
            if stripped.endswith(","):
                return None
        else:
            if not stripped.endswith(","):
                return None
            stripped = stripped[:-1]
        m = _PORT_DECL.match(stripped.strip(" \t"))
        if not m:
            return None
        is_vector = m.group("msb") is not None
        if is_vector:
            msb = _parse_uint(m.group("msb"))
            lsb = _parse_uint(m.group("lsb"))
            if msb is None or lsb is None:
                return None
            width = abs(msb - lsb) + 1
            if width > _MAX_WIDTH:
                return None
        else:
            msb, lsb, width = 0, 0, 1
        name = m.group("name")
        if name in _VERILOG_KEYWORDS or name in used_names:
            return None
        used_names.add(name)
        decl_kind = m.group("kind") or "wire"
        decls[name] = (msb, lsb, width, is_vector, decl_kind)
    ports = component.get("ports") or []
    if not ports or len(ports) != len(decls):
        return None
    for p in ports:
        name, width = p.get("name"), p.get("width")
        if (not isinstance(width, int) or isinstance(width, bool)
                or name not in decls or decls[name][2] != width):
            return None
    tokens = _tokenize_body(orig_lines, header_end + 1, mod_end)
    if tokens is None:
        return None
    try:
        top_assign_lines = _BodyParser(tokens, decls, used_names).parse()
    except (_Unsupported, RecursionError):
        return None
    return header_end, decls, top_assign_lines


def _tokenize_expr(expr):
    if _UNSAFE_CHAR.search(expr):
        return None
    tokens, pos, end = [], 0, len(expr)
    while pos < end:
        if expr[pos] in (" ", "\t"):
            pos += 1
            continue
        m = _EXPR_TOKEN.match(expr, pos)
        if not m or m.lastgroup == "BAD":
            return None
        kind = m.lastgroup
        val = m.group(kind)
        pos = m.end()
        if kind == "NUM":
            kind = _classify_num(val, expr, pos)
            if kind is None:
                return None
        tokens.append((kind, val))
    return tokens


def _literal_info(token):
    width_str, rest = token.split("'", 1)
    width = _parse_uint(width_str)
    if width is None or width < 1 or width > _MAX_WIDTH or len(rest) < 2:
        raise _Unsupported
    base, digits = rest[0].lower(), rest[1:].lower()
    allowed = _BASE_DIGITS.get(base)
    if allowed is None or digits.startswith("_"):
        raise _Unsupported
    stripped = digits.replace("_", "")
    if not stripped:
        raise _Unsupported
    if base == "d" and stripped in ("x", "z"):
        return width, False
    if not set(digits) <= allowed:
        raise _Unsupported
    return width, ("x" not in stripped and "z" not in stripped)


class _ExprAnalyzer:
    """Compute exact self-determined width of a proven-unsigned Verilog-2001
    expression, rejecting unknown shifts, signed/unsized values and excess depth.

    Returns (self_width, is_pure_atom), where is_pure_atom holds only for
    context-independent unsigned atoms (declared nets, constant selects,
    2-state sized literals, concatenations and parenthesized atoms) that
    zero-extend identically under any wider unsigned assignment context."""

    def __init__(self, tokens, decls):
        self.tokens = tokens
        self.decls = decls
        self.pos = 0
        self.depth = 0

    def peek(self, offset=0):
        idx = self.pos + offset
        return self.tokens[idx] if idx < len(self.tokens) else (None, None)

    def consume(self, kind=None, value=None):
        tk, tv = self.peek()
        if (kind is not None and tk != kind) or (value is not None and tv != value):
            raise _Unsupported
        self.pos += 1
        return tv

    def _enter(self):
        self.depth += 1
        if self.depth > _MAX_DEPTH:
            raise _Unsupported

    def _leave(self):
        self.depth -= 1

    def parse(self):
        result = self.logical_or()
        if self.pos != len(self.tokens):
            raise _Unsupported
        return result

    def logical_or(self):
        res = self.logical_and()
        while self.peek() == ("OP", "||"):
            self.consume()
            self.logical_and()
            res = (1, False)
        return res

    def logical_and(self):
        res = self.bit_or()
        while self.peek() == ("OP", "&&"):
            self.consume()
            self.bit_or()
            res = (1, False)
        return res

    def bit_or(self):
        w, atom = self.bit_xor()
        while self.peek() == ("OP", "|"):
            self.consume()
            w2, _ = self.bit_xor()
            w, atom = max(w, w2), False
        return w, atom

    def bit_xor(self):
        w, atom = self.bit_and()
        while self.peek()[0] == "OP" and self.peek()[1] in ("^", "^~", "~^"):
            self.consume()
            w2, _ = self.bit_and()
            w, atom = max(w, w2), False
        return w, atom

    def bit_and(self):
        w, atom = self.equality()
        while self.peek() == ("OP", "&"):
            self.consume()
            w2, _ = self.equality()
            w, atom = max(w, w2), False
        return w, atom

    def equality(self):
        res = self.relational()
        while self.peek()[0] == "OP" and self.peek()[1] in ("==", "!="):
            self.consume()
            self.relational()
            res = (1, False)
        return res

    def relational(self):
        res = self.shift()
        while self.peek()[0] == "OP" and self.peek()[1] in ("<", "<=", ">", ">="):
            self.consume()
            self.shift()
            res = (1, False)
        return res

    def shift(self):
        w, atom = self.additive()
        while self.peek()[0] == "OP" and self.peek()[1] in ("<<", ">>"):
            self.consume()
            if self.peek()[0] != "INT" or self.peek(1) in (("OP", "+"), ("OP", "-")):
                raise _Unsupported
            if _parse_uint(self.consume("INT")) is None:
                raise _Unsupported
            atom = False
        return w, atom

    def additive(self):
        w, atom = self.unary()
        while self.peek()[0] == "OP" and self.peek()[1] in ("+", "-"):
            self.consume()
            w2, _ = self.unary()
            w, atom = max(w, w2), False
        return w, atom

    def unary(self):
        tk, tv = self.peek()
        if tk == "OP" and tv == "~":
            self.consume()
            self._enter()
            try:
                w, _ = self.unary()
                return w, False
            finally:
                self._leave()
        if tk == "OP" and tv in ("!", "&", "|", "^", "~&", "~|", "~^", "^~"):
            self.consume()
            self._enter()
            try:
                self.unary()
                return 1, False
            finally:
                self._leave()
        return self.primary()

    def primary(self):
        tk, tv = self.peek()
        if tk == "PUNCT" and tv == "(":
            self.consume()
            self._enter()
            try:
                res = self.logical_or()
            finally:
                self._leave()
            self.consume("PUNCT", ")")
            return res
        if tk == "LIT":
            return _literal_info(self.consume("LIT"))
        if tk == "IDENT":
            name = self.consume("IDENT")
            if name not in self.decls:
                raise _Unsupported
            msb, lsb, width, is_vector, _ = self.decls[name]
            if self.peek() == ("PUNCT", "["):
                if not is_vector:
                    raise _Unsupported
                self.consume()
                hi = _parse_uint(self.consume("INT"))
                if hi is None:
                    raise _Unsupported
                lo_bound, hi_bound = min(msb, lsb), max(msb, lsb)
                if not (lo_bound <= hi <= hi_bound):
                    raise _Unsupported
                if self.peek() == ("PUNCT", ":"):
                    self.consume()
                    lo = _parse_uint(self.consume("INT"))
                    self.consume("PUNCT", "]")
                    if lo is None or not (lo_bound <= lo <= hi_bound):
                        raise _Unsupported
                    if (msb >= lsb and hi < lo) or (msb <= lsb and hi > lo):
                        raise _Unsupported
                    return abs(hi - lo) + 1, True
                self.consume("PUNCT", "]")
                return 1, True
            return width, True
        if tk == "PUNCT" and tv == "{":
            self.consume()
            self._enter()
            try:
                if self.peek()[0] == "INT" and self.peek(1) == ("PUNCT", "{"):
                    count = _parse_uint(self.consume("INT"))
                    if count is None or count < 1:
                        raise _Unsupported
                    self.consume("PUNCT", "{")
                    inner = self._concat_items()
                    self.consume("PUNCT", "}")
                    self.consume("PUNCT", "}")
                    width = count * inner
                    if width > _MAX_WIDTH:
                        raise _Unsupported
                    return width, True
                total = self._concat_items()
                self.consume("PUNCT", "}")
                return total, True
            finally:
                self._leave()
        raise _Unsupported

    def _concat_items(self):
        total, _ = self.logical_or()
        while self.peek() == ("PUNCT", ","):
            self.consume()
            w, _ = self.logical_or()
            total += w
            if total > _MAX_WIDTH:
                raise _Unsupported
        return total


def _analyze_unsigned_expr(expr, decls):
    tokens = _tokenize_expr(expr)
    if not tokens:
        return None
    try:
        return _ExprAnalyzer(tokens, decls).parse()
    except (_Unsupported, RecursionError):
        return None


def text_faults(component, rtl, faults):
    """Inline single-assign text faults into the core module only when the
    module scope, unsignedness and assignment-context width equivalence are
    proven across all branches; emit standalone variant copies otherwise. Each
    "subs" entry [pattern, replacement, hits] must match exactly hits times
    (an anchor that drifts is ANCHOR_LOST, never a silent no-op). Returns
    (faults_json, verilog)."""
    module = component["module"]
    head = re.compile(r"^module " + re.escape(module) + r" \(", re.M)
    if len(head.findall(rtl)) != 1:
        raise AnchorLost(f"module {module} not found once")
    orig_lines = rtl.split("\n")
    has_trailing_nl = rtl.endswith("\n")
    if has_trailing_nl:
        orig_lines = orig_lines[:-1]
    mod_prefix = f"module {module} ("
    mod_start = next((i for i, line in enumerate(orig_lines)
                      if line.startswith(mod_prefix)
                      and line.split("//", 1)[0].strip(" \t") == mod_prefix), -1)
    mod_end = next((i for i in range(mod_start + 1, len(orig_lines))
                    if orig_lines[i].split("//", 1)[0].strip(" \t") == "endmodule"),
                   -1) if mod_start >= 0 else -1
    parsed_mod = (_parse_top_module(rtl, orig_lines, mod_start, mod_end, component)
                  if mod_start >= 0 and mod_end > mod_start
                  and not re.search(r"\bnl_nlv_fault_sel\b", rtl, re.ASCII) else None)
    can_inline = parsed_mod is not None
    header_end, decls, top_assign_lines = parsed_mod if can_inline else (-1, {}, set())
    inline_edits = {}
    variant_texts, variants, resolved = [], [], []
    for k, f in enumerate(faults, 1):
        text = rtl
        subs = f["subs"](rtl, component.get("map")) if callable(f["subs"]) else f["subs"]
        for pattern, replacement, hits in subs:
            text, n = re.subn(pattern, replacement, text, flags=re.M)
            if n != hits:
                raise AnchorLost(f"{f['id']}: {pattern!r} matched {n} times, want {hits}")
        inlined = False
        if can_inline and k <= 255 and not _UNSAFE_CHAR.search(text):
            mut_lines = text.split("\n")
            if text.endswith("\n"):
                mut_lines = mut_lines[:-1]
            if text.endswith("\n") == has_trailing_nl and len(mut_lines) == len(orig_lines):
                changed = [i for i, (a, b) in enumerate(zip(orig_lines, mut_lines)) if a != b]
                parsed = []
                for idx in changed:
                    if idx not in top_assign_lines:
                        parsed = []
                        break
                    om = _ASSIGN_LINE.match(orig_lines[idx])
                    mm = _ASSIGN_LINE.match(mut_lines[idx])
                    if not (om and mm and om.group(1) == mm.group(1)):
                        parsed = []
                        break
                    lhs, orig_rhs, mut_rhs = om.group(1), om.group(2), mm.group(2)
                    if (lhs not in decls or decls[lhs][4] == "reg"
                            or re.search(r"\bnl_nlv_fault_sel\b", mut_rhs, re.ASCII)):
                        parsed = []
                        break
                    orig_info = _analyze_unsigned_expr(orig_rhs, decls)
                    mut_info = _analyze_unsigned_expr(mut_rhs, decls)
                    if orig_info is None or mut_info is None:
                        parsed = []
                        break
                    w_lhs = decls[lhs][2]
                    existing = inline_edits.get(idx, [])
                    branches = [orig_info, *((wi, ai) for _, _, wi, ai in existing), mut_info]
                    w_inlined = max(w_lhs, *(wb for wb, _ in branches))
                    if not all(atom or max(w_lhs, wb) == w_inlined for wb, atom in branches):
                        parsed = []
                        break
                    parsed.append((idx, mut_rhs, mut_info[0], mut_info[1]))
                if parsed:
                    for idx, mut_rhs, wk, ak in parsed:
                        inline_edits.setdefault(idx, []).append((k, mut_rhs, wk, ak))
                    inlined = True
        if not inlined:
            name = f"{module}__nlvf{k}"
            variant_texts.append(head.sub(lambda _: f"module {name} (", text))
            variants.append(dict(index=k, module=name))
        resolved.append(dict(id=f["id"], index=k, component=component["label"], kind="text",
                             op="text", hits=sum(h for _, _, h in subs)))
    if inline_edits:
        core_lines = list(orig_lines)
        for idx, edits in inline_edits.items():
            lhs, orig_rhs = _ASSIGN_LINE.match(core_lines[idx]).groups()
            expr = orig_rhs
            for k, mut_rhs, _, _ in reversed(edits):
                expr = f"(nl_nlv_fault_sel == 8'd{k}) ? ({mut_rhs}) : ({expr})"
            core_lines[idx] = f"assign {lhs} = {expr};"
        core_lines[header_end - 1] = core_lines[header_end - 1].rstrip(" \t") + ","
        core_lines.insert(header_end, "  input wire [7:0] nl_nlv_fault_sel")
        core_lines[mod_start] = head.sub(lambda _: f"module {module}__nlv (",
                                         core_lines[mod_start], count=1)
        core_rtl = "\n".join(core_lines) + ("\n" if has_trailing_nl else "")
        mod_entry = dict(label=component["label"], module=module, core=module + "__nlv",
                         sel_port="nl_nlv_fault_sel", variants=variants)
    else:
        core_rtl = head.sub(lambda _: f"module {module}__nlv (", rtl)
        mod_entry = dict(label=component["label"], module=module, core=module + "__nlv",
                         variants=variants)
    fjson = dict(recipe="text", faults=resolved, modules=[mod_entry])
    return fjson, "\n".join([core_rtl, *variant_texts])


def wrapper(components, faults_json):
    by_label = {c["label"]: c for c in components}
    out = ["// Test-only fault selection wrapper (tests/verif); not a product artifact."]
    for m in faults_json["modules"]:
        comp = by_label[m["label"]]
        ports = comp["ports"]
        decl = []
        for p in ports:
            w = "" if p["width"] == 1 else f"[{p['width']-1}:0] "
            decl.append(f"  {'input' if p['input'] else 'output'} wire {w}{p['name']}")
        body = [f"module {m['module']} (\n" + ",\n".join(decl) + "\n);",
                "  reg [7:0] nlv_sel = 8'd0;",
                "  integer nlv_value;",
                "  initial begin",
                "    nlv_sel = 8'd0;",
                "    if ($value$plusargs(\"NLV_FAULT=%d\", nlv_value)) nlv_sel = nlv_value;",
                "  end"]
        outputs = [p for p in ports if not p["input"]]
        # Hold inactive inputs constant so inactive copies do not evaluate traffic.
        copies = [v["index"] for v in m["variants"]]

        def connections(active, prefix):
            nets = []
            for port in ports:
                name = port["name"]
                if not port["input"]:
                    signal = prefix + name
                elif copies:
                    signal = f"{active} ? {name} : {port['width']}'d0"
                else:
                    signal = name
                nets.append(f".{name}({signal})")
            return nets

        if copies:
            body.append("  wire nlv_core_on = !(" + " || ".join(
                f"nlv_sel == 8'd{k}" for k in copies) + ");")
        conns = connections("nlv_core_on", "core_")
        if "sel_port" in m:
            conns.append(f".{m['sel_port']}(nlv_sel)")
        for p in outputs:
            w = "" if p["width"] == 1 else f"[{p['width']-1}:0] "
            body.append(f"  wire {w}core_{p['name']};")
        body.append(f"  {m['core']} core (" + ", ".join(conns) + ");")
        for v in m["variants"]:
            prefix = "v%d_" % v["index"]
            body.append(f"  wire nlv_v{v['index']}_on = nlv_sel == 8'd{v['index']};")
            vc = connections(f"nlv_v{v['index']}_on", prefix)
            for p in outputs:
                w = "" if p["width"] == 1 else f"[{p['width']-1}:0] "
                body.append(f"  wire {w}v{v['index']}_{p['name']};")
            body.append(f"  {v['module']} variant{v['index']} (" + ", ".join(vc) + ");")
        for p in outputs:
            expr = f"core_{p['name']}"
            for v in reversed(m["variants"]):
                expr = f"(nlv_sel == 8'd{v['index']}) ? v{v['index']}_{p['name']} : {expr}"
            body.append(f"  assign {p['name']} = {expr};")
        body.append("endmodule")
        out.append("\n".join(body))
    return "\n".join(out) + "\n"


def expect_errors(expect):
    """A TAPE.* rule matches any hang, so it is accepted only with the label
    of the wait that must time out (TAPE.WAIT_TIMEOUT:PROGRESS)."""
    return [e for e in expect if e.startswith("TAPE.") and ":" not in e]


def hits(result):
    """Names a run failed with: the first online rule, the rule with its tape
    label, every offline mismatch kind, and the kind with its direction
    ("TARGET_FOOTPRINT:w") when the mismatch records one."""
    out = set()
    verdict = result.get("verdict", {})
    for rule_key, label_key in (("first_rule", "first_label"), ("hang_rule", "hang_label")):
        rule = verdict.get(rule_key)
        if rule:
            out.add(rule)
            label = verdict.get(label_key)
            if label:
                out.add(rule + ":" + label)
    for m in result.get("check", {}).get("mismatches", []):
        out.add(m["kind"])
        if m.get("dir") in ("w", "r"):
            out.add(m["kind"] + ":" + m["dir"])
    return out


def classify(fault, result):
    """CAUGHT only when the first online rule or an offline mismatch kind is
    one the fault declared; TIMEOUT and tool errors never count."""
    bad = expect_errors(fault.get("expect", []))
    if bad:
        raise ValueError(f"fault {fault.get('id')}: unlabeled expectation {bad}")
    status = result.get("status")
    if status in ("TOOL_ERROR", "BUILD_FAIL"):
        return status
    if result.get("verdict", {}).get("status") == "TIMEOUT":
        return "TIMEOUT"
    if status == "PASS":
        return "SURVIVED"
    found = hits(result)
    result["caught_by"] = sorted(found)
    want = set(fault.get("expect", []))
    if fault.get("op") == "scenario":
        return "CAUGHT" if want and want <= found else "CAUGHT_OTHER"
    return "CAUGHT" if found & want else "CAUGHT_OTHER"
