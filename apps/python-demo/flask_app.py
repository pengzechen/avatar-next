from flask import Flask, jsonify, request
import os
import platform
import socket
import time

app = Flask(__name__)
START_NS = time.time_ns()


@app.get("/")
def index():
    return f"""<!doctype html>
<html>
<head><meta charset="utf-8"><title>Avatar Flask</title></head>
<body style="font-family:monospace;max-width:720px;margin:40px auto">
<h1>Avatar OS + Flask</h1>
<p>Hello from <b>{socket.gethostname()}</b>.</p>
<table border="1" cellpadding="6" cellspacing="0">
<tr><td>Python</td><td>{platform.python_version()}</td></tr>
<tr><td>Flask</td><td>{__import__('flask').__version__}</td></tr>
<tr><td>Kernel</td><td>{platform.release()}</td></tr>
<tr><td>Uptime</td><td>{time.time() - START_NS / 1e9:.1f}s</td></tr>
<tr><td>Client</td><td>{request.remote_addr}</td></tr>
<tr><td>X-Forwarded-For</td><td>{request.headers.get('X-Forwarded-For', '-')}</td></tr>
</table>
<p>Try <a href="/api/info">/api/info</a>,
<a href="/nginx/">/nginx/</a>,
<a href="/static/hello.txt">/static/hello.txt</a>.</p>
</body></html>"""


@app.get("/api/info")
def info():
    return jsonify({
        "app": "avatar-flask",
        "hostname": socket.gethostname(),
        "python": platform.python_version(),
        "flask": __import__("flask").__version__,
        "kernel": platform.release(),
        "pid": os.getpid(),
        "uptime_s": round(time.time() - START_NS / 1e9, 3),
        "remote_addr": request.remote_addr,
        "forwarded_for": request.headers.get("X-Forwarded-For"),
    })


@app.get("/api/time")
def now():
    return jsonify({"unix": time.time(), "monotonic": time.monotonic()})


@app.post("/api/echo")
def echo():
    return jsonify({
        "json": request.get_json(silent=True),
        "args": request.args.to_dict(),
        "body": request.get_data(as_text=True)[:4096],
        "content_type": request.content_type,
    })


@app.get("/healthz")
def healthz():
    return "ok\n"


if __name__ == "__main__":
    app.run(host="0.0.0.0", port=8000, threaded=True)
