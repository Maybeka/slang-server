"""Run LRM regression fixtures against the actual editor protocol."""

import json
import re
import shlex
import subprocess
import sys
from contextlib import contextmanager
from pathlib import Path
from queue import Empty
from tempfile import TemporaryDirectory

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "method_scope"))
from protocol import Client, RpcError


FIXTURES = Path(__file__).resolve().parents[1] / "lrm"
MARKER = re.compile(r"«(\w+):([^»]+)»")
CLI_CHECKS = {"oracleMember", "cliErrors", "cliWarnings", "expectedTypes"}


def read_cases(*, compiler_only=False):
    for path in sorted(FIXTURES.glob("*.json")):
        for case in json.loads(path.read_text(encoding="utf-8")):
            if compiler_only and not CLI_CHECKS.intersection(case):
                continue
            name = "-".join([*case["defects"], case["id"]])
            yield pytest.param(case, id=name)


def decode_sources(files):
    sources, markers = {}, {}
    for name, marked in files.items():
        parts, previous, length = [], 0, 0
        for match in MARKER.finditer(marked):
            label, spelling = match.groups()
            assert label not in markers, (name, label)
            length += match.start() - previous
            markers[label] = (name, length, length + len(spelling))
            parts.extend((marked[previous:match.start()], spelling))
            length += len(spelling)
            previous = match.end()
        sources[name] = "".join([*parts, marked[previous:]])
    return sources, markers


def point(text, index, encoding):
    prefix = text[text.rfind("\n", 0, index) + 1:index]
    width = len(prefix.encode("utf-8")) if encoding == "utf-8" else len(prefix.encode("utf-16-le")) // 2
    return {"line": text.count("\n", 0, index), "character": width}


def flatten_symbols(symbols):
    for symbol in symbols:
        yield symbol
        yield from flatten_symbols(symbol.get("children", []))


def symbol_paths(symbols, prefix=()):
    for symbol in symbols:
        yield prefix, symbol
        yield from symbol_paths(symbol.get("children", []), (*prefix, symbol["name"]))


class RegressionClient(Client):
    def __init__(self, binary, root, encoding):
        self.encoding = encoding
        super().__init__(binary, root)

    def request(self, method, params, changes=()):
        if method == "initialize":
            params["capabilities"]["general"] = {"positionEncodings": [self.encoding]}
        response, elapsed = super().request(method, params, changes)
        if method == "initialize":
            assert response["capabilities"].get("positionEncoding", "utf-16") == self.encoding
        return response, elapsed


@contextmanager
def connected(binary, root, encoding):
    # Keep a handle even when the initialize request itself fails.
    client = RegressionClient.__new__(RegressionClient)
    try:
        client.__init__(binary, root, encoding)
        yield client
    except BaseException:
        if hasattr(client, "process"):
            if client.process.poll() is None:
                client.process.kill()
            client.process.wait()
        if hasattr(client, "stderr"):
            client.stderr.close()
        raise
    else:
        client.close()


def markdown(value):
    if isinstance(value, dict):
        return value["value"]
    if isinstance(value, list):
        return "\n".join(map(markdown, value))
    return value or ""


def unordered(items):
    return sorted(json.dumps(item, sort_keys=True) for item in items)


def replace_spans(sources, replacements, markers):
    result = dict(sources)
    for label, replacement in sorted(replacements.items(), key=lambda edit: markers[edit[0]], reverse=True):
        name, first, last = markers[label]
        result[name] = result[name][:first] + replacement + result[name][last:]
    return result


def check_query(client, query, location, sources, markers, compile_edited, encoding):
    uri, span = location(query["at"])
    position = dict(span["start"])
    position["character"] += query.get("characterOffset", 0)
    params = {"textDocument": {"uri": uri}, "position": position}

    def request(method, **extra):
        return client.request(f"textDocument/{method}", {**params, **extra})[0]

    if "definition" in query:
        links = request("definition") or []
        actual = [(link.get("targetUri", link.get("uri")),
                   link.get("targetSelectionRange", link.get("range"))) for link in links]
        assert actual == [location(label) for label in query["definition"]]

    if "references" in query:
        references = request("references", context={
            "includeDeclaration": query.get("includeDeclaration", False),
        }) or []
        actual = [(ref["uri"], ref["range"]) for ref in references]
        assert unordered(actual) == unordered(location(label) for label in query["references"])

    if "hover" in query or "hoverAbsent" in query:
        result = request("hover")
        text = markdown(result["contents"]) if result else ""
        assert all(fragment in text for fragment in query.get("hover", [])), text
        assert all(fragment not in text for fragment in query.get("hoverAbsent", [])), text

    signature_keys = {"signature", "signatureContains", "signaturePattern", "signatureDocContains",
                      "activeParameter", "expectedParameters"}
    if signature_keys & query.keys():
        result = request("signatureHelp") or {}
        options = result.get("signatures", [])
        active = options[result.get("activeSignature", 0)] if options else {}
        label = active.get("label", "")
        if "signature" in query:
            assert label == query["signature"]
        if "signaturePattern" in query:
            assert re.search(query["signaturePattern"], label), label
        assert all(part in label for part in query.get("signatureContains", [])), label
        documentation = markdown(active.get("documentation"))
        assert all(part in documentation for part in query.get("signatureDocContains", [])), documentation
        if "activeParameter" in query:
            assert active.get("activeParameter", result.get("activeParameter")) == query["activeParameter"]
        if "expectedParameters" in query:
            labels = [parameter["label"] for parameter in active.get("parameters", [])]
            actual = [label[value[0]:value[1]] if isinstance(value, list) else value for value in labels]
            assert actual == query["expectedParameters"]

    if "completion" in query:
        result = request("completion", context={"triggerKind": 1}) or []
        items = result["items"] if isinstance(result, dict) else result
        for label, expectation in query["completion"].items():
            matches = [item for item in items if item["label"] == label]
            if expectation is None:
                assert not matches, label
            elif expectation is True:
                assert matches, label
            else:
                expected = expectation if isinstance(expectation, dict) else {"kind": expectation}
                assert any(all(item.get(key) == value for key, value in expected.items())
                           for item in matches), (label, expected, matches)
        if expansion := query.get("compileCompletion"):
            item = next(item for item in items if item["label"] == expansion["label"])
            edit = item["textEdit"]
            file, _, _ = markers[query["at"]]
            source = sources[file]
            text = edit["newText"]
            for token, replacement in expansion.get("replacePlaceholders", {}).items():
                text = text.replace(token, replacement)
            if expansion.get("stripSnippetPlaceholders"):
                text = re.sub(r"\$\{\d+:((?:\\.|[^}])*)\}", r"\1", text)
                text = re.sub(r"(?<!\\)\$\d+", "", text)
                text = re.sub(r"\\([\\$}])", r"\1", text)
            if "insertedText" in expansion:
                assert text == expansion["insertedText"]
            offsets = []
            encoding = client.encoding
            for position in (edit["range"]["start"], edit["range"]["end"]):
                lines = source.split("\n")
                prefix = sum(len(line) + 1 for line in lines[:position["line"]])
                line = lines[position["line"]]
                offset = next(i for i in range(len(line) + 1)
                              if point(line, i, encoding)["character"] == position["character"])
                offsets.append(prefix + offset)
            first, last = offsets
            compile_edited({**sources, file: source[:first] + text + source[last:]})

    if "renameError" in query:
        with pytest.raises(RpcError, match=re.escape(query["renameError"])) as error:
            request("rename", newName=query["newName"])
        assert error.value.code == -32803

    if "edits" in query:
        result = request("rename", newName=query["newName"]) or {}
        changes = result.get("changes", {})
        actual = [(uri, edit["range"], edit["newText"])
                  for uri, edits in changes.items() for edit in edits]
        if not actual and query.get("allowNoEdits"):
            return
        replacements = query["edits"]
        if isinstance(replacements, list):
            replacements = dict.fromkeys(replacements, query["newName"])
        expected = [(*location(label), text) for label, text in replacements.items()]
        assert unordered(actual) == unordered(expected)
        if query.get("compileRename"):
            options = {name: query[f"{name}After"]
                       for name in ("oracleMember", "cliWarnings", "expectedTypes")
                       if f"{name}After" in query}
            compile_edited(replace_spans(sources, replacements, markers), options)

    if "highlights" in query:
        actual = [highlight["range"] for highlight in request("documentHighlight") or []]
        assert unordered(actual) == unordered(location(label)[1] for label in query["highlights"])

    if "inlayHints" in query:
        source = sources[markers[query["at"]][0]]
        result, _ = client.request("textDocument/inlayHint", {"textDocument": {"uri": uri}, "range": {
            "start": {"line": 0, "character": 0},
            "end": point(source, len(source), encoding),
        }})
        actual = [hint["label"] for hint in result or [] if hint["position"] == span["start"]]
        assert actual == query["inlayHints"]

    if "callHierarchy" in query:
        expected = query["callHierarchy"]
        items = request("prepareCallHierarchy") or []

        def identity(item):
            assert 1 <= item["kind"] <= 26, item
            return item["name"], item["uri"], item["selectionRange"]

        assert [identity(item) for item in items] == [(expected["name"], *location(expected["selection"]))]
        for direction, endpoint in [("incoming", "from"), ("outgoing", "to")]:
            if direction not in expected:
                continue
            calls, _ = client.request(f"callHierarchy/{direction}Calls", {"item": items[0]})
            actual = [(identity(call[endpoint]), call["fromRanges"]) for call in calls or []]
            desired = [((call["name"], *location(call["selection"])),
                        [location(marker)[1] for marker in call["ranges"]]) for call in expected[direction]]
            assert unordered(actual) == unordered(desired)


def check_diagnostics(case, notes, uris, location):
    for severity, key in [(1, "errors"), (2, "warnings")]:
        for file, fragments in case.get(key, {}).items():
            messages = [diag["message"] for diag in notes[uris[file]] if diag["severity"] == severity]
            assert len(messages) == len(fragments), messages
            for fragment in fragments:
                matches = [message for message in messages if fragment in message]
                assert matches, (fragment, messages)
                messages.remove(matches[0])

    all_diagnostics = [diag for diagnostics in notes.values() for diag in diagnostics]
    if case.get("expectError"):
        assert any(diag["severity"] == 1 for diag in all_diagnostics), all_diagnostics
    for fragment in case.get("diagnosticAbsent", []):
        assert not any(fragment in diag["message"] for diag in all_diagnostics)
    for file, fragments in case.get("expectedDiagnostics", {}).items():
        diagnostics = notes[uris[file]]
        assert all(any(fragment in diagnostic["message"] for diagnostic in diagnostics)
                   for fragment in fragments), (file, fragments, diagnostics)
    for file, fragments in case.get("forbiddenDiagnostics", {}).items():
        for diagnostic in notes[uris[file]]:
            assert not any(fragment in diagnostic["message"] for fragment in fragments), diagnostic
    for label, anchor in case.get("diagnosticAnchors", {}).items():
        uri, span = location(label)
        if isinstance(anchor, str):
            anchor = {"message": anchor}
        if anchor.get("point"):
            span = {"start": span["start"], "end": span["start"]}
        matches = [diag for diag in notes[uri] if anchor["message"] in diag["message"]]
        assert any(diag["range"] == span and
                   diag["severity"] == anchor.get("severity", diag["severity"])
                   for diag in matches), (label, span, matches)


def ast_objects(root):
    if isinstance(root, dict):
        yield root
        for value in root.values():
            yield from ast_objects(value)
    elif isinstance(root, list):
        for value in root:
            yield from ast_objects(value)


def check_cli(compiler, root, case, entries, flags, markers=None, sources=None):
    diagnostics = root / "compiler-diagnostics.json"
    arguments = [str(compiler), *flags, "--quiet", "--diag-json", diagnostics.name]
    member = case.get("oracleMember")
    expected_types = case.get("expectedTypes")
    if member or expected_types:
        arguments += ["--ast-json", "bound.json", "--ast-json-source-info"]
    if member:
        arguments += ["--ast-json-scope", member.get("typeScope", member["instance"])]
    result = subprocess.run([*arguments, *entries], cwd=root, capture_output=True,
                            text=True, timeout=30)
    expected = case.get("cliErrors", [])
    assert diagnostics.is_file(), (result.returncode, result.stderr, result.stdout)
    reported = json.loads(diagnostics.read_text())
    assert [diagnostic["code"] for diagnostic in reported if diagnostic["severity"] == "error"] == expected
    assert (result.returncode == 0) == (not expected), result.stderr
    if "cliWarnings" in case:
        for code, count in case["cliWarnings"].items():
            assert sum(diag["code"] == code and diag["severity"] == "warning" for diag in reported) == count
    if expected_types:
        ast = json.loads((root / "bound.json").read_text())
        actual = {item["name"]: item["value"].strip('"') for item in ast_objects(ast)
                  if item.get("kind") == "Parameter" and item["name"] in expected_types}
        assert actual == expected_types
    if member:
        ast = json.loads((root / "bound.json").read_text())
        by_address = {str(item["addr"]): item for item in ast_objects(ast) if "addr" in item}

        def instance_body(instance):
            body = instance["body"]
            return by_address[body.partition(" ")[0]] if isinstance(body, str) else body

        bodies = [instance_body(ast)]
        if scope := member.get("typeScope"):
            prefix = scope + "."
            assert member["instance"].startswith(prefix), member
            for instance_name in member["instance"].removeprefix(prefix).split("."):
                instance = next(item for item in bodies[-1]["members"]
                                if item["kind"] == "Instance" and item["name"] == instance_name)
                bodies.append(instance_body(instance))

        entry = next(item for item in bodies[-1]["members"] if item["name"] == member["member"])
        if "typeContains" in member:
            # The serializer links to a type parameter's alias object, while the members
            # array records its TypeParameter symbol. Use the exact lexical spelling in
            # the selected instance and its retained parents if that alias is absent.
            type_parameters = {f"{body['name']}.{item['name']}": item
                               for body in bodies for item in body["members"]
                               if item["kind"] == "TypeParameter"}
            resolved = entry["type"]
            seen = set()
            while isinstance(resolved, str):
                address, _, qualified_name = resolved.partition(" ")
                item = by_address.get(address)
                if item is None and address.isdecimal():
                    item = type_parameters.get(qualified_name)
                if item is None or address in seen:
                    break
                seen.add(address)
                resolved = item.get("target", item.get("type", resolved))
            assert member["typeContains"] in resolved, (entry, resolved)
        if markers is not None and "at" in member:
            file, offset, _ = markers[member["at"]]
            expected = point(sources[file], offset, "utf-8")
            assert (root / entry["source_file"]).resolve() == (root / file).resolve(), entry
            assert entry["source_line"] == expected["line"] + 1, entry
            assert entry["source_column"] == expected["character"] + 1, entry


def write_sources(root, files):
    for name, text in files.items():
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(text.encode("utf-8"))


def write_settings(root, case, entries, flags):
    settings = {"flags": shlex.join(flags), **case.get("settings", {})}
    if case.get("configureBuild", True):
        (root / "build.f").write_text("\n".join(entries) + "\n")
        settings["build"] = "build.f"
    (root / ".slang").mkdir()
    (root / ".slang/server.json").write_text(json.dumps(settings))


def open_documents(client, root, sources, opened, settle=False):
    notes = {}
    for name in opened:
        uri = (root / name).as_uri()
        client.notify("textDocument/didOpen", {"textDocument": {
            "uri": uri, "version": 1, "languageId": "systemverilog", "text": sources[name],
        }})
        result, _ = client.wait(lambda entry: entry.get("method") == "textDocument/publishDiagnostics"
                                and entry["params"]["uri"] == uri)
        notes[uri] = result["params"]["diagnostics"]
    if settle:
        while True:
            try:
                result, _ = client.wait(
                    lambda entry: entry.get("method") == "textDocument/publishDiagnostics"
                    and entry["params"]["uri"] in notes, timeout=0.08,
                )
            except Empty:
                break
            notes[result["params"]["uri"]] = result["params"]["diagnostics"]
    return notes


def build_inputs(case, sources):
    entries = case.get("entries", list(sources))
    flags = list(case.get("flags", []))
    editions = [index for index, flag in enumerate(flags)
                if flag == "--std" or flag.startswith("--std=")]
    assert len(editions) <= 1, flags
    if editions:
        index = editions[0]
        flag = flags[index]
        selected = flag.partition("=")[2] if "=" in flag else flags[index + 1]
        assert case.get("standard", selected) == selected, (case.get("standard"), flags)
    else:
        if (standard := case.get("standard", "1800-2023")) is not None:
            flags[:0] = ["--std", standard]
    if case.get("singleUnit", True):
        flags.insert(0, "--single-unit")
    return entries, flags


@pytest.mark.parametrize("case", list(read_cases(compiler_only=True)))
def test_lrm_compiler_oracle(my_options, tmp_path, case):
    compiler = Path(my_options.binary).resolve().with_name("slang")
    if not compiler.is_file():
        pytest.skip("The separate slang CLI is available in builds with SLANG_SERVER_INCLUDE_SDK_TESTS")
    sources, markers = decode_sources(case["files"])
    write_sources(tmp_path, sources)
    entries, flags = build_inputs(case, sources)
    check_cli(compiler, tmp_path, case, entries, flags, markers, sources)


@pytest.mark.parametrize("case", list(read_cases()))
def test_lrm_regression(my_options, tmp_path, case):
    binary = Path(my_options.binary).resolve()
    sources, markers = decode_sources(case["files"])
    encoding = case.get("positionEncoding", "utf-16")
    uris = {name: (tmp_path / name).as_uri() for name in sources}

    def location(label):
        name, first, last = markers[label]
        return uris[name], {"start": point(sources[name], first, encoding),
                            "end": point(sources[name], last, encoding)}

    write_sources(tmp_path, sources)
    entries, flags = build_inputs(case, sources)
    write_settings(tmp_path, case, entries, flags)
    opened = case.get("open", list(sources))

    def compile_edited(files, options=None):
        with TemporaryDirectory(dir=tmp_path) as directory:
            root = Path(directory)
            write_sources(root, files)
            compiler = binary.with_name("slang")
            if compiler.is_file():
                check_cli(compiler, root, options or {}, entries, flags)
                return
            write_settings(root, case, entries, flags)
            with connected(binary, root, encoding) as edited_client:
                diagnostics = open_documents(edited_client, root, files, opened)
                errors = [diag for notes in diagnostics.values() for diag in notes if diag["severity"] == 1]
                assert not errors, errors

    with connected(binary, tmp_path, encoding) as client:
        notes = open_documents(client, tmp_path, sources, opened, case.get("settleDiagnostics", False))
        check_diagnostics(case, notes, uris, location)
        links = {}
        for expected in case.get("documentLinks", []):
            uri, span = location(expected["at"])
            if uri not in links:
                response, _ = client.request("textDocument/documentLink", {"textDocument": {"uri": uri}})
                links[uri] = response or []
            target = (tmp_path / expected["target"]).as_uri()
            assert any(link["range"] == span and link.get("target") == target for link in links[uri]), links[uri]
        outlines = {}

        def outline(uri):
            if uri not in outlines:
                response, _ = client.request("textDocument/documentSymbol", {"textDocument": {"uri": uri}})
                outlines[uri] = response or []
            return outlines[uri]

        for field, present in [("outlineDeclarations", True), ("outlineAbsent", False)]:
            for label in case.get(field, []):
                uri, span = location(label)
                file, first, last = markers[label]
                spelling = sources[file][first:last]
                matches = [symbol for symbol in flatten_symbols(outline(uri)) if symbol["name"] == spelling]
                if present:
                    assert any(symbol["selectionRange"] == span for symbol in matches), (label, matches)
                else:
                    assert not matches, (label, matches)
        for label, parent in case.get("outlineParents", {}).items():
            uri, span = location(label)
            matches = [ancestors for ancestors, symbol in symbol_paths(outline(uri))
                       if symbol["selectionRange"] == span]
            assert any(ancestors and ancestors[-1] == parent for ancestors in matches), (label, matches)
        for query in case.get("queries", []):
            try:
                check_query(client, query, location, sources, markers, compile_edited, encoding)
            except AssertionError as error:
                error.add_note(f"Fixture query at {query['at']}: {query}")
                raise
