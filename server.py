#!/usr/bin/env python3
"""
Local HTTP + USB-C Serial Bridge for Conveyor Control Web App.
Allows ANY browser (Firefox, Chrome, Edge, Brave, Safari) to talk to the
ESP32-C3 over USB-C Serial without requiring Web Serial API support.
"""

import glob
import json
import os
import queue
import select
import termios
import threading
import time
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer

ROOT_DIR = os.path.dirname(os.path.abspath(__file__))
PORT = 8080


class SerialBridge:
    def __init__(self):
        self.lock = threading.Lock()
        self.fd = None
        self.port_name = None
        self.running = False
        self.reader_thread = None
        self.clients = set()
        self.clients_lock = threading.Lock()

    def list_ports(self):
        ports = sorted(glob.glob('/dev/ttyACM*') + glob.glob('/dev/ttyUSB*'))
        return ports

    def broadcast(self, event_type, payload):
        msg = f"event: {event_type}\ndata: {payload}\n\n".encode('utf-8')
        with self.clients_lock:
            dead = []
            for q in self.clients:
                try:
                    q.put_nowait(msg)
                except queue.Full:
                    dead.append(q)
            for q in dead:
                self.clients.discard(q)

    def _configure_tty(self, fd):
        attrs = termios.tcgetattr(fd)
        # Raw mode: no echo, no canonical line buffering, no CR/LF translation
        attrs[0] = 0
        attrs[1] = 0
        attrs[2] = (attrs[2] & ~(termios.PARENB | termios.CSTOPB | termios.CSIZE | termios.CRTSCTS | termios.HUPCL)) | termios.CS8 | termios.CLOCAL | termios.CREAD
        attrs[3] = 0
        attrs[4] = termios.B115200
        attrs[5] = termios.B115200
        attrs[6][termios.VMIN] = 0
        attrs[6][termios.VTIME] = 1
        termios.tcsetattr(fd, termios.TCSANOW, attrs)
        termios.tcflush(fd, termios.TCIOFLUSH)

    def connect(self, port_name=None):
        with self.lock:
            if self.fd is not None:
                return self.port_name

            ports = self.list_ports()
            target = port_name or (ports[0] if ports else None)
            if not target:
                raise RuntimeError("No ESP32-C3 USB-C port found (/dev/ttyACM* or /dev/ttyUSB*). Plug in your board.")

            fd = os.open(target, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
            try:
                self._configure_tty(fd)
            except Exception:
                os.close(fd)
                raise

            self.fd = fd
            self.port_name = target
            self.running = True
            self.reader_thread = threading.Thread(target=self._read_loop, daemon=True)
            self.reader_thread.start()
            self.broadcast("status", json.dumps({"connected": True, "port": target}))
            return target

    def disconnect(self):
        with self.lock:
            self.running = False
            if self.fd is not None:
                try:
                    os.close(self.fd)
                except OSError:
                    pass
                self.fd = None
            old_port = self.port_name
            self.port_name = None
        if old_port:
            self.broadcast("status", json.dumps({"connected": False, "port": None}))

    def write_line(self, cmd):
        with self.lock:
            if self.fd is None:
                raise RuntimeError("Not connected to ESP32-C3")
            data = (cmd.strip() + "\n").encode('utf-8')
            os.write(self.fd, data)

    def _read_loop(self):
        buf = b""
        while self.running:
            with self.lock:
                fd = self.fd
            if fd is None:
                break
            try:
                rlist, _, _ = select.select([fd], [], [], 0.15)
                if not rlist:
                    continue
                chunk = os.read(fd, 1024)
                if not chunk:
                    # USB device disconnected
                    self.disconnect()
                    break
                buf += chunk
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    text = line.decode('utf-8', errors='replace').strip()
                    if text:
                        self.broadcast("serial", text)
            except BlockingIOError:
                continue
            except OSError:
                self.disconnect()
                break

    def register_client(self):
        q = queue.Queue(maxsize=200)
        with self.clients_lock:
            self.clients.add(q)
        return q

    def unregister_client(self, q):
        with self.clients_lock:
            self.clients.discard(q)


bridge = SerialBridge()


class ConveyorHandler(SimpleHTTPRequestHandler):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, directory=ROOT_DIR, **kwargs)

    def end_headers(self):
        # Prevent browsers from caching stale HTML/JS/CSS
        if not self.path.startswith('/api/'):
            self.send_header('Cache-Control', 'no-store, must-revalidate')
        super().end_headers()

    def log_message(self, format, *args):
        # Suppress noisy static file logs; keep errors visible
        pass

    def _send_json(self, code, obj):
        body = json.dumps(obj).encode('utf-8')
        self.send_response(code)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        self.wfile.write(body)

    def _read_json_body(self):
        length = int(self.headers.get('Content-Length', '0') or '0')
        if length <= 0:
            return {}
        raw = self.rfile.read(length).decode('utf-8', errors='replace')
        return json.loads(raw) if raw.strip() else {}

    def do_GET(self):
        if self.path == '/api/ports':
            self._send_json(200, {
                "ports": bridge.list_ports(),
                "connected": bridge.fd is not None,
                "activePort": bridge.port_name
            })
            return

        if self.path == '/api/stream':
            self.send_response(200)
            self.send_header('Content-Type', 'text/event-stream')
            self.send_header('Cache-Control', 'no-cache')
            self.send_header('Connection', 'keep-alive')
            self.end_headers()

            q = bridge.register_client()
            try:
                init_evt = f"event: status\ndata: {json.dumps({'connected': bridge.fd is not None, 'port': bridge.port_name})}\n\n"
                self.wfile.write(init_evt.encode('utf-8'))
                self.wfile.flush()

                while True:
                    try:
                        msg = q.get(timeout=15)
                        self.wfile.write(msg)
                        self.wfile.flush()
                    except queue.Empty:
                        # Keepalive comment
                        self.wfile.write(b": keepalive\n\n")
                        self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError, OSError):
                pass
            finally:
                bridge.unregister_client(q)
            return

        super().do_GET()

    def do_POST(self):
        try:
            if self.path == '/api/connect':
                data = self._read_json_body()
                port = bridge.connect(data.get('port'))
                self._send_json(200, {"ok": True, "port": port})
                return

            if self.path == '/api/disconnect':
                bridge.disconnect()
                self._send_json(200, {"ok": True})
                return

            if self.path == '/api/send':
                data = self._read_json_body()
                cmd = data.get('cmd', '')
                if not cmd:
                    self._send_json(400, {"ok": False, "error": "Empty command"})
                    return
                bridge.write_line(cmd)
                self._send_json(200, {"ok": True})
                return

            self._send_json(404, {"ok": False, "error": "Not found"})
        except Exception as exc:
            self._send_json(500, {"ok": False, "error": str(exc)})


if __name__ == '__main__':
    ThreadingHTTPServer.allow_reuse_address = True
    server = ThreadingHTTPServer(('0.0.0.0', PORT), ConveyorHandler)
    print(f"Conveyor Control Server running at http://localhost:{PORT}", flush=True)
    server.serve_forever()
