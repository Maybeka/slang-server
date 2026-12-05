"""Protocol sequencing regressions for lexical contexts and source coordinates."""

import json
import re
import subprocess
from pathlib import Path

import pytest

from .test_lrm_regressions import connected, point


def configure(root, entries, flags="--single-unit --std 1800-2023"):
    (root / ".slang").mkdir()
    (root / "build.f").write_text("\n".join(entries) + "\n")
    (root / ".slang/server.json").write_text(json.dumps({"build": "build.f", "flags": flags}))


def open_source(client, path, source):
    uri = path.as_uri()
    client.notify("textDocument/didOpen", {"textDocument": {
        "uri": uri, "version": 1, "languageId": "systemverilog", "text": source,
    }})
    return {"uri": uri}


def diagnostics(client, document, version):
    message, _ = client.wait(lambda event: event.get("method") == "textDocument/publishDiagnostics"
                             and event["params"]["uri"] == document["uri"]
                             and event["params"].get("version") == version)
    return [note for note in message["params"]["diagnostics"] if note["severity"] == 1]


@pytest.mark.parametrize("encoding", ["utf-16", "utf-8"])
def test_L01_signature_position_past_eol(my_options, tmp_path, encoding):
    source = ("module top;\n function int foo(input int k); return k; endfunction\n"
              " initial begin\n  foo(\n     1);\n end\nendmodule\n")
    path = tmp_path / "top.sv"
    configure(tmp_path, [path.name])
    path.write_text(source)
    with connected(Path(my_options.binary).resolve(), tmp_path, encoding) as client:
        doc = open_source(client, path, source)
        assert not diagnostics(client, doc, 1)
        signatures = [client.request("textDocument/signatureHelp", {
            "textDocument": doc, "position": {"line": 3, "character": column},
        })[0] for column in (6, 100, 2_147_483_647)]
        expected = signatures[0]
        assert expected["signatures"][0]["label"] == "function int foo(input int k)"
        assert expected["activeParameter"] == 0
        assert signatures == [expected, expected, expected]


@pytest.mark.parametrize("encoding", ["utf-16", "utf-8"])
def test_L01_multibyte_incremental_diagnostic_range(my_options, tmp_path, encoding):
    source = ("module top;\r\n  int declared;\r\n  initial begin\r\n"
              "    $display(/*汉🙂*/ declared);\r\n  end\r\nendmodule\r\n")
    first = source.rindex("declared")
    path = tmp_path / "top.sv"
    configure(tmp_path, [path.name])
    path.write_bytes(source.encode("utf-8"))

    def span(text, length):
        return {"start": point(text, first, encoding),
                "end": point(text, first + length, encoding)}

    with connected(Path(my_options.binary).resolve(), tmp_path, encoding) as client:
        doc = open_source(client, path, source)
        assert not diagnostics(client, doc, 1)
        changed = source[:first] + "missing_name" + source[first + len("declared"):]
        for version, text, edit_range in [
            (2, "missing_name", span(source, len("declared"))),
            (3, "declared", span(changed, len("missing_name"))),
        ]:
            client.notify("textDocument/didChange", {
                "textDocument": {**doc, "version": version},
                "contentChanges": [{"range": edit_range, "text": text}],
            })
            errors = diagnostics(client, doc, version)
            if version == 2:
                assert len(errors) == 1
                assert "undeclared identifier 'missing_name'" in errors[0]["message"]
                assert errors[0]["range"] == span(changed, len("missing_name"))
            else:
                assert not errors


def test_L02_hierarchy_paths_round_trip_through_code_lens(my_options, tmp_path):
    leaf = "module leaf #(parameter int W=2); logic [W-1:0] value; endmodule\n"
    top = ("module top;\n  leaf #(4) normal ();\n  leaf #(11) \\module ();\n"
           "  leaf #(13) \\punct.dot ();\n  leaf #(17) \\bank[0] ();\n"
           "  leaf #(19) bank [1:0] ();\n  if (1) begin : punct\n"
           "    leaf #(23) dot ();\n  end\nendmodule\n")
    package = "package \\interface ; localparam int WIDTH = 7; endpackage\n"
    expected = {
        "top.normal": (4, 1, 12),
        "top.\\module ": (11, 2, 13),
        "top.\\punct.dot ": (13, 3, 13),
        "top.\\bank[0] ": (17, 4, 13),
        "top.bank[0]": (19, 5, 13),
        "top.bank[1]": (19, 5, 13),
        "top.punct.dot": (23, 7, 15),
    }
    files = {"leaf.sv": leaf, "top.sv": top, "package.sv": package}
    configure(tmp_path, files)
    for name, source in files.items():
        (tmp_path / name).write_text(source)

    with connected(Path(my_options.binary).resolve(), tmp_path, "utf-16") as client:
        doc = open_source(client, tmp_path / "leaf.sv", leaf)
        assert not diagnostics(client, doc, 1)

        def command(name, arg):
            return client.request("workspace/executeCommand", {
                "command": "slang." + name, "arguments": [arg],
            })[0]

        lenses, _ = client.request("textDocument/codeLens", {"textDocument": doc})
        picker = next(lens["command"] for lens in lenses
                      if lens["command"]["command"] == "slang.quickPick")
        values = picker["arguments"][0]["items"]
        assert picker["arguments"][0]["onSelectCommand"] == "slang.activateInstance"
        assert {item["value"]["hierPath"] for item in values} == set(expected)
        search = command("searchHierarchy", "")
        paths = {item["path"] for item in search["matches"]}
        assert set(expected) <= paths
        assert {"top.\\punct.dot .value", "top.punct.dot.value", "top.bank[0].value",
                "top.\\bank[0] .value"} <= paths
        assert command("getScopes", "\\interface ")[-1]["path"] == "\\interface "

        for item in values:
            value = item["value"]
            path = value["hierPath"]
            width, line, column = expected[path]
            assert command("activateInstance", value) is True
            assert command("getScopes", path)[-1]["path"] == path
            selected = command("getActiveInstance", "leaf")
            assert selected["instPath"] == path
            assert selected["instLoc"]["uri"] == (tmp_path / "top.sv").as_uri()
            assert selected["instLoc"]["range"]["start"] == {"line": line, "character": column}
            hovering, _ = client.request("textDocument/hover", {
                "textDocument": doc, "position": point(leaf, leaf.index("value"), "utf-16"),
            })
            assert f"logic[{width-1}:0]" in hovering["contents"]["value"]


def test_L09_keyword_mapping_examples_are_executable(my_options, tmp_path):
    compiler = Path(my_options.binary).resolve().with_name("slang")
    help_text = subprocess.run([str(compiler), "--help"], cwd=tmp_path, check=True,
                               capture_output=True, text=True, timeout=30).stdout
    patterns = re.findall(r"'(1364-2005\+[^']+)'", help_text)
    assert patterns == ["1364-2005+*.v,*.vh", "1364-2005+...*.v,...*.vh"]
    ancient = "module legacy; reg logic; initial $display(logic); endmodule\n"
    sources = ("legacy.v", "headers/legacy.vh")
    (tmp_path / "headers").mkdir()
    for name in sources:
        (tmp_path / name).write_text(ancient)
    (tmp_path / "modern.sv").write_text("module modern; logic word; endmodule\n")

    for pattern, legacy in zip(patterns, sources):
        subprocess.run([str(compiler), "--quiet", "--map-keyword-version", pattern,
                        legacy, "modern.sv"], cwd=tmp_path, check=True, timeout=30)


@pytest.mark.parametrize("configured", [True, False])
def test_L08_keyword_directive_diagnostics_follow_edits(my_options, tmp_path, configured):
    source = '`begin_keywords "1364-1995"\nmodule top; endmodule\n'
    (tmp_path / "top.sv").write_text(source)
    if configured:
        configure(tmp_path, ["top.sv"])
    with connected(Path(my_options.binary).resolve(), tmp_path, "utf-16") as client:
        doc = open_source(client, tmp_path / "top.sv", source)
        for version, current in [(1, None), (2, source + "`end_keywords\n"), (3, source)]:
            if current is not None:
                client.notify("textDocument/didChange", {
                    "textDocument": {**doc, "version": version},
                    "contentChanges": [{"text": current}],
                })
            errors = diagnostics(client, doc, version)
            if version == 2:
                assert not errors
            else:
                assert len(errors) == 1
                assert "missing `end_keywords directive" in errors[0]["message"]
                assert errors[0]["range"] == {
                    "start": {"line": 0, "character": 0},
                    "end": {"line": 0, "character": len("`begin_keywords")},
                }
