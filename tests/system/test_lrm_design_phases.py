"""Design contracts that need multiple editor snapshots or native AST checks."""

import json
import shlex
import subprocess
from pathlib import Path
from queue import Empty

import pytest

from .test_lrm_regressions import connected, decode_sources, open_documents, point, write_sources


CASES = Path(__file__).resolve().parents[1] / "lrm" / "design-language.json"
DIAGNOSTICS = "textDocument/publishDiagnostics"
MISMATCH = "extern module 'leaf' does not match implementation"


def is_diagnostic(event):
    return event.get("method") == DIAGNOSTICS


def test_module_include_diagnostics_refresh_when_owner_opens(my_options, tmp_path):
    sources = {
        "top.sv": 'module top(input logic clk_i);\n`ifdef CHECKS\n'
                  '  `include "checks.sv"\n`endif\nendmodule\n',
        "checks.sv": "assert property (@(posedge clk_i) 1'b1);\n",
    }
    write_sources(tmp_path, sources)
    binary = Path(my_options.binary).resolve()
    header_uri = (tmp_path / "checks.sv").as_uri()
    owner_uri = (tmp_path / "top.sv").as_uri()
    with connected(binary, tmp_path, "utf-16") as client:
        diagnostics = open_documents(client, tmp_path, sources, ["checks.sv"])
        assert any(diag["severity"] == 1 for diag in diagnostics[header_uri])
        # The editor can supply a different first version from the indexed disk text.
        client.notify("textDocument/didOpen", {"textDocument": {
            "uri": owner_uri, "version": 1, "languageId": "systemverilog",
            "text": "`define CHECKS\n" + sources["top.sv"],
        }})
        message, _ = client.wait(
            lambda event: is_diagnostic(event) and event["params"]["uri"] == header_uri
            and not any(diag["severity"] == 1 for diag in event["params"]["diagnostics"])
        )
        assert message["params"]["version"] == 1
        location = point(sources["checks.sv"], sources["checks.sv"].index("clk_i"), "utf-16")
        definitions, _ = client.request("textDocument/definition", {
            "textDocument": {"uri": header_uri}, "position": location,
        })
        assert [link["targetUri"] for link in definitions] == [owner_uri]


@pytest.mark.parametrize("single_unit", [False, True], ids=["separate", "shared"])
@pytest.mark.parametrize("invalid", [False, True], ids=["valid", "mismatch"])
@pytest.mark.parametrize("open_provider", [False, True], ids=["provider-closed", "provider-open"])
def test_extern_filelist_diagnostics_after_edit(my_options, tmp_path, single_unit, invalid, open_provider):
    case_id = "extern-mismatch" if invalid else "extern-wildcard"
    unit = "shared" if single_unit else "separate"
    fixture = next(case for case in json.loads(CASES.read_text(encoding="utf-8"))
                   if case["id"] == f"{case_id}-{unit}-proto-impl-top")
    sources, markers = decode_sources(fixture["files"])
    binary = Path(my_options.binary).resolve()
    uris = {file: (tmp_path / file).as_uri() for file in sources}
    for file, source in sources.items():
        (tmp_path / file).write_text(source, encoding="utf-8")
    (tmp_path / "build.f").write_text("proto.sv\nimpl.sv\ntop.sv\n", encoding="utf-8")
    flags = ["--std", "1800-2023"]
    if single_unit:
        flags.append("--single-unit")
    (tmp_path / ".slang").mkdir()
    (tmp_path / ".slang/server.json").write_text(
        json.dumps({"build": "build.f", "flags": shlex.join(flags)}), encoding="utf-8"
    )

    expected = {uris["proto.sv"]: [MISMATCH]} if invalid else {}
    latest = {}
    with connected(binary, tmp_path, "utf-16") as client:
        def remember(event):
            params = event["params"]
            latest[params["uri"]] = [diagnostic["message"] for diagnostic in params["diagnostics"]
                                     if diagnostic["severity"] == 1]

        def settle():
            # A model can publish several files after its edited-file notification.
            while True:
                try:
                    event, _ = client.wait(is_diagnostic, timeout=0.15)
                except Empty:
                    return
                remember(event)

        if invalid:
            # The build file can publish the mismatch before any didOpen request.
            event, _ = client.wait(lambda event: is_diagnostic(event)
                                   and event["params"]["uri"] == uris["proto.sv"]
                                   and event["params"].get("version") is None)
            remember(event)
            assert latest == expected

        # Open the implementation before its prototype to exercise file-list order.
        opened = ("impl.sv", "proto.sv", "top.sv") if open_provider else ("impl.sv", "top.sv")
        for file in opened:
            client.notify("textDocument/didOpen", {"textDocument": {
                "uri": uris[file], "version": 1, "languageId": "systemverilog", "text": sources[file],
            }})
        event, _ = client.wait(lambda event: is_diagnostic(event)
                               and event["params"]["uri"] == uris["top.sv"]
                               and event["params"].get("version") == 1)
        remember(event)
        if not invalid:
            name, start, _ = markers["port_use"]
            links, _ = client.request("textDocument/definition", {
                "textDocument": {"uri": uris[name]},
                "position": point(sources[name], start, "utf-16"),
            })
            name, first, last = markers["formal"]
            assert [(link["targetUri"], link["targetSelectionRange"]) for link in links] == [
                (uris[name], {"start": point(sources[name], first, "utf-16"),
                              "end": point(sources[name], last, "utf-16")})
            ]
        settle()
        assert {uri: errors for uri, errors in latest.items() if errors} == expected
        client.notify("textDocument/didChange", {
            "textDocument": {"uri": uris["top.sv"], "version": 2},
            "contentChanges": [{"text": sources["top.sv"] + "\n// live edit\n"}],
        })
        event, _ = client.wait(lambda event: is_diagnostic(event)
                               and event["params"]["uri"] == uris["top.sv"]
                               and event["params"].get("version") == 2)
        remember(event)
        settle()
        assert {uri: errors for uri, errors in latest.items() if errors} == expected


def ast_nodes(value):
    if isinstance(value, dict):
        yield value
        for child in value.values():
            yield from ast_nodes(child)
    elif isinstance(value, list):
        for child in value:
            yield from ast_nodes(child)


@pytest.mark.parametrize("filename,case_id,error_limit,terminals", [
    ("design-language.json", "pulse-variant-single-limit", "1", True),
    ("design-language.json", "pulse-global-single-limit", "1", False),
    ("design-language.json", "pulse-fractional-ordered-limits", "1.25", True),
    ("design-binding.json", "pulse-encoded-path", "2", True),
])
def test_pathpulse_terminal_and_limit_binding(my_options, tmp_path, filename, case_id, error_limit, terminals):
    compiler = Path(my_options.binary).resolve().with_name("slang")
    if not compiler.is_file():
        pytest.skip("The separate slang CLI is available in builds with SLANG_SERVER_INCLUDE_SDK_TESTS")
    case = next(case for case in json.loads(CASES.with_name(filename).read_text(encoding="utf-8"))
                if case["id"] == case_id)
    sources, _ = decode_sources(case["files"])
    write_sources(tmp_path, sources)
    subprocess.run([str(compiler), "--quiet", "--std", "1800-2023", "--ast-json", "bound.json",
                    "--ast-json-scope", "timed", "top.sv"],
                   cwd=tmp_path, check=True, capture_output=True, timeout=30)
    ast = json.loads((tmp_path / "bound.json").read_text(encoding="utf-8"))
    name = "PATHPULSE$din$qout" if terminals else "PATHPULSE$"
    pulse = next(node for node in ast_nodes(ast) if node.get("name") == name)
    assert pulse["isPathPulse"]
    assert pulse["rejectLimit"] == "1"
    assert pulse["errorLimit"] == error_limit
    if terminals:
        assert pulse["pathSource"].split(" ", 1)[1] == "din"
        assert pulse["pathDest"].split(" ", 1)[1] == "qout"
    else:
        assert "pathSource" not in pulse and "pathDest" not in pulse
