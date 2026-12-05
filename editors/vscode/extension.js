'use strict';

const vscode = require('vscode');
const path = require('path');
const { LanguageClient } = require('vscode-languageclient/node');

let client;

async function activate(context) {
  const config = vscode.workspace.getConfiguration('edg');
  if (!config.get('enabled')) return;
  const command = config.get('command');
  const compilationDatabaseDirectory = config.get('compilationDatabaseDirectory');
  const cacheDirectory = config.get('cacheDirectory');
  const initialWhitelist = config.get('initialIndexWhitelist', []);
  if (!command || !compilationDatabaseDirectory || !cacheDirectory) {
    vscode.window.showErrorMessage('EDG requires a server command, compilation database directory, and cache directory.');
    return;
  }

  const output = vscode.window.createOutputChannel('EDG Language Server');
  const status = vscode.window.createStatusBarItem(vscode.StatusBarAlignment.Right, 40);
  status.name = 'EDG Language Server';
  status.text = '$(sync~spin) EDG starting';
  status.tooltip = 'EDG Language Server';
  status.show();
  context.subscriptions.push(output, status);
  const folder = vscode.workspace.workspaceFolders?.[0]?.uri.fsPath;
  if (!folder) return;
  const serverOptions = { command, options: { cwd: folder } };
  const clientOptions = {
    documentSelector: [
      { scheme: 'file', language: 'c' },
      { scheme: 'file', language: 'cpp' },
      { scheme: 'file', language: 'cuda-cpp' }
    ],
    initializationOptions: {
      compilationDatabaseDirectory: path.resolve(folder, compilationDatabaseDirectory),
      cache: { directory: path.resolve(folder, cacheDirectory) },
      index: {
        staged: true,
        onChange: true,
        initialNoLinkage: true,
        localSymbolsInHeaders: false,
        threads: config.get('indexThreads', 1),
        interactiveThreads: config.get('interactiveIndexThreads', 1),
        initialWhitelist,
        initialBlacklist: initialWhitelist.length ? ['.*'] : []
      },
      diagnostics: { onOpen: 5000, onChange: 2000 },
      request: { timeout: config.get('requestTimeout', 90000) }
    },
    outputChannel: output
  };
  client = new LanguageClient('edg', 'EDG Language Server', serverOptions, clientOptions);
  try {
    await client.start();
    status.text = '$(check) EDG ready';
    output.appendLine('EDG client initialized; indexing may continue in the background.');
    const prioritize = (editor) => {
      if (!editor || editor.document.uri.scheme !== 'file' ||
          !['c', 'cpp', 'cuda-cpp'].includes(editor.document.languageId)) return;
      client.sendNotification('$edg/activeDocument', { uri: editor.document.uri.toString() })
        .catch(error => output.appendLine('Unable to prioritize active file: ' + String(error)));
    };
    context.subscriptions.push(vscode.window.onDidChangeActiveTextEditor(prioritize));
    prioritize(vscode.window.activeTextEditor);
  } catch (error) {
    status.text = '$(error) EDG failed';
    output.appendLine(String(error));
    vscode.window.showErrorMessage('EDG language server failed to start. See the EDG Language Server output.');
  }
}

async function deactivate() {
  if (client) await client.stop();
}

module.exports = { activate, deactivate };
