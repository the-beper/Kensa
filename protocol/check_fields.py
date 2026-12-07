#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""Field gate of the protocol: protocol/kensa.proto must keep every field and enum value of protocol/released.proto.

released.proto is a committed copy of the schema of the last release, written by `--freeze` at each tag. Both files are parsed strictly and only the subset that kensa.proto uses is accepted, so that `kensa.proto` stays parsable by this script: `syntax = "proto3";`, `package a.b;`, top-level messages and enums, fields, `oneof`, `reserved` and `//` comments. Anything else fails with its file name and line.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from pathlib import Path
import re
import sys
from typing import TextIO


HERE = Path(__file__).resolve().parent
CURRENT = HERE / "kensa.proto"
BASELINE = HERE / "released.proto"

MAX_FIELD_NUMBER = 536870911
MAX_ENUM_NUMBER = 2147483647

TOKEN = re.compile(
    r"""
    (?P<space>[ \t\r]+)
    |(?P<comment>//[^\n]*)
    |(?P<block>/\*)
    |(?P<string>"[^"\\\n]*")
    |(?P<number>-?[0-9]+)
    |(?P<ident>[A-Za-z_][A-Za-z0-9_]*(?:\.[A-Za-z_][A-Za-z0-9_]*)*)
    |(?P<punct>[{}=;,])
    """,
    re.VERBOSE,
)

# Words that open a construct outside the subset, named in the refusal instead of failing later on a puzzling token; where a name may stand (an enum value) they open one only when no `=` follows
UNSUPPORTED = frozenset({
    "extend", "extensions", "group", "import", "map", "optional", "option", "required", "rpc", "service", "stream",
})


class ProtoError(ValueError):
    """A file uses something outside the subset, or is malformed."""


@dataclass(frozen=True)
class Token:
    kind: str
    text: str
    line: int


@dataclass(frozen=True)
class Member:
    """A message field or an enum value"""

    number: int
    type: str = ""
    repeated: bool = False
    oneof: str | None = None
    line: int = field(default=0, compare=False)


@dataclass
class Container:
    kind: str
    name: str
    members: dict[str, Member] = field(default_factory=dict)
    reserved_ranges: list[tuple[int, int]] = field(default_factory=list)
    reserved_names: set[str] = field(default_factory=set)

    def reserves(self, number: int) -> bool:
        return any(low <= number <= high for low, high in self.reserved_ranges)

    def reserves_all(self, low: int, high: int) -> bool:
        """True when every number from low to high is reserved, by one range or by several that touch"""
        number = low
        for first, last in sorted(self.reserved_ranges):
            if first > number:
                break
            number = max(number, last + 1)
        return number > high


@dataclass
class Schema:
    package: str
    types: dict[str, Container]


def tokenize(text: str, name: str) -> list[Token]:
    tokens: list[Token] = []
    for line_number, line in enumerate(text.split("\n"), 1):
        position = 0
        while position < len(line):
            matched = TOKEN.match(line, position)
            if matched is None:
                raise ProtoError(f"{name}:{line_number}: unexpected character {line[position]!r}")
            kind = matched.lastgroup or ""
            if kind == "block":
                raise ProtoError(f"{name}:{line_number}: block comments are not supported, use //")
            if kind == "number" and re.fullmatch(r"-?0[0-9]+", matched.group()):
                raise ProtoError(f"{name}:{line_number}: '{matched.group()}' has a leading zero, which protoc reads as octal")
            if kind not in ("space", "comment"):
                tokens.append(Token(kind, matched.group(), line_number))
            position = matched.end()
    return tokens


class Parser:
    def __init__(self, text: str, name: str) -> None:
        self.name = name
        self.tokens = tokenize(text, name)
        self.index = 0
        self.last_line = max(1, len(text.removesuffix("\n").split("\n")))

    def fail(self, message: str, token: Token | None = None) -> ProtoError:
        line = token.line if token else self.last_line
        return ProtoError(f"{self.name}:{line}: {message}")

    def peek(self) -> Token | None:
        return self.tokens[self.index] if self.index < len(self.tokens) else None

    def next(self) -> Token:
        token = self.peek()
        if token is None:
            raise self.fail("unexpected end of file")
        self.index += 1
        return token

    def expect(self, text: str) -> Token:
        token = self.next()
        if token.text != text:
            raise self.fail(f"expected '{text}', found '{token.text}'", token)
        return token

    def kind(self, kind: str, what: str) -> Token:
        token = self.next()
        if token.kind != kind:
            raise self.fail(f"expected {what}, found '{token.text}'", token)
        return token

    def name_token(self, what: str) -> Token:
        token = self.kind("ident", what)
        if "." in token.text:
            raise self.fail(f"a {what} cannot contain a dot", token)
        return token

    def parse(self) -> Schema:
        first = self.next()
        if first.text != "syntax":
            raise self.fail("the file must start with syntax = \"proto3\";", first)
        self.expect("=")
        syntax = self.kind("string", "a string")
        if syntax.text != '"proto3"':
            raise self.fail("only syntax = \"proto3\"; is supported", syntax)
        self.expect(";")

        package: str | None = None
        types: dict[str, Container] = {}
        while (token := self.peek()) is not None:
            self.index += 1
            if token.text == "package":
                if package is not None:
                    raise self.fail("a second package statement", token)
                package = self.kind("ident", "a package name").text
                self.expect(";")
            elif token.text in ("message", "enum"):
                container = self.parse_container(token.text)
                if container.name in types:
                    raise self.fail(f"{container.name} is defined twice", token)
                types[container.name] = container
            else:
                raise self.fail(f"unsupported statement '{token.text}'", token)
        if package is None:
            raise self.fail("the file has no package statement")
        return Schema(package, types)

    def parse_container(self, kind: str) -> Container:
        container = Container(kind, self.name_token(f"{kind} name").text)
        self.expect("{")
        while True:
            token = self.next()
            if token.text == "}":
                break
            if token.text == "reserved":
                self.parse_reserved(container)
            elif kind == "message" and token.text == "oneof":
                self.parse_oneof(container)
            elif kind == "message":
                self.parse_field(container, token, None)
            else:
                self.parse_value(container, token)
        for member_name, member in container.members.items():
            if container.reserves(member.number) or member_name in container.reserved_names:
                raise ProtoError(f"{self.name}:{member.line}: {container.name}.{member_name} is also reserved")
        return container

    def parse_reserved(self, container: Container) -> None:
        maximum = MAX_FIELD_NUMBER if container.kind == "message" else MAX_ENUM_NUMBER
        first = self.peek()
        if first is None:
            raise self.fail("unexpected end of file")
        if first.kind == "string":
            while True:
                token = self.kind("string", "a quoted name")
                container.reserved_names.add(token.text[1:-1])
                if self.next().text == ";":
                    return
                self.index -= 1
                self.expect(",")
        while True:
            low = self.kind("number", "a number or a range")
            high = low
            if (nxt := self.peek()) is not None and nxt.text == "to":
                self.index += 1
                limit = self.next()
                if limit.text == "max":
                    high = Token("number", str(maximum), limit.line)
                elif limit.kind == "number":
                    high = limit
                else:
                    raise self.fail(f"expected the end of the range, found '{limit.text}'", limit)
            if int(high.text) < int(low.text):
                raise self.fail("a reserved range ends before it starts", low)
            container.reserved_ranges.append((int(low.text), int(high.text)))
            if self.next().text == ";":
                return
            self.index -= 1
            self.expect(",")

    def parse_oneof(self, container: Container) -> None:
        oneof = self.name_token("oneof name")
        self.expect("{")
        while (token := self.next()).text != "}":
            if token.text == "repeated":
                raise self.fail("a oneof member cannot be repeated", token)
            self.parse_field(container, token, oneof.text)

    def parse_field(self, container: Container, first: Token, oneof: str | None) -> None:
        repeated = first.text == "repeated"
        type_token = self.next() if repeated else first
        if type_token.text in ("message", "enum"):
            raise self.fail(f"a nested {type_token.text} is not supported", type_token)
        if type_token.kind != "ident" or type_token.text in UNSUPPORTED or type_token.text in ("oneof", "reserved"):
            raise self.fail(f"unsupported construct '{type_token.text}'", type_token)
        name = self.name_token("field name")
        self.expect("=")
        number = self.kind("number", "a field number")
        if not 1 <= int(number.text) <= MAX_FIELD_NUMBER:
            raise self.fail(f"field number {number.text} is out of range", number)
        after = self.next()
        if after.text != ";":
            raise self.fail(f"expected ';', found '{after.text}' (field options are not supported)", after)
        self.add(container, name, Member(int(number.text), type_token.text, repeated, oneof, name.line))

    def parse_value(self, container: Container, name: Token) -> None:
        following = self.peek()
        opens_construct = name.text in UNSUPPORTED and (following is None or following.text != "=")
        if name.kind != "ident" or "." in name.text or opens_construct:
            raise self.fail(f"unsupported construct '{name.text}'", name)
        self.expect("=")
        number = self.kind("number", "an enum number")
        if abs(int(number.text)) > MAX_ENUM_NUMBER:
            raise self.fail(f"enum number {number.text} is out of range", number)
        after = self.next()
        if after.text != ";":
            raise self.fail(f"expected ';', found '{after.text}' (value options are not supported)", after)
        self.add(container, name, Member(int(number.text), line=name.line))

    def add(self, container: Container, name: Token, member: Member) -> None:
        if name.text in container.members:
            raise self.fail(f"{container.name}.{name.text} is defined twice", name)
        if any(other.number == member.number for other in container.members.values()):
            raise self.fail(f"{container.name}.{name.text}: number {member.number} is used twice", name)
        container.members[name.text] = member


def parse(text: str, name: str) -> Schema:
    return Parser(text, name).parse()


def compare(baseline: Schema, current: Schema) -> list[str]:
    """Return one line per way the current schema breaks the baseline"""
    problems: list[str] = []
    if baseline.package != current.package:
        problems.append(f"the package changed from {baseline.package} to {current.package}")
    for type_name, old in baseline.types.items():
        new = current.types.get(type_name)
        if new is None or new.kind != old.kind:
            problems.append(f"{old.kind} {type_name} is gone or is now another kind")
            continue
        problems.extend(compare_container(old, new))
    return problems


def compare_container(old: Container, new: Container) -> list[str]:
    problems: list[str] = []
    what = "field" if old.kind == "message" else "value"
    by_number = {member.number: name for name, member in new.members.items()}
    for name, was in old.members.items():
        label = f"{old.name}.{name}"
        now = new.members.get(name)
        if now is None:
            lacking = []
            if not new.reserves(was.number):
                lacking.append(f"number {was.number}")
            if name not in new.reserved_names:
                lacking.append(f'name "{name}"')
            if lacking:
                problems.append(f"{what} {label} is gone without reserving its {' and '.join(lacking)}")
        else:
            if now.number != was.number:
                problems.append(f"{what} {label} changed number from {was.number} to {now.number}")
            if now.type != was.type:
                problems.append(f"{what} {label} changed type from {was.type} to {now.type}")
            if now.repeated != was.repeated:
                problems.append(f"{what} {label} {'became' if now.repeated else 'is no longer'} repeated")
            if now.oneof != was.oneof:
                problems.append(f"{what} {label} moved from {describe_oneof(was.oneof)} to {describe_oneof(now.oneof)}")
        other = by_number.get(was.number)
        if other is not None and other != name:
            problems.append(f"number {was.number} of {what} {label} now names {old.name}.{other}")
    for low, high in old.reserved_ranges:
        if not new.reserves_all(low, high):
            problems.append(f"{old.kind} {old.name} no longer reserves {describe_numbers(low, high)}")
    for reserved_name in sorted(old.reserved_names - new.reserved_names):
        problems.append(f'{old.kind} {old.name} no longer reserves the name "{reserved_name}"')
    for member_name, member in new.members.items():
        if any(low <= member.number <= high for low, high in old.reserved_ranges):
            problems.append(f"number {member.number}, reserved in the baseline, now names {old.name}.{member_name}")
        if member_name in old.reserved_names:
            problems.append(f'name "{member_name}", reserved in the baseline, now names {old.name}.{member_name}')
    return problems


def describe_numbers(low: int, high: int) -> str:
    return f"number {low}" if low == high else f"numbers {low} to {high}"


def describe_oneof(oneof: str | None) -> str:
    return f"oneof {oneof}" if oneof else "no oneof"


def usage(stream: TextIO = sys.stderr) -> None:
    print(
        "usage: python3 -I protocol/check_fields.py [--freeze]\n"
        "\n"
        "  (no argument)  fail when protocol/kensa.proto drops or changes a message, enum, field or enum value of protocol/released.proto\n"
        "  --freeze       write protocol/kensa.proto to protocol/released.proto, for the release tooling at each tag; refused (exit 1) unless the check above passes",
        file=stream,
    )


def read(path: Path) -> str:
    try:
        return path.read_text(encoding="utf-8")
    except (OSError, UnicodeError) as error:
        raise ProtoError(f"cannot read {path.name}: {error}") from error


def freeze(text: str) -> None:
    """Replace the baseline through a file of the same folder, so that a failed write leaves the old one"""
    temporary = BASELINE.with_name(BASELINE.name + ".tmp")
    try:
        temporary.write_text(text, encoding="utf-8")
        temporary.replace(BASELINE)
    except OSError:
        temporary.unlink(missing_ok=True)
        raise


def main(argv: list[str]) -> int:
    if argv in (["-h"], ["--help"]):
        usage(sys.stdout)
        return 0
    if argv not in ([], ["--freeze"]):
        usage()
        return 2
    try:
        current_text = read(CURRENT)
        current = parse(current_text, CURRENT.name)
        baseline = parse(read(BASELINE), BASELINE.name) if BASELINE.exists() else None
        problems = compare(baseline, current) if baseline is not None else []
        for problem in problems:
            print(f"check_fields: {problem}", file=sys.stderr)
        if problems:
            if argv:
                print(f"check_fields: not frozen, {BASELINE.name} is as it was", file=sys.stderr)
            return 1
        if argv:
            freeze(current_text)
            print(f"check_fields: wrote {BASELINE.name} from {CURRENT.name}")
            return 0
    except (ProtoError, OSError) as error:
        print(f"check_fields: {error}", file=sys.stderr)
        return 1
    if baseline is None:
        print(f"check_fields: no {BASELINE.name} yet, nothing to compare")
        return 0
    print(f"check_fields: {CURRENT.name} keeps all of {BASELINE.name} ({len(baseline.types)} messages and enums compared)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
