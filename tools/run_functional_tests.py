# -*- coding: utf-8 -*-
"""Full functional test suite for PrtEasyServer (run outside sandbox)."""
import socket
import sys
import io
import os
import time

sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")

HOST = "127.0.0.1"
WEB = 80
PDF = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "test_api.pdf")

results = []


def report(name, ok, detail=""):
    results.append((name, ok, detail))
    print("[{}] {} {}".format("PASS" if ok else "FAIL", name, detail), flush=True)


def http_req(method, path, body=None, headers=None, host=HOST, port=WEB, timeout=20):
    s = socket.create_connection((host, port), timeout=timeout)
    req = "{} {} HTTP/1.1\r\nHost: {}\r\nConnection: close\r\n".format(method, path, host)
    for k, v in (headers or {}).items():
        req += "{}: {}\r\n".format(k, v)
    if body is not None:
        req += "Content-Length: {}\r\n".format(len(body))
    req += "\r\n"
    s.sendall(req.encode() + (body or b""))
    resp = b""
    while True:
        c = s.recv(65536)
        if not c:
            break
        resp += c
    s.close()
    head, _, b = resp.partition(b"\r\n\r\n")
    lines = head.split(b"\r\n")
    status = int(lines[0].split()[1]) if lines and len(lines[0].split()) > 1 else 0
    return status, b


# ---------- HTTP API ----------
st, b = http_req("GET", "/api/printers")
report("HTTP GET /api/printers", st == 200 and b.count(b'"name"') >= 1,
       "status={} body={}".format(st, b.decode("utf-8", "replace")[:120]))

st, b = http_req("GET", "/")
report("HTTP GET / 设置页", st == 200 and len(b) > 1000, "status={} size={}".format(st, len(b)))

st, b = http_req("GET", "/api/print?printer=test")
report("HTTP GET /api/print 应拒绝", st == 405 or st == 400, "status={} body={}".format(st, b[:80]))

st, b = http_req("POST", "/api/print?printer=NOPE", body=b"x")
report("HTTP 未知打印机应拒绝", st == 400, "status={} body={}".format(st, b[:80]))

st, b = http_req("POST", "/api/print", body=b"x")
report("HTTP 缺 printer 应拒绝", st == 400, "status={} body={}".format(st, b[:80]))

st, b = http_req("POST", "/api/print?printer=NOPE2")
report("HTTP 空 body 应拒绝", st == 400, "status={} body={}".format(st, b[:80]))

st, b = http_req("GET", "/no/such/path")
report("HTTP 未知路径 404", st == 404, "status={}".format(st))

# ---------- hostname / IPv6 连接 ----------
hostname = socket.gethostname()
try:
    st, b = http_req("GET", "/api/printers", host=hostname)
    report("HTTP 经计算机名({})连接".format(hostname), st == 200, "status={}".format(st))
except Exception as e:
    report("HTTP 经计算机名({})连接".format(hostname), False, repr(e))

try:
    st, b = http_req("GET", "/api/printers", host="::1")
    report("HTTP 经 IPv6(::1) 连接", st == 200, "status={}".format(st))
except Exception as e:
    report("HTTP 经 IPv6(::1) 连接", False, repr(e))

try:
    s = socket.create_connection((hostname, 9501), timeout=10)
    s.close()
    report("RAW 9501 经计算机名连接", True, "")
except Exception as e:
    report("RAW 9501 经计算机名连接", False, repr(e))

try:
    s = socket.create_connection(("::1", 9501), timeout=10)
    s.close()
    report("RAW 9501 经 IPv6 连接", True, "")
except Exception as e:
    report("RAW 9501 经 IPv6 连接", False, repr(e))

# ---------- LPD ----------
try:
    s = socket.create_connection((HOST, 515), timeout=10)
    s.sendall(b"\x06")
    s.shutdown(socket.SHUT_WR)
    reply = b""
    s.settimeout(5)
    try:
        while True:
            c = s.recv(4096)
            if not c:
                break
            reply += c
    except socket.timeout:
        pass
    s.close()
    queues = reply[1:].decode("utf-8", "replace").strip().splitlines()
    report("LPD 0x06 列队列", len(reply) > 0 and reply[0] == 0 and len(queues) == 5,
           "queues={}".format(queues))
except Exception as e:
    report("LPD 0x06 列队列", False, repr(e))

# ---------- POST /api/print PDF 到 Zebra 假队列（需假标签机在听 9601/9602）----------
with open(PDF, "rb") as f:
    pdf_bytes = f.read()

qname = "Zebra GK888 (ZPL) 测试"
from urllib.parse import quote
path = "/api/print?printer=" + quote(qname) + "&copies=1"
try:
    st, b = http_req("POST", path, body=pdf_bytes)
    report("HTTP POST PDF→Zebra 队列", st == 200, "status={} body={}".format(st, b[:120].decode("utf-8", "replace")))
except Exception as e:
    report("HTTP POST PDF→Zebra 队列", False, repr(e))

qname2 = "芯烨 XPrinter 58mm 测试"
path2 = "/api/print?printer=" + quote(qname2)
try:
    st, b = http_req("POST", path2, body=pdf_bytes)
    report("HTTP POST PDF→芯烨队列", st == 200, "status={} body={}".format(st, b[:120].decode("utf-8", "replace")))
except Exception as e:
    report("HTTP POST PDF→芯烨队列", False, repr(e))

# PNG 图片负载（P0-1 修复验证）
PNG = os.path.join(os.path.dirname(os.path.abspath(__file__)), "test_image.png")
if os.path.exists(PNG):
    with open(PNG, "rb") as f:
        png_bytes = f.read()
    try:
        st, b = http_req("POST", "/api/print?printer=" + quote(qname), body=png_bytes)
        report("HTTP POST PNG→Zebra 队列(P0-1)", st == 200, "status={} body={}".format(st, b[:120].decode("utf-8", "replace")))
    except Exception as e:
        report("HTTP POST PNG→Zebra 队列(P0-1)", False, repr(e))
    try:
        st, b = http_req("POST", "/api/print?printer=" + quote(qname2), body=png_bytes)
        report("HTTP POST PNG→芯烨队列(P0-1)", st == 200, "status={} body={}".format(st, b[:120].decode("utf-8", "replace")))
    except Exception as e:
        report("HTTP POST PNG→芯烨队列(P0-1)", False, repr(e))
else:
    print("!! 缺 test_image.png，跳过图片负载测试", flush=True)

n_fail = sum(1 for _, ok, _ in results if not ok)
print("\n==== SUMMARY: {} pass, {} fail ====".format(len(results) - n_fail, n_fail), flush=True)
