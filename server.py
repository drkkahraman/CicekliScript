#!/usr/bin/env python3
import codecs
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
import uuid
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
DOCS_DIR = os.path.join(BASE_DIR, "docs")
BIN_PATH = os.path.join(BASE_DIR, "bin", "cicekliscript")
if not os.path.isfile(BIN_PATH):
    fallback_bin = os.path.join(BASE_DIR, "bin", "metescript")
    if os.path.isfile(fallback_bin):
        BIN_PATH = fallback_bin

SERVER_HOST = os.environ.get("CCL_SERVER_HOST", "127.0.0.1")
MAX_BODY_BYTES = 128 * 1024  # 128 KB
MAX_INPUT_BYTES = 64 * 1024  # 64 KB
LOCAL_ORIGIN_RE = re.compile(r"^https?://(localhost|127\.0\.0\.1)(:\d+)?$")
EXTRA_ALLOWED_ORIGINS = {
    o.strip() for o in os.environ.get("CCL_CORS_ORIGINS", "https://drkkahraman.github.io").split(",") if o.strip()
}

# --- Etkileşimli oturum yönetimi -----------------------------------------
SESSIONS = {}
SESSION_LOCK = threading.Lock()
MAX_SESSIONS = 16
SESSION_MAX_TOTAL = 120.0      # bir oturum en fazla bu kadar süre yaşayabilir (sn)
SESSION_MAX_IDLE = 30.0        # bu kadar süredir girdi/çıktı olmayan oturum sonlandırılır
REAP_INTERVAL = 5.0            # temizlik döngüsü
IDLE_KILL_REASON = "Zaman aşımı: oturum çok uzun süre hareketsiz kaldı."
TOTAL_KILL_REASON = "Zaman aşımı: oturum en fazla çalışma süresini aştı."

class CicekliScriptHandler(SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=DOCS_DIR, **kwargs)

    def _allowed_origin(self):
        origin = self.headers.get("Origin", "")
        if not origin:
            return None
        if origin in EXTRA_ALLOWED_ORIGINS or LOCAL_ORIGIN_RE.match(origin):
            return origin
        return None

    def _send_cors_headers(self):
        allowed = self._allowed_origin()
        if allowed:
            self.send_header("Access-Control-Allow-Origin", allowed)
            self.send_header("Vary", "Origin")

    def _read_json_body(self):
        raw_len = self.headers.get("Content-Length", "0")
        try:
            content_length = int(raw_len)
        except ValueError:
            self._send_json(400, {"error": "Geçersiz Content-Length başlığı."})
            return None
        if content_length < 0:
            self._send_json(400, {"error": "Geçersiz Content-Length başlığı."})
            return None
        if content_length > MAX_BODY_BYTES:
            self._send_json(413, {"error": "İstek boyutu çok büyük (maksimum 128KB)."})
            return None
        post_data = self.rfile.read(content_length) if content_length > 0 else b"{}"
        try:
            data = json.loads(post_data.decode("utf-8"))
            if not isinstance(data, dict):
                self._send_json(400, {"error": "JSON nesnesi bekleniyor."})
                return None
            return data
        except Exception as e:
            self._send_json(400, {"error": f"Geçersiz JSON: {str(e)}"})
            return None

    def do_OPTIONS(self):
        self.send_response(200)
        self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type")
        self.end_headers()

    def _send_json(self, status, payload):
        body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        if self.path == "/api/run":
            data = self._read_json_body()
            if data is None:
                return
            code = str(data.get("code", ""))
            user_stdin = str(data.get("stdin", ""))

            if not code.strip():
                self._send_json(200, {
                    "stdout": "",
                    "stderr": "Uyarı: Çalıştırılacak kod boş!",
                    "exit_code": 0,
                    "execution_time_ms": 0
                })
                return

            if len(code) > 65536:
                self._send_json(400, {"error": "Kod boyutu çok büyük (maksimum 64KB)"})
                return

            if len(user_stdin) > MAX_INPUT_BYTES:
                self._send_json(400, {"error": "Girdi boyutu çok büyük (maksimum 64KB)"})
                return

            start_time = time.time()
            temp_filename = ""
            try:
                with tempfile.NamedTemporaryFile("w", suffix=".ccl", delete=False) as tf:
                    tf.write(code)
                    temp_filename = tf.name

                proc = subprocess.run(
                    [BIN_PATH, temp_filename],
                    input=user_stdin,
                    capture_output=True,
                    text=True,
                    timeout=5,
                    env=_child_env(),
                )
                exec_time_ms = round((time.time() - start_time) * 1000, 2)
                resp = {
                    "stdout": proc.stdout,
                    "stderr": proc.stderr,
                    "exit_code": proc.returncode,
                    "execution_time_ms": exec_time_ms
                }
            except subprocess.TimeoutExpired:
                exec_time_ms = round((time.time() - start_time) * 1000, 2)
                resp = {
                    "stdout": "",
                    "stderr": "Zaman Aşımı Hatası: Kod 5 saniye içinde tamamlanamadı (sonsuz döngü olabilir).",
                    "exit_code": -1,
                    "execution_time_ms": exec_time_ms
                }
            except Exception as e:
                exec_time_ms = round((time.time() - start_time) * 1000, 2)
                resp = {
                    "stdout": "",
                    "stderr": f"Sistem hatası: {str(e)}",
                    "exit_code": -1,
                    "execution_time_ms": exec_time_ms
                }
            finally:
                _remove_tmpfile(temp_filename)

            self._send_json(200, resp)
        elif self.path == "/api/interactive/start":
            data = self._read_json_body()
            if data is None:
                return
            code = str(data.get("code", ""))
            initial_stdin = str(data.get("stdin", "") or "")

            if not code.strip():
                self._send_json(400, {"error": "Kod boş olamaz."})
                return
            if len(code) > 65536:
                self._send_json(400, {"error": "Kod boyutu çok büyük (maksimum 64KB)"})
                return
            if len(initial_stdin) > MAX_INPUT_BYTES:
                self._send_json(400, {"error": "Girdi boyutu çok büyük (maksimum 64KB)"})
                return

            try:
                sid, _session = _spawn_interactive(code, initial_stdin)
            except Exception as e:
                self._send_json(500, {"error": f"İşlem başlatılamadı: {str(e)}"})
                return
            self._send_json(200, {"id": sid})

        elif self.path.startswith("/api/interactive/") and self.path.endswith("/input"):
            sid = self.path[len("/api/interactive/"):-len("/input")]
            data = self._read_json_body()
            if data is None:
                return
            user_input = str(data.get("input", ""))
            if len(user_input) > MAX_INPUT_BYTES:
                self._send_json(400, {"error": "Girdi boyutu çok büyük (maksimum 64KB)"})
                return

            with SESSION_LOCK:
                session = SESSIONS.get(sid)
                if not session or session["proc"].poll() is not None:
                    self._send_json(404, {"error": "Oturum bulunamadı veya sona erdi."})
                    return
                try:
                    session["proc"].stdin.write(user_input.encode("utf-8"))
                    session["proc"].stdin.flush()
                    session["last_activity"] = time.time()
                except (BrokenPipeError, OSError, ValueError):
                    self._send_json(410, {"error": "Süreç girdi kabul etmiyor (sonlanmış olabilir)."})
                    return
            self._send_json(200, {"ok": True})
        elif self.path.startswith("/api/interactive/") and self.path.endswith("/stop"):
            sid = self.path[len("/api/interactive/"):-len("/stop")]
            with SESSION_LOCK:
                _close_session(sid)
            self._send_json(200, {"ok": True})
        else:
            self.send_error(404, "Not Found")

    def do_GET(self):
        if self.path.startswith("/api/interactive/") and self.path.endswith("/poll"):
            sid = self.path[len("/api/interactive/"):-len("/poll")]
            with SESSION_LOCK:
                session = SESSIONS.get(sid)
                if not session:
                    self._send_json(404, {"error": "Oturum bulunamadı."})
                    return

                proc = session["proc"]
                new_stdout = ""
                new_stderr = ""
                if not session["stdout_state"]["eof"]:
                    new_stdout = _drain_pipe(proc, proc.stdout, session["stdout_state"])
                if not session["stderr_state"]["eof"]:
                    new_stderr = _drain_pipe(proc, proc.stderr, session["stderr_state"])

                rc = proc.poll()
                if rc is not None and session["ended_at"] is None:
                    session["ended_at"] = time.time()

                payload = {
                    "stdout": new_stdout,
                    "stderr": new_stderr,
                    "running": rc is None,
                    "exit_code": rc,
                    "killed": session["killed"],
                    "kill_reason": session["kill_reason"],
                }
            self._send_json(200, payload)
        else:
            super().do_GET()

    def end_headers(self):
        self.send_header("X-Content-Type-Options", "nosniff")
        self._send_cors_headers()
        super().end_headers()

def _child_env():
    env = dict(os.environ)
    env["CICEKLI_GUI_HEADLESS"] = "1"  # GUI kodları web önizlemesi için komut dökümü yazar
    env["METE_GUI_HEADLESS"] = "1"
    return env


def _drain_pipe(proc, stream, state):
    """Eşzamansız olmayan engellemesiz okuma: mevcut olan tüm veriyi döndürür."""
    chunks = []
    try:
        while True:
            data = os.read(stream.fileno(), 8192)
            if not data:
                state["eof"] = True
                break
            chunks.append(data)
    except BlockingIOError:
        pass
    except OSError:
        state["eof"] = True
    if chunks:
        return state["decoder"].decode(b"".join(chunks))
    return ""


def _remove_tmpfile(path):
    if path:
        try:
            os.remove(path)
        except OSError:
            pass


def _close_session(sid):
    """Oturumu listeden çıkarır, süreç kapatır ve geçici dosyayı siler."""
    session = SESSIONS.pop(sid, None)
    if not session:
        return None
    try:
        proc = session["proc"]
        if proc.poll() is None:
            proc.kill()
        for f in (proc.stdout, proc.stderr, proc.stdin):
            try:
                f.close()
            except Exception:
                pass
        proc.wait(timeout=3)
    except Exception:
        pass
    _remove_tmpfile(session.get("tmpfile"))
    return session


def _session_reaper():
    while True:
        time.sleep(REAP_INTERVAL)
        now = time.time()
        with SESSION_LOCK:
            for sid in list(SESSIONS):
                s = SESSIONS[sid]
                proc = s["proc"]
                rc = proc.poll()
                if rc is not None:
                    if s["ended_at"] is None:
                        s["ended_at"] = now
                    elif now - s["ended_at"] > 60:
                        _close_session(sid)
                    continue
                if s.get("killed"):
                    continue
                if (now - s["last_activity"] > SESSION_MAX_IDLE
                        or now - s["started_at"] > SESSION_MAX_TOTAL):
                    s["killed"] = True
                    s["kill_reason"] = (TOTAL_KILL_REASON
                                        if now - s["started_at"] > SESSION_MAX_TOTAL
                                        else IDLE_KILL_REASON)
                    try:
                        proc.kill()
                        proc.wait(timeout=3)
                    except Exception:
                        pass
                    for f in (proc.stdout, proc.stderr, proc.stdin):
                        try:
                            f.close()
                        except Exception:
                            pass
                    s["stdout_state"]["eof"] = True
                    s["stderr_state"]["eof"] = True
                    _remove_tmpfile(s.get("tmpfile"))


def _spawn_interactive(code, initial_stdin=""):
    if not os.path.isfile(BIN_PATH):
        raise FileNotFoundError(f"CicekliScript binary not found: {BIN_PATH}")
    tf_name = ""
    proc = None
    try:
        with tempfile.NamedTemporaryFile("w", suffix=".ccl", delete=False) as tf:
            tf_name = tf.name
            tf.write(code)
        proc = subprocess.Popen(
            [BIN_PATH, tf_name],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=_child_env(),
        )
        os.set_blocking(proc.stdout.fileno(), False)
        os.set_blocking(proc.stderr.fileno(), False)
    except Exception:
        if proc is not None:
            try:
                proc.kill()
                proc.wait(timeout=3)
            except Exception:
                pass
            for f in (proc.stdout, proc.stderr, proc.stdin):
                try:
                    f.close()
                except Exception:
                    pass
        _remove_tmpfile(tf_name)
        raise

    session = {
        "proc": proc,
        "started_at": time.time(),
        "last_activity": time.time(),
        "ended_at": None,
        "killed": False,
        "kill_reason": "",
        "tmpfile": tf_name,
        "stdout_state": {"decoder": codecs.getincrementaldecoder("utf-8")(errors="replace"), "eof": False},
        "stderr_state": {"decoder": codecs.getincrementaldecoder("utf-8")(errors="replace"), "eof": False},
    }

    if initial_stdin:
        try:
            proc.stdin.write(initial_stdin.encode("utf-8"))
            proc.stdin.flush()
        except (BrokenPipeError, OSError):
            pass

    with SESSION_LOCK:
        sid = str(uuid.uuid4())
        SESSIONS[sid] = session
        # Limit aşılırsa en eski oturumu sonlandır
        if len(SESSIONS) > MAX_SESSIONS:
            oldest = min(SESSIONS, key=lambda k: SESSIONS[k]["started_at"])
            _close_session(oldest)
    return sid, session


def _serve_port(port):
    try:
        ThreadingHTTPServer.allow_reuse_address = True
        server = ThreadingHTTPServer((SERVER_HOST, port), CicekliScriptHandler)
        print(f"CicekliScript Dokümantasyon & Online Compiler sunucusu çalışıyor: http://{SERVER_HOST}:{port}")
        server.serve_forever()
    except Exception as e:
        print(f"Port {port} üzerinde sunucu başlatılamadı: {e}", file=sys.stderr)

def run(port=6000):
    reaper = threading.Thread(target=_session_reaper, daemon=True)
    reaper.start()

    # Port 6001'i de paralel başlat
    if port == 6000:
        t_alt = threading.Thread(target=_serve_port, args=(6001,), daemon=True)
        t_alt.start()
    elif port == 6001:
        t_alt = threading.Thread(target=_serve_port, args=(6000,), daemon=True)
        t_alt.start()

    _serve_port(port)

if __name__ == "__main__":
    try:
        p = int(sys.argv[1]) if len(sys.argv) > 1 else 6000
        if not (1 <= p <= 65535):
            raise ValueError("port out of range")
    except ValueError:
        print("Kullanım: python3 server.py [1-65535]", file=sys.stderr)
        sys.exit(1)
    run(p)
