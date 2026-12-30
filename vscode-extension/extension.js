const vscode = require('vscode');
const crypto = require('crypto');
const fs = require('fs');
const path = require('path');
const os = require('os');
const { spawn } = require('child_process');

let runStatusBarItem;
let debugStatusBarItem;
let extensionContext = null;
let guiWebviewPanel = null;
let activeGuiProc = null;
let activeGuiTimer = null;

/**
 * CicekliScript çalıştırılabilir dosyasını (binary) çözümler:
 * 1. Kullanıcı özel ayarı (cicekliscript.executablePath)
 * 2. Eklenti içindeki yerleşik derleyici (extension/bin/cicekliscript.exe veya extension/bin/cicekliscript)
 * 3. Sistem dizinleri (~/.local/bin, /usr/local/bin, PATH)
 */
function resolveExecutable() {
    // 1. Kullanıcı özel ayarı
    const config = vscode.workspace.getConfiguration('cicekliscript');
    let customPath = config.get('executablePath');
    if (!customPath) {
        const oldConfig = vscode.workspace.getConfiguration('metescript');
        customPath = oldConfig.get('executablePath');
    }
    if (customPath && customPath.trim() !== '') {
        return customPath.trim();
    }

    // 2. Eklenti içine gömülü yerel derleyici (Bundled Binary)
    const extDir = (extensionContext && extensionContext.extensionPath) ? extensionContext.extensionPath : __dirname;
    const isWin = process.platform === 'win32';
    const binName = isWin ? 'cicekliscript.exe' : 'cicekliscript';
    const binAlt = isWin ? 'ccl.exe' : 'ccl';

    const bundledCandidates = [
        path.join(extDir, 'bin', binName),
        path.join(extDir, 'bin', binAlt),
        path.join(__dirname, 'bin', binName),
        path.join(__dirname, 'bin', binAlt)
    ];

    for (const bp of bundledCandidates) {
        try {
            if (fs.existsSync(bp)) {
                // Unix sistemlerde çalıştırma iznini garanti et (+x)
                if (!isWin) {
                    try {
                        const stat = fs.statSync(bp);
                        if ((stat.mode & 0o111) === 0) {
                            fs.chmodSync(bp, 0o755);
                        }
                    } catch (e) {
                        // yetki hatası olursa yoksay
                    }
                }
                return bp;
            }
        } catch (e) {
            // yoksay
        }
    }

    // 3. Sistem dizinlerini ara (~/.local/bin, /usr/local/bin, /usr/bin, Program Files, PATH)
    const homeDir = os.homedir();
    const candidatePaths = isWin ? [
        path.join(homeDir, '.cicekliscript', 'bin', 'ccl.exe'),
        path.join(homeDir, '.cicekliscript', 'bin', 'cicekliscript.exe'),
        'ccl.exe',
        'cicekliscript.exe',
        'ccl',
        'cicekliscript'
    ] : [
        path.join(homeDir, '.local', 'bin', 'ccl'),
        path.join(homeDir, '.local', 'bin', 'cicekliscript'),
        path.join(homeDir, '.local', 'bin', 'cicekli'),
        path.join(homeDir, '.local', 'bin', 'metescript'),
        '/usr/local/bin/ccl',
        '/usr/local/bin/cicekliscript',
        '/usr/bin/ccl',
        '/usr/bin/cicekliscript',
        'ccl',
        'cicekliscript',
        'metescript'
    ];

    for (const p of candidatePaths) {
        if (p === 'ccl' || p === 'cicekliscript' || p === 'metescript' || p === 'ccl.exe' || p === 'cicekliscript.exe') return p;
        try {
            if (fs.existsSync(p)) return p;
        } catch (e) {
            // yoksay
        }
    }

    return isWin ? 'cicekliscript.exe' : 'cicekliscript';
}

function getTerminal() {
    const termName = 'CicekliScript';
    let term = vscode.window.terminals.find(t => t.name === termName);
    if (!term) {
        term = vscode.window.createTerminal(termName);
    }
    return term;
}

function escapeHtml(s) {
    return String(s == null ? '' : s)
        .replace(/&/g, '&amp;')
        .replace(/</g, '&lt;')
        .replace(/>/g, '&gt;')
        .replace(/"/g, '&quot;')
        .replace(/'/g, '&#39;');
}

function jsonForScript(value) {
    return JSON.stringify(value == null ? null : value)
        .replace(/&/g, '\\u0026')
        .replace(/</g, '\\u003c')
        .replace(/>/g, '\\u003e')
        .replace(/\u2028/g, '\\u2028')
        .replace(/\u2029/g, '\\u2029');
}

function quotePosixArg(arg) {
    return `'${String(arg).replace(/'/g, `'\\''`)}'`;
}

function quotePowerShellArg(arg) {
    return `'${String(arg).replace(/'/g, "''")}'`;
}

function quoteCmdArg(arg) {
    return `"${String(arg).replace(/"/g, '""').replace(/%/g, '%%')}"`;
}

/**
 * Windows (PowerShell / CMD) ve Unix için komut dizesini hazırlar.
 * Windows PowerShell'de tırnak içine alınmış yolların doğrudan çalışabilmesi için
 * '& '\''path\to\exe'\'' '\''arg'\''' sözdizimi kullanılır.
 */
function formatRunCommand(exe, args = []) {
    const isWin = process.platform === 'win32';
    if (isWin) {
        const shell = (vscode.env.shell || '').toLowerCase();
        const isCmd = shell.endsWith('cmd.exe');
        if (isCmd) {
            return [quoteCmdArg(exe), ...args.map(quoteCmdArg)].join(' ');
        }
        return `& ${[quotePowerShellArg(exe), ...args.map(quotePowerShellArg)].join(' ')}`;
    }
    return [quotePosixArg(exe), ...args.map(quotePosixArg)].join(' ');
}

/**
 * Eklenti içindeki derleyiciyi doğrudan sisteme kurar:
 * Linux/macOS: ~/.local/bin/cicekliscript ve ccl
 * Windows: %USERPROFILE%\.cicekliscript\bin\cicekliscript.exe ve ccl.exe
 */
async function installToSystem() {
    const extDir = (extensionContext && extensionContext.extensionPath) ? extensionContext.extensionPath : __dirname;
    const isWin = process.platform === 'win32';
    const binName = isWin ? 'cicekliscript.exe' : 'cicekliscript';

    const sourceBin = path.join(extDir, 'bin', binName);
    if (!fs.existsSync(sourceBin)) {
        vscode.window.showErrorMessage(`CicekliScript: Eklenti içindeki derleyici ikili dosyası bulunamadı (${sourceBin})!`);
        return;
    }

    const homeDir = os.homedir();
    const targetDir = isWin ? path.join(homeDir, '.cicekliscript', 'bin') : path.join(homeDir, '.local', 'bin');

    try {
        if (!fs.existsSync(targetDir)) {
            fs.mkdirSync(targetDir, { recursive: true });
        }

        const targetBin = path.join(targetDir, binName);
        fs.copyFileSync(sourceBin, targetBin);

        if (isWin) {
            const targetCcl = path.join(targetDir, 'ccl.exe');
            fs.copyFileSync(sourceBin, targetCcl);
        } else {
            fs.chmodSync(targetBin, 0o755);
            const symlinks = ['ccl', 'cicekli', 'metescript'];
            for (const sym of symlinks) {
                const symPath = path.join(targetDir, sym);
                try {
                    fs.lstatSync(symPath);
                    fs.unlinkSync(symPath);
                } catch (e) {}
                try {
                    fs.symlinkSync(targetBin, symPath);
                } catch (e) {}
            }
        }

        const pathEnv = process.env.PATH || '';
        const inPath = pathEnv.split(path.delimiter).some(p => path.resolve(p) === path.resolve(targetDir));

        let msg = `✓ CicekliScript derleyicisi başarıyla "${targetDir}" dizinine kuruldu!`;
        if (!inPath) {
            if (isWin) {
                msg += `\nNot: 'ccl' komutunu PowerShell/CMD'den her yerde kullanabilmek için bu dizini Windows Ortam Değişkenleri PATH listesine ekleyebilirsiniz.`;
            } else {
                msg += `\nNot: Bu dizini PATH değişkeninize eklemek için terminalde şunu çalıştırabilirsiniz: export PATH="$HOME/.local/bin:$PATH"`;
            }
        }

        const choice = await vscode.window.showInformationMessage(msg, 'Terminalde Test Et', 'Tamam');
        if (choice === 'Terminalde Test Et') {
            const term = getTerminal();
            term.show(true);
            term.sendText(formatRunCommand(targetBin, ['--version']));
        }
    } catch (err) {
        vscode.window.showErrorMessage(`CicekliScript kurulurken bir hata oluştu: ${err.message}`);
    }
}

async function runCicekliScriptFile(uri) {
    let filePath;

    if (uri && uri.fsPath) {
        filePath = uri.fsPath;
    } else {
        const editor = vscode.window.activeTextEditor;
        if (!editor) {
            vscode.window.showWarningMessage('CicekliScript: Çalıştırılacak aktif bir dosya bulunamadı!');
            return;
        }
        if (editor.document.isDirty) {
            await editor.document.save();
        }
        filePath = editor.document.uri.fsPath;
    }

    const ext = path.extname(filePath).toLowerCase();
    if (ext !== '.ccl' && ext !== '.cicekli' && ext !== '.ms' && ext !== '.metescript') {
        const docLang = vscode.window.activeTextEditor && vscode.window.activeTextEditor.document.languageId;
        if (docLang !== 'cicekliscript' && docLang !== 'metescript') {
            const answer = await vscode.window.showWarningMessage(
                `"${path.basename(filePath)}" bir CicekliScript (.ccl) dosyası gibi görünmüyor. Yine de çalıştırmak ister misiniz?`,
                'Evet', 'İptal'
            );
            if (answer !== 'Evet') return;
        }
    }

    const exe = resolveExecutable();
    const term = getTerminal();
    term.show(true);

    const config = vscode.workspace.getConfiguration('cicekliscript');
    if (config.get('clearTerminalBeforeRun', true)) {
        term.sendText(process.platform === 'win32' ? 'cls' : 'clear');
    }

    // Dosyayı çalıştır (PowerShell/CMD/Unix uyumlu format)
    term.sendText(formatRunCommand(exe, [filePath]));
}

/**
 * Doğrudan VS Code Grafiksel Hata Ayıklayıcısını Başlatır (Native DAP Session)
 */
async function startNativeDebugging(uri) {
    let filePath;

    if (uri && uri.fsPath) {
        filePath = uri.fsPath;
    } else {
        const editor = vscode.window.activeTextEditor;
        if (!editor) {
            vscode.window.showWarningMessage('CicekliScript: Hata ayıklanacak aktif bir dosya bulunamadı!');
            return;
        }
        if (editor.document.isDirty) {
            await editor.document.save();
        }
        filePath = editor.document.uri.fsPath;
    }

    const folder = vscode.workspace.workspaceFolders ? vscode.workspace.workspaceFolders[0] : undefined;
    return vscode.debug.startDebugging(folder, {
        type: 'cicekliscript',
        name: 'Debug CicekliScript File',
        request: 'launch',
        program: filePath,
        stopOnEntry: false
    });
}

async function debugCicekliScriptFile(uri) {
    let filePath;

    if (uri && uri.fsPath) {
        filePath = uri.fsPath;
    } else {
        const editor = vscode.window.activeTextEditor;
        if (!editor) {
            vscode.window.showWarningMessage('CicekliScript: Debug edilecek aktif bir dosya bulunamadı!');
            return;
        }
        if (editor.document.isDirty) {
            await editor.document.save();
        }
        filePath = editor.document.uri.fsPath;
    }

    const exe = resolveExecutable();
    const term = getTerminal();
    term.show(true);

    const config = vscode.workspace.getConfiguration('cicekliscript');
    if (config.get('clearTerminalBeforeRun', true)) {
        term.sendText(process.platform === 'win32' ? 'cls' : 'clear');
    }

    // CLI Debugger'ı başlat (--debug)
    term.sendText(formatRunCommand(exe, ['--debug', filePath]));
}

class CicekliDebugAdapterDescriptorFactory {
    createDebugAdapterDescriptor(session) {
        const exe = resolveExecutable();
        return new vscode.DebugAdapterExecutable(exe, ['--dap']);
    }
}

async function runSelection() {
    const editor = vscode.window.activeTextEditor;
    if (!editor) return;

    const selection = editor.selection;
    const text = selection.isEmpty ? editor.document.lineAt(selection.active.line).text : editor.document.getText(selection);
    if (!text || text.trim() === '') return;

    const exe = resolveExecutable();
    const term = getTerminal();
    term.show(true);

    // Çok satırlı veya Windows/özel karakterli seçimleri geçici dosyadan çalıştır
    if (process.platform === 'win32' || /[\r\n]/.test(text)) {
        const tmpFile = path.join(os.tmpdir(), 'cicekliscript_selection.ccl');
        try {
            fs.writeFileSync(tmpFile, text, 'utf8');
            term.sendText(formatRunCommand(exe, [tmpFile]));
        } catch (err) {
            vscode.window.showErrorMessage(`CicekliScript: Seçili kod çalıştırılamadı: ${err.message}`);
        }
        return;
    }

    // Tek satırlı POSIX kodu güvenli tırnaklama ile -c üzerinden çalıştır
    term.sendText(formatRunCommand(exe, ['-c', text]));
}

function openRepl() {
    const exe = resolveExecutable();
    const term = getTerminal();
    term.show(true);
    term.sendText(formatRunCommand(exe, []));
}

function stopActiveGuiProc() {
    if (activeGuiTimer) {
        clearTimeout(activeGuiTimer);
        activeGuiTimer = null;
    }
    if (activeGuiProc) {
        try {
            activeGuiProc.kill();
        } catch (e) {}
        activeGuiProc = null;
    }
}

async function runGuiPreview(uri) {
    let filePath;
    if (uri && uri.fsPath) {
        filePath = uri.fsPath;
    } else {
        const editor = vscode.window.activeTextEditor;
        if (!editor) {
            vscode.window.showWarningMessage('CicekliScript: Önizlenecek aktif bir dosya bulunamadı!');
            return;
        }
        if (editor.document.isDirty) {
            await editor.document.save();
        }
        filePath = editor.document.uri.fsPath;
    }

    const exe = resolveExecutable();
    if (!exe) {
        vscode.window.showErrorMessage('CicekliScript: Derleyici ikili dosyası bulunamadı!');
        return;
    }

    stopActiveGuiProc();

    if (!guiWebviewPanel) {
        guiWebviewPanel = vscode.window.createWebviewPanel(
            'cicekliscriptGui',
            'CicekliScript GUI Önizleme',
            vscode.ViewColumn.Beside,
            {
                enableScripts: true,
                retainContextWhenHidden: true
            }
        );
        guiWebviewPanel.onDidDispose(() => {
            stopActiveGuiProc();
            guiWebviewPanel = null;
        });
    } else {
        guiWebviewPanel.reveal(vscode.ViewColumn.Beside);
    }

    guiWebviewPanel.webview.html = getLoadingWebviewHtml(path.basename(filePath));

    // CICEKLI_GUI_HEADLESS=1 ile çalıştırıp JSON dökümünü al
    const proc = spawn(exe, [filePath], {
        env: { ...process.env, CICEKLI_GUI_HEADLESS: '1' }
    });
    activeGuiProc = proc;
    let timedOut = false;
    activeGuiTimer = setTimeout(() => {
        if (activeGuiProc === proc) {
            timedOut = true;
            try { proc.kill(); } catch (e) {}
        }
    }, 15000);

    let stdout = '';
    let stderr = '';

    proc.stdout.on('data', (d) => { stdout += d.toString(); });
    proc.stderr.on('data', (d) => { stderr += d.toString(); });

    proc.on('close', (code) => {
        if (activeGuiProc !== proc) return;
        activeGuiProc = null;
        if (activeGuiTimer) {
            clearTimeout(activeGuiTimer);
            activeGuiTimer = null;
        }
        if (timedOut) {
            stderr += (stderr ? '\n' : '') + 'GUI önizleme zaman aşımına uğradı (15 sn).';
        }
        let guiData = null;
        const re = /(?:CICEKLI_GUI|METE_GUI)\s+(\{.*\})/g;
        let match;
        while ((match = re.exec(stdout)) !== null) {
            try {
                guiData = JSON.parse(match[1]);
            } catch (e) {}
        }

        const cleanStdout = stdout.split('\n').filter(line => !/^(?:CICEKLI_GUI|METE_GUI)\s+\{/.test(line.trim())).join('\n');

        if (guiWebviewPanel) {
            guiWebviewPanel.webview.html = getGuiWebviewHtml(path.basename(filePath), guiData, cleanStdout, stderr, code);
        }
    });

    proc.on('error', (err) => {
        if (activeGuiProc !== proc) return;
        activeGuiProc = null;
        if (activeGuiTimer) {
            clearTimeout(activeGuiTimer);
            activeGuiTimer = null;
        }
        if (guiWebviewPanel) {
            guiWebviewPanel.webview.html = getErrorWebviewHtml(path.basename(filePath), err.message);
        }
    });
}

function getGuiWebviewHtml(fileName, guiData, stdout, stderr, exitCode) {
    const nonce = crypto.randomBytes(16).toString('base64');
    const dataJson = jsonForScript(guiData || null);
    const safeFileName = escapeHtml(fileName);
    const safeExitCode = escapeHtml(exitCode == null ? '' : String(exitCode));
    const safeOutput = escapeHtml(stdout || stderr ? (stdout + (stderr ? '\nHata:\n' + stderr : '')) : '(Standart çıktı yok)');
    return `<!DOCTYPE html>
<html lang="tr">
<head>
<meta charset="UTF-8">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; style-src 'unsafe-inline'; script-src 'nonce-${nonce}';">
<style>
  body {
    background: var(--vscode-editor-background, #1e1e1e);
    color: var(--vscode-editor-foreground, #d4d4d4);
    font-family: var(--vscode-font-family, -apple-system, BlinkMacSystemFont, 'Segoe UI', sans-serif);
    margin: 0;
    padding: 16px;
    display: flex;
    flex-direction: column;
    gap: 16px;
  }
  .header {
    display: flex;
    align-items: center;
    justify-content: space-between;
    padding-bottom: 8px;
    border-bottom: 1px solid var(--vscode-panel-border, #333);
  }
  .title {
    font-size: 16px;
    font-weight: 600;
    display: flex;
    align-items: center;
    gap: 8px;
  }
  .tag {
    font-size: 11px;
    padding: 2px 6px;
    border-radius: 4px;
    background: #0284c7;
    color: #fff;
  }
  .canvas-card {
    background: #111;
    border: 1px solid var(--vscode-panel-border, #444);
    border-radius: 8px;
    overflow: hidden;
    display: inline-block;
    align-self: flex-start;
    box-shadow: 0 4px 16px rgba(0,0,0,0.4);
  }
  .window-bar {
    background: #252526;
    padding: 6px 12px;
    font-size: 12px;
    display: flex;
    align-items: center;
    gap: 8px;
    border-bottom: 1px solid #333;
  }
  .window-dots {
    display: flex;
    gap: 4px;
  }
  .dot {
    width: 10px;
    height: 10px;
    border-radius: 50%;
  }
  .dot-red { background: #ff5f56; }
  .dot-yellow { background: #ffbd2e; }
  .dot-green { background: #27c93f; }
  canvas {
    display: block;
    background: #ffffff;
  }
  .terminal-box {
    background: var(--vscode-terminal-background, #141414);
    border: 1px solid var(--vscode-panel-border, #333);
    border-radius: 6px;
    padding: 12px;
    font-family: var(--vscode-editor-font-family, monospace);
    font-size: 12px;
    max-height: 200px;
    overflow-y: auto;
    white-space: pre-wrap;
  }
  .term-title {
    font-size: 11px;
    text-transform: uppercase;
    letter-spacing: 0.05em;
    color: var(--vscode-descriptionForeground, #888);
    margin-bottom: 6px;
  }
  .no-gui {
    padding: 20px;
    background: rgba(255, 193, 7, 0.1);
    border: 1px solid rgba(255, 193, 7, 0.3);
    border-radius: 6px;
    color: #ffc107;
  }
</style>
</head>
<body>
  <div class="header">
    <div class="title">
      <span>📐 CicekliScript GUI Önizleme</span>
      <span class="tag">${safeFileName}</span>
    </div>
    <div style="font-size: 12px; color: #888;">Çıkış Kodu: ${safeExitCode}</div>
  </div>

  <div id="guiContainer"></div>

  <div>
    <div class="term-title">Çıktı &amp; Loglar</div>
    <div class="terminal-box">${safeOutput}</div>
  </div>

  <script nonce="${nonce}">
    const data = ${dataJson};
    const container = document.getElementById('guiContainer');

    function rgbStr(f) {
      const c = (v) => Math.max(0, Math.min(255, Math.round((Number(v) || 0) * 255)));
      return 'rgb(' + c(f[0]) + ',' + c(f[1]) + ',' + c(f[2]) + ')';
    }

    const w = data ? Number(data.w) : 0;
    const h = data ? Number(data.h) : 0;
    if (data && Number.isFinite(w) && Number.isFinite(h) && w > 0 && h > 0 && w <= 4096 && h <= 4096) {
      const card = document.createElement('div');
      card.className = 'canvas-card';

      const bar = document.createElement('div');
      bar.className = 'window-bar';
      const dots = document.createElement('div');
      dots.className = 'window-dots';
      ['dot-red', 'dot-yellow', 'dot-green'].forEach(cls => {
        const s = document.createElement('span');
        s.className = 'dot ' + cls;
        dots.appendChild(s);
      });
      const titleSpan = document.createElement('span');
      titleSpan.style.marginLeft = '6px';
      titleSpan.textContent = (data.title || 'CicekliScript Penceresi') + ' (' + w + 'x' + h + ')';
      bar.appendChild(dots);
      bar.appendChild(titleSpan);
      card.appendChild(bar);

      const canvas = document.createElement('canvas');
      canvas.width = Math.round(w);
      canvas.height = Math.round(h);
      card.appendChild(canvas);
      container.appendChild(card);

      const ctx = canvas.getContext('2d');
      ctx.fillStyle = '#ffffff';
      ctx.fillRect(0, 0, canvas.width, canvas.height);

      (Array.isArray(data.ops) ? data.ops : []).forEach(op => {
        if (!Array.isArray(op)) return;
        const type = op[0];
        if (type === 'color') {
          ctx.fillStyle = rgbStr(op.slice(1, 4));
          ctx.fillRect(0, 0, canvas.width, canvas.height);
        } else if (type === 'rect') {
          ctx.fillStyle = rgbStr(op.slice(5, 8));
          ctx.fillRect(Number(op[1]) || 0, Number(op[2]) || 0, Number(op[3]) || 0, Number(op[4]) || 0);
        } else if (type === 'circle') {
          ctx.fillStyle = rgbStr(op.slice(4, 7));
          ctx.beginPath();
          ctx.arc(Number(op[1]) || 0, Number(op[2]) || 0, Math.max(0, Number(op[3]) || 0), 0, 2 * Math.PI);
          ctx.fill();
        } else if (type === 'line') {
          ctx.strokeStyle = rgbStr(op.slice(5, 8));
          ctx.lineWidth = Number(op[8]) || 1;
          ctx.beginPath();
          ctx.moveTo(Number(op[1]) || 0, Number(op[2]) || 0);
          ctx.lineTo(Number(op[3]) || 0, Number(op[4]) || 0);
          ctx.stroke();
        } else if (type === 'text') {
          const sz = Math.max(1, Math.min(256, Number(op[5]) || 14));
          ctx.fillStyle = rgbStr(op.slice(2, 5));
          ctx.font = 'bold ' + sz + 'px Sans, Arial, sans-serif';
          ctx.fillText(String(op[1] == null ? '' : op[1]), Number(op[6]) || 0, (Number(op[7]) || 0) + sz);
        }
      });
    } else {
      container.innerHTML = '<div class="no-gui">⚠️ Bu programda aktif bir GUI penceresi (<code>cicekli.window(...)</code>) oluşturulmadı veya henüz çizim yapılmadı.<br><br>💡 İpucu: GUI penceresini yerel masaüstünüzde (Windows / Linux penceresi olarak) çalıştırmak için yukarıdaki <strong>▶ CicekliScript</strong> (Ctrl+F5) butonunu kullanabilirsiniz.</div>';
    }
  </script>
</body>
</html>`;
}

function getLoadingWebviewHtml(fileName) {
    return `<!DOCTYPE html><html><head><meta charset="UTF-8"><meta http-equiv="Content-Security-Policy" content="default-src 'none'; style-src 'unsafe-inline';"></head><body style="background:#1e1e1e;color:#ccc;font-family:sans-serif;padding:24px;"><h3>⏳ "${escapeHtml(fileName)}" çalıştırılıyor ve grafikler çiziliyor...</h3></body></html>`;
}

function getErrorWebviewHtml(fileName, err) {
    return `<!DOCTYPE html><html><head><meta charset="UTF-8"><meta http-equiv="Content-Security-Policy" content="default-src 'none'; style-src 'unsafe-inline';"></head><body style="background:#1e1e1e;color:#ff5f56;font-family:sans-serif;padding:24px;"><h3>❌ Hata: ${escapeHtml(fileName)}</h3><pre>${escapeHtml(err)}</pre></body></html>`;
}

function updateStatusBarItem() {
    const editor = vscode.window.activeTextEditor;
    if (editor && (editor.document.languageId === 'cicekliscript' || editor.document.languageId === 'metescript' || editor.document.fileName.endsWith('.ccl') || editor.document.fileName.endsWith('.cicekli') || editor.document.fileName.endsWith('.ms') || editor.document.fileName.endsWith('.metescript'))) {
        runStatusBarItem.show();
        debugStatusBarItem.show();
    } else {
        runStatusBarItem.hide();
        debugStatusBarItem.hide();
    }
}

function activate(context) {
    extensionContext = context;

    // 1. Çalıştırma Komutları
    const runCmd = vscode.commands.registerCommand('cicekliscript.run', (uri) => {
        return runCicekliScriptFile(uri);
    });
    const runCmdOld = vscode.commands.registerCommand('metescript.run', (uri) => {
        return runCicekliScriptFile(uri);
    });

    const runTerminalCmd = vscode.commands.registerCommand('cicekliscript.runInTerminal', (uri) => {
        return runCicekliScriptFile(uri);
    });
    const runTerminalCmdOld = vscode.commands.registerCommand('metescript.runInTerminal', (uri) => {
        return runCicekliScriptFile(uri);
    });

    const runSelectionCmd = vscode.commands.registerCommand('cicekliscript.runSelection', () => {
        return runSelection();
    });
    const runSelectionCmdOld = vscode.commands.registerCommand('metescript.runSelection', () => {
        return runSelection();
    });

    const replCmd = vscode.commands.registerCommand('cicekliscript.openRepl', () => {
        return openRepl();
    });

    const installCmd = vscode.commands.registerCommand('cicekliscript.installToSystem', () => {
        return installToSystem();
    });

    const openDocsCmd = vscode.commands.registerCommand('cicekliscript.openDocs', () => {
        vscode.env.openExternal(vscode.Uri.parse('https://drkkahraman.github.io/CicekliScript/'));
    });
    const openDocsCmdOld = vscode.commands.registerCommand('metescript.openDocs', () => {
        vscode.env.openExternal(vscode.Uri.parse('https://drkkahraman.github.io/CicekliScript/'));
    });

    const runGuiPreviewCmd = vscode.commands.registerCommand('cicekliscript.runGuiPreview', (uri) => {
        return runGuiPreview(uri);
    });

    const debugCmd = vscode.commands.registerCommand('cicekliscript.debug', (uri) => {
        return startNativeDebugging(uri);
    });

    const debugCliCmd = vscode.commands.registerCommand('cicekliscript.debugCli', (uri) => {
        return debugCicekliScriptFile(uri);
    });

    // 2. VS Code Native Debugger Adapter (F5)
    const debugFactory = new CicekliDebugAdapterDescriptorFactory();
    const debugProvider = vscode.debug.registerDebugAdapterDescriptorFactory('cicekliscript', debugFactory);

    // 3. Status Bar Butonları (▶ CicekliScript Çalıştır & 🐞 Debug)
    runStatusBarItem = vscode.window.createStatusBarItem(vscode.StatusBarAlignment.Left, 100);
    runStatusBarItem.command = 'cicekliscript.run';
    runStatusBarItem.text = '$(play) CicekliScript';
    runStatusBarItem.tooltip = 'Aktif CicekliScript dosyasını çalıştır (Ctrl+F5)';

    debugStatusBarItem = vscode.window.createStatusBarItem(vscode.StatusBarAlignment.Left, 99);
    debugStatusBarItem.command = 'cicekliscript.debug';
    debugStatusBarItem.text = '$(debug-alt) Debug';
    debugStatusBarItem.tooltip = 'CicekliScript: Dosyayı Doğrudan Hata Ayıkla (F5)';

    context.subscriptions.push(
        runCmd,
        runCmdOld,
        runTerminalCmd,
        runTerminalCmdOld,
        runSelectionCmd,
        runSelectionCmdOld,
        replCmd,
        installCmd,
        openDocsCmd,
        openDocsCmdOld,
        runGuiPreviewCmd,
        debugCmd,
        debugCliCmd,
        debugProvider,
        runStatusBarItem,
        debugStatusBarItem,
        vscode.window.onDidChangeActiveTextEditor(updateStatusBarItem),
        vscode.workspace.onDidOpenTextDocument(updateStatusBarItem)
    );

    updateStatusBarItem();
}

function deactivate() {
    stopActiveGuiProc();
    if (runStatusBarItem) {
        runStatusBarItem.dispose();
    }
    if (debugStatusBarItem) {
        debugStatusBarItem.dispose();
    }
}

module.exports = {
    activate,
    deactivate
};
