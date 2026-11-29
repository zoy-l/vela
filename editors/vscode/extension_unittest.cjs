"use strict";

const assert = require("node:assert/strict");
const fs = require("node:fs");
const os = require("node:os");
const path = require("node:path");
const vm = require("node:vm");
const { pathToFileURL } = require("node:url");
const { test } = require("node:test");

const mock = {
  workspace: { textDocuments: [] },
  Uri: { parse: value => ({ toString: () => value }) },
  Range: class { constructor(...values) { this.values = values; } },
  WorkspaceEdit: class {
    constructor() { this.replacements = []; }
    replace(uri, range, newText) { this.replacements.push({ uri, range, newText }); }
  },
  Diagnostic: class { constructor(range, message, severity) { Object.assign(this, { range, message, severity }); } },
  CompletionItem: class { constructor(label, kind) { Object.assign(this, { label, kind }); } },
  Location: class { constructor(uri, range) { Object.assign(this, { uri, range }); } },
  MarkdownString: class { constructor(value) { this.value = value; this.isTrusted = false; } },
  Hover: class { constructor(contents, range) { Object.assign(this, { contents, range }); } },
  SemanticTokensLegend: class { constructor(tokenTypes, tokenModifiers) { Object.assign(this, { tokenTypes, tokenModifiers }); } },
  SemanticTokens: class { constructor(data) { this.data = data; } },
  DocumentLink: class { constructor(range, target) { Object.assign(this, { range, target }); } },
  EventEmitter: class {
    constructor() { this.listeners = []; this.event = listener => {
      this.listeners.push(listener); return { dispose: () => { this.listeners = this.listeners.filter(item => item !== listener); } };
    }; }
    fire() { for (const listener of this.listeners) listener(); }
    dispose() { this.listeners = []; }
  },
  DiagnosticSeverity: { Error: 0, Warning: 1 },
  DiagnosticTag: { Unnecessary: 1 }
};
const source = fs.readFileSync(path.join(__dirname, "extension.js"), "utf8");
const { ByteQueue, Connection, registerSymbolProviders, runFile } = vm.runInNewContext(`${source}\n({ ByteQueue, Connection, registerSymbolProviders, runFile });`, {
  require: name => name === "vscode" ? mock : require(name), module: { exports: {} },
  Buffer, process, setTimeout, clearTimeout
});

test("Run File saves edits and launches the configured executable without shell quoting", async context => {
  const originalWorkspace = mock.workspace;
  context.after(() => { mock.workspace = originalWorkspace; });
  const folder = { uri: { fsPath: path.join(os.tmpdir(), "Vela workspace") } };
  const file = path.join(folder.uri.fsPath, "run $shell; 中文.vela");
  let saved = false;
  const document = { languageId: "vela", uri: { scheme: "file", fsPath: file }, isDirty: true,
    async save() { saved = true; return true; } };
  mock.workspace = {
    workspaceFolders: [folder], getWorkspaceFolder: () => folder,
    getConfiguration: () => ({ get: () => path.join("bin", "vela runner") })
  };
  const errors = [];
  mock.window = { activeTextEditor: { document }, showErrorMessage: async message => errors.push(message) };
  mock.TaskScope = { Workspace: 2 };
  mock.TaskRevealKind = { Always: 1 };
  mock.TaskPanelKind = { Dedicated: 2 };
  mock.Task = class {
    constructor(definition, scope, name, source, execution, problemMatchers) {
      Object.assign(this, { definition, scope, name, source, execution, problemMatchers });
    }
  };
  mock.ProcessExecution = class {
    constructor(process, args, options) { Object.assign(this, { process, args, options }); }
  };
  const tasks = [];
  const execution = { terminate() {} };
  mock.tasks = { async executeTask(task) {
    assert.ok(saved, "the disk entry must contain current edits before launching");
    tasks.push(task);
    return execution;
  } };
  assert.equal(await runFile(), execution);
  const task = tasks[0];
  assert.equal(task.execution.process, path.join(folder.uri.fsPath, "bin", "vela runner"));
  assert.deepEqual(Array.from(task.execution.args), ["run", file]);
  assert.equal(task.execution.options.cwd, folder.uri.fsPath);
  assert.equal(task.scope, folder);

  document.save = async () => false;
  assert.equal(await runFile(), undefined);
  assert.equal(tasks.length, 1, "cancelling a save must not run stale disk contents");
  document.isDirty = false;
  mock.workspace.workspaceFolders = undefined;
  assert.equal(await runFile(), undefined);
  assert.match(errors.pop(), /workspace folder/);
  assert.equal(tasks.length, 1);
  mock.workspace.workspaceFolders = [folder];
  mock.workspace.getConfiguration = () => ({ get: () => path.join(folder.uri.fsPath, "vela") });
  mock.workspace.getWorkspaceFolder = () => undefined;
  assert.equal(await runFile(), execution);
  assert.equal(tasks[1].scope, mock.TaskScope.Workspace);
  assert.equal(tasks[1].execution.options.cwd, path.dirname(file));
  mock.window.activeTextEditor = undefined;
  assert.equal(await runFile(), undefined);
  assert.match(errors.pop(), /saved Vela file/);
  assert.equal(tasks.length, 2);
});

test("byte queue preserves fragmented UTF-8 and releases consumed chunks", () => {
  const queue = new ByteQueue();
  const expected = Buffer.from("中文😀 and bytes", "utf8");
  for (const byte of expected) queue.push(Buffer.from([byte]));
  assert.deepEqual(queue.peek(expected.length), expected);
  assert.equal(queue.size, expected.length);
  assert.deepEqual(queue.read(expected.length), expected);
  assert.equal(queue.size, 0);
  assert.equal(queue.chunks.length, 0);
  queue.push(Buffer.from("next"));
  assert.equal(queue.read(2).toString(), "ne");
  queue.push(Buffer.from(" time"));
  assert.equal(queue.read(queue.size).toString(), "xt time");
});

test("client decodes byte-at-a-time headers and multiple Unicode frames", () => {
  const client = Object.create(Connection.prototype);
  client.queue = new ByteQueue();
  client.length = null;
  const messages = [];
  client.dispatch = message => messages.push(message);
  const expected = [{ text: "你好😀" }, { id: 2, result: [] }];
  const frames = expected.map(message => {
    const body = Buffer.from(JSON.stringify(message));
    return Buffer.concat([Buffer.from(`Content-Length: ${body.length}\r\n\r\n`), body]);
  });
  for (const byte of Buffer.concat(frames)) client.receive(Buffer.from([byte]));
  assert.equal(JSON.stringify(messages), JSON.stringify(expected));
  assert.equal(client.queue.size, 0);
  assert.throws(() => client.receive(Buffer.from("Content-Length: 67108865\r\n\r\n")), /Oversized/);
});

test("extension connection initializes, formats, publishes diagnostics and shuts down", { timeout: 10000 }, async context => {
  const root = path.resolve(__dirname, "../..");
  const executable = process.env.VELA_TEST_EXECUTABLE || path.join(root, "out", "debug", process.platform === "win32" ? "vela.exe" : "vela");
  const directory = fs.realpathSync(fs.mkdtempSync(path.join(os.tmpdir(), "vela-editor-")));
  const uri = pathToFileURL(path.join(directory, "你好.vela")).toString();
  const logs = [];
  const diagnostics = new Map();
  const connection = new Connection(executable, root, {
    append: text => logs.push(text), appendLine: text => logs.push(text)
  }, { set: (key, value) => diagnostics.set(key.toString(), value) });
  context.after(async () => { await connection.stop(); fs.rmSync(directory, { recursive: true, force: true }); });
  const capabilities = await connection.ready;
  assert.ok(capabilities.semanticTokensProvider.legend.tokenTypes.includes("keyword"));
  assert.ok(capabilities.semanticTokensProvider.legend.tokenTypes.includes("property"));
  assert.ok(capabilities.semanticTokensProvider.legend.tokenModifiers.includes("readonly"));
  connection.notify("textDocument/didOpen", { textDocument: {
    uri, version: 1, languageId: "vela", text: "func main():int{return 42;}"
  }});
  const first = await connection.request("textDocument/formatting", { textDocument: { uri }, options: {} });
  assert.equal(first[0].newText, "func main(): int {\n  return 42;\n}\n");
  assert.equal(diagnostics.get(uri).length, 0);
  connection.notify("textDocument/didChange", { textDocument: { uri, version: 2 }, contentChanges: [
    { text: 'func main(): int { const label = "中文😀"; return true; }' }
  ]});
  await connection.request("textDocument/formatting", { textDocument: { uri } });
  assert.equal(diagnostics.get(uri).length, 1);
  assert.match(diagnostics.get(uri)[0].message, /return/);
  assert.equal(diagnostics.get(uri)[0].severity, mock.DiagnosticSeverity.Error);
  const text = "func answer(): int { return 42; }\nfunc main(): int { return answer(); }";
  connection.notify("textDocument/didChange", { textDocument: { uri, version: 3 }, contentChanges: [{ text }] });
  const completions = await connection.request("textDocument/completion", {
    textDocument: { uri }, position: { line: 1, character: 26 }
  });
  assert.ok(completions.some(item => item.label === "answer"));
  const target = await connection.request("textDocument/definition", {
    textDocument: { uri }, position: { line: 1, character: 26 }
  });
  assert.equal(target.uri, uri);
  assert.equal(target.range.start.line, 0);
  assert.equal(target.range.start.character, 5);
  assert.equal(logs.length, 0);
});

test("diagnostics preserve protocol warning severity, codes, ranges and unnecessary tags", () => {
  const uri = "file:///unused.vela";
  const published = new Map();
  const connection = Object.create(Connection.prototype);
  connection.diagnostics = { set: (key, value) => published.set(key.toString(), value) };
  connection.dispatch({
    method: "textDocument/publishDiagnostics",
    params: { uri, diagnostics: [{
      range: { start: { line: 1, character: 12 }, end: { line: 1, character: 17 } },
      severity: 2, source: "vela", code: "unused_parameter", tags: [1],
      message: "parameter 'value' is never read"
    }] }
  });
  const [diagnostic] = published.get(uri);
  assert.equal(diagnostic.severity, mock.DiagnosticSeverity.Warning);
  assert.equal(diagnostic.source, "vela");
  assert.equal(diagnostic.code, "unused_parameter");
  assert.deepEqual(diagnostic.range.values, [1, 12, 1, 17]);
  assert.deepEqual(diagnostic.tags, [mock.DiagnosticTag.Unnecessary]);
});

test("VS Code symbol providers synchronize text, map protocol results and discard stale replies", async testContext => {
  const originalDocuments = mock.workspace.textDocuments;
  testContext.after(() => { mock.workspace.textDocuments = originalDocuments; });
  const providers = {};
  const protocolLegend = { tokenTypes: ["property", "keyword", "variable"], tokenModifiers: ["readonly", "declaration"] };
  const protocolTokens = [0, 0, 6, 1, 0, 0, 7, 4, 0, 1];
  mock.languages = {
    registerDocumentSemanticTokensProvider(selector, provider, legend) {
      assert.equal(selector.language, "vela");
      assert.deepEqual(Array.from(legend.tokenTypes), protocolLegend.tokenTypes);
      assert.deepEqual(Array.from(legend.tokenModifiers), protocolLegend.tokenModifiers);
      providers.semantic = provider;
      return { dispose() {} };
    },
    registerDocumentLinkProvider(selector, provider) {
      assert.equal(selector.language, "vela");
      providers.links = provider;
      return { dispose() {} };
    },
    registerCompletionItemProvider(selector, provider, ...triggers) {
      assert.equal(selector.language, "vela");
      assert.deepEqual(triggers, [".", "(", ","]);
      providers.completion = provider;
      return { dispose() {} };
    },
    registerRenameProvider(selector, provider) {
      assert.equal(selector.language, "vela");
      providers.rename = provider;
      return { dispose() {} };
    },
    registerDefinitionProvider(selector, provider) {
      assert.equal(selector.scheme, "file");
      providers.definition = provider;
      return { dispose() {} };
    },
    registerReferenceProvider(selector, provider) {
      assert.equal(selector.language, "vela");
      providers.references = provider;
      return { dispose() {} };
    },
    registerDocumentFormattingEditProvider(selector, provider) {
      providers.formatting = provider;
      return { dispose() {} };
    },
    registerHoverProvider(selector, provider) {
      assert.equal(selector.language, "vela");
      providers.hover = provider;
      return { dispose() {} };
    }
  };
  mock.EndOfLine = { LF: 1, CRLF: 2 };
  mock.TextEdit = class {
    constructor(range, newText) { Object.assign(this, { range, newText }); }
    static setEndOfLine(newEol) { return { newEol }; }
  };
  const document = { uri: { toString: () => "file:///test.vela" }, version: 1,
    isClosed: false, eol: mock.EndOfLine.CRLF };
  const token = { isCancellationRequested: false };
  const position = { line: 2, character: 5 };
  const events = [];
  const range = { start: { line: 2, character: 3 }, end: { line: 2, character: 7 } };
  let stale = false;
  let staleDocument = document;
  const client = { async request(method, params, cancellation) {
    events.push(method);
    assert.equal(cancellation, token);
    if (stale) staleDocument.version++;
    if (method.endsWith("semanticTokens/full")) {
      assert.equal(params.textDocument.uri, "file:///test.vela");
      return { data: protocolTokens };
    }
    if (method.endsWith("documentLink")) {
      assert.equal(params.textDocument.uri, "file:///test.vela");
      assert.equal(params.position, undefined);
      return [{ target: "file:///library.vela", range, tooltip: "Open imported Vela module" }];
    }
    if (method.endsWith("/formatting")) {
      assert.equal(params.options.tabSize, 2);
      return [{ range, newText: "formatted" }];
    }
    assert.equal(params.position.line, 2);
    assert.equal(params.position.character, 5);
    if (method.endsWith("prepareRename")) return range;
    if (method.endsWith("references")) {
      assert.equal(params.context.includeDeclaration, false);
      return [{ uri: "file:///library.vela", range }];
    }
    if (method.endsWith("/rename")) {
      assert.equal(params.newName, "Element");
      return { changes: { "file:///test.vela": [{ range, newText: params.newName }] } };
    }
    if (method.endsWith("hover")) return { contents: { kind: "markdown", value: "```vela\nvalue: int\n```" }, range };
    return method.endsWith("completion")
      ? [{ label: "value:", kind: 5, detail: "value: int", sortText: "0value:",
          documentation: { kind: "markdown", value: "The initial value." }, textEdit: { range, newText: "value: " } }]
      : { uri: "file:///library.vela", range };
  }};
  const context = { subscriptions: [] };
  const refreshLinks = registerSymbolProviders(context, client, async () => { events.push("flush"); }, protocolLegend);
  assert.equal(context.subscriptions.length, 10);
  const completions = await providers.completion.provideCompletionItems(document, position, token);
  assert.equal(completions[0].label, "value:");
  assert.equal(completions[0].kind, 4);
  assert.equal(completions[0].insertText, "value: ");
  assert.equal(completions[0].sortText, "0value:");
  assert.equal(completions[0].documentation.value, "The initial value.");
  assert.deepEqual(completions[0].range.values, [2, 3, 2, 7]);
  const target = await providers.definition.provideDefinition(document, position, token);
  assert.equal(target.uri.toString(), "file:///library.vela");
  assert.deepEqual(events, ["flush", "textDocument/completion", "flush", "textDocument/definition"]);
  const references = await providers.references.provideReferences(document, position, { includeDeclaration: false }, token);
  assert.equal(references[0].uri.toString(), "file:///library.vela");
  assert.deepEqual(references[0].range.values, [2, 3, 2, 7]);
  const hover = await providers.hover.provideHover(document, position, token);
  assert.equal(hover.contents.value, "```vela\nvalue: int\n```");
  assert.equal(hover.contents.isTrusted, false);
  assert.deepEqual(hover.range.values, [2, 3, 2, 7]);
  const prepared = await providers.rename.prepareRename(document, position, token);
  assert.deepEqual(prepared.values, [2, 3, 2, 7]);
  const renamed = await providers.rename.provideRenameEdits(document, position, "Element", token);
  assert.equal(renamed.replacements.length, 1);
  assert.equal(renamed.replacements[0].uri.toString(), "file:///test.vela");
  assert.deepEqual(renamed.replacements[0].range.values, [2, 3, 2, 7]);
  assert.equal(renamed.replacements[0].newText, "Element");
  const semantic = await providers.semantic.provideDocumentSemanticTokens(document, token);
  assert.deepEqual(Array.from(semantic.data), protocolTokens);
  const links = await providers.links.provideDocumentLinks(document, token);
  assert.equal(links[0].target.toString(), "file:///library.vela");
  assert.equal(links[0].tooltip, "Open imported Vela module");
  assert.deepEqual(links[0].range.values, [2, 3, 2, 7]);
  const options = { tabSize: 2 };
  const formatted = await providers.formatting.provideDocumentFormattingEdits(document, options, token);
  assert.equal(formatted[0].newText, "formatted");
  assert.deepEqual(formatted[0].range.values, [2, 3, 2, 7]);
  assert.equal(formatted[1].newEol, mock.EndOfLine.LF);
  let invalidations = 0;
  providers.links.onDidChangeDocumentLinks(() => invalidations++);
  let semanticInvalidations = 0;
  providers.semantic.onDidChangeSemanticTokens(() => semanticInvalidations++);
  refreshLinks();
  assert.equal(invalidations, 1);
  assert.equal(semanticInvalidations, 1);
  stale = true;
  assert.equal((await providers.completion.provideCompletionItems(document, position, token)).length, 0);
  assert.equal(await providers.definition.provideDefinition(document, position, token), null);
  assert.equal((await providers.references.provideReferences(document, position, { includeDeclaration: false }, token)).length, 0);
  assert.equal(await providers.hover.provideHover(document, position, token), null);
  assert.equal(await providers.rename.prepareRename(document, position, token), null);
  assert.equal(await providers.rename.provideRenameEdits(document, position, "Element", token), null);
  assert.equal(await providers.semantic.provideDocumentSemanticTokens(document, token), null);
  assert.equal((await providers.links.provideDocumentLinks(document, token)).length, 0);
  assert.equal((await providers.formatting.provideDocumentFormattingEdits(document, options, token)).length, 0);
  const otherDocument = { uri: { scheme: "file" }, languageId: "vela", version: 1, isClosed: false };
  mock.workspace.textDocuments = [otherDocument];
  staleDocument = otherDocument;
  const beforeReferences = events.length;
  assert.equal((await providers.references.provideReferences(document, position,
    { includeDeclaration: false }, token)).length, 1);
  assert.deepEqual(events.slice(beforeReferences), ["flush", "flush", "textDocument/references"]);
  token.isCancellationRequested = true;
  const count = events.length;
  assert.equal((await providers.links.provideDocumentLinks(document, token)).length, 0);
  assert.equal((await providers.completion.provideCompletionItems(document, position, token)).length, 0);
  assert.equal(await providers.hover.provideHover(document, position, token), null);
  assert.equal(await providers.semantic.provideDocumentSemanticTokens(document, token), null);
  assert.equal((await providers.references.provideReferences(document, position,
    { includeDeclaration: false }, token)).length, 0);
  assert.equal(events.length, count);
});
