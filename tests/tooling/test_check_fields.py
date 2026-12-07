# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests of the protocol field gate: each rule with a pair of small schemas, and the parser's refusals."""

from __future__ import annotations

from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


SOURCE = Path(__file__).resolve().parents[2]
SCRIPT = SOURCE / "protocol/check_fields.py"
sys.path.insert(0, str(SCRIPT.parent))
import check_fields as sut  # noqa: E402

BASE = """\
syntax = "proto3";
package demo.v1;
message Item {
  uint32 id = 1;
  repeated string tags = 2;
  oneof body {
    Ping ping = 3;
    Pong pong = 4;
  }
}
message Ping {}
message Pong { uint32 n = 1; }
enum Kind { KIND_A = 0; KIND_B = 1; }
"""

# The same schema with what a release may reserve: a range and a name in a message, a range and a number in an enum
RESERVING = BASE.replace("uint32 id = 1;", 'uint32 id = 1; reserved 5 to 7; reserved "old";').replace(
    "KIND_B = 1;", 'KIND_B = 1; reserved 10 to max; reserved -3; reserved "KIND_OLD";'
)


def problems(baseline: str, current: str) -> list[str]:
    return sut.compare(sut.parse(baseline, "released.proto"), sut.parse(current, "kensa.proto"))


class RuleTests(unittest.TestCase):
    def assertFails(self, current: str, expected: str, baseline: str = BASE) -> None:
        found = problems(baseline, current)
        self.assertTrue(any(expected in line for line in found), f"{expected!r} not in {found}")

    def test_identical_schemas_pass(self) -> None:
        self.assertEqual(problems(BASE, BASE), [])

    def test_a_field_changing_number_fails(self) -> None:
        self.assertFails(BASE.replace("uint32 id = 1;", "uint32 id = 9;"), "Item.id changed number from 1 to 9")

    def test_a_field_changing_type_fails(self) -> None:
        self.assertFails(BASE.replace("uint32 id = 1;", "uint64 id = 1;"), "Item.id changed type from uint32 to uint64")

    def test_a_field_becoming_repeated_fails(self) -> None:
        self.assertFails(BASE.replace("uint32 id = 1;", "repeated uint32 id = 1;"), "Item.id became repeated")

    def test_a_field_ceasing_to_be_repeated_fails(self) -> None:
        self.assertFails(BASE.replace("repeated string tags", "string tags"), "Item.tags is no longer repeated")

    def test_a_field_leaving_its_oneof_fails(self) -> None:
        current = BASE.replace("oneof body {\n    Ping ping = 3;\n    Pong pong = 4;\n  }", "Ping ping = 3;\n  oneof body { Pong pong = 4; }")
        self.assertFails(current, "Item.ping moved from oneof body to no oneof")

    def test_a_field_joining_a_oneof_fails(self) -> None:
        current = BASE.replace("uint32 id = 1;", "oneof extra { uint32 id = 1; }")
        self.assertFails(current, "Item.id moved from no oneof to oneof extra")

    def test_an_enum_value_changing_number_fails(self) -> None:
        self.assertFails(BASE.replace("KIND_B = 1", "KIND_B = 2"), "Kind.KIND_B changed number from 1 to 2")

    def test_a_number_naming_another_field_fails(self) -> None:
        current = BASE.replace("uint32 id = 1;", "uint32 other = 1;")
        self.assertFails(current, "number 1 of field Item.id now names Item.other")

    def test_a_number_naming_another_enum_value_fails(self) -> None:
        self.assertFails(BASE.replace("KIND_B = 1", "KIND_C = 1"), "number 1 of value Kind.KIND_B now names Kind.KIND_C")

    def test_a_reserved_baseline_number_reused_fails(self) -> None:
        baseline = BASE.replace("uint32 id = 1;", "uint32 id = 1; reserved 5 to 7;")
        current = baseline.replace("reserved 5 to 7;", "reserved 5; uint32 back = 6;")
        self.assertFails(current, "number 6, reserved in the baseline, now names Item.back", baseline=baseline)

    def test_a_removed_field_without_reserved_fails(self) -> None:
        current = BASE.replace("repeated string tags = 2;", "")
        self.assertFails(current, 'Item.tags is gone without reserving its number 2 and name "tags"')

    def test_a_removed_field_with_only_its_number_reserved_fails(self) -> None:
        current = BASE.replace("repeated string tags = 2;", "reserved 2;")
        self.assertFails(current, 'Item.tags is gone without reserving its name "tags"')

    def test_a_removed_field_with_only_its_name_reserved_fails(self) -> None:
        current = BASE.replace("repeated string tags = 2;", 'reserved "tags";')
        self.assertFails(current, "Item.tags is gone without reserving its number 2")

    def test_a_removed_enum_value_without_reserved_fails(self) -> None:
        self.assertFails(BASE.replace(" KIND_B = 1;", ""), 'Kind.KIND_B is gone without reserving its number 1 and name "KIND_B"')

    def test_a_removal_with_reserved_number_and_name_passes(self) -> None:
        current = BASE.replace("repeated string tags = 2;", 'reserved 2; reserved "tags";')
        self.assertEqual(problems(BASE, current), [])

    def test_a_removal_with_a_reserved_range_passes(self) -> None:
        current = BASE.replace("repeated string tags = 2;", 'reserved 2 to max; reserved "tags";').replace("Ping ping = 3;", "").replace("Pong pong = 4;", "")
        baseline = BASE.replace("Ping ping = 3;", "").replace("Pong pong = 4;", "")
        self.assertEqual(problems(baseline, current), [])

    def test_a_removed_enum_value_with_reserved_passes(self) -> None:
        self.assertEqual(problems(BASE, BASE.replace(" KIND_B = 1;", ' reserved 1; reserved "KIND_B";')), [])

    def test_a_vanished_message_fails(self) -> None:
        self.assertFails(BASE.replace("message Pong { uint32 n = 1; }", ""), "message Pong is gone or is now another kind")

    def test_a_vanished_enum_fails(self) -> None:
        self.assertFails(BASE.replace("enum Kind { KIND_A = 0; KIND_B = 1; }", ""), "enum Kind is gone or is now another kind")

    def test_a_message_turned_into_an_enum_fails(self) -> None:
        self.assertFails(BASE.replace("message Ping {}", "enum Ping { PING_A = 0; }"), "message Ping is gone or is now another kind")

    def test_a_dropped_reserved_range_fails(self) -> None:
        self.assertFails(RESERVING.replace(" reserved 5 to 7;", ""), "message Item no longer reserves numbers 5 to 7", baseline=RESERVING)

    def test_a_narrowed_reserved_range_fails(self) -> None:
        self.assertFails(RESERVING.replace("reserved 5 to 7;", "reserved 5 to 6;"), "message Item no longer reserves numbers 5 to 7", baseline=RESERVING)

    def test_a_dropped_reserved_enum_range_fails(self) -> None:
        self.assertFails(RESERVING.replace(" reserved 10 to max;", ""), "enum Kind no longer reserves numbers 10 to 2147483647", baseline=RESERVING)

    def test_a_dropped_reserved_enum_number_fails(self) -> None:
        self.assertFails(RESERVING.replace(" reserved -3;", ""), "enum Kind no longer reserves number -3", baseline=RESERVING)

    def test_a_dropped_reserved_name_fails(self) -> None:
        self.assertFails(RESERVING.replace(' reserved "old";', ""), 'message Item no longer reserves the name "old"', baseline=RESERVING)

    def test_a_reserved_name_used_by_a_field_fails(self) -> None:
        self.assertFails(
            RESERVING.replace(' reserved "old";', " uint32 old = 9;"),
            'name "old", reserved in the baseline, now names Item.old',
            baseline=RESERVING,
        )

    def test_a_reserved_enum_number_used_by_a_value_fails(self) -> None:
        self.assertFails(
            RESERVING.replace(" reserved -3;", " KIND_NEG = -3;"),
            "number -3, reserved in the baseline, now names Kind.KIND_NEG",
            baseline=RESERVING,
        )

    def test_a_reserved_enum_name_used_by_a_value_fails(self) -> None:
        self.assertFails(
            RESERVING.replace(' reserved "KIND_OLD";', " KIND_OLD = 4;"),
            'name "KIND_OLD", reserved in the baseline, now names Kind.KIND_OLD',
            baseline=RESERVING,
        )

    def test_a_dropped_reserved_enum_name_fails(self) -> None:
        self.assertFails(RESERVING.replace(' reserved "KIND_OLD";', ""), 'enum Kind no longer reserves the name "KIND_OLD"', baseline=RESERVING)

    def test_a_widened_reserved_range_passes(self) -> None:
        current = RESERVING.replace("reserved 5 to 7;", "reserved 5 to 9;").replace("reserved -3;", "reserved -9 to -1;")
        self.assertEqual(problems(RESERVING, current), [])

    def test_a_reserved_range_split_into_ranges_that_touch_passes(self) -> None:
        self.assertEqual(problems(RESERVING, RESERVING.replace("reserved 5 to 7;", "reserved 5 to 6, 7;")), [])

    def test_a_reserved_range_split_with_a_gap_fails(self) -> None:
        self.assertFails(RESERVING.replace("reserved 5 to 7;", "reserved 5, 7;"), "message Item no longer reserves numbers 5 to 7", baseline=RESERVING)

    def test_unchanged_reservations_pass(self) -> None:
        self.assertEqual(problems(RESERVING, RESERVING), [])

    def test_a_changed_package_fails(self) -> None:
        self.assertFails(BASE.replace("demo.v1", "demo.v2"), "the package changed from demo.v1 to demo.v2")

    def test_every_problem_is_listed(self) -> None:
        current = BASE.replace("uint32 id = 1;", "uint64 id = 9;").replace("KIND_B = 1", "KIND_B = 2").replace("demo.v1", "demo.v2")
        self.assertEqual(len(problems(BASE, current)), 4)

    def test_additions_pass(self) -> None:
        current = BASE.replace("uint32 id = 1;", "uint32 id = 1;\n  bytes extra = 10;").replace(
            "KIND_B = 1;", "KIND_B = 1; KIND_C = 2;"
        ) + "message Added { uint32 a = 1; }\nenum More { MORE_A = 0; }\n"
        self.assertEqual(problems(BASE, current), [])


class ParserTests(unittest.TestCase):
    def refuses(self, body: str, expected: str) -> None:
        with self.assertRaises(sut.ProtoError) as caught:
            sut.parse(f'syntax = "proto3";\npackage demo.v1;\n{body}', "x.proto")
        self.assertIn(expected, str(caught.exception))

    def test_the_real_schema_parses(self) -> None:
        schema = sut.parse((SOURCE / "protocol/kensa.proto").read_text(encoding="utf-8"), "kensa.proto")
        self.assertEqual(schema.package, "kensa.v1")

    def test_a_nested_message_is_refused_with_its_line(self) -> None:
        self.refuses("message A {\n  message B {}\n}\n", "x.proto:4: a nested message is not supported")

    def test_a_nested_enum_is_refused(self) -> None:
        self.refuses("message A { enum E { E_A = 0; } }\n", "a nested enum is not supported")

    def test_an_option_is_refused(self) -> None:
        self.refuses("message A { option deprecated = true; }\n", "unsupported construct 'option'")

    def test_a_field_option_is_refused(self) -> None:
        self.refuses("message A { uint32 a = 1 [deprecated = true]; }\n", "unexpected character '['")

    def test_a_file_option_is_refused(self) -> None:
        self.refuses('option java_package = "x";\n', "unsupported statement 'option'")

    def test_an_import_is_refused(self) -> None:
        self.refuses('import "other.proto";\n', "unsupported statement 'import'")

    def test_a_map_is_refused(self) -> None:
        self.refuses("message A { map<string, string> m = 1; }\n", "x.proto:3:")

    def test_optional_is_refused(self) -> None:
        self.refuses("message A { optional uint32 a = 1; }\n", "unsupported construct 'optional'")

    def test_a_block_comment_is_refused(self) -> None:
        self.refuses("/* note */\nmessage A {}\n", "x.proto:3: block comments are not supported")

    def test_a_repeated_oneof_member_is_refused(self) -> None:
        self.refuses("message A { oneof o { repeated uint32 a = 1; } }\n", "a oneof member cannot be repeated")

    def test_proto2_is_refused(self) -> None:
        with self.assertRaises(sut.ProtoError):
            sut.parse('syntax = "proto2";\npackage a;\n', "x.proto")

    def test_a_missing_package_is_refused(self) -> None:
        with self.assertRaises(sut.ProtoError):
            sut.parse('syntax = "proto3";\nmessage A {}\n', "x.proto")

    def test_a_duplicate_number_is_refused(self) -> None:
        self.refuses("message A { uint32 a = 1; uint32 b = 1; }\n", "number 1 is used twice")

    def test_a_duplicate_name_is_refused(self) -> None:
        self.refuses("message A { uint32 a = 1; uint32 a = 2; }\n", "A.a is defined twice")

    def test_a_field_that_is_also_reserved_is_refused(self) -> None:
        self.refuses("message A { reserved 1; uint32 a = 1; }\n", "A.a is also reserved")

    def test_an_unterminated_message_is_refused(self) -> None:
        self.refuses("message A { uint32 a = 1;\n", "unexpected end of file")

    def test_the_end_of_file_is_reported_on_the_last_line(self) -> None:
        self.refuses("message A { uint32 a = 1;\n", "x.proto:3: unexpected end of file")
        self.refuses("message A { uint32 a = 1;", "x.proto:3: unexpected end of file")

    def test_a_second_package_is_refused(self) -> None:
        self.refuses("package demo.v2;\n", "x.proto:3: a second package statement")

    def test_a_duplicate_message_is_refused(self) -> None:
        self.refuses("message A {}\nmessage A { uint32 a = 1; }\n", "x.proto:4: A is defined twice")

    def test_a_message_and_an_enum_of_one_name_are_refused(self) -> None:
        self.refuses("message A {}\nenum A { A_X = 0; }\n", "A is defined twice")

    def test_field_number_0_is_refused(self) -> None:
        self.refuses("message A { uint32 a = 0; }\n", "field number 0 is out of range")

    def test_a_field_number_above_the_maximum_is_refused(self) -> None:
        self.refuses("message A { uint32 a = 536870912; }\n", "field number 536870912 is out of range")

    def test_the_maximum_field_number_parses(self) -> None:
        schema = sut.parse('syntax = "proto3";\npackage a;\nmessage A { uint32 a = 536870911; }\n', "x.proto")
        self.assertEqual(schema.types["A"].members["a"].number, 536870911)

    def test_an_enum_number_out_of_range_is_refused(self) -> None:
        self.refuses("enum E { E_A = 2147483648; }\n", "enum number 2147483648 is out of range")

    def test_a_number_with_a_leading_zero_is_refused(self) -> None:
        self.refuses("message A { uint32 a = 010; }\n", "x.proto:3: '010' has a leading zero")
        self.refuses("enum E { E_A = 00; }\n", "'00' has a leading zero")
        self.refuses("message A { reserved 1 to 07; }\n", "'07' has a leading zero")
        self.refuses("enum E { E_A = 0; E_B = -010; }\n", "'-010' has a leading zero")

    def test_the_number_zero_parses(self) -> None:
        schema = sut.parse('syntax = "proto3";\npackage a;\nenum E { E_A = 0; }\n', "x.proto")
        self.assertEqual(schema.types["E"].members["E_A"].number, 0)

    def test_enum_values_may_be_named_like_words_of_unsupported_constructs(self) -> None:
        names = ["map", "import", "rpc", "service", "stream", "option", "extend", "group", "required", "optional"]
        body = " ".join(f"{name} = {number};" for number, name in enumerate(names))
        schema = sut.parse(f'syntax = "proto3";\npackage a;\nenum E {{ {body} }}\n', "x.proto")
        self.assertEqual(list(schema.types["E"].members), names)

    def test_an_enum_option_is_refused(self) -> None:
        self.refuses("enum E { option allow_alias = true; E_A = 0; }\n", "unsupported construct 'option'")

    def test_a_service_statement_is_refused(self) -> None:
        self.refuses("service S {}\n", "unsupported statement 'service'")

    def test_a_negative_enum_number_parses(self) -> None:
        schema = sut.parse('syntax = "proto3";\npackage a;\nenum E { E_A = 0; E_B = -2; }\n', "x.proto")
        self.assertEqual(schema.types["E"].members["E_B"].number, -2)

    def test_one_line_forms_parse(self) -> None:
        schema = sut.parse('syntax = "proto3";\npackage a;\nenum E { E_A = 0; E_B = 1; } // note\nmessage M { uint32 a = 1; }\nmessage N {}\n', "x.proto")
        self.assertEqual(schema.types["E"].members["E_B"].number, 1)
        self.assertEqual(sorted(schema.types), ["E", "M", "N"])

    def test_reserved_forms_parse(self) -> None:
        schema = sut.parse('syntax = "proto3";\npackage a;\nmessage M { reserved 2, 5 to 7, 9 to max; reserved "x", "y"; }\n', "x.proto")
        message = schema.types["M"]
        self.assertTrue(message.reserves(6) and message.reserves(100) and not message.reserves(3))
        self.assertEqual(message.reserved_names, {"x", "y"})

    def test_a_message_range_to_max_ends_at_the_largest_field_number(self) -> None:
        message = sut.parse('syntax = "proto3";\npackage a;\nmessage M { reserved 5 to max; }\n', "x.proto").types["M"]
        self.assertTrue(message.reserves(536870911) and not message.reserves(536870912) and not message.reserves(4))

    def test_reserved_forms_of_an_enum_parse(self) -> None:
        text = 'syntax = "proto3";\npackage a;\nenum E { E_A = 0; reserved 5 to max; reserved -3; reserved -9 to -7, 2; reserved "E_OLD"; }\n'
        enum = sut.parse(text, "x.proto").types["E"]
        self.assertTrue(enum.reserves(5) and enum.reserves(2147483647) and not enum.reserves(2147483648))
        self.assertTrue(enum.reserves(-3) and enum.reserves(-8) and enum.reserves(2))
        self.assertFalse(enum.reserves(-4) or enum.reserves(-6) or enum.reserves(4))
        self.assertEqual(enum.reserved_names, {"E_OLD"})

    def test_a_range_that_ends_before_it_starts_is_refused(self) -> None:
        self.refuses("enum E { E_A = 0; reserved -3 to -9; }\n", "a reserved range ends before it starts")


class CommandLineTests(unittest.TestCase):
    def setUp(self) -> None:
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.protocol = Path(temp.name) / "repo with spaces/protocol"
        self.protocol.mkdir(parents=True)
        shutil.copy(SCRIPT, self.protocol / "check_fields.py")
        self.current = self.protocol / "kensa.proto"
        self.baseline = self.protocol / "released.proto"
        self.current.write_text(BASE, encoding="utf-8")

    def run_script(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, "-I", str(self.protocol / "check_fields.py"), *args],
            capture_output=True, text=True, timeout=10, check=False,
        )

    def test_the_script_passes_on_the_repository(self) -> None:
        result = subprocess.run([sys.executable, "-I", str(SCRIPT)], capture_output=True, text=True, timeout=10, check=False)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_no_baseline_passes_with_a_message(self) -> None:
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("nothing to compare", result.stdout)
        self.assertFalse(self.baseline.exists())

    def test_a_malformed_current_file_fails_even_without_a_baseline(self) -> None:
        self.current.write_text(BASE + "/* x */\n", encoding="utf-8")
        result = self.run_script()
        self.assertEqual(result.returncode, 1)
        self.assertIn("kensa.proto:", result.stderr)

    def test_freeze_writes_the_baseline_and_a_check_then_passes(self) -> None:
        self.assertEqual(self.run_script("--freeze").returncode, 0)
        self.assertEqual(self.baseline.read_text(encoding="utf-8"), BASE)
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("keeps all of released.proto", result.stdout)

    def test_freeze_refuses_a_file_that_does_not_parse(self) -> None:
        self.current.write_text("message A {", encoding="utf-8")
        self.assertEqual(self.run_script("--freeze").returncode, 1)
        self.assertFalse(self.baseline.exists())

    def test_a_clean_freeze_replaces_the_baseline_and_leaves_no_temporary_file(self) -> None:
        self.assertEqual(self.run_script("--freeze").returncode, 0)
        changed = BASE.replace("uint32 id = 1;", "uint32 id = 1;\n  bytes extra = 10;")
        self.current.write_text(changed, encoding="utf-8")
        result = self.run_script("--freeze")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("wrote released.proto", result.stdout)
        self.assertEqual(self.baseline.read_text(encoding="utf-8"), changed)
        self.assertEqual(sorted(path.name for path in self.protocol.iterdir()), ["check_fields.py", "kensa.proto", "released.proto"])

    def test_freeze_refuses_a_breaking_change_and_keeps_the_baseline(self) -> None:
        self.run_script("--freeze")
        self.current.write_text(BASE.replace("uint32 id = 1;", "uint64 id = 9;"), encoding="utf-8")
        result = self.run_script("--freeze")
        self.assertEqual(result.returncode, 1)
        self.assertIn("check_fields: field Item.id changed number from 1 to 9", result.stderr)
        self.assertEqual(self.baseline.read_text(encoding="utf-8"), BASE)
        self.assertEqual(sorted(path.name for path in self.protocol.iterdir()), ["check_fields.py", "kensa.proto", "released.proto"])

    def test_freeze_refuses_a_baseline_that_does_not_parse(self) -> None:
        self.baseline.write_text("garbage", encoding="utf-8")
        result = self.run_script("--freeze")
        self.assertEqual(result.returncode, 1)
        self.assertIn("released.proto:", result.stderr)
        self.assertEqual(self.baseline.read_text(encoding="utf-8"), "garbage")

    def test_a_breaking_change_exits_1_with_one_line_per_problem(self) -> None:
        self.run_script("--freeze")
        self.current.write_text(BASE.replace("uint32 id = 1;", "uint64 id = 9;"), encoding="utf-8")
        result = self.run_script()
        self.assertEqual(result.returncode, 1)
        lines = result.stderr.strip().splitlines()
        self.assertEqual(len(lines), 2, lines)
        self.assertTrue(all(line.startswith("check_fields: ") for line in lines))

    def test_a_reserved_removal_and_an_addition_pass(self) -> None:
        self.run_script("--freeze")
        changed = BASE.replace("repeated string tags = 2;", 'reserved 2; reserved "tags"; bool fresh = 5;')
        self.current.write_text(changed, encoding="utf-8")
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_a_malformed_baseline_fails(self) -> None:
        self.baseline.write_text("garbage", encoding="utf-8")
        result = self.run_script()
        self.assertEqual(result.returncode, 1)
        self.assertIn("released.proto:", result.stderr)

    def test_a_usage_error_exits_2(self) -> None:
        result = self.run_script("--thaw")
        self.assertEqual(result.returncode, 2)
        self.assertIn("usage:", result.stderr)

    def test_help_exits_0_with_the_usage_on_stdout(self) -> None:
        for option in ("-h", "--help"):
            with self.subTest(option=option):
                result = self.run_script(option)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("usage:", result.stdout)
                self.assertIn("(no argument)", result.stdout)

    def test_a_missing_kensa_proto_exits_1(self) -> None:
        self.current.unlink()
        result = self.run_script()
        self.assertEqual(result.returncode, 1)
        self.assertIn("cannot read kensa.proto", result.stderr)

    def test_a_missing_kensa_proto_is_no_reason_to_freeze(self) -> None:
        self.current.unlink()
        self.assertEqual(self.run_script("--freeze").returncode, 1)
        self.assertFalse(self.baseline.exists())

    def test_a_dropped_reservation_exits_1(self) -> None:
        self.current.write_text(RESERVING, encoding="utf-8")
        self.run_script("--freeze")
        self.current.write_text(RESERVING.replace(' reserved "old";', ""), encoding="utf-8")
        result = self.run_script()
        self.assertEqual(result.returncode, 1)
        self.assertIn('message Item no longer reserves the name "old"', result.stderr)


if __name__ == "__main__":
    unittest.main()
