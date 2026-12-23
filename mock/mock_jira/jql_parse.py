"""JQL text to a tree. The error texts are the ones a real site gives."""

from __future__ import annotations

from dataclasses import dataclass, field

# The words that matter to the tests; the extension has the whole list and quotes every one of them.
RESERVED = {"order", "select", "from", "where", "group", "by", "limit", "user", "field", "end", "start", "value", "size", "with"}
ESCAPES = {"n": "\n", "r": "\r", "t": "\t", '"': '"', "'": "'", "\\": "\\", " ": " "}
SYMBOLS = ("!=", "!~", ">=", "<=", "=", "~", ">", "<", "(", ")", ",")
OPPOSITE = {"=": "!=", "!=": "=", "in": "not in", "not in": "in", "is": "is not", "is not": "is", "~": "!~", "!~": "~",
            ">": "<=", "<=": ">", "<": ">=", ">=": "<"}


class JqlSyntaxError(Exception):
    pass


@dataclass(frozen=True)
class Token:
    kind: str  # word, text (quoted), symbol, end
    value: str
    at: int  # 0-based

    def is_word(self, *words: str) -> bool:
        return self.kind == "word" and self.value.lower() in words


@dataclass(frozen=True)
class Value:
    text: str
    quoted: bool = False
    function: bool = False

    @property
    def empty(self) -> bool:
        return not self.quoted and self.text.lower() in ("empty", "null")


@dataclass
class Clause:
    field: str
    operator: str
    values: list[Value]


@dataclass
class Group:
    operator: str  # and, or
    children: list["Clause | Group"]


@dataclass
class Query:
    where: Clause | Group | None = None
    order: list[tuple[str, str | None]] = field(default_factory=list)  # field, "asc" or "desc" if written


def _fail(message: str, at: int | None = None) -> JqlSyntaxError:
    where = "" if at is None else f" (line 1, character {at + 1})"
    return JqlSyntaxError(f"Error in the JQL Query: {message}{where}")


def _quoted(jql: str, start: int) -> tuple[str, int]:
    quote, out, i = jql[start], "", start + 1
    while i < len(jql):
        c = jql[i]
        if c == quote:
            return out, i + 1
        if c == "\\":
            e = jql[i + 1:i + 2]
            if e == "u" and len(jql) >= i + 6:
                out += chr(int(jql[i + 2:i + 6], 16))
                i += 6
                continue
            if e not in ESCAPES or not e:
                raise _fail(f"'\\{e}' is an illegal JQL escape sequence. The valid escape sequences are "
                            "\\', \\\", \\t, \\n, \\r, \\\\, '\\ ' and \\uXXXX.", i)
            out += ESCAPES[e]
            i += 2
            continue
        if ord(c) < 0x20 and c not in "\r\n":  # observed: a raw line break is accepted
            name, escape = ("TAB", "\\t") if c == "\t" else (f"U+{ord(c):04X}", f"\\u{ord(c):04x}")
            raise _fail(f"The character '{name}' on line 1 at position {i + 1} must be escaped. Use the escape '{escape}' instead.", i)
        out += c
        i += 1
    raise _fail(f"The quoted string '{out}' has not been completed.", start)


def tokenize(jql: str) -> list[Token]:
    tokens, i = [], 0
    while i < len(jql):
        if jql[i].isspace():
            i += 1
        elif jql[i] in "\"'":
            text, end = _quoted(jql, i)
            tokens.append(Token("text", text, i))
            i = end
        elif symbol := next((s for s in SYMBOLS if jql.startswith(s, i)), None):
            tokens.append(Token("symbol", symbol, i))
            i += len(symbol)
        else:
            end = i
            while end < len(jql) and not jql[end].isspace() and jql[end] not in "\"'=!~<>(),":
                end += 1
            if end == i:
                raise _fail(f"The character '{jql[i]}' is a reserved JQL character. You must enclose it in a string.", i)
            tokens.append(Token("word", jql[i:end], i))
            i = end
    return tokens + [Token("end", "", len(jql))]


class _Parser:
    def __init__(self, jql: str) -> None:
        self.tokens, self.pos = tokenize(jql), 0

    @property
    def now(self) -> Token:
        return self.tokens[self.pos]

    def take(self) -> Token:
        self.pos += 1
        return self.tokens[self.pos - 1]

    def symbol(self, value: str) -> bool:
        if self.now.kind == "symbol" and self.now.value == value:
            self.pos += 1
            return True
        return False

    def word(self, *words: str) -> bool:
        if self.now.is_word(*words):
            self.pos += 1
            return True
        return False

    def query(self) -> Query:
        q = Query()
        if not self.at_order() and self.now.kind != "end":
            q.where = self.disjunction()
        if self.at_order():
            self.pos += 2
            while True:
                name = self.field_name()
                direction = self.take().value.lower() if self.now.is_word("asc", "desc") else None
                q.order.append((name, direction))
                if not self.symbol(","):
                    break
        if self.now.kind != "end":
            raise _fail(f"Expecting either 'OR' or 'AND' but got '{self.now.value}'.", self.now.at)
        return q

    def at_order(self) -> bool:
        return self.now.is_word("order") and self.tokens[self.pos + 1].is_word("by")

    def disjunction(self) -> Clause | Group:
        return self.joined("or", self.conjunction)

    def conjunction(self) -> Clause | Group:
        return self.joined("and", self.negation)

    def joined(self, operator: str, part) -> Clause | Group:
        children = [part()]
        while self.word(operator):
            children.append(part())
        return children[0] if len(children) == 1 else Group(operator, children)

    def negation(self) -> Clause | Group:
        if self.word("not"):
            return negate(self.negation())
        if self.symbol("("):
            inner = self.disjunction()
            if not self.symbol(")"):
                got = f"'{self.now.value}'" if self.now.kind != "end" else "the end of the query"
                raise _fail(f"Expecting either 'OR' or 'AND' but got {got}.", self.now.at if self.now.kind != "end" else None)
            return inner
        return self.clause()

    def field_name(self) -> str:
        t = self.now
        if t.kind == "end":
            raise _fail("Expecting a field name at the end of the query.")
        if t.kind == "symbol" or (t.kind == "word" and t.value.lower() in RESERVED):
            raise _fail(f"Expecting a field name but got '{t.value}'. You must surround '{t.value}' in quotation marks to use "
                        "it as a field name.", t.at)
        return self.take().value

    def clause(self) -> Clause:
        name = self.field_name()
        if self.word("is"):
            operator = "is not" if self.word("not") else "is"
            return Clause(name, operator, [self.value()])
        if self.word("not"):
            if not self.word("in"):
                raise _fail(f"Expecting 'IN' but got '{self.now.value}'.", self.now.at)
            return Clause(name, "not in", self.values())
        if self.word("in"):
            return Clause(name, "in", self.values())
        if self.now.kind == "symbol" and self.now.value in OPPOSITE:
            operator = self.take().value
            return Clause(name, operator, [self.value()])
        raise _fail(f"Expecting operator but got '{self.now.value}'. The valid operators are '=', '!=', '<', '>', '<=', '>=', "
                    "'~', '!~', 'IN', 'NOT IN', 'IS' and 'IS NOT'.", self.now.at)

    def values(self) -> list[Value]:
        if not self.symbol("("):
            return [self.value()]
        out = [self.value()]
        while self.symbol(","):
            out.append(self.value())
        if not self.symbol(")"):
            raise _fail(f"Expecting ')' but got '{self.now.value}'.", self.now.at)
        return out

    def value(self) -> Value:
        t = self.now
        if t.kind in ("end", "symbol"):
            raise _fail(f"Expecting either a value, list or function but got '{t.value}'.", t.at)
        self.pos += 1
        if t.kind == "text":
            return Value(t.value, quoted=True)
        if self.symbol("("):
            if not self.symbol(")"):
                raise _fail("the mock knows functions without arguments only", t.at)
            return Value(t.value, function=True)
        return Value(t.value)


def negate(node: Clause | Group) -> Clause | Group:
    """NOT as the opposite operator: observed, empty values match neither a condition nor its opposite."""
    if isinstance(node, Clause):
        return Clause(node.field, OPPOSITE[node.operator], node.values)
    return Group("and" if node.operator == "or" else "or", [negate(c) for c in node.children])


def parse(jql: str) -> Query:
    return _Parser(jql).query()
