# -*- coding: utf-8 -*-
"""Fake label printer: listens on TCP ports and captures raw streams to files.

Simulates a network label printer (which receives its data as a plain TCP
stream, exactly like JetDirect/9100). Usage:

    python tools/fake_label_printer.py

Captures:
    127.0.0.1:9601 -> C:\\PrtEasyServer_test\\zpl_out.prn      (Zebra GK888 测试)
    127.0.0.1:9602 -> C:\\PrtEasyServer_test\\escpos_out.prn   (芯烨 58mm 测试)
"""
import socket
import threading
import sys
import io

sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding="utf-8", errors="replace")

SINKS = [
    (9601, r"C:\PrtEasyServer_test\zpl_out.prn", "ZPL"),
    (9602, r"C:\PrtEasyServer_test\escpos_out.prn", "ESCPOS"),
]

def serve(port, out_path, tag):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port))
    srv.listen(2)
    print("[%s] listening on 127.0.0.1:%d -> %s" % (tag, port, out_path), flush=True)
    while True:
        conn, addr = srv.accept()
        chunks = []
        try:
            conn.settimeout(10)
            while True:
                data = conn.recv(65536)
                if not data:
                    break
                chunks.append(data)
        except socket.timeout:
            pass
        finally:
            conn.close()
        payload = b"".join(chunks)
        with open(out_path, "wb") as f:
            f.write(payload)
        print("[%s] job captured: %d bytes -> %s" % (tag, len(payload), out_path), flush=True)

def main():
    threads = [threading.Thread(target=serve, args=s, daemon=True) for s in SINKS]
    for t in threads:
        t.start()
    print("fake label printer ready; Ctrl+C to stop", flush=True)
    try:
        threads[0].join()
    except KeyboardInterrupt:
        pass

if __name__ == "__main__":
    main()
