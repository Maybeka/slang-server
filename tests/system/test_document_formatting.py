# SPDX-License-Identifier: MIT
from pathlib import Path

import pytest

from tests.method_scope.protocol import Client


def apply_edits(source, edits):
    # The protocol client's default position encoding is UTF-16.
    data = bytearray(source.encode("utf-16-le"))
    starts = [0]
    for line in source.splitlines(keepends=True):
        starts.append(starts[-1] + len(line.encode("utf-16-le")))

    def offset(position):
        return starts[position["line"]] + 2 * position["character"]

    last = len(data)
    for edit in reversed(edits):
        start = offset(edit["range"]["start"])
        end = offset(edit["range"]["end"])
        assert 0 <= start <= end <= last
        data[start:end] = edit["newText"].encode("utf-16-le")
        last = start
    return data.decode("utf-16-le")


class FormattingClient(Client):
    def request(self, method, params, changes=()):
        result = super().request(method, params, changes)
        if method == "initialize":
            assert result[0]["capabilities"]["documentFormattingProvider"] is True
        return result


@pytest.fixture
def formatter(tmp_path, my_options):
    root = tmp_path.resolve()
    path = root / "top.sv"
    doc = {"uri": path.as_uri()}
    client = FormattingClient(Path(my_options.binary).resolve(), root)
    version = 0

    def format_text(text, **options):
        nonlocal version
        version += 1
        if version == 1:
            client.notify("textDocument/didOpen", {"textDocument": {
                **doc, "version": version, "languageId": "systemverilog", "text": text,
            }})
        else:
            client.notify("textDocument/didChange", {
                "textDocument": {**doc, "version": version}, "contentChanges": [{"text": text}],
            })
        edits, _ = client.request("textDocument/formatting", {
            "textDocument": doc, "options": {"tabSize": 2, "insertSpaces": True, **options},
        })
        return apply_edits(text, edits), edits

    try:
        yield format_text
    finally:
        client.close()


def test_formats_physical_code_and_preserves_macro_spelling(formatter):
    source = (
        "`define VALUE(X) (X) \\\n"
        "    + 1\n"
        "module top;\n"
        "int a=1;\n"
        "`ifdef UNDEFINED\n"
        "    int untouched       = 2;\n"
        "`else\n"
        "int b=`VALUE(\n"
        "   1+  3\n"
        " );\n"
        "`endif\n"
        "initial begin\n"
        "if(a==1) begin\n"
        '   $display("macro `TEXT 😀",a);\n'
        "end\n"
        "end\n"
        "endmodule\n"
    )
    text, edits = formatter(source)
    assert text == (
        "`define VALUE(X) (X) \\\n"
        "    + 1\n"
        "module top;\n"
        "  int a = 1;\n"
        "`ifdef UNDEFINED\n"
        "    int untouched       = 2;\n"
        "`else\n"
        "int b=`VALUE(\n"
        "   1+  3\n"
        " );\n"
        "`endif\n"
        "  initial begin\n"
        "    if (a == 1) begin\n"
        '      $display("macro `TEXT 😀", a);\n'
        "    end\n"
        "  end\n"
        "endmodule\n"
    )
    assert edits
    assert formatter(text) == (text, [])


def test_deep_syntax_tree_has_no_formatter_depth_cutoff(formatter):
    expression = "a|" * 1200 + "b"
    source = f"module top;\nwire value={expression};\nendmodule\n"
    text, edits = formatter(source)
    assert edits
    assert text == f"module top;\n  wire value = {expression.replace('|', ' | ')};\nendmodule\n"
    assert formatter(text) == (text, [])


def test_formats_unsaved_crlf_text_with_tabs(formatter):
    source = "module top;\r\nint a=1;  \r\nendmodule"
    text, edits = formatter(source, insertSpaces=False, trimTrailingWhitespace=True,
                            insertFinalNewline=True)
    assert edits
    assert text == "module top;\r\n\tint a = 1;\r\nendmodule\r\n"
    assert formatter(text, insertSpaces=False, trimTrailingWhitespace=True,
                     insertFinalNewline=True) == (text, [])


def test_formats_each_editor_snapshot_of_a_symlink(tmp_path, my_options):
    root = tmp_path.resolve()
    first = "module top;\nint v=1;\nendmodule\n"
    second = "module top;\nint v=2;\nint other=3;\nendmodule\n"
    canonical = root / "top.sv"
    canonical.write_text(first)
    alias = root / "alias.sv"
    alias.symlink_to(canonical.name)
    client = FormattingClient(Path(my_options.binary).resolve(), root)
    try:
        for path in (canonical, alias):
            client.notify("textDocument/didOpen", {"textDocument": {
                "uri": path.as_uri(), "version": 1, "languageId": "systemverilog", "text": first,
            }})
        client.notify("textDocument/didChange", {
            "textDocument": {"uri": alias.as_uri(), "version": 2},
            "contentChanges": [{"text": second}],
        })
        for path, source in ((canonical, first), (alias, second)):
            edits, _ = client.request("textDocument/formatting", {
                "textDocument": {"uri": path.as_uri()},
                "options": {"tabSize": 2, "insertSpaces": True},
            })
            expected = source.replace("\nint ", "\n  int ").replace("=", " = ")
            assert apply_edits(source, edits) == expected
    finally:
        client.close()


def test_trims_extra_final_newlines_and_preserves_escaped_identifiers(formatter):
    source = "module top;\nwire \\escaped_name ;\nendmodule\n\n\n"
    text, edits = formatter(source, trimFinalNewlines=True)
    assert edits
    assert text == "module top;\n  wire \\escaped_name ;\nendmodule\n"
    assert formatter(text, trimFinalNewlines=True) == (text, [])
